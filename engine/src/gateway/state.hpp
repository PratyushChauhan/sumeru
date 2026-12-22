#pragma once
// Live state of the HTTP gateway, held by App. Fields other than `running` belong to gateway.cpp.

#include <memory>

namespace sumeru {

struct GatewayServer;  ///< listener and open connections (gateway/server.hpp)

struct GatewayState {
  bool running = false;  ///< this process serves 127.0.0.1:7341
  /// The listener while serving; stop_gateway closes it and its connections.
  std::shared_ptr<GatewayServer> server;
};

}  // namespace sumeru
