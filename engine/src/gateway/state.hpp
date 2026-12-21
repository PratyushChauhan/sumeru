#pragma once
// Live state of the HTTP gateway, held by App. Fields other than `running` belong to gateway.cpp.

#include "core/async.hpp"

#include <memory>

namespace sumeru {

struct GatewayState {
  bool running = false;  ///< this process serves 127.0.0.1:7341
  /// Emitted by `stop` to end the listener and its connections.
  std::shared_ptr<asio::cancellation_signal> stop;
  /// Completes (is cancelled) once the listener has fully stopped.
  std::shared_ptr<asio::steady_timer> stopped;
};

}  // namespace sumeru
