// manage_sumeru: which keys see and may use it, what it can change, and what it must never do.
#include "api_fixture.hpp"
#include "gateway/mcp.hpp"

#include <doctest/doctest.h>

#include <string>

namespace sumeru {
namespace {

/// @param e engine. @param app the app that serves the call. @param method JSON-RPC method. @param params its params.
/// @return the response's result.
Value rpc(test::Engine& e, App& app, const std::string& method, const std::string& params) {
  auto message = mcp::parse_message(R"({"jsonrpc":"2.0","id":1,"method":")" + method + R"(","params":)" + params + "}");
  const auto reply = e.run(mcp::handle_request(app, std::string{kDefaultKeyId}, std::move(message)));
  return field(parse_json<Value>(reply).value_or(Value{}), "result");
}

/// @param action the action. @param params its params as JSON. @return manage_sumeru's structuredContent.
Value manage(test::Engine& e, App& app, const std::string& action, const std::string& params = "null") {
  return field(rpc(e, app, "tools/call", R"({"name":"manage_sumeru","arguments":{"action":")" + action + R"(","params":)" + params + "}}"),
               "structuredContent");
}

/// @return ok after the user lets the Default key manage Sumeru.
void allow(test::Engine& e) {
  REQUIRE(e.run(dispatch(*e.app, "upsert_key", R"({"id":"default","name":"Default","mode":"exclude","mcpIds":[],"manage":true})", nullptr)).has_value());
}

constexpr auto kServer = R"({"name":"Files","enabled":true,"transport":{"kind":"stdio","command":"/bin/files","args":[],"env_keys":["K"]},"secrets":{"env":{"K":"s3cret"}}})";

TEST_CASE("only keys the user allows see and use manage_sumeru") {
  test::Engine e;
  REQUIRE(e.run(e.app->reload_tokens()).has_value());
  CHECK(!write_value(rpc(e, *e.app, "tools/list", "{}")).contains("manage_sumeru"));
  CHECK(string_of(field(manage(e, *e.app, "list_servers"), "error")).starts_with("this API key can't manage Sumeru"));
  allow(e);
  const auto tools = rpc(e, *e.app, "tools/list", "{}");
  REQUIRE(list(field(tools, "tools")).size() == 5);
  CHECK(string_of(field(list(field(tools, "tools"))[3], "name")) == "manage_sumeru");
  CHECK(write_value(manage(e, *e.app, "list_servers")) == R"({"result":[]})");
}

TEST_CASE("an agent manages servers and keys, without tokens or more rights") {
  test::Engine e;
  auto& app = *e.app;
  REQUIRE(e.run(app.reload_tokens()).has_value());
  allow(e);
  const auto id = string_of(field(manage(e, app, "upsert_server", kServer), "result"));
  REQUIRE(id.size() == 36);
  const auto servers = write_value(manage(e, app, "list_servers"));
  CHECK((servers.contains("/bin/files") && !servers.contains("s3cret")));
  CHECK(write_value(manage(e, app, "set_server_enabled", R"({"id":")" + id + R"(","enabled":false})")) == R"({"result":null})");
  CHECK(string_of(field(manage(e, app, "test_server", R"({"id":")" + id + "\"}"), "error")).contains("disabled"));

  const auto key = string_of(field(manage(e, app, "upsert_key", R"({"name":"work","mode":"include","mcpIds":[]})"), "result"));
  CHECK(manage(e, app, "set_key_access", R"({"keyId":")" + key + R"(","mcpId":")" + id + R"(","allow":true})").contains("result"));
  const auto keys = write_value(manage(e, app, "list_keys"));
  CHECK((keys.contains(R"("name":"work")") && keys.contains(id) && !keys.contains("token")));

  for (const auto* on : {"true", "false", "null"}) {
    const auto grant = R"({"id":")" + key + R"(","name":"work","mode":"include","mcpIds":[],"manage":)" + on + "}";
    CHECK(string_of(field(manage(e, app, "upsert_key", grant), "error")) == "only the user can change which keys manage Sumeru");
  }
  for (const auto* action : {"rotate_key", "set_key_manage", "set_callback_url", "start_mcp_oauth", "open_url", "stop_funnel", "nope"}) {
    CHECK_MESSAGE(string_of(field(manage(e, app, action), "error")) == "unknown action", action);
  }
  // Editing a key keeps the user's choice.
  CHECK(manage(e, app, "upsert_key", R"({"id":"default","name":"Default","mode":"exclude","mcpIds":[]})").contains("result"));
  CHECK(manage(e, app, "remove_key", R"({"id":")" + key + "\"}").contains("result"));
  CHECK(manage(e, app, "remove_server", R"({"id":")" + id + "\"}").contains("result"));
  CHECK(write_value(manage(e, app, "list_servers")) == R"({"result":[]})");
}

TEST_CASE("mcp-stdio manages through the running engine and sees changes at once") {
  test::Engine e;
  REQUIRE(e.run(e.app->reload_tokens()).has_value());
  App stdio{e.ctx, e.dir, SecretBackend::memory, e.app->config};
  allow(e);  // after the session began
  CHECK(string_of(field(manage(e, stdio, "list_servers"), "error")).starts_with("Sumeru isn't running"));
  auto lock = lock_store(e.dir, std::chrono::milliseconds{0});
  REQUIRE(lock.has_value());
  REQUIRE(e.serve_socket(std::move(*lock)));
  CHECK(manage(e, stdio, "upsert_server", kServer).contains("result"));
  const auto id = stdio.config.servers.at(0).id;
  CHECK(manage(e, stdio, "remove_server", R"({"id":")" + id + "\"}").contains("result"));
  CHECK(e.run([](const App& app) -> Task<std::size_t> { co_return app.config.servers.size(); }(stdio)) == 0);
  CHECK(manage(e, stdio, "upsert_server", kServer).contains("result"));
  CHECK(write_value(field(rpc(e, stdio, "tools/call", R"({"name":"list_mcps","arguments":{}})"), "structuredContent")).contains("Files"));
}

}  // namespace
}  // namespace sumeru
