// Port of pool.rs `expired_oauth_token_is_refreshed_then_reconnects`.
#include "pool/pool.hpp"

#include "config/secrets.hpp"
#include "mcp_fixture.hpp"
#include "net/http.hpp"
#include "secrets_peer.hpp"

#include <doctest/doctest.h>

#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

namespace sumeru {
namespace {

/// @param body `a=b&c=d` (values here need no percent-decoding). @return the fields.
std::map<std::string, std::string> parse_form(std::string_view body) {
  std::map<std::string, std::string> out;
  for (std::size_t start = 0; start < body.size();) {  // one pass over the body
    const auto end = std::min(body.find('&', start), body.size());
    const auto pair = body.substr(start, end - start);
    const auto eq = pair.find('=');
    out[std::string{pair.substr(0, eq)}] = eq == std::string_view::npos ? "" : std::string{pair.substr(eq + 1)};
    start = end + 1;
  }
  return out;
}

/// The fake OAuth MCP: `/mcp` accepts only bearer `new`; `/token` trades refresh token `rt`
/// (client `cid`) for it; the well-known documents point back at the same server.
struct FakeOAuthMcp {
  std::string base;

  /// @param socket connection. @param request one request. @return after answering it.
  Task<void> answer(test::tcp::socket& socket, const test::Request& request) const {
    const std::string target{request.target()};
    if (target == "/.well-known/oauth-protected-resource/mcp") {
      co_await test::respond(socket, 200, R"({"authorization_servers":[")" + base + R"("]})", "application/json");
    } else if (target == "/.well-known/oauth-authorization-server") {
      co_await test::respond(socket, 200,
                             R"({"authorization_endpoint":")" + base + R"(/authorize","token_endpoint":")" + base + R"(/token"})",
                             "application/json");
    } else if (target == "/token") {
      auto form = parse_form(request.body());
      const bool ok = form["grant_type"] == "refresh_token" && form["refresh_token"] == "rt" && form["client_id"] == "cid";
      co_await test::respond(socket, ok ? 200 : 400,
                             ok ? R"({"access_token":"new","refresh_token":"rt2"})" : R"({"error":"invalid_grant"})",
                             "application/json");
    } else if (request["Authorization"] != "Bearer new") {
      co_await test::respond(socket, 401, "");
    } else {
      const auto message = parse_json<Json>(request.body()).value_or(Json{});
      const auto method = test::str(message, "method");
      const auto* object = message.get_if<Json::object_t>();
      const auto id = object == nullptr || object->find("id") == object->end() ? Json{} : object->find("id")->second;
      if (method == "initialize") {
        co_await test::respond(socket, 200, test::FakeHttpMcp::reply(id, test::FakeHttpMcp::result_for(method, Json{})), "application/json");
      } else if (method == "tools/list") {
        co_await test::respond(socket, 200, test::FakeHttpMcp::reply(id, Json{{"tools", Json::array_t{Json{{"name", "ping"}}}}}),
                               "application/json");
      } else {
        co_await test::respond(socket, 202, "");
      }
    }
  }
};

/// @param secrets vault. @param base server URL. @param id MCP id. @param refresh saved refresh
/// token. @return an OAuth server whose access token (`old`) has expired.
McpServer expired(Secrets& secrets, const std::string& base, const std::string& id, const std::string& refresh) {
  CHECK(secrets.store(id, SecretMap{.env = {}, .headers = {}, .bearer = "old"}).has_value());
  CHECK(secrets.store_oauth_client(id, "cid", std::nullopt).has_value());
  CHECK(secrets.store_oauth_refresh(id, refresh).has_value());
  return McpServer{.id = id, .name = "Fake", .enabled = true,
                   .transport = HttpTransport{.url = base + "/mcp", .header_keys = {}, .has_bearer = true}};
}

TEST_CASE("expired_oauth_token_is_refreshed_then_reconnects") {
  asio::io_context ctx;
  asio::thread_pool workers{1};
  Secrets secrets{SecretBackend::memory, std::filesystem::temp_directory_path()};
  HttpClient http{ctx.get_executor()};
  AsyncMutex flows{ctx.get_executor()};
  asio::thread_pool writer{1};
  Services services{ctx.get_executor(), workers, writer, secrets, http, flows};
  auto acceptor = test::listen(ctx);
  const FakeOAuthMcp fake{.base = test::url(acceptor, "")};
  auto handle = [&fake](test::tcp::socket& socket, const test::Request& request) -> Task<void> {
    co_await fake.answer(socket, request);
  };
  asio::co_spawn(ctx, test::serve(acceptor, handle, 1000), asio::detached);

  const auto server = expired(secrets, fake.base, "refresh-ok", "rt");
  Pool pool{services};
  const auto tools = [&] {
    const std::lock_guard prompt{SecretsTestPeer::store(secrets)};  // the save waits at a keychain prompt
    return test::run(ctx, pool.list_tools(server));
  }();
  REQUIRE_MESSAGE(tools.has_value(), tools.error_or(""));
  CHECK(test::str(tools->at(0), "name") == "ping");
  CHECK(secrets.bearer(server.id).value_or(std::nullopt) == "new");
  CHECK(secrets.oauth_refresh(server.id).value_or(std::nullopt) == "rt2");  // rotated

  const auto revoked = expired(secrets, fake.base, "refresh-bad", "revoked");
  Pool fresh{services};
  const auto error = test::run(ctx, fresh.list_tools(revoked)).error_or("");
  CHECK_MESSAGE(error.find("Fake session expired; sign in again") != std::string::npos, error);

  auto& vault = SecretsTestPeer::memory(secrets)["vault"];  // another process renews it in the keychain
  for (const auto& [old, renewed] : {std::pair{R"("old")", R"("new")"}, std::pair{R"("revoked")", R"("rt3")"}}) {
    REQUIRE(vault.find(old) != std::string::npos);
    vault.replace(vault.find(old), std::string_view{old}.size(), renewed);
  }
  const auto renewed = test::run(ctx, fresh.list_tools(revoked));
  CHECK_MESSAGE(renewed.has_value(), renewed.error_or(""));
}

}  // namespace
}  // namespace sumeru
