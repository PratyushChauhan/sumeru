#pragma once
// The Linux desktop host: a frameless GTK window with the Svelte UI in WebKitGTK, a tray with
// Open/Quit, and `window.__sumeru.api(method, params)` bridged to `sumeru engine`. Closing the
// window hides it; Quit closes the engine's stdin and exits once the engine has (capped).

#include "engine_process.hpp"
#include "gobj.hpp"

#include <gtk/gtk.h>
#include <libsoup/soup.h>
#include <webkit2/webkit2.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <string_view>

namespace sumeru::gui {

/// Most UI calls waiting on the engine at once (rule 3).
inline constexpr std::size_t kMaxPending = 1024;
/// How long Quit waits for the engine to stop the gateway and exit before killing it.
inline constexpr guint kQuitTimeoutSeconds = 10;
/// Where `open_docs` serves the built VitePress docs (the Tauri app's address).
inline constexpr std::string_view kDocsUrl = "http://127.0.0.1:7343/";
inline constexpr guint kDocsPort = 7343;

/// Releases a WebKit script message reply.
struct ReplyUnref {
  /// @param reply a reply. @return nothing.
  void operator()(WebKitScriptMessageReply* reply) const { webkit_script_message_reply_unref(reply); }
};

/// A UI call waiting for its result: the page's promise and the JS context to build the value in.
struct Pending {
  std::unique_ptr<WebKitScriptMessageReply, ReplyUnref> reply;
  GObj<JSCContext> context;
};

/// Files the host serves and runs, found next to its binary.
struct Paths {
  std::filesystem::path dist;    ///< built Svelte UI (`npm run build`)
  std::filesystem::path docs;    ///< built VitePress docs (`npm run docs:build`)
  std::filesystem::path engine;  ///< `sumeru` (SUMERU_ENGINE overrides, for tests)
  std::filesystem::path icon;    ///< window and tray icon
};

class Host {
 public:
  /// @param paths resources and the engine binary.
  explicit Host(Paths paths) : paths_{std::move(paths)}, engine_{*this, paths_.engine} {}

  /// Builds the window, webview and tray and starts the engine. @param hidden start in the tray.
  /// @return success, or what failed.
  [[nodiscard]] Status build(bool hidden);

  /// Shows, raises and focuses the window. @return nothing.
  void show();

  /// Stops the engine (capped by kQuitTimeoutSeconds), then leaves the GTK main loop.
  /// @return nothing.
  void quit();

  /// @param json the `{method, params}` the page posted. @param pending its reply. @return
  /// nothing; the reply is answered now (host methods) or when the engine replies.
  void call(std::string_view json, Pending pending);

  /// @param reply an engine reply. @return nothing; answers the waiting call.
  void on_reply(EngineReply reply);

  /// Fails every waiting call; finishes a quit. @return nothing.
  void on_engine_exit();

  /// Kills the engine after the quit timeout. @return nothing.
  void force_quit();

  /// @return the served UI directory, for the `sumeru://` scheme handler.
  [[nodiscard]] const std::filesystem::path& dist() const { return paths_.dist; }

 private:
  [[nodiscard]] Result<std::string> run_host_method(std::string_view method, std::string_view params);
  [[nodiscard]] Result<std::string> open_docs();
  [[nodiscard]] GtkWidget* build_webview();
  void build_tray();
  void start_drag();

  Paths paths_;
  EngineProcess<Host> engine_;
  std::map<std::int64_t, Pending> pending_;
  GtkWidget* window_ = nullptr;  // owned by GTK (toplevel)
  GObj<GObject> tray_;
  GObj<SoupServer> docs_;
  bool quitting_ = false;
};

/// @param pending a waiting call. @param result the JSON result or an error message. @return
/// nothing; resolves or rejects the page's promise.
void resolve(Pending pending, const Result<std::string>& result);

/// Serves `root` on 127.0.0.1:kDocsPort. @param root built docs (must outlive the server).
/// @return the running server, or the bind error.
Result<GObj<SoupServer>> serve_docs(const std::filesystem::path& root);

}  // namespace sumeru::gui
