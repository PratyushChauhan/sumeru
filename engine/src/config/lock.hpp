#pragma once
// Cross-process file locks (flock, like Rust's File::try_lock): `engine.lock` guards the config
// store, `vault.lock` guards keychain rewrites.

#include <chrono>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>

namespace sumeru {

/// A held lock; released when destroyed. Move-only.
class FileLock {
 public:
  /// @param fd an open, locked file descriptor this object now owns.
  explicit FileLock(int fd) : fd_{fd} {}
  FileLock(FileLock&& other) noexcept;
  FileLock& operator=(FileLock&& other) noexcept;
  FileLock(const FileLock&) = delete;
  FileLock& operator=(const FileLock&) = delete;
  ~FileLock();

 private:
  int fd_;
};

enum class LockFailure { timed_out, error };

struct LockError {
  LockFailure kind = LockFailure::error;
  std::string message;
};

/// Blocks the calling thread (polling every 50 ms); call it off the engine thread.
/// @param dir directory (created if missing). @param name lock file name. @param wait longest wait.
/// @return the held lock; timed_out past `wait`; error if the file can't be opened or locked.
std::expected<FileLock, LockError> lock_file(const std::filesystem::path& dir, std::string_view name,
                                             std::chrono::milliseconds wait);

/// @param dir config dir. @param wait longest wait. @return `engine.lock`, as `lock_file`. Engines
/// take it at startup; the CLI takes it to edit the store when no engine runs.
std::expected<FileLock, LockError> lock_store(const std::filesystem::path& dir, std::chrono::milliseconds wait);

}  // namespace sumeru
