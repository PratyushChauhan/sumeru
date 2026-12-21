// `sumeru engine` (api.rs serve_engine/autostart_gateway/own_store): JSON lines on stdin answered
// concurrently on stdout, the gateway started at launch, and the store lock that makes this
// process the store's only writer.
#include "api/internal.hpp"
#include "gateway/gateway.hpp"

#include <unistd.h>

#include <algorithm>
#include <memory>
#include <tuple>
#include <utility>

namespace sumeru {

namespace {

constexpr std::size_t kMaxInFlight = 256;  ///< beyond this, requests are answered one at a time

struct EngineIo {
  /// @param exec engine executor.
  explicit EngineIo(const asio::any_io_executor& exec) : in{exec}, out{exec}, writing{exec} {}
  asio::posix::stream_descriptor in;
  asio::posix::stream_descriptor out;
  AsyncMutex writing;  ///< one reply line at a time
  std::size_t in_flight = 0;
};

/// @param io the session. @param reply a reply line. @return after writing it and a newline.
Task<void> write_reply(std::shared_ptr<EngineIo> io, std::string reply) {
  const auto guard = co_await io->writing.lock(AsyncMutex::Clock::duration::max());
  if (!guard) {
    log_error("engine", "too many replies waiting; dropped one");
    co_return;
  }
  reply += '\n';
  // A failed write means the app quit; stdin closes next and ends the session.
  std::ignore = co_await asio::async_write(io->out, asio::buffer(reply), use);
}

/// @param app app state. @param io the session. @param line one request. @return after its reply is written.
Task<void> answer(App& app, std::shared_ptr<EngineIo> io, std::string line) {
  co_await write_reply(io, co_await handle_line(app, std::move(line), nullptr));
  --io->in_flight;
}

/// @param app app state. @param edits the held edits mutex, released once the store is ours.
/// @return after this process owns the store (waits as long as another process holds it).
Task<void> await_store(App& app, std::optional<AsyncMutex::Guard> edits) {
  if (co_await own_store(app, kForever)) {
    edits.reset();
    log_err("can't reload key tokens", co_await app.reload_tokens());
  }
}

}  // namespace

Task<bool> own_store(App& app, std::chrono::milliseconds wait) {
  auto lock = co_await off_worker(app.workers, [dir = app.dir, wait] { return lock_store(dir, wait); });
  if (!lock) {
    if (lock.error().kind != LockFailure::timed_out) {
      log_error("can't lock the config store", lock.error().message);
    }
    co_return false;
  }
  if (auto cfg = load_config(app.dir)) {
    app.config = std::move(*cfg);
  } else {
    log_error("config reload failed", cfg.error());
  }
  co_await app.pool.clear();  // a CLI may have changed secrets behind cached connections
  asio::co_spawn(app.ctx, serve_socket(app, std::move(*lock)), asio::detached);
  co_return true;
}

Task<void> autostart_gateway(App& app) {
  auto edits = co_await app.edits.lock(AsyncMutex::Clock::duration::max());
  if (co_await own_store(app, std::chrono::seconds{5})) {
    edits.reset();
  } else {
    log_error("config locked by another process", "edits fail until it is free");
    asio::co_spawn(app.ctx, await_store(app, std::move(edits)), asio::detached);
  }
  auto started = co_await app.reload_tokens();
  if (started) {
    started = co_await start_gateway(app);
  }
  log_err("auto-start failed", started);
}

Task<void> serve_engine_fds(App& app, int in, int out) {
  auto io = std::make_shared<EngineIo>(app.ctx.get_executor());
  boost::system::error_code error;
  if (io->in.assign(in, error)) {
    ::close(in);  // close errors on this failure path add nothing to report
    ::close(out);
    co_return log_error("engine stdin", error.message());
  }
  if (io->out.assign(out, error)) {
    ::close(out);  // as above; `in` closes with `io`
    co_return log_error("engine stdout", error.message());
  }
  std::string buffer;
  bool skipping = false;  ///< dropping the rest of a line over kMaxLine
  for (;;) {  // one line per turn until EOF (each read is capped at kMaxLine)
    const auto [read_error, length] = co_await asio::async_read_until(io->in, asio::dynamic_buffer(buffer, kMaxLine), '\n', use);
    if (read_error == asio::error::not_found) {
      buffer.clear();
      skipping = true;
      continue;
    }
    // At EOF a last line without a newline still counts (tokio's `lines`).
    const std::size_t take = read_error ? buffer.size() : length;
    std::string line = buffer.substr(0, take);
    buffer.erase(0, take);
    if (skipping) {
      skipping = false;
      co_await write_reply(io, R"({"error":"invalid request: line longer than 16 MiB","id":null})");
    } else if (line.find_first_not_of(" \t\r\n") == std::string::npos) {
      // blank lines get no reply
    } else if (++io->in_flight <= kMaxInFlight) {
      asio::co_spawn(app.ctx, answer(app, io, std::move(line)), asio::detached);
    } else {
      co_await answer(app, io, std::move(line));
    }
    if (read_error) {
      break;
    }
  }
}

Task<void> serve_engine(App& app) {
  asio::co_spawn(app.ctx, autostart_gateway(app), asio::detached);
  const int in = ::dup(STDIN_FILENO);
  const int out = ::dup(STDOUT_FILENO);
  if (in < 0 || out < 0) {
    for (const int fd : {in, out}) {
      if (fd >= 0) {
        ::close(fd);  // close errors on this failure path add nothing to report
      }
    }
    log_error("engine", "cannot open stdin/stdout");
  } else {
    co_await serve_engine_fds(app, in, out);
  }
  log_err("can't stop the gateway", co_await stop_gateway(app));
}

}  // namespace sumeru
