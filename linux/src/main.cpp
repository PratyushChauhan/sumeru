// `sumeru-gui`: the Linux desktop app. `sumeru` with no command execs it. `--hidden` starts in the
// tray (launch at login). Resources sit next to the binary: dist/, docs/, sumeru.png, sumeru.
// Environment: SUMERU_GUI_URL loads a dev server (`npm run dev`) instead of dist/;
// SUMERU_ENGINE runs another engine binary (tests use a fake one).

#include "host.hpp"

#include <glib-unix.h>

#include <algorithm>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <span>
#include <string_view>

namespace {

using namespace sumeru;
using namespace sumeru::gui;

/// @return the resources next to this binary, or an error when its path is unknown.
Result<Paths> find_paths() {
  std::error_code ec;
  const auto exe = std::filesystem::read_symlink("/proc/self/exe", ec);
  if (ec) {
    return fail("can't find this program: " + ec.message());
  }
  const auto dir = exe.parent_path();
  // NOLINTNEXTLINE(concurrency-mt-unsafe) -- read-only environment, nothing calls setenv
  const char* engine = std::getenv("SUMERU_ENGINE");
  return Paths{.dist = dir / "dist",
               .docs = dir / "docs",
               .engine = engine != nullptr && *engine != '\0' ? std::filesystem::path{engine} : dir / "sumeru",
               .icon = dir / "sumeru.png"};
}

/// Drops libayatana-appindicator's deprecation warning (logged on every tray create), as the
/// Tauri app did. @param domain @param level @param message the log record. @return nothing.
void filter_tray_log(const gchar* domain, GLogLevelFlags level, const gchar* message, gpointer /*data*/) {
  if (message != nullptr && std::strstr(message, "is deprecated") != nullptr) {
    return;
  }
  g_log_default_handler(domain, level, message, nullptr);
}

/// SIGINT/SIGTERM: quit cleanly (stop the engine first). @param host the Host.
/// @return G_SOURCE_CONTINUE.
gboolean on_signal(gpointer host) {
  static_cast<Host*>(host)->quit();
  return G_SOURCE_CONTINUE;
}

}  // namespace

int main(int argc, char** argv) {
  const std::span<char*> args{argv, static_cast<std::size_t>(argc)};
  const bool hidden = std::ranges::any_of(args, [](const char* a) { return std::string_view{a} == "--hidden"; });
  // A write to an engine that just exited must fail with EPIPE, not kill the app.
  if (std::signal(SIGPIPE, SIG_IGN) == SIG_ERR) {  // NOLINT(cppcoreguidelines-pro-type-cstyle-cast) -- libc's SIG_* macros
    log_error("sumeru-gui", "can't ignore SIGPIPE");
  }
  g_set_prgname("sumeru");  // WM class and Wayland app id: matches sumeru.desktop
  if (gtk_init_check(nullptr, nullptr) == FALSE) {
    log_error("sumeru-gui", "can't open a display");
    return 1;
  }
  g_log_set_handler("libayatana-appindicator", G_LOG_LEVEL_WARNING, &filter_tray_log, nullptr);
  auto paths = find_paths();
  if (!paths) {
    log_error("sumeru-gui", paths.error());
    return 1;
  }
  Host host{std::move(*paths)};
  g_unix_signal_add(SIGINT, &on_signal, &host);
  g_unix_signal_add(SIGTERM, &on_signal, &host);
  if (auto built = host.build(hidden); !built) {
    log_error("sumeru-gui", built.error());  // the UI still opens; calls retry the engine
  }
  gtk_main();
  return 0;
}
