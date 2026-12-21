#include "core/async.hpp"

#include <algorithm>
#include <tuple>

namespace sumeru {

AsyncMutex::Guard& AsyncMutex::Guard::operator=(Guard&& other) noexcept {
  if (this != &other) {
    if (mutex_ != nullptr) {
      mutex_->unlock();
    }
    mutex_ = std::exchange(other.mutex_, nullptr);
  }
  return *this;
}

AsyncMutex::Guard::~Guard() {
  if (mutex_ != nullptr) {
    mutex_->unlock();
  }
}

Task<std::optional<AsyncMutex::Guard>> AsyncMutex::lock(Clock::duration wait) {
  if (!locked_) {
    locked_ = true;
    co_return Guard{this};
  }
  if (waiters_.size() >= kMaxWaiters || wait <= Clock::duration::zero()) {
    co_return std::nullopt;
  }
  auto waiter = std::make_shared<Waiter>(exec_);
  if (wait == Clock::duration::max()) {
    waiter->timer.expires_at(Clock::time_point::max());
  } else {
    waiter->timer.expires_after(wait);
  }
  waiters_.push_back(waiter);
  // Wakes on timeout, or with operation_aborted when unlock() hands the mutex over; the outcome
  // is read from `granted`, not the error code.
  std::ignore = co_await waiter->timer.async_wait(use);
  if (waiter->granted) {
    co_return Guard{this};
  }
  std::erase(waiters_, waiter);
  co_return std::nullopt;
}

/// Hands the mutex to the oldest waiter (it stays locked), or unlocks it when none wait.
void AsyncMutex::unlock() {
  if (waiters_.empty()) {
    locked_ = false;
    return;
  }
  auto next = waiters_.front();
  waiters_.pop_front();
  next->granted = true;
  next->timer.cancel();
}

}  // namespace sumeru
