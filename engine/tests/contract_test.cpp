#include "config/config.hpp"
#include "core/json.hpp"

#include <doctest/doctest.h>

namespace sumeru {
namespace {

TEST_CASE("servers.json written by the Rust engine round-trips through glaze") {
  constexpr std::string_view rust = R"({
  "servers": [
    {"id": "a", "name": "Files", "enabled": false, "transport": {"kind": "stdio", "command": "/bin/files", "args": ["--root"], "env_keys": ["API_KEY"]}},
    {"id": "b", "name": "Granola", "transport": {"kind": "http", "url": "https://mcp.granola.ai/mcp", "header_keys": [], "has_bearer": true}},
    {"id": "c", "name": "Bare", "transport": {"kind": "http", "url": "https://x.example/mcp"}}
  ],
  "keys": [{"id": "default", "name": "Default", "mode": "exclude", "mcp_ids": []}, {"id": "k", "name": "Work", "mode": "include", "mcp_ids": ["b"]}]
})";
  const auto cfg = parse_json<AppConfig>(rust);
  REQUIRE(cfg.has_value());
  REQUIRE(cfg->servers.size() == 3);
  CHECK_FALSE(cfg->servers[0].enabled);
  CHECK(std::get<StdioTransport>(cfg->servers[0].transport).env_keys == std::vector<std::string>{"API_KEY"});
  CHECK(cfg->servers[1].enabled);
  CHECK(std::get<HttpTransport>(cfg->servers[1].transport).has_bearer);
  CHECK_FALSE(std::get<HttpTransport>(cfg->servers[2].transport).has_bearer);
  CHECK(cfg->keys[1].mode == KeyMode::include);
  const auto written = to_json(cfg->servers[1]);
  REQUIRE(written.has_value());
  MESSAGE(*written);
  CHECK(*written == R"({"id":"b","name":"Granola","enabled":true,"transport":{"kind":"http","url":"https://mcp.granola.ai/mcp","header_keys":[],"has_bearer":true}})");
  CHECK(to_json(cfg->keys[1]).value_or("") == R"({"id":"k","name":"Work","mode":"include","mcp_ids":["b"]})");
}

}  // namespace
}  // namespace sumeru
