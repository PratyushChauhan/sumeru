// Cross-process file locks: lock_file/lock_store in src-tauri/src/config.rs (Rust File::try_lock is flock).
#include "config/lock.hpp"

#include "core/core.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <cerrno>
#include <system_error>
#include <thread>
#include <utility>

namespace sumeru {
namespace {

/// @param err errno value. @return the error as Rust's io::Error prints it ("<text> (os error N)").
LockError os_error(int err) {
  return {LockFailure::error, std::generic_category().message(err) + " (os error " + std::to_string(err) + ")"};
}

}  // namespace

FileLock::FileLock(FileLock&& other) noexcept : fd_{std::exchange(other.fd_, -1)} {}

FileLock& FileLock::operator=(FileLock&& other) noexcept {
  std::swap(fd_, other.fd_);  // `other` now closes (and unlocks) what this held
  return *this;
}

FileLock::~FileLock() {
  if (fd_ >= 0 && ::close(fd_) != 0) {  // closing the last fd releases the flock
    log_error("close lock file", std::generic_category().message(errno));
  }
}

std::expected<FileLock, LockError> lock_file(const std::filesystem::path& dir, std::string_view name,
                                             std::chrono::milliseconds wait) {
  if (name.empty() || wait.count() < 0) {
    return std::unexpected{LockError{LockFailure::error, "invalid lock file name or wait"}};
  }
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  if (ec) {
    return std::unexpected{os_error(ec.value())};
  }
  const auto path = dir / name;
  const int fd = ::open(path.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0666);
  if (fd < 0) {
    return std::unexpected{os_error(errno)};
  }
  FileLock held{fd};
  const auto deadline = std::chrono::steady_clock::now() + wait;
  while (::flock(fd, LOCK_EX | LOCK_NB) != 0) {  // bounded by `deadline`
    if (errno != EWOULDBLOCK) {
      return std::unexpected{os_error(errno)};
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      return std::unexpected{LockError{LockFailure::timed_out, "timed out"}};
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
  }
  return held;
}

std::expected<FileLock, LockError> lock_store(const std::filesystem::path& dir, std::chrono::milliseconds wait) {
  return lock_file(dir, "engine.lock", wait);
}

}  // namespace sumeru
