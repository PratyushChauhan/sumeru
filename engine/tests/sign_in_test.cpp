// sign_in_mcp end to end: the gateway tool, a fake OAuth MCP on loopback, and the real callback
// listener on 127.0.0.1:7342.
#include "api_fixture.hpp"
#include "gateway/mcp.hpp"
#include "mcp_fixture.hpp"
#include "oauth/oauth.hpp"
#include "secrets_peer.hpp"

#include <doctest/doctest.h>

#include <future>
#include <string>

namespace sumeru {
namespace {

/// An OAuth MCP: `/mcp` accepts bearer `new`, which `/token` gives for any authorization code.
struct FakeMcp {
  std::string base;

  /// @param socket connection. @param request one request. @return after answering it.
  Task<void> answer(test::tcp::socket& socket, const test::Request& request) const {
    const std::string target{request.target()};
    if (target == "/.well-known/oauth-protected-resource/mcp") {
      co_await test::respond(socket, 200, R"({"authorization_servers":[")" + base + R"("]})", "application/json");
    } else if (target == "/.well-known/oauth-authorization-server") {
      co_await test::respond(socket, 200,
                             R"({"authorization_endpoint":")" + base + R"(/authorize","token_endpoint":")" + base +
                                 R"(/token","registration_endpoint":")" + base + R"(/register"})",
                             "application/json");
    } else if (target == "/register") {
      co_await test::respond(socket, 201, R"({"client_id":"cid"})", "application/json");
    } else if (target == "/token") {
      co_await test::respond(socket, 200, R"({"access_token":"new","refresh_token":"rt"})", "application/json");
    } else if (request["Authorization"] != "Bearer new") {
      co_await test::respond(socket, 401, "");
    } else {
      const auto message = parse_json<Json>(request.body()).value_or(Json{});
      const auto method = test::str(message, "method");
      const auto* object = message.get_if<Json::object_t>();
      const auto id = object == nullptr || object->find("id") == object->end() ? Json{} : object->find("id")->second;
      const Json tools{{"tools", Json::array_t{Json{{"name", "ping"}}}}};
      const auto result = method == "tools/list" ? tools : test::FakeHttpMcp::result_for(method, Json{});
      co_await test::respond(socket, id.is_null() ? 202 : 200, id.is_null() ? "" : test::FakeHttpMcp::reply(id, result),
                             "application/json");
    }
  }
};

/// The engine with one signed-out MCP, `m`, and its fake upstream.
struct Env {
  Env() {
    fake.base = test::url(acceptor, "");
    engine.run([](Env& env) -> Task<bool> {
      env.engine.app->config.servers = {{.id = "m", .name = "Fake", .enabled = true,
                                         .transport = HttpTransport{.url = env.fake.base + "/mcp", .header_keys = {}, .has_bearer = false}},
                                        {.id = "cmd", .name = "Cmd", .enabled = true, .transport = StdioTransport{"/bin/true", {}, {}}}};
      env.engine.app->tokens = {{std::string{kDefaultKeyId}, "t"}};
      asio::co_spawn(env.engine.ctx, test::serve(env.acceptor, [&env](test::tcp::socket& s, const test::Request& r) { return env.fake.answer(s, r); }, 1000),
                     asio::detached);
      co_return true;
    }(*this));
  }

  /// @param app the app that serves the call. @param args tool arguments. @return structuredContent.
  Value call(App& app, const std::string& args) {
    auto message = mcp::parse_message(R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"sign_in_mcp","arguments":)" + args + "}}");
    const auto reply = engine.run(mcp::handle_request(app, std::string{kDefaultKeyId}, std::move(message)));
    return field(field(parse_json<Value>(reply).value_or(Value{}), "result"), "structuredContent");
  }

  FakeMcp fake{};  ///< before the engine: its thread serves this until it stops
  test::Engine engine{};
  test::tcp::acceptor acceptor = test::listen(engine.ctx);
};

/// @param reply a pending reply. @return the callback address a browser would end on.
std::string callback(const Value& reply) {
  const auto url = string_of(field(reply, "url"));
  const auto at = url.find("state=");
  REQUIRE(at != std::string::npos);
  return std::string{kRedirectUri} + "?code=c&" + url.substr(at, url.find('&', at) - at);
}

TEST_CASE("an agent gets a link, then finishes with the address from another device") {
  Env env;
  auto& app = *env.engine.app;
  const auto pending = env.call(app, R"({"mcp_id":"m"})");
  CHECK(string_of(field(pending, "status")) == "pending");
  CHECK(string_of(field(pending, "url")).starts_with(env.fake.base + "/authorize?"));
  const auto wrong = env.call(app, R"({"mcp_id":"m","callback_url":"http://127.0.0.1:7342/oauth/callback?code=c&state=other"})");
  CHECK(string_of(field(wrong, "error")).starts_with("callback_url must be"));
  CHECK(string_of(field(env.call(app, R"({"mcp_id":"m","callback_url":"https://evil.example/?state=x"})"), "error")).starts_with("callback_url must be"));
  const auto done = env.call(app, R"({"mcp_id":"m","callback_url":")" + callback(pending) + "\"}");
  CHECK(write_value(done) == R"({"status":"signed_in","tools":1})");
  // Working now: another call starts nothing, so an agent can't replace the sign-in.
  CHECK(write_value(env.call(app, R"({"mcp_id":"m","callback_url":null})")) == R"({"status":"signed_in","tools":1})");
}

TEST_CASE("with a sign-in address, the pasted fallback comes from there") {
  Env env;
  auto& app = *env.engine.app;
  REQUIRE(env.engine.run(dispatch(app, "set_callback_url", R"({"url":"https://mac.example.ts.net:7342"})", nullptr)).has_value());
  const auto pending = env.call(app, R"({"mcp_id":"m"})");
  CHECK(string_of(field(pending, "url")).contains("redirect_uri=https%3A%2F%2Fmac.example.ts.net%3A7342%2Foauth%2Fcallback"));
  REQUIRE(env.engine.run(dispatch(app, "set_callback_url", R"({"url":null})", nullptr)).has_value());  // the open link keeps its address
  const auto address = "https://mac.example.ts.net:7342/oauth/callback" + callback(pending).substr(kRedirectUri.size());
  CHECK(string_of(field(env.call(app, R"({"mcp_id":"m","callback_url":")" + address + "\"}"), "status")) == "signed_in");
}

TEST_CASE("only URL MCPs sign in, and bad arguments say why") {
  Env env;
  CHECK(string_of(field(env.call(*env.engine.app, R"({"mcp_id":"cmd"})"), "error")) == "only URL MCPs sign in");
  CHECK(string_of(field(env.call(*env.engine.app, R"({"mcp_id":"zzz"})"), "error")) == "unknown mcp_id");
}

TEST_CASE("the app's own sign-in replaces a waiting agent one") {
  Env env;
  REQUIRE(string_of(field(env.call(*env.engine.app, R"({"mcp_id":"m"})"), "status")) == "pending");
  auto events = std::make_shared<SignInChannel>(env.engine.ctx.get_executor(), 1);
  std::promise<bool> done;
  const auto params = R"({"id":"m","noBrowser":true,"url":")" + env.fake.base + "/mcp\"}";
  asio::co_spawn(env.engine.ctx, dispatch(*env.engine.app, "start_mcp_oauth", params, events.get()),
                 [events, &done](const std::exception_ptr&, const Result<std::string>& out) { done.set_value(out.has_value()); });
  const auto url = env.engine.run([](std::shared_ptr<SignInChannel> channel) -> Task<std::string> {
    co_return std::get<1>(co_await channel->async_receive(asio::cancel_after(std::chrono::seconds{10}, use)));
  }(events));
  REQUIRE(url.starts_with(env.fake.base + "/authorize?"));
  const auto page = env.engine.run([](App& app, HttpRequest request) -> Task<Result<HttpResponse>> {
    co_return co_await app.http.fetch(std::move(request));
  }(*env.engine.app, HttpRequest{.url = callback(Value{{"url", url}})}));
  CHECK(page.has_value());
  CHECK(done.get_future().get());
  CHECK(string_of(field(env.call(*env.engine.app, R"({"mcp_id":"m"})"), "status")) == "signed_in");
}

TEST_CASE("mcp-stdio asks the running engine, then uses the new sign-in") {
  Env env;
  // A stdio process is another App on the same config dir, without key tokens.
  App stdio{env.engine.ctx, env.engine.dir, SecretBackend::memory, env.engine.app->config};
  CHECK(string_of(field(env.call(stdio, R"({"mcp_id":"m"})"), "error")).starts_with("Sumeru isn't running"));
  auto lock = lock_store(env.engine.dir, std::chrono::milliseconds{0});
  REQUIRE(lock.has_value());
  REQUIRE(env.engine.serve_socket(std::move(*lock)));
  const auto pending = env.call(stdio, R"({"mcp_id":"m"})");
  REQUIRE(string_of(field(pending, "status")) == "pending");
  const auto done = env.call(stdio, R"({"mcp_id":"m","callback_url":")" + callback(pending) + "\"}");
  CHECK(string_of(field(done, "status")) == "signed_in");
  CHECK(env.engine.run([](App& app) -> Task<bool> {
    const auto server = app.find("m");
    const auto* http = server ? std::get_if<HttpTransport>(&server->transport) : nullptr;
    co_return http != nullptr && http->has_bearer;
  }(stdio)));
  SecretsTestPeer::since(stdio.secrets) = 1;  // a keychain prompt keeps the new secrets waiting
  CHECK(string_of(field(env.call(stdio, R"({"mcp_id":"m"})"), "notice")) == kKeychainPrompt);
}

}  // namespace
}  // namespace sumeru
