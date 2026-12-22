// Port of store_lock_is_exclusive (src-tauri/src/config.rs).
#include "config/lock.hpp"

#include <doctest/doctest.h>

#include <chrono>
#include <filesystem>
#include <random>
#include <string>

namespace sumeru {
namespace {

/// @return a fresh temp directory path (lock_file creates it).
std::filesystem::path temp_dir() {
  std::random_device rd;
  return std::filesystem::temp_directory_path() / ("sumeru-lock-test-" + std::to_string(rd()));
}

TEST_CASE("store lock is exclusive") {
  const auto dir = temp_dir();
  {
    auto held = lock_store(dir, std::chrono::milliseconds{0});
    CHECK(held.has_value());
    const auto start = std::chrono::steady_clock::now();
    const auto busy = lock_store(dir, std::chrono::milliseconds{100});
    CHECK(std::chrono::steady_clock::now() - start >= std::chrono::milliseconds{100});
    CHECK_FALSE(busy.has_value());
    CHECK((!busy && busy.error().kind == LockFailure::timed_out));
    CHECK(lock_file(dir, "other.lock", std::chrono::milliseconds{0}).has_value());  // other names are free
  }
  CHECK(lock_store(dir, std::chrono::milliseconds{0}).has_value());  // released on destruction
  std::filesystem::remove_all(dir);
}

TEST_CASE("a moved lock stays held until its last owner goes") {
  const auto dir = temp_dir();
  auto first = lock_store(dir, std::chrono::milliseconds{0});
  CHECK(first.has_value());
  if (first) {
    FileLock moved{std::move(*first)};
    CHECK_FALSE(lock_store(dir, std::chrono::milliseconds{0}).has_value());
  }
  CHECK(lock_store(dir, std::chrono::milliseconds{0}).has_value());
  std::filesystem::remove_all(dir);
}

TEST_CASE("an unusable lock directory is an error, not a timeout") {
  const auto file = temp_dir();
  CHECK(lock_file(file, "a.lock", std::chrono::milliseconds{0}).has_value());  // creates the dir
  const auto bad = lock_file(file / "a.lock", "b.lock", std::chrono::milliseconds{0});  // parent is a file
  CHECK((!bad && bad.error().kind == LockFailure::error));
  std::filesystem::remove_all(file);
}

}  // namespace
}  // namespace sumeru
