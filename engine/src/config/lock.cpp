// STUB: replaced by the config module port (lock_file/lock_store in src-tauri/src/config.rs).
#include "config/lock.hpp"

#include <utility>

namespace sumeru {

FileLock::FileLock(FileLock&& other) noexcept : fd_{std::exchange(other.fd_, -1)} {}
FileLock& FileLock::operator=(FileLock&& other) noexcept {
  fd_ = std::exchange(other.fd_, -1);
  return *this;
}
FileLock::~FileLock() = default;

std::expected<FileLock, LockError> lock_file(const std::filesystem::path& /*dir*/, std::string_view /*name*/,
                                             std::chrono::milliseconds /*wait*/) {
  return std::unexpected{LockError{LockFailure::error, "not implemented"}};
}

std::expected<FileLock, LockError> lock_store(const std::filesystem::path& dir, std::chrono::milliseconds wait) {
  return lock_file(dir, "engine.lock", wait);
}

}  // namespace sumeru
