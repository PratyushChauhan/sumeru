#pragma once
// Test helpers: run a coroutine to completion, and a loopback Beast server on an ephemeral port
// that serves a fixed number of connections (one request each), so io_context::run() returns.

#include "core/async.hpp"
#include "core/core.hpp"

#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

#include <chrono>
#include <optional>
#include <string>
#include <tuple>
#include <utility>

namespace sumeru::test {

namespace bhttp = boost::beast::http;
using tcp = asio::ip::tcp;
using Request = bhttp::request<bhttp::string_body>;

/// @param ctx io context (restarted first, stopped when the task finishes: servers may still wait).
/// @param task coroutine. @return its result, or an error when it never finished.
template <class T>
Result<T> run(asio::io_context& ctx, Task<Result<T>> task) {
  std::optional<Result<T>> out;
  ctx.restart();
  asio::co_spawn(ctx, std::move(task), [&out, &ctx](const std::exception_ptr&, Result<T> value) {
    out = std::move(value);
    ctx.stop();
  });
  ctx.run();
  return out ? std::move(*out) : Result<T>{fail("task did not finish")};
}

/// @param ctx io context. @return a listener on 127.0.0.1 with an OS-chosen port.
inline tcp::acceptor listen(asio::io_context& ctx) {
  tcp::acceptor acceptor{ctx};
  boost::system::error_code ec;
  const tcp::endpoint endpoint{asio::ip::make_address_v4("127.0.0.1"), 0};
  std::ignore = acceptor.open(endpoint.protocol(), ec);
  std::ignore = acceptor.bind(endpoint, ec);
  std::ignore = acceptor.listen(asio::socket_base::max_listen_connections, ec);
  return acceptor;
}

/// @param acceptor listener. @param path URL path. @return `http://127.0.0.1:<port><path>`.
inline std::string url(const tcp::acceptor& acceptor, std::string_view path = "/") {
  boost::system::error_code ec;
  return "http://127.0.0.1:" + std::to_string(acceptor.local_endpoint(ec).port()) + std::string{path};
}

/// @param socket connection. @param raw bytes. @return after writing them (errors ignored: tests
/// check what the client saw).
inline Task<void> write_raw(tcp::socket& socket, std::string raw) {
  std::ignore = co_await asio::async_write(socket, asio::buffer(raw), use);
}

/// @param socket connection. @param status code. @param body body. @param type Content-Type.
/// @param extra more header lines, each ending in CRLF. @return after writing the response.
inline Task<void> respond(tcp::socket& socket, unsigned status, const std::string& body,
                          const std::string& type = "text/plain", const std::string& extra = {}) {
  return write_raw(socket, "HTTP/1.1 " + std::to_string(status) + " X\r\nContent-Type: " + type +
                               "\r\nContent-Length: " + std::to_string(body.size()) + "\r\n" + extra + "\r\n" + body);
}

/// @param exec executor. @param wait how long. @return after `wait`.
inline Task<void> sleep_for(asio::any_io_executor exec, std::chrono::milliseconds wait) {
  asio::steady_timer timer{std::move(exec), wait};
  std::ignore = co_await timer.async_wait(use);
}

/// @param socket accepted connection. @param handle coroutine (socket&, const Request&) -> Task<void>.
/// @return after one request is answered.
template <class Handler>
Task<void> session(tcp::socket socket, Handler handle) {
  boost::beast::flat_buffer buffer;
  Request request;
  const auto read = co_await bhttp::async_read(socket, buffer, request, use);
  if (std::get<0>(read)) {
    co_return;
  }
  co_await handle(socket, request);
}

/// @param acceptor listener. @param handle per-request handler. @param connections how many to
/// accept before returning. @return after the last connection is accepted.
template <class Handler>
Task<void> serve(tcp::acceptor& acceptor, Handler handle, int connections) {
  for (int i = 0; i < connections; ++i) {
    auto [ec, socket] = co_await acceptor.async_accept(use);
    if (ec) {
      co_return;
    }
    asio::co_spawn(acceptor.get_executor(), session(std::move(socket), handle), asio::detached);
  }
}

}  // namespace sumeru::test
