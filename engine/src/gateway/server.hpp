#pragma once
// Private to the gateway (and its tests): the HTTP listener's state and test entry points.

#include "core/async.hpp"
#include "core/core.hpp"

#include <boost/beast/core/tcp_stream.hpp>

#include <cstdint>
#include <map>
#include <memory>
#include <string>

namespace sumeru {

class App;

/// One accepted HTTP connection.
struct GatewayConnection {
  /// @param socket the accepted socket.
  explicit GatewayConnection(asio::ip::tcp::socket socket)
      : stream{std::move(socket)}, timer{stream.get_executor()} {}
  boost::beast::tcp_stream stream;
  asio::steady_timer timer;  ///< SSE keep-alive interval
};

struct GatewayServer {
  /// @param exec engine executor.
  explicit GatewayServer(const asio::any_io_executor& exec) : acceptor{exec}, done{exec} {}
  asio::ip::tcp::acceptor acceptor;
  asio::steady_timer done;  ///< cancelled once stopping and the listener and every connection ended
  std::map<std::uint64_t, std::shared_ptr<GatewayConnection>> connections;
  std::uint64_t next_id = 0;
  bool accepting = false;
  bool stopping = false;
};

/// start_gateway on any endpoint (tests listen on port 0).
/// @param app app state. @param endpoint where to listen.
/// @return the bound port; or, as start_gateway, the "<endpoint> already in use ..." error.
Task<Result<unsigned short>> start_gateway_at(App& app, asio::ip::tcp::endpoint endpoint);

/// serve_stdio on any pipe pair. @param app app state. @param key_id API key.
/// @param in readable fd, @param out writable fd (both owned and closed by the session).
/// @return ok at EOF; an error when the first message is not initialize (or ping).
Task<Status> serve_stdio_fds(App& app, std::string key_id, int in, int out);

}  // namespace sumeru
