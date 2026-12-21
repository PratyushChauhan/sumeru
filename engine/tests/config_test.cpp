// Port of the pure-config tests in src-tauri/src/config.rs.
#include "config/config.hpp"

#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

namespace sumeru {
namespace {

/// @return a fresh, empty temp directory (removed by the OS temp cleaner).
std::filesystem::path temp_dir() {
  std::random_device rd;
  auto dir = std::filesystem::temp_directory_path() / ("sumeru-test-" + std::to_string(rd()));
  std::filesystem::create_directories(dir);
  return dir;
}

McpServer stdio(std::string id, std::string name, std::string command = "/bin/true") {
  return McpServer{std::move(id), std::move(name), true, StdioTransport{std::move(command), {}, {}}};
}

TEST_CASE("rejects shell stdio commands and remote plain http") {
  CHECK_FALSE(validate_server(stdio("a", "a", "npx -y x")).has_value());
  CHECK_FALSE(validate_server(stdio("a", " ", "/bin/true")).has_value());
  CHECK_FALSE(validate_http_url("http://example.com/mcp").has_value());
  CHECK(validate_http_url("http://127.0.0.1:9/mcp").has_value());
  CHECK(validate_http_url("http://localhost:9/mcp").has_value());
  CHECK(validate_http_url("http://[::1]:9/mcp").has_value());
  CHECK(validate_http_url("https://example.com/mcp").has_value());
  CHECK_FALSE(validate_http_url("https://user:pass@example.com/mcp").has_value());
  CHECK_FALSE(validate_http_url("ftp://example.com/mcp").has_value());
  CHECK_FALSE(validate_http_url("not a url").has_value());
}

TEST_CASE("redacts full bearer tokens") {
  const std::string token = "abcdefghijklmnopqr";
  const auto redacted = redact("Authorization: Bearer " + token + " and BEARER " + token);
  CHECK(redacted.find(token) == std::string::npos);
  CHECK(redacted == "Authorization: Bearer *** and BEARER ***");
}

TEST_CASE("redacts any needle order, overlaps and unicode") {
  const std::vector<std::pair<std::string, std::string>> cases{
      {"Authorization=ab Bearer XXXXXXXXXX", "Authorization=*** Bearer ***"},
      {"api_key=k1&x=1 api_key=k2, bearer t1;bearer t2", "api_key=***&x=1 api_key=***, bearer ***;bearer ***"},
      {"authorization=api_key=secret tail", "authorization=*** tail"},
      {"API_KEY=bearer zz", "API_KEY=*** ***"},
      {"ends with bearer tok", "ends with bearer ***"},
      {"é→ Bearer sëcrét 日本 api_key=ключ", "é→ Bearer *** 日本 api_key=***"},
      {"nothing here", "nothing here"},
  };
  for (const auto& [input, want] : cases) {
    CAPTURE(input);
    CHECK(redact(input) == want);
  }
}

TEST_CASE("save_config overwrites the existing file and keeps it private") {
  const auto dir = temp_dir();
  AppConfig cfg{};
  REQUIRE(save_config(dir, cfg).has_value());
  cfg.servers.push_back(stdio("x", "x"));
  REQUIRE(save_config(dir, cfg).has_value());
  const auto loaded = load_config(dir);
  REQUIRE(loaded.has_value());
  REQUIRE(loaded->servers.size() == 1);
  CHECK(loaded->servers[0].id == "x");
  const auto perms = std::filesystem::status(dir / "servers.json").permissions();
  CHECK((perms & std::filesystem::perms::group_all) == std::filesystem::perms::none);
  CHECK((perms & std::filesystem::perms::others_all) == std::filesystem::perms::none);
}

TEST_CASE("unreadable servers.json is an error, not an empty config") {
  const auto dir = temp_dir();
  std::ofstream{dir / "servers.json"} << "{not json";
  CHECK_FALSE(load_config(dir).has_value());
}

TEST_CASE("rejects duplicate ids and names") {
  AppConfig cfg{};
  cfg.servers.push_back(stdio("x", "Plane"));
  CHECK_FALSE(validate_unique(cfg, stdio("x", "Plane"), false).has_value());
  CHECK(validate_unique(cfg, stdio("x", "Plane"), true).has_value());
  CHECK_FALSE(validate_unique(cfg, stdio("y", " plane "), false).has_value());
  CHECK(validate_unique(cfg, stdio("y", "Plane 2"), false).has_value());
}

TEST_CASE("api key scope modes") {
  auto key = [](KeyMode mode, std::vector<std::string> ids) { return ApiKey{"k", "k", mode, std::move(ids)}; };
  CHECK(key(KeyMode::exclude, {}).allows("a"));
  CHECK_FALSE(key(KeyMode::exclude, {"a"}).allows("a"));
  CHECK(key(KeyMode::exclude, {"a"}).allows("b"));
  CHECK(key(KeyMode::include, {"a"}).allows("a"));
  CHECK_FALSE(key(KeyMode::include, {"a"}).allows("b"));
  CHECK_FALSE(key(KeyMode::include, {}).allows("a"));
  for (const auto mode : {KeyMode::exclude, KeyMode::include}) {
    auto k = key(mode, {});
    k.set_access("a", true);
    k.set_access("a", true);
    CHECK((k.allows("a") && k.mcp_ids.size() <= 1));
    k.set_access("a", false);
    CHECK_FALSE(k.allows("a"));
    CHECK(k.allows("b") == (mode == KeyMode::exclude));
  }
}

TEST_CASE("legacy config gets a Default key") {
  const auto dir = temp_dir();
  std::ofstream{dir / "servers.json"} << R"({"servers":[]})";
  const auto cfg = load_config(dir);
  REQUIRE(cfg.has_value());
  REQUIRE(cfg->keys.size() == 1);
  CHECK(cfg->keys[0].id == kDefaultKeyId);
  CHECK(cfg->keys[0].allows("anything"));
  REQUIRE(cfg->find_key("default") != nullptr);
  CHECK(cfg->find_key("default")->name == "Default");
  REQUIRE(cfg->find_key(" DEFAULT ") != nullptr);
  CHECK(cfg->find_key(" DEFAULT ")->id == kDefaultKeyId);
  CHECK(cfg->find_key("work") == nullptr);
}

TEST_CASE("key names are unique and required") {
  const auto cfg = load_config(temp_dir());
  REQUIRE(cfg.has_value());
  auto key = [](std::string id, std::string name) { return ApiKey{std::move(id), std::move(name), KeyMode::exclude, {}}; };
  CHECK_FALSE(validate_key(*cfg, key("x", " default ")).has_value());
  CHECK_FALSE(validate_key(*cfg, key("x", "  ")).has_value());
  CHECK(validate_key(*cfg, key("x", "Work")).has_value());
  CHECK(validate_key(*cfg, key(std::string{kDefaultKeyId}, "Default")).has_value());
}

TEST_CASE("tokens and uuids are random and well-formed") {
  const auto a = generate_token();
  const auto b = generate_token();
  REQUIRE((a.has_value() && b.has_value()));
  CHECK(a->size() == 64);
  CHECK(*a != *b);
  const auto id = new_uuid();
  REQUIRE(id.has_value());
  CHECK(id->size() == 36);
  CHECK((*id)[14] == '4');
  CHECK(std::string_view{"89ab"}.find((*id)[19]) != std::string_view::npos);
}

TEST_CASE("transport fingerprints change with the transport") {
  auto a = stdio("a", "a");
  const auto before = transport_fingerprint(a);
  CHECK_FALSE(before.empty());
  std::get<StdioTransport>(a.transport).args.emplace_back("--x");
  CHECK(transport_fingerprint(a) != before);
}

}  // namespace
}  // namespace sumeru
