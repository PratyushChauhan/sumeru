// Stdio side of the gateway (`sumeru mcp-stdio`): rmcp's line-delimited JSON-RPC server over
// stdin/stdout (tests/golden/gateway/stdio.json). Requests after initialize run concurrently.
#include "app/app.hpp"
#include "gateway/gateway.hpp"
#include "gateway/mcp.hpp"
#include "gateway/server.hpp"

#include <unistd.h>

#include <chrono>
#include <csignal>
#include <memory>
#include <tuple>
#include <utility>

namespace sumeru {

namespace {

constexpr std::size_t kMaxLine = std::size_t{16} << 20U;
constexpr std::size_t kMaxInFlight = 64;  ///< beyond this, requests are answered one at a time
constexpr auto kDrainLimit = std::chrono::seconds{3};  ///< wait at EOF for requests still running
constexpr std::string_view kBom = "\xEF\xBB\xBF";

struct StdioSession {
  /// @param exec engine executor.
  explicit StdioSession(const asio::any_io_executor& exec) : in{exec}, out{exec}, writing{exec}, idle{exec} {}
  asio::posix::stream_descriptor in;
  asio::posix::stream_descriptor out;
  AsyncMutex writing;  ///< one response line at a time
  asio::steady_timer idle;  ///< cancelled when the last running request finishes
  std::size_t in_flight = 0;
  bool initialized = false;
};

/// @param session the session. @param line a JSON message. @return after writing it and a newline.
Task<void> write_line(std::shared_ptr<StdioSession> session, std::string line) {
  const auto guard = co_await session->writing.lock(AsyncMutex::Clock::duration::max());
  if (!guard) {
    log_error("mcp-stdio", "too many responses waiting; dropped one");
    co_return;
  }
  line += '\n';
  if (const auto error = std::get<0>(co_await asio::async_write(session->out, asio::buffer(line), use))) {
    log_error("mcp-stdio write", error.message());
  }
}

/// @param app app state. @param session the session. @param key_id API key. @param message a request.
/// @return after its response is written.
Task<void> answer(App& app, std::shared_ptr<StdioSession> session, std::string key_id, mcp::Message message) {
  co_await write_line(session, co_await mcp::handle_request(app, std::move(key_id), std::move(message)));
}

/// As `answer`, for a request running alongside others. @return after `in_flight` drops by one.
Task<void> answer_counted(App& app, std::shared_ptr<StdioSession> session, std::string key_id, mcp::Message message) {
  co_await answer(app, session, std::move(key_id), std::move(message));
  if (--session->in_flight == 0) {
    session->idle.cancel();
  }
}

/// @param app app state. @param session the session. @param key_id API key. @param raw one line.
/// @return ok to read on; an error ends the session (anything but initialize or ping comes first).
Task<Status> on_line(App& app, std::shared_ptr<StdioSession> session, std::string key_id, std::string_view raw) {
  auto line = raw.substr(0, raw.find_last_not_of("\r\n") + 1);  // npos + 1 == 0: nothing left
  if (line.starts_with(kBom)) {
    line.remove_prefix(kBom.size());
  }
  if (line.empty()) {
    co_return Status{};
  }
  auto message = mcp::parse_message(line);
  if (message.kind == mcp::Kind::invalid_json) {
    co_return Status{};  // no id to answer, and answering garbage can start an error storm
  }
  if (message.kind == mcp::Kind::invalid_message) {
    if (!mcp::ignorable(line)) {
      co_await write_line(session, mcp::error_response("", -32600, "Invalid request"));
    }
    co_return Status{};
  }
  if (!session->initialized) {
    const auto known = message.kind == mcp::Kind::request ? message.known : mcp::Method::other;
    if (known != mcp::Method::initialize && known != mcp::Method::ping) {
      co_return fail("expect initialized request, but received: " +
                     (message.method.empty() ? std::string{"a response"} : message.method));
    }
    session->initialized = known == mcp::Method::initialize;
    co_await answer(app, session, std::move(key_id), std::move(message));
    co_return Status{};
  }
  if (message.kind != mcp::Kind::request) {
    co_return Status{};  // notifications and client responses need no answer
  }
  if (session->in_flight >= kMaxInFlight) {
    co_await answer(app, session, std::move(key_id), std::move(message));
    co_return Status{};
  }
  ++session->in_flight;
  asio::co_spawn(app.ctx, answer_counted(app, session, std::move(key_id), std::move(message)), asio::detached);
  co_return Status{};
}

/// @param session the session. @return after requests still running finish (kDrainLimit at most).
Task<void> drain(std::shared_ptr<StdioSession> session) {
  if (session->in_flight == 0) {
    co_return;
  }
  session->idle.expires_after(kDrainLimit);
  // Cancelled by the last request, else times out: either way the session is over.
  std::ignore = co_await session->idle.async_wait(use);
}

}  // namespace

// cppcheck-suppress passedByValue -- a coroutine: its copy must outlive the caller's argument
Task<Status> serve_stdio_fds(App& app, std::string key_id, int in, int out) {
  auto session = std::make_shared<StdioSession>(app.ctx.get_executor());
  boost::system::error_code error;
  if (session->in.assign(in, error)) {
    ::close(in);  // close errors on this failure path add nothing to report
    ::close(out);
    co_return fail("stdin: " + error.message());
  }
  if (session->out.assign(out, error)) {
    ::close(out);  // as above
    co_return fail("stdout: " + error.message());
  }
  std::string buffer;
  for (;;) {  // one line per turn until EOF (each read is capped at kMaxLine)
    const auto [read_error, length] = co_await asio::async_read_until(session->in, asio::dynamic_buffer(buffer, kMaxLine), '\n', use);
    if (read_error == asio::error::not_found) {
      co_return fail("mcp-stdio: line longer than 16 MiB");
    }
    // At EOF a last line without a newline still counts (rmcp's read_until).
    const std::size_t take = read_error ? buffer.size() : length;
    const std::string line = buffer.substr(0, take);
    buffer.erase(0, take);
    if (auto status = co_await on_line(app, session, key_id, line); !status) {
      co_return status;
    }
    if (read_error) {
      break;
    }
  }
  co_await drain(session);
  co_return Status{};
}

Task<Status> serve_stdio(App& app, std::string key_id) {
  // A client that closes its end must end writes with EPIPE, not kill the process (as in Rust).
  // NOLINTNEXTLINE(cert-err33-c) -- SIG_IGN can't fail for SIGPIPE
  std::signal(SIGPIPE, SIG_IGN);
  const int in = ::dup(STDIN_FILENO);
  const int out = ::dup(STDOUT_FILENO);
  if (in < 0 || out < 0) {
    for (const int fd : {in, out}) {
      if (fd >= 0) {
        ::close(fd);  // as above
      }
    }
    co_return fail("cannot open stdin/stdout");
  }
  co_return co_await serve_stdio_fds(app, std::move(key_id), in, out);
}

}  // namespace sumeru
