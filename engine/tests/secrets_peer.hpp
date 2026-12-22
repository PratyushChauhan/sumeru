#pragma once
// Test seam (a friend of Secrets): its store, cache and locks.
#include "config/secrets.hpp"

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>

namespace sumeru {

struct SecretsTestPeer {
  /// @param s secrets. @return its memory store (account -> value; "vault" holds the JSON map).
  static std::map<std::string, std::string>& memory(Secrets& s) { return s.memory_; }
  /// @param s secrets. @return its cached vault.
  static std::optional<std::map<std::string, std::string>>& cache(Secrets& s) { return s.cache_; }
  /// @param s secrets. @return the lock a keychain call holds while it waits for a prompt.
  static std::mutex& store(Secrets& s) { return s.store_; }
  /// @param s secrets. @return when that lock was taken (steady clock ms; 0 when free).
  static std::atomic<std::int64_t>& since(Secrets& s) { return s.since_; }
};

}  // namespace sumeru
