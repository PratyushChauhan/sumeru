#pragma once
// `sumeru engine` as a child process: requests go to its stdin, replies come back on its stdout.
// Owner gets `on_reply(EngineReply)` per reply and `on_engine_exit()` once the child has exited
// (stdout reached EOF and the child was reaped). The next send() after an exit starts a new one.
// The process object must outlive the GLib main loop iterations that run its callbacks.

#include "engine_link.hpp"
#include "gobj.hpp"

#include <gio/gio.h>

#include <array>
#include <filesystem>
#include <string>
#include <utility>

namespace sumeru::gui {

/// Bytes read from the engine's stdout per read.
inline constexpr gsize kReadChunk = gsize{64} << 10U;

template <class Owner>
class EngineProcess {
 public:
  /// @param owner receives replies and exits. @param exe the `sumeru` binary.
  EngineProcess(Owner& owner, std::filesystem::path exe) : owner_{owner}, exe_{std::move(exe)} {}

  /// @return whether a child is running (it may be shutting down).
  [[nodiscard]] bool running() const { return proc_ != nullptr; }

  /// Starts the child unless one runs. @return success, or the spawn error.
  [[nodiscard]] Status start() {
    if (proc_) {
      return {};
    }
    const std::string exe = exe_.string();
    const std::array<const gchar*, 3> argv{exe.c_str(), "engine", nullptr};
    GError* error = nullptr;
    // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange) -- GLib flag enums are bitmasks
    constexpr auto kPipes = static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE);
    GObj<GSubprocess> proc{g_subprocess_newv(argv.data(), kPipes, &error)};
    if (!proc) {
      return fail("can't start " + exe + ": " + take_message(error));
    }
    proc_ = std::move(proc);
    input_open_ = true;
    link_.reset();
    read_next(g_subprocess_get_stdout_pipe(proc_.get()));
    return {};
  }

  /// @param call method and params. @return the request id once its line is written (a child is
  /// started if none runs), or the error.
  [[nodiscard]] Result<std::int64_t> send(const UiCall& call) {
    if (auto started = start(); !started) {
      return fail(started.error());
    }
    if (!input_open_) {
      return fail("Sumeru engine is stopping");
    }
    auto request = link_.request(call);
    if (!request) {
      return fail(request.error());
    }
    GError* error = nullptr;
    const auto& line = request->second;
    if (g_output_stream_write_all(g_subprocess_get_stdin_pipe(proc_.get()), line.data(), line.size(), nullptr,
                                  nullptr, &error) == FALSE) {
      return fail("can't reach the engine: " + take_message(error));
    }
    return request->first;
  }

  /// Closes the child's stdin, so it stops the gateway and exits. @return nothing.
  void close_input() {
    if (!proc_ || !std::exchange(input_open_, false)) {
      return;
    }
    GError* error = nullptr;
    if (g_output_stream_close(g_subprocess_get_stdin_pipe(proc_.get()), nullptr, &error) == FALSE) {
      log_error("engine stdin", take_message(error));
    }
  }

  /// Kills the child (quit timed out). @return nothing.
  void kill() {
    if (proc_) {
      g_subprocess_force_exit(proc_.get());
    }
  }

 private:
  /// @param stdout_pipe the current child's stdout. @return nothing; schedules the next read.
  void read_next(GInputStream* stdout_pipe) {
    g_input_stream_read_bytes_async(stdout_pipe, kReadChunk, G_PRIORITY_DEFAULT, nullptr, &on_read, this);
  }

  /// @param source the stdout stream read. @param result the read. @param self this.
  /// @return nothing; delivers replies, or at EOF waits for the child to exit.
  static void on_read(GObject* source, GAsyncResult* result, gpointer self) {
    auto& me = *static_cast<EngineProcess*>(self);
    GError* error = nullptr;
    GBytes* raw = g_input_stream_read_bytes_finish(as<GInputStream>(source), result, &error);
    const std::unique_ptr<GBytes, decltype(&g_bytes_unref)> bytes{raw, &g_bytes_unref};
    if (!me.proc_ || as<GObject>(g_subprocess_get_stdout_pipe(me.proc_.get())) != source) {
      g_clear_error(&error);  // a replaced engine's bytes: nobody waits on them
      return;
    }
    gsize size = 0;
    const auto* data = bytes ? static_cast<const char*>(g_bytes_get_data(bytes.get(), &size)) : nullptr;
    if (data == nullptr || size == 0) {
      if (error != nullptr) {
        log_error("engine stdout", take_message(error));
      }
      me.input_open_ = false;
      g_subprocess_wait_async(me.proc_.get(), nullptr, &on_exit, self);
      return;
    }
    auto fed = me.link_.feed(std::string_view{data, size});
    log_err("engine stdout", fed.status);
    me.read_next(as<GInputStream>(source));
    for (auto& reply : fed.replies) {
      me.owner_.on_reply(std::move(reply));
    }
  }

  /// @param source the child. @param result the wait. @param self this. @return nothing; tells
  /// the owner the child exited.
  static void on_exit(GObject* source, GAsyncResult* result, gpointer self) {
    auto& me = *static_cast<EngineProcess*>(self);
    GError* error = nullptr;
    if (g_subprocess_wait_finish(as<GSubprocess>(source), result, &error) == FALSE) {
      log_error("engine wait", take_message(error));
    }
    if (as<GObject>(me.proc_.get()) == source) {
      me.proc_.reset();
      me.owner_.on_engine_exit();
    }
  }

  Owner& owner_;
  std::filesystem::path exe_;
  EngineLink link_;
  GObj<GSubprocess> proc_;
  bool input_open_ = false;
};

}  // namespace sumeru::gui
