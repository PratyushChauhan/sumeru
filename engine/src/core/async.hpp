#pragma once
// Concurrency model: all engine state lives on one io_context thread (no locks needed for it).
// Blocking work (keychain prompts, file-lock waits) runs on a thread pool via `off_worker` and
// resumes on the caller's executor. Coroutines are Asio awaitables; every async call uses `use`
// (or redirect_error) so errors come back as values. Never `co_await asio::this_coro::executor`:
// clang's analyzer reports a false positive in it; pass executors in as parameters instead.

#include <boost/asio.hpp>

#include <chrono>
#include <cstddef>
#include <deque>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

namespace sumeru {

namespace asio = boost::asio;

/// A coroutine returning T.
template <class T>
using Task = asio::awaitable<T>;

/// Completion token for awaited calls: results come back as a tuple led by the error_code.
inline constexpr auto use = asio::as_tuple(asio::use_awaitable);

/// Runs blocking work on `pool`, then resumes the awaiting coroutine on its own executor.
/// @param pool worker threads. @param work a callable returning a value (e.g. a `Result`).
/// @return awaitable of work's result.
template <class F>
Task<std::invoke_result_t<F&>> off_worker(asio::thread_pool& pool, F work) {
  using R = std::invoke_result_t<F&>;
  static_assert(!std::is_void_v<R>, "off_worker work must return a value (e.g. a Status)");
  return asio::async_initiate<const asio::use_awaitable_t<>, void(R)>(
      [&pool](auto handler, F job) {
        auto home = asio::prefer(asio::get_associated_executor(handler), asio::execution::outstanding_work.tracked);
        asio::post(pool, [handler = std::move(handler), job = std::move(job), home = std::move(home)]() mutable {
          R result = job();
          asio::dispatch(home, [handler = std::move(handler), result = std::move(result)]() mutable {
            std::move(handler)(std::move(result));
          });
        });
      },
      asio::use_awaitable, std::move(work));
}

/// FIFO mutex for coroutines on one executor (not thread-safe: use it on the engine thread only).
/// Holds across co_await points, unlike std::mutex. At most kMaxWaiters wait at once.
class AsyncMutex {
 public:
  using Clock = std::chrono::steady_clock;
  static constexpr std::size_t kMaxWaiters = 1024;

  /// Unlocks its mutex when destroyed (or hands it to the next waiter). Move-only.
  class Guard {
   public:
    /// @param mutex the held mutex (non-owning; it must outlive the guard).
    explicit Guard(AsyncMutex* mutex) : mutex_{mutex} {}
    Guard(Guard&& other) noexcept : mutex_{std::exchange(other.mutex_, nullptr)} {}
    Guard& operator=(Guard&& other) noexcept;
    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;
    ~Guard();

   private:
    AsyncMutex* mutex_;
  };

  /// @param exec the engine executor its wait timers run on.
  explicit AsyncMutex(asio::any_io_executor exec) : exec_{std::move(exec)} {}

  /// @param wait longest wait (Clock::duration::max() waits forever).
  /// @return a guard once held; nullopt after `wait`, or when kMaxWaiters already wait.
  Task<std::optional<Guard>> lock(Clock::duration wait);

 private:
  struct Waiter {
    explicit Waiter(const asio::any_io_executor& exec) : timer{exec} {}
    asio::steady_timer timer;
    bool granted = false;
  };
  void unlock();

  asio::any_io_executor exec_;
  bool locked_ = false;
  std::deque<std::shared_ptr<Waiter>> waiters_;
};

}  // namespace sumeru
