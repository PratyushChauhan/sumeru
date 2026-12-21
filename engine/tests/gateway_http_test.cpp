// Gateway paths that need a real HttpClient. Skipped until the HTTP client port (net/http.cpp)
// merges, since the stub's fetch always fails: then remove `doctest::skip()`.
#include "app/app.hpp"
#include "gateway/gateway.hpp"
#include "gateway/server.hpp"

#include <doctest/doctest.h>

#include <filesystem>
#include <future>
#include <random>
#include <thread>

namespace sumeru {
namespace {

/// @param ctx engine context (run on another thread). @param task a coroutine. @return its result.
template <class T>
T run(asio::io_context& ctx, Task<T> task) {
  std::promise<T> done;
  auto result = done.get_future();
  asio::co_spawn(ctx, std::move(task), [&done](const std::exception_ptr&, T value) { done.set_value(std::move(value)); });
  return result.get();
}

TEST_CASE("existing_endpoint_healthy recognizes a Sumeru gateway on 127.0.0.1:7341" * doctest::skip()) {
  asio::io_context ctx;
  auto guard = asio::make_work_guard(ctx);
  std::random_device rd;
  const auto dir = std::filesystem::temp_directory_path() / ("sumeru-gateway-http-" + std::to_string(rd()));
  std::filesystem::create_directories(dir);
  AppConfig config{{}, {ApiKey{std::string{kDefaultKeyId}, "Default", KeyMode::exclude, {}}}};
  App app{ctx, dir, SecretBackend::memory, std::move(config)};
  app.tokens = {{std::string{kDefaultKeyId}, "health-token"}};
  std::thread thread{[&ctx] { ctx.run(); }};
  const auto started = run(ctx, start_gateway(app));
  CHECK(started.has_value());
  if (app.gateway.running) {  // another Sumeru already owns the port: its token is unknown here
    CHECK(run(ctx, existing_endpoint_healthy(app.services, "health-token")));
    CHECK_FALSE(run(ctx, existing_endpoint_healthy(app.services, "wrong-token")));
    // A second start on the taken port finds the healthy gateway and succeeds without serving.
    App other{ctx, dir, SecretBackend::memory, app.config};
    other.tokens = app.tokens;
    CHECK(run(ctx, start_gateway_at(other, {asio::ip::address_v4::loopback(), kBindPort})).has_value());
    CHECK_FALSE(other.gateway.running);
  }
  CHECK(run(ctx, stop_gateway(app)).has_value());
  guard.reset();
  ctx.stop();
  thread.join();
}

}  // namespace
}  // namespace sumeru
