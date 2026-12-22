// engine.sock (api.rs serve_socket/serve_conn): the CLI's way into the running engine. One reply
// line per request line; a sign-in URL raised while a request runs goes out first as
// `{"sign_in_url": …}`. A sign-in whose client hangs up (Ctrl-C) is cancelled.
#include "api/internal.hpp"

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <array>
#include <filesystem>
#include <memory>
#include <optional>
#include <tuple>
#include <utility>

namespace sumeru::api_wire {

/// The method of a request line, to spot sign-ins.
struct MethodOnly {
  std::string method;
};

}  // namespace sumeru::api_wire

namespace sumeru {

namespace {

using Socket = asio::local::stream_protocol::socket;
constexpr auto kReplyWait = std::chrono::minutes{3};  ///< ask_engine: a sign-in wait plus connecting
constexpr std::size_t kMaxEvents = 64;  ///< sign-in URLs forwarded per request (one is usual)

/// One CLI connection.
struct CliConn {
  /// @param socket the accepted socket.
  explicit CliConn(Socket accepted) : socket{std::move(accepted)}, watched{socket.get_executor()} {}
  Socket socket;
  std::string buffer;          ///< bytes read past the current line
  asio::steady_timer watched;  ///< cancelled when the hang-up watch ends
  bool watching = false;
  bool hung_up = false;
};

/// @param fd a connected Unix socket. @return the peer's uid, if the OS reports it.
std::optional<uid_t> peer_uid(int fd) {
#if defined(__linux__)
  ucred cred{};
  socklen_t size = sizeof cred;
  return ::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &size) == 0 ? std::optional<uid_t>{cred.uid} : std::nullopt;
#else
  uid_t uid = 0;
  gid_t gid = 0;
  return ::getpeereid(fd, &uid, &gid) == 0 ? std::optional<uid_t>{uid} : std::nullopt;
#endif
}

/// @param app app state. @param line a request. @param events gets sign-in URLs, then the reply
/// (sent with `eof`). @return after the reply is sent (also when cancelled: the client hung up).
Task<void> respond(App& app, std::string line, std::shared_ptr<SignInChannel> events) {
  co_await asio::this_coro::throw_if_cancelled(false);  // cancellation ends the sign-in, not the process
  auto reply = co_await handle_line(app, std::move(line), events.get());
  // Fails only when the client hung up and the channel is closed: nobody wants the reply.
  std::ignore = co_await events->async_send(asio::error::eof, std::move(reply), use);
}

/// While a sign-in runs: a hang-up cancels it. Ends at the first read (data is kept for later).
/// @param conn the connection. @param cancel the request's cancellation. @param events its channel.
Task<void> watch_hangup(std::shared_ptr<CliConn> conn, std::shared_ptr<asio::cancellation_signal> cancel,
                        std::shared_ptr<SignInChannel> events) {
  std::array<char, 4096> chunk{};
  const auto [error, size] = co_await conn->socket.async_read_some(asio::buffer(chunk), use);
  conn->buffer.append(chunk.data(), size);
  if ((error && error != asio::error::operation_aborted) || conn->buffer.size() > kMaxLine) {
    conn->hung_up = true;
    cancel->emit(asio::cancellation_type::terminal);
    events->close();
  }
  conn->watching = false;
  conn->watched.cancel();
}

/// @param app app state. @param conn the connection. @param line one request.
/// @return its reply line, or nullopt when the client hung up during a sign-in.
Task<std::optional<std::string>> run_request(App& app, std::shared_ptr<CliConn> conn, std::string line) {
  const bool sign_in = parse_json<api_wire::MethodOnly>(line).value_or(api_wire::MethodOnly{}).method == "start_mcp_oauth";
  auto events = std::make_shared<SignInChannel>(app.ctx.get_executor(), kMaxEvents);
  auto cancel = std::make_shared<asio::cancellation_signal>();
  // The completion handler owns the signal: the request's frames use its slot until they end.
  asio::co_spawn(app.ctx, respond(app, std::move(line), events),
                 asio::bind_cancellation_slot(cancel->slot(), [cancel](const std::exception_ptr&) {}));
  if (sign_in) {
    conn->watching = true;
    conn->watched.expires_at(asio::steady_timer::time_point::max());
    asio::co_spawn(app.ctx, watch_hangup(conn, cancel, events), asio::detached);
  }
  std::optional<std::string> reply;
  for (std::size_t i = 0; i <= kMaxEvents && !reply; ++i) {  // the URLs, then the reply
    auto [error, message] = co_await events->async_receive(use);
    if (error == asio::error::eof) {
      reply = std::move(message);
    } else if (error) {
      break;  // closed: the client hung up
    } else {
      auto event = write_value(Value{{"sign_in_url", std::move(message)}}) + "\n";
      std::ignore = co_await asio::async_write(conn->socket, asio::buffer(event), use);  // the CLI may have quit
    }
  }
  if (conn->watching) {
    boost::system::error_code ignored;  // cancel fails only on a closed socket: the watch has ended
    std::ignore = conn->socket.cancel(ignored);
    std::ignore = co_await conn->watched.async_wait(use);  // cancelled when the watch ends
  }
  co_return conn->hung_up ? std::nullopt : reply;
}

/// @param app app state. @param socket an accepted CLI connection. @return when the client hangs up.
Task<void> serve_conn(App& app, Socket socket) {
  auto conn = std::make_shared<CliConn>(std::move(socket));
  for (;;) {  // one request per turn until EOF, an error or a hang-up (each read is capped at kMaxLine)
    const auto [read_error, length] = co_await asio::async_read_until(conn->socket, asio::dynamic_buffer(conn->buffer, kMaxLine), '\n', use);
    const std::size_t take = read_error == asio::error::eof ? conn->buffer.size() : length;
    if ((read_error && read_error != asio::error::eof) || take == 0) {
      co_return;
    }
    std::string line = conn->buffer.substr(0, take);
    conn->buffer.erase(0, take);
    auto reply = co_await run_request(app, conn, std::move(line));
    if (!reply) {
      co_return;
    }
    *reply += '\n';
    if (std::get<0>(co_await asio::async_write(conn->socket, asio::buffer(*reply), use)) || read_error) {
      co_return;
    }
  }
}

/// @param dir config dir. @return the socket listening at dir/engine.sock (0600), or an error.
Result<asio::local::stream_protocol::acceptor> listen_at(App& app, const std::filesystem::path& dir) {
  const auto path = (dir / kSocketName).string();
  if (path.size() >= sizeof(sockaddr_un{}.sun_path)) {
    return fail("path must be shorter than SUN_LEN");
  }
  std::error_code fs_error;
  std::filesystem::remove(path, fs_error);  // a stale socket is usually not there: nothing to report
  asio::local::stream_protocol::acceptor acceptor{app.ctx};
  boost::system::error_code ec;
  if (acceptor.open(asio::local::stream_protocol{}, ec) || acceptor.bind({path}, ec) ||
      acceptor.listen(asio::socket_base::max_listen_connections, ec)) {
    return fail(ec.message() + " (os error " + std::to_string(ec.value()) + ")");
  }
  std::filesystem::permissions(path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write, fs_error);
  if (fs_error) {
    log_error("can't restrict the CLI socket", fs_error.message());
  }
  return acceptor;
}

}  // namespace

Task<Result<std::string>> ask_engine(App& app, std::string_view method, std::string_view params) {
  std::string buffer = R"({"id":1,"method":")" + std::string{method} + R"(","params":)" + std::string{params} + "}\n";
  Socket socket{app.ctx};
  const auto path = (app.dir / kSocketName).string();
  if (path.size() >= sizeof(sockaddr_un{}.sun_path) || std::get<0>(co_await socket.async_connect({path}, use))) {
    co_return fail("Sumeru isn't running; open it (or run `sumeru engine`) and try again");
  }
  const auto sent = std::get<0>(co_await asio::async_write(socket, asio::buffer(buffer), use));
  buffer.clear();
  const auto read = std::get<0>(co_await asio::async_read_until(socket, asio::dynamic_buffer(buffer, kMaxLine), '\n',
                                                                asio::cancel_after(kReplyWait, use)));
  if (sent || read) {
    co_return fail("Sumeru didn't answer: " + (sent ? sent : read).message());
  }
  const auto reply = parse_json<Value>(buffer);
  if (!reply) {
    co_return fail(reply.error());
  }
  const auto& error = field(*reply, "error");
  co_return error.is_string() ? Result<std::string>{fail(string_of(error))} : write_value(field(*reply, "result"));
}

Task<void> serve_socket(App& app, [[maybe_unused]] FileLock lock) {
  std::error_code fs_error;
  std::filesystem::permissions(app.dir, std::filesystem::perms::owner_all, fs_error);
  if (fs_error) {
    log_error("can't restrict the config dir", fs_error.message());
  }
  auto acceptor = listen_at(app, app.dir);
  if (!acceptor) {
    log_error("CLI socket failed", acceptor.error());
    asio::steady_timer forever{app.ctx, asio::steady_timer::time_point::max()};
    std::ignore = co_await forever.async_wait(use);  // keeps the store lock until the process exits
    co_return;
  }
  struct stat info{};
  const auto owner = ::stat(app.dir.c_str(), &info) == 0 ? std::optional<uid_t>{info.st_uid} : std::nullopt;
  asio::steady_timer backoff{app.ctx};
  for (;;) {  // serves until the process exits
    auto [error, peer] = co_await acceptor->async_accept(use);
    if (error) {
      backoff.expires_after(std::chrono::milliseconds{100});  // e.g. EMFILE
      std::ignore = co_await backoff.async_wait(use);
    } else if (owner && peer_uid(peer.native_handle()) == owner) {
      asio::co_spawn(app.ctx, serve_conn(app, std::move(peer)), asio::detached);
    }
  }
}

}  // namespace sumeru
