// Port of the vault tests in src-tauri/src/config.rs, on the memory backend (no real keychain).
#include "config/secrets.hpp"

#include "core/json.hpp"
#include "secrets_peer.hpp"

#include <doctest/doctest.h>

#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>

namespace sumeru {

namespace {

using Peer = SecretsTestPeer;
using Vault = std::map<std::string, std::string>;

/// @param service keychain service name. @return memory-backed secrets.
Secrets memory_secrets(std::string service = "sumeru") {
  return Secrets{SecretBackend::memory, std::filesystem::temp_directory_path(), std::move(service)};
}

/// @param s secrets. @return the vault as stored (empty if absent or unparsable).
Vault stored(Secrets& s) {
  const auto& mem = Peer::memory(s);
  const auto it = mem.find("vault");
  return it == mem.end() ? Vault{} : parse_json<Vault>(it->second).value_or(Vault{});
}

/// @param secret a MaybeSecret. @return its value, "<absent>" or "<error>".
std::string show(const MaybeSecret& secret) {
  return secret ? secret->value_or("<absent>") : "<error>";
}

TEST_CASE("memory secrets round trip, migrating legacy items") {
  auto s = memory_secrets("sumeru-migrate-test");
  Peer::memory(s)["hdr:old:authorization_bearer"] = "legacy";
  CHECK(s.reload().has_value());
  const auto moved = stored(s);
  CHECK(moved == Vault{{"hdr:old:authorization_bearer", "legacy"}});
  CHECK(Peer::memory(s).size() == 1);  // the per-secret item is gone, only `vault` remains
  CHECK(show(s.bearer("old")) == "legacy");
  CHECK(s.reload().has_value());  // later loads read the single vault item
  CHECK(stored(s) == moved);

  CHECK(s.rotate_key_token("k").has_value());
  CHECK(s.reload().has_value());  // another process's view: re-read from the store
  const auto first = s.ensure_key_token("k");
  CHECK((first && first->size() == 64 && first == s.ensure_key_token("k")));
  CHECK(s.store("mem-test", SecretMap{.env = {}, .headers = {}, .bearer = "b"}).has_value());
  CHECK(show(s.bearer("mem-test")) == "b");
  CHECK(s.remove("mem-test", {}, {}, true).has_value());
  CHECK(show(s.bearer("mem-test")) == "<absent>");
}

TEST_CASE("a migration with no legacy items writes an empty vault") {
  auto s = memory_secrets();
  CHECK(show(s.env("m", "X")) == "<absent>");
  CHECK(Peer::memory(s).at("vault") == "{}");
}

TEST_CASE("failed vault read is an error, not a missing secret") {
  auto s = memory_secrets();
  CHECK(s.store("read-err", SecretMap{.env = {}, .headers = {}, .bearer = "keep"}).has_value());
  const auto good = Peer::memory(s).at("vault");
  Peer::cache(s).reset();
  Peer::memory(s)["vault"] = "{not json";
  CHECK(show(s.bearer("read-err")) == "<error>");
  CHECK_FALSE(s.store_bearer("other", "x").has_value());  // edits don't overwrite an unreadable vault
  CHECK(Peer::memory(s).at("vault") == "{not json");
  Peer::memory(s)["vault"] = good;
  CHECK(show(s.bearer("read-err")) == "keep");
}

TEST_CASE("secret users are namespaced and escaped") {
  auto s = memory_secrets();
  CHECK(s.store("a:b", SecretMap{.env = {{"c:d", "1"}, {"e", ""}}, .headers = {{"%x", "2"}}, .bearer = ""}).has_value());
  CHECK(s.store_oauth_client("mcp-1", "id", "sec").has_value());
  CHECK(s.store_oauth_host_client("mcp.slack.com", "hid", std::nullopt).has_value());
  CHECK(s.store_oauth_refresh("mcp-1", "r").has_value());
  CHECK(s.rotate_key_token(std::string{kDefaultKeyId}).has_value());
  CHECK(s.rotate_key_token("a:b").has_value());
  Vault keys = stored(s);
  for (auto& [user, value] : keys) {
    value.clear();
  }
  CHECK(keys == Vault{{"endpoint-token", ""},
                      {"env:a%3Ab:c%3Ad", ""},
                      {"hdr:a%3Ab:%25x", ""},
                      {"key:a%3Ab", ""},
                      {"oauth:mcp-1:client_id", ""},
                      {"oauth:mcp-1:client_secret", ""},
                      {"oauth:mcp-1:refresh_token", ""},
                      {"oauthhost:mcp.slack.com:client_id", ""}});
  CHECK(show(s.env("a:b", "c:d")) == "1");
  CHECK(show(s.header("a:b", "%x")) == "2");
  CHECK(show(s.oauth_client_secret("mcp-1")) == "sec");
  CHECK(show(s.oauth_host_client_id("mcp.slack.com")) == "hid");
  CHECK(show(s.oauth_host_client_secret("mcp.slack.com")) == "<absent>");
}

TEST_CASE("key tokens cover every key and stay stable") {
  const auto dir = std::filesystem::temp_directory_path() / "sumeru-secrets-test-empty";
  auto config = load_config(dir);
  CHECK(config.has_value());
  if (!config) {
    return;
  }
  config->keys.push_back(ApiKey{.id = "x", .name = "Work", .mode = KeyMode::exclude, .mcp_ids = {}});
  auto s = memory_secrets();
  const auto tokens = s.key_tokens(*config);
  CHECK((tokens && tokens->size() == 2 && tokens->at(0).first == kDefaultKeyId && tokens->at(1).first == "x"));
  CHECK(tokens == s.key_tokens(*config));
  CHECK(stored(s).contains("endpoint-token"));
  CHECK(s.delete_key_token("x").has_value());
  CHECK_FALSE(stored(s).contains("key:x"));
  const auto rotated = s.rotate_key_token("x");
  CHECK((rotated && tokens && *rotated != tokens->at(1).second));
}

TEST_CASE("oauth clients, sessions, prune and no-op edits") {
  auto s = memory_secrets();
  CHECK(s.store_oauth_client("m", "id", "sec").has_value());
  CHECK(s.store_oauth_client("m", "id2", "").has_value());  // an empty secret removes the stored one
  CHECK(show(s.oauth_client_id("m")) == "id2");
  CHECK(show(s.oauth_client_secret("m")) == "<absent>");
  CHECK(s.oauth_session_present("m") == Result<bool>{false});
  CHECK(s.store_oauth_refresh("m", "r").has_value());
  CHECK(s.oauth_session_present("m") == Result<bool>{true});
  CHECK(s.delete_oauth("m").has_value());
  CHECK(s.oauth_session_present("m") == Result<bool>{false});
  CHECK(s.store_bearer("m", "b").has_value());
  CHECK(s.oauth_session_present("m") == Result<bool>{true});

  const McpServer before{.id = "m", .name = "M", .enabled = true, .transport = HttpTransport{"https://x", {"A", "B"}, true}};
  const McpServer after{.id = "m", .name = "M", .enabled = true, .transport = HttpTransport{"https://x", {"B"}, false}};
  CHECK(s.store("m", SecretMap{.env = {}, .headers = {{"A", "1"}, {"B", "2"}}, .bearer = std::nullopt}).has_value());
  CHECK(s.prune(before, after).has_value());
  CHECK(show(s.header("m", "A")) == "<absent>");
  CHECK(show(s.header("m", "B")) == "2");
  CHECK(show(s.bearer("m")) == "<absent>");

  Peer::memory(s)["vault"] = " " + Peer::memory(s).at("vault");  // same map, different text
  const auto text = Peer::memory(s).at("vault");
  CHECK(s.remove("m", {"absent"}, {}, false).has_value());
  CHECK(Peer::memory(s).at("vault") == text);  // nothing changed, so nothing was written
}

TEST_CASE("a stuck keychain write doesn't hold up cached reads or renewed tokens") {
  auto s = memory_secrets();
  CHECK(s.store("m", SecretMap{.env = {}, .headers = {}, .bearer = "old"}).has_value());
  CHECK_FALSE(s.waiting());
  {
    const std::lock_guard prompt{Peer::store(s)};  // a writer is waiting at the keychain prompt
    Peer::since(s) = 1;                            // ... since long ago
    CHECK(s.waiting());
    CHECK(show(s.bearer("m")) == "old");
    s.hold_tokens("m", "new", "rt2");
    CHECK(show(s.bearer("m")) == "new");
    CHECK(show(s.oauth_refresh("m")) == "rt2");
  }
  CHECK(s.reload().has_value());  // re-reading the store doesn't bring the old token back
  CHECK(show(s.bearer("m")) == "new");
  CHECK(stored(s).at("hdr:m:authorization_bearer") == "old");
  CHECK_FALSE(s.waiting());

  const auto good = Peer::memory(s).at("vault");
  Peer::memory(s)["vault"] = "{not json";
  CHECK_FALSE(s.save_held().has_value());
  CHECK(show(s.bearer("m")) == "new");  // still held
  Peer::memory(s)["vault"] = good;
  CHECK(s.store_bearer("other", "x").has_value());  // any later write saves them
  CHECK(stored(s).at("hdr:m:authorization_bearer") == "new");
  CHECK(s.store_bearer("m", "newer").has_value());  // and they don't come back after a newer sign-in
  CHECK(s.reload().has_value());
  CHECK(show(s.bearer("m")) == "newer");
}

}  // namespace
}  // namespace sumeru
