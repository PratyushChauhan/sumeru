#pragma once
// What modules below the app (pool, oauth, gateway health checks) need from it.

#include "core/async.hpp"

#include <utility>

namespace sumeru {

class Secrets;
class HttpClient;

struct Services {
  /// @param engine engine executor. @param pool worker threads. @param store secrets. @param client HTTP client.
  Services(asio::any_io_executor engine, asio::thread_pool& pool, Secrets& store, HttpClient& client)
      : exec{std::move(engine)}, workers{pool}, secrets{store}, http{client} {}

  asio::any_io_executor exec;  ///< the engine thread: all state lives here
  asio::thread_pool& workers;  ///< for blocking calls (`off_worker`), e.g. every Secrets method
  Secrets& secrets;
  HttpClient& http;
};

}  // namespace sumeru
