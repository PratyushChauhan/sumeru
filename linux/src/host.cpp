#include "host.hpp"

#include "core/json.hpp"
#include "files.hpp"

#include <libayatana-appindicator/app-indicator.h>

#include <utility>

namespace sumeru::gui::wire {

/// `set_autostart` params.
struct Enabled {
  bool enabled = false;
};

}  // namespace sumeru::gui::wire

namespace sumeru::gui {
namespace {

/// Defines `window.__sumeru.api(method, params)`: a promise of the command's result that rejects
/// with the error message string, as Tauri's invoke did.
constexpr const char* kBridgeScript =
    "window.__sumeru = Object.freeze({ api: (method, params = null) =>"
    " window.webkit.messageHandlers.sumeru.postMessage({ method, params })"
    ".catch((e) => { throw e && e.message !== undefined ? e.message : String(e); }) });";

/// Calls the host answers itself; everything else goes to the engine.
enum class HostMethod {
  engine,
  get_autostart,
  set_autostart,
  open_docs,
  window_minimize,
  window_toggle_maximize,
  window_close,
  window_drag,
};

/// @param method a UI method name. @return the host method, or `engine`.
HostMethod host_method(std::string_view method) {
  constexpr std::array<std::pair<std::string_view, HostMethod>, 7> kMethods{{
      {"get_autostart", HostMethod::get_autostart},
      {"set_autostart", HostMethod::set_autostart},
      {"open_docs", HostMethod::open_docs},
      {"window_minimize", HostMethod::window_minimize},
      {"window_toggle_maximize", HostMethod::window_toggle_maximize},
      {"window_close", HostMethod::window_close},
      {"window_drag", HostMethod::window_drag},
  }};
  for (const auto& [name, value] : kMethods) {
    if (name == method) {
      return value;
    }
  }
  return HostMethod::engine;
}

/// @return the program autostart launches: the AppImage when running from one, else this binary.
Result<std::string> launcher() {
  // NOLINTNEXTLINE(concurrency-mt-unsafe) -- read-only environment, nothing calls setenv
  if (const char* appimage = std::getenv("APPIMAGE"); appimage != nullptr && *appimage == '/') {
    return std::string{appimage};
  }
  std::error_code ec;
  auto exe = std::filesystem::read_symlink("/proc/self/exe", ec);
  return ec ? fail("can't find this program: " + ec.message()) : Result<std::string>{exe.string()};
}

/// @param on whether launch-at-login should be on. @return "null", or the error.
Result<std::string> write_autostart(bool on) {
  auto home = xdg_config_home();
  auto exe = launcher();
  if (!home || !exe) {
    return fail(home ? exe.error() : home.error());
  }
  auto done = set_autostart(autostart_file(*home), on, *exe);
  return done ? Result<std::string>{"null"} : fail(done.error());
}

/// @return "true" or "false": whether the launch-at-login entry exists.
Result<std::string> read_autostart() {
  auto home = xdg_config_home();
  if (!home) {
    return fail(home.error());
  }
  std::error_code ec;
  return std::filesystem::exists(autostart_file(*home), ec) ? "true" : "false";
}

/// `script-message-with-reply-received::sumeru`. @param value the posted call. @param reply its
/// promise. @param host the Host. @return TRUE: the reply is kept and answered later.
gboolean on_message(WebKitUserContentManager* /*manager*/, JSCValue* value, WebKitScriptMessageReply* reply,
                    gpointer host) {
  const GText json{jsc_value_to_json(value, 0)};
  Pending pending{std::unique_ptr<WebKitScriptMessageReply, ReplyUnref>{webkit_script_message_reply_ref(reply)},
                  GObj<JSCContext>{as<JSCContext>(g_object_ref(jsc_value_get_context(value)))}};
  static_cast<Host*>(host)->call(json ? json.get() : "", std::move(pending));
  return TRUE;
}

/// `sumeru://` handler. @param request the page's request. @param host the Host. @return nothing;
/// answers with the file from dist/.
void on_scheme(WebKitURISchemeRequest* request, gpointer host) {
  const GText path{g_uri_unescape_string(webkit_uri_scheme_request_get_path(request), nullptr)};
  auto asset = read_asset(static_cast<Host*>(host)->dist(), path ? path.get() : "");
  if (!asset) {
    GError* error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_NOT_FOUND, asset.error().c_str());
    webkit_uri_scheme_request_finish_error(request, error);
    g_error_free(error);
    return;
  }
  const std::unique_ptr<GBytes, decltype(&g_bytes_unref)> bytes{
      g_bytes_new(asset->bytes.data(), asset->bytes.size()), &g_bytes_unref};
  const GObj<GInputStream> stream{g_memory_input_stream_new_from_bytes(bytes.get())};
  webkit_uri_scheme_request_finish(request, stream.get(), static_cast<gint64>(asset->bytes.size()),
                                   std::string{asset->mime}.c_str());
}

/// `delete-event`: closing the window hides it to the tray. @return TRUE (don't destroy it).
gboolean on_delete(GtkWidget* window, GdkEvent* /*event*/, gpointer /*data*/) {
  gtk_widget_hide(window);
  return TRUE;
}

/// Tray "Open". @param host the Host. @return nothing.
void on_open(GtkMenuItem* /*item*/, gpointer host) { static_cast<Host*>(host)->show(); }

/// Tray "Quit". @param host the Host. @return nothing.
void on_quit(GtkMenuItem* /*item*/, gpointer host) { static_cast<Host*>(host)->quit(); }

/// Quit timeout. @param host the Host. @return G_SOURCE_REMOVE (runs once).
gboolean on_quit_timeout(gpointer host) {
  static_cast<Host*>(host)->force_quit();
  return G_SOURCE_REMOVE;
}

}  // namespace

void resolve(Pending pending, const Result<std::string>& result) {
  if (result) {
    const GObj<JSCValue> value{jsc_value_new_from_json(pending.context.get(), result->c_str())};
    if (value) {
      webkit_script_message_reply_return_value(pending.reply.get(), value.get());
      return;
    }
  }
  const std::string message = result ? "invalid JSON result" : result.error();
  webkit_script_message_reply_return_error_message(pending.reply.get(), message.c_str());
}

Status Host::build(bool hidden) {
  window_ = gtk_window_new(GTK_WINDOW_TOPLEVEL);
  auto* window = as<GtkWindow>(window_);
  gtk_window_set_title(window, "sumeru");
  gtk_window_set_default_size(window, 960, 720);
  gtk_window_set_decorated(window, FALSE);
  GError* error = nullptr;
  if (gtk_window_set_icon_from_file(window, paths_.icon.c_str(), &error) == FALSE) {
    log_error("window icon", take_message(error));
  }
  connect(window_, "delete-event", &on_delete, nullptr);
  gtk_container_add(as<GtkContainer>(window_), build_webview());
  build_tray();
  if (!hidden) {
    show();
  }
  return engine_.start();
}

GtkWidget* Host::build_webview() {
  WebKitWebContext* context = webkit_web_context_get_default();
  webkit_web_context_register_uri_scheme(context, "sumeru", &on_scheme, this, nullptr);
  WebKitSecurityManager* security = webkit_web_context_get_security_manager(context);
  webkit_security_manager_register_uri_scheme_as_secure(security, "sumeru");
  webkit_security_manager_register_uri_scheme_as_cors_enabled(security, "sumeru");

  WebKitUserContentManager* content = webkit_user_content_manager_new();  // the webview takes it
  WebKitUserScript* script = webkit_user_script_new(kBridgeScript, WEBKIT_USER_CONTENT_INJECT_TOP_FRAME,
                                                    WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, nullptr, nullptr);
  webkit_user_content_manager_add_script(content, script);
  webkit_user_script_unref(script);
  connect(content, "script-message-with-reply-received::sumeru", &on_message, this);
  if (webkit_user_content_manager_register_script_message_handler_with_reply(content, "sumeru", nullptr) == FALSE) {
    log_error("bridge", "can't register the sumeru message handler");
  }
  GtkWidget* view = webkit_web_view_new_with_user_content_manager(content);
  g_object_unref(content);
  const GdkRGBA background{.red = 0.09, .green = 0.09, .blue = 0.1, .alpha = 1.0};
  webkit_web_view_set_background_color(as<WebKitWebView>(view), &background);
  // NOLINTNEXTLINE(concurrency-mt-unsafe) -- read-only environment, nothing calls setenv
  const char* dev_url = std::getenv("SUMERU_GUI_URL");  // `npm run dev` (vite) while developing
  webkit_web_view_load_uri(as<WebKitWebView>(view), dev_url != nullptr ? dev_url : "sumeru://app/");
  return view;
}

void Host::build_tray() {
  AppIndicator* tray = app_indicator_new("sumeru", paths_.icon.c_str(), APP_INDICATOR_CATEGORY_APPLICATION_STATUS);
  tray_.reset(as<GObject>(tray));
  app_indicator_set_title(tray, "sumeru");
  GtkWidget* menu = gtk_menu_new();
  GtkWidget* open_item = gtk_menu_item_new_with_label("Open");
  GtkWidget* quit_item = gtk_menu_item_new_with_label("Quit");
  connect(open_item, "activate", &on_open, this);
  connect(quit_item, "activate", &on_quit, this);
  gtk_menu_shell_append(as<GtkMenuShell>(menu), open_item);
  gtk_menu_shell_append(as<GtkMenuShell>(menu), quit_item);
  gtk_widget_show_all(menu);
  app_indicator_set_menu(tray, as<GtkMenu>(menu));
  app_indicator_set_secondary_activate_target(tray, open_item);  // middle click opens; trays send no left clicks
  app_indicator_set_status(tray, APP_INDICATOR_STATUS_ACTIVE);
}

void Host::show() {
  gtk_widget_show_all(window_);
  gtk_window_deiconify(as<GtkWindow>(window_));
  gtk_window_present(as<GtkWindow>(window_));
}

void Host::quit() {
  if (std::exchange(quitting_, true)) {
    return;
  }
  if (!engine_.running()) {
    gtk_main_quit();
    return;
  }
  engine_.close_input();
  g_timeout_add_seconds(kQuitTimeoutSeconds, &on_quit_timeout, this);
}

void Host::force_quit() {
  log_error("quit", "the engine didn't exit in time; killing it");
  engine_.kill();
  gtk_main_quit();
}

void Host::call(std::string_view json, Pending pending) {
  auto call = parse_ui_call(json);
  if (!call) {
    return resolve(std::move(pending), fail(call.error()));
  }
  if (host_method(call->method) != HostMethod::engine) {
    return resolve(std::move(pending), run_host_method(call->method, call->params));
  }
  if (pending_.size() >= kMaxPending) {
    return resolve(std::move(pending), fail("too many calls waiting on the engine"));
  }
  auto id = engine_.send(*call);
  if (!id) {
    return resolve(std::move(pending), fail(id.error()));
  }
  pending_.insert_or_assign(*id, std::move(pending));
}

Result<std::string> Host::run_host_method(std::string_view method, std::string_view params) {
  switch (host_method(method)) {
    case HostMethod::engine:
      return fail("not a host method");
    case HostMethod::get_autostart:
      return read_autostart();
    case HostMethod::set_autostart: {
      auto enabled = parse_json<wire::Enabled>(params);
      return enabled ? write_autostart(enabled->enabled) : fail("invalid params: " + enabled.error());
    }
    case HostMethod::open_docs:
      return open_docs();
    case HostMethod::window_minimize:
      gtk_window_iconify(as<GtkWindow>(window_));
      return "null";
    case HostMethod::window_toggle_maximize:
      if (gtk_window_is_maximized(as<GtkWindow>(window_)) != FALSE) {
        gtk_window_unmaximize(as<GtkWindow>(window_));
      } else {
        gtk_window_maximize(as<GtkWindow>(window_));
      }
      return "null";
    case HostMethod::window_close:
      gtk_widget_hide(window_);
      return "null";
    case HostMethod::window_drag:
      start_drag();
      return "null";
  }
  return fail("unknown host method");
}

void Host::start_drag() {
  GdkSeat* seat = gdk_display_get_default_seat(gtk_widget_get_display(window_));
  gint x = 0;
  gint y = 0;
  gdk_device_get_position(gdk_seat_get_pointer(seat), nullptr, &x, &y);
  gtk_window_begin_move_drag(as<GtkWindow>(window_), GDK_BUTTON_PRIMARY, x, y, GDK_CURRENT_TIME);
}

Result<std::string> Host::open_docs() {
  if (!docs_) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(paths_.docs / "index.html", ec)) {
      return fail("docs not built — run `npm run docs:build` (" + paths_.docs.string() + ")");
    }
    auto server = serve_docs(paths_.docs);
    if (!server) {
      return fail(server.error());
    }
    docs_ = std::move(*server);
  }
  const std::string url{kDocsUrl};
  GError* error = nullptr;
  if (g_app_info_launch_default_for_uri(url.c_str(), nullptr, &error) == FALSE) {
    return fail("can't open " + url + ": " + take_message(error));
  }
  return json_string(url);
}

void Host::on_reply(EngineReply reply) {
  const auto it = pending_.find(reply.id);
  if (it == pending_.end()) {
    return;  // its caller is gone (the page reloaded or the call was failed already)
  }
  auto pending = std::move(it->second);
  pending_.erase(it);
  resolve(std::move(pending), reply.result);
}

void Host::on_engine_exit() {
  auto waiting = std::exchange(pending_, {});
  for (auto& [id, pending] : waiting) {
    resolve(std::move(pending), fail("Sumeru engine stopped"));
  }
  if (quitting_) {
    gtk_main_quit();
  }
}

}  // namespace sumeru::gui
