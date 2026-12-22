#pragma once
// What modules below the app (pool, oauth, gateway health checks) need from it.

#include "core/async.hpp"

#include <utility>

namespace sumeru {

class Secrets;
class HttpClient;

struct Services {
  /// @param engine engine executor. @param pool worker threads. @param writer vault writes. @param store secrets. @param client HTTP client.
  /// @param flows serializes browser OAuth sign-ins.
  Services(asio::any_io_executor engine, asio::thread_pool& pool, asio::thread_pool& writer, Secrets& store, HttpClient& client, AsyncMutex& flows)
      : exec{std::move(engine)}, workers{pool}, vault_writer{writer}, secrets{store}, http{client}, sign_ins{flows} {}

  asio::any_io_executor exec;  ///< the engine thread: all state lives here
  asio::thread_pool& workers;  ///< for blocking calls (`off_worker`), e.g. Secrets reads
  asio::thread_pool& vault_writer;  ///< one thread for Secrets writes: a keychain prompt may hold them up
  Secrets& secrets;
  HttpClient& http;
  AsyncMutex& sign_ins;  ///< one browser OAuth sign-in at a time (callback port 7342)
};

}  // namespace sumeru
