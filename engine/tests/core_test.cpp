#include "core/async.hpp"
#include "core/core.hpp"
#include "core/json.hpp"

#include <doctest/doctest.h>

#include <chrono>
#include <string>
#include <thread>
#include <vector>

namespace sumeru::test {

struct Sample {
  std::string name;
  int count = 7;
};

}  // namespace sumeru::test

namespace sumeru {
namespace {

TEST_CASE("json ignores unknown keys and keeps defaults for missing ones") {
  const auto parsed = parse_json<test::Sample>(R"({"name":"a","extra":[1,2]})");
  REQUIRE(parsed.has_value());
  CHECK(parsed->name == "a");
  CHECK(parsed->count == 7);
  CHECK_FALSE(parse_json<test::Sample>("not json").has_value());
  CHECK(to_json(test::Sample{"b", 2}).value_or("") == R"({"name":"b","count":2})");
  CHECK_FALSE(parse_json<test::Sample>(R"({"name":"a"} x)").has_value());
  CHECK(to_json(test::Sample{std::string{"a\x01\n"}, 1}).value_or("") == R"({"name":"a\u0001\n","count":1})");
}

TEST_CASE("off_worker runs on a pool thread and resumes on the caller's executor") {
  asio::io_context ctx;
  asio::thread_pool pool{1};
  const auto engine_thread = std::this_thread::get_id();
  std::thread::id worker_thread;
  std::thread::id resumed_thread;
  int result = 0;
  asio::co_spawn(
      ctx,
      [&]() -> Task<void> {
        result = co_await off_worker(pool, [&worker_thread] {
          worker_thread = std::this_thread::get_id();
          return 42;
        });
        resumed_thread = std::this_thread::get_id();
      },
      asio::detached);
  ctx.run();
  CHECK(result == 42);
  CHECK(worker_thread != engine_thread);
  CHECK(resumed_thread == engine_thread);
}

TEST_CASE("AsyncMutex is FIFO, hands over on unlock, and times out") {
  asio::io_context ctx;
  AsyncMutex mutex{ctx.get_executor()};
  std::vector<int> order;
  bool timed_out = false;
  auto holder = [&](int id, std::chrono::milliseconds hold) -> Task<void> {
    auto guard = co_await mutex.lock(AsyncMutex::Clock::duration::max());
    REQUIRE(guard.has_value());
    order.push_back(id);
    asio::steady_timer timer{ctx, hold};
    std::ignore = co_await timer.async_wait(use);
  };
  asio::co_spawn(ctx, holder(1, std::chrono::milliseconds{30}), asio::detached);
  asio::co_spawn(ctx, holder(2, std::chrono::milliseconds{1}), asio::detached);
  asio::co_spawn(
      ctx,
      [&]() -> Task<void> {
        const auto guard = co_await mutex.lock(std::chrono::milliseconds{5});
        timed_out = !guard.has_value();
      },
      asio::detached);
  asio::co_spawn(ctx, holder(3, std::chrono::milliseconds{1}), asio::detached);
  ctx.run();
  CHECK(order == std::vector<int>{1, 2, 3});
  CHECK(timed_out);
}

}  // namespace
}  // namespace sumeru
