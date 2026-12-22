// Real OS keychain round trips; run only with SUMERU_KEYCHAIN_TESTS=1 (they touch the login
// keychain / Secret Service). Every item uses a test-only service and is deleted afterwards.
#include "config/keychain.hpp"
#include "config/secrets.hpp"

#include <doctest/doctest.h>

#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>

namespace sumeru {
namespace {

constexpr std::string_view kService = "sumeru-cpp-keychain-test";

/// @return true when SUMERU_KEYCHAIN_TESTS=1.
bool enabled() {
  // NOLINTNEXTLINE(concurrency-mt-unsafe) -- read once at test start, no setenv anywhere
  const char* flag = std::getenv("SUMERU_KEYCHAIN_TESTS");
  if (flag == nullptr || std::string_view{flag} != "1") {
    MESSAGE("skipped: set SUMERU_KEYCHAIN_TESTS=1 to run real-keychain tests");
    return false;
  }
  return true;
}

/// @return nothing; deletes every item under the test service.
void cleanup() {
  const auto users = keychain::accounts(kService);
  CHECK(users.has_value());
  for (const auto& user : users.value_or(std::vector<std::string>{})) {
    CHECK(keychain::remove(kService, user).has_value());
  }
}

TEST_CASE("keychain item get/set/remove/accounts") {
  if (!enabled()) {
    return;
  }
  cleanup();
  CHECK(keychain::get(kService, "a") == Result<std::optional<std::string>>{std::nullopt});
  CHECK(keychain::set(kService, "a", "one").has_value());
  CHECK(keychain::set(kService, "a", "two ✓").has_value());  // updates in place
  CHECK(keychain::set(kService, "b:c", "x").has_value());
  CHECK(keychain::get(kService, "a") == Result<std::optional<std::string>>{"two ✓"});
  auto users = keychain::accounts(kService);
  CHECK((users && users->size() == 2));
  CHECK(keychain::remove(kService, "a").has_value());
  CHECK(keychain::remove(kService, "a").has_value());  // already absent is fine
  CHECK(keychain::get(kService, "a") == Result<std::optional<std::string>>{std::nullopt});
  CHECK_FALSE(keychain::get(kService, "").has_value());
  cleanup();
  CHECK(keychain::accounts(kService) == Result<std::vector<std::string>>{std::vector<std::string>{}});
}

TEST_CASE("keychain vault migrates legacy items and round trips") {
  if (!enabled()) {
    return;
  }
  cleanup();
  CHECK(keychain::set(kService, "hdr:old:authorization_bearer", "legacy").has_value());
  const auto dir = std::filesystem::temp_directory_path() / "sumeru-keychain-test";
  Secrets s{SecretBackend::keychain, dir, std::string{kService}};
  CHECK(s.bearer("old") == MaybeSecret{"legacy"});
  CHECK(keychain::get(kService, "hdr:old:authorization_bearer") == Result<std::optional<std::string>>{std::nullopt});
  CHECK(keychain::get(kService, "vault") ==
        Result<std::optional<std::string>>{R"({"hdr:old:authorization_bearer":"legacy"})"});
  CHECK(s.store_bearer("m", "b").has_value());
  Secrets other{SecretBackend::keychain, dir, std::string{kService}};  // another process's view
  CHECK(other.bearer("m") == MaybeSecret{"b"});
  CHECK(s.remove("m", {}, {}, true).has_value());
  CHECK(other.reload().has_value());
  CHECK(other.bearer("m") == MaybeSecret{std::nullopt});
  cleanup();
  std::filesystem::remove_all(dir);
}

}  // namespace
}  // namespace sumeru
