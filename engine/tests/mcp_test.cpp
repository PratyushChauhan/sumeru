#include "mcp/mcp.hpp"
#include "mcp_fixture.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace sumeru {
namespace {

using namespace std::chrono_literals;
using Clock = McpClient::Clock;
using Client = std::shared_ptr<McpClient>;

/// @param tools tool objects. @return their names.
std::vector<std::string> names(const std::vector<Json>& tools) {
  std::vector<std::string> out(tools.size());
  std::ranges::transform(tools, out.begin(), [](const Json& tool) { return test::str(tool, "name"); });
  return out;
}

/// @param result a CallToolResult. @return the text of its first content item.
std::string first_text(const Json& result) {
  const auto* object = result.get_if<Json::object_t>();
  const auto content = object == nullptr ? Json::object_t::const_iterator{} : object->find("content");
  if (object == nullptr || content == object->end() || !content->second.holds<Json::array_t>() ||
      content->second.get<Json::array_t>().empty()) {
    return {};
  }
  return test::str(content->second.get<Json::array_t>().front(), "text");
}

/// Runs `calls` tools/call requests at once. @param client connected client. @param calls (tool,
/// arguments). @param order receives each call's index as it finishes. @return ok when all finished.
Task<Result<bool>> concurrently(asio::any_io_executor exec, Client client, std::vector<std::pair<std::string, Json>> calls,
                                std::vector<int>& order) {
  asio::steady_timer all_done{exec, 10s};
  std::size_t left = calls.size();
  for (std::size_t i = 0; i < calls.size(); ++i) {
    auto one = [](Client c, std::string tool, Json args, int index, std::vector<int>& done, std::size_t& remaining,
                  asio::steady_timer& timer) -> Task<void> {
      const auto res = co_await c->call_tool(std::move(tool), std::move(args));
      if (res) {
        done.push_back(index);
      }
      if (--remaining == 0) {
        timer.cancel();
      }
    };
    asio::co_spawn(exec, one(client, calls[i].first, calls[i].second, static_cast<int>(i), order, left, all_done),
                   asio::detached);
  }
  std::ignore = co_await all_done.async_wait(use);
  co_return left == 0;
}

TEST_CASE("encode, unwrap, ids and durations follow JSON-RPC and Rust formatting") {
  CHECK(mcp::encode(3, "tools/list", Json::object_t{}).value_or("") == R"({"jsonrpc":"2.0","id":3,"method":"tools/list","params":{}})");
  CHECK(mcp::encode(std::nullopt, "notifications/initialized", Json{}).value_or("") ==
        R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
  const auto reply = parse_json<Json>(R"({"jsonrpc":"2.0","id":7,"result":{"x":1}})").value_or(Json{});
  CHECK(mcp::message_id(reply) == 7);
  CHECK(mcp::is_reply(reply));
  const auto error = parse_json<Json>(R"({"jsonrpc":"2.0","id":7,"error":{"code":-32601,"message":"nope","data":"d"}})");
  CHECK(mcp::unwrap(error.value_or(Json{})).error_or("") == R"(Mcp error: -32601: nope("d"))");
  CHECK(mcp::format_duration(300ms) == "300ms");
  CHECK(mcp::format_duration(30s) == "30s");
  CHECK(mcp::format_duration(1500ms) == "1.5s");
  const auto ping = parse_json<Json>(R"({"jsonrpc":"2.0","id":"srv","method":"ping"})").value_or(Json{});
  CHECK(mcp::answer_server_request(ping).value_or("") == R"({"jsonrpc":"2.0","id":"srv","result":{}})");
}

TEST_CASE("stdio: handshake, pagination, calls, env, server ping, and child exit") {
  asio::io_context ctx;
  test::StdioScript script;
  auto flow = [&]() -> Task<Result<Client>> {
    co_return co_await McpClient::spawn(ctx.get_executor(), "python3", script.args(), {{"SECRET_TOKEN", "x"}},
                                        Clock::now() + 10s);
  };
  const auto client = test::run(ctx, flow());
  REQUIRE_MESSAGE(client.has_value(), client.error_or(""));
  const auto tools = test::run(ctx, (*client)->list_tools());
  CHECK(names(tools.value_or(std::vector<Json>{})) == std::vector<std::string>{"a", "b"});
  const auto echoed = test::run(ctx, (*client)->call_tool("echo", Json{{"k", "v"}}));
  CHECK(first_text(echoed.value_or(Json{})) == R"({"k": "v"})");
  const auto env = test::run(ctx, (*client)->call_tool("env", std::nullopt));
  CHECK(first_text(env.value_or(Json{})) == R"(["HOME", "PATH", "SECRET_TOKEN"])");
  const auto pinged = test::run(ctx, (*client)->call_tool("pinged", std::nullopt));
  CHECK(first_text(pinged.value_or(Json{})) == "true");
  const auto big = test::run(ctx, (*client)->call_tool("big", std::nullopt));
  CHECK(to_json(big.value_or(Json{})).value_or("") ==
        R"({"content":[],"structuredContent":{"i":-9007199254740993,"u":18446744073709551615}})");
  const auto sent = test::run(ctx, (*client)->call_tool("echo", Json{{"id", std::int64_t{1234567890123456789}}}));
  CHECK(first_text(sent.value_or(Json{})) == R"({"id": 1234567890123456789})");
  const auto unknown = test::run(ctx, (*client)->request("nope/nope", Json{}, Clock::now() + 5s));
  CHECK(unknown.error_or("") == "Mcp error: -32601: Method not found");
  CHECK_FALSE((*client)->closed());
  const auto gone = test::run(ctx, (*client)->call_tool("exit", std::nullopt));
  CHECK(gone.error_or("") == "Transport closed");
  CHECK((*client)->closed());
}

TEST_CASE("stdio: overlapping requests are matched by id") {
  asio::io_context ctx;
  test::StdioScript script;
  const auto client = test::run(ctx, McpClient::spawn(ctx.get_executor(), "python3", script.args(), {}, Clock::now() + 10s));
  REQUIRE_MESSAGE(client.has_value(), client.error_or(""));
  std::vector<int> order;
  const auto done = test::run(ctx, concurrently(ctx.get_executor(), *client,
                                                {{"delay", Json{{"ms", 300.0}}}, {"delay", Json{{"ms", 20.0}}},
                                                 {"delay", Json{{"ms", 150.0}}}},
                                                order));
  CHECK(done.value_or(false));
  CHECK(order == std::vector<int>{1, 2, 0});
  std::ignore = test::run(ctx, [&]() -> Task<Result<bool>> { co_return (co_await (*client)->close(2s)).has_value(); }());
  CHECK((*client)->closed());
}

TEST_CASE("stdio: closing lets the server exit by itself, but not for longer than the limit") {
  asio::io_context ctx;
  test::StdioScript script;
  const auto close = [&](const Client& c, Clock::duration limit) {
    std::ignore = test::run(ctx, [](Client held, Clock::duration wait) -> Task<Result<bool>> {
      co_return (co_await held->close(wait)).has_value();
    }(c, limit));
  };
  const auto client = test::run(ctx, McpClient::spawn(ctx.get_executor(), "python3", script.args(), {}, Clock::now() + 10s));
  REQUIRE_MESSAGE(client.has_value(), client.error_or(""));
  const auto started = Clock::now();
  close(*client, 5s);
  CHECK((*client)->closed());
  CHECK(Clock::now() - started < 4s);
  CHECK(std::filesystem::exists(script.dir / "spawns.log.eof"));
  const auto stubborn = test::run(ctx, McpClient::spawn(ctx.get_executor(), "python3", {"-c", std::string{test::kStubbornServer}}, {}, Clock::now() + 10s));
  REQUIRE_MESSAGE(stubborn.has_value(), stubborn.error_or(""));
  const auto again = Clock::now();
  close(*stubborn, 200ms);
  CHECK((*stubborn)->closed());
  CHECK(Clock::now() - again < 5s);
}

TEST_CASE("stdio: a write that times out closes the transport") {
  asio::io_context ctx;
  const auto client = test::run(ctx, McpClient::spawn(ctx.get_executor(), "python3", {"-c", std::string{test::kStubbornServer}}, {}, Clock::now() + 10s));
  REQUIRE_MESSAGE(client.has_value(), client.error_or(""));
  const Json params{{"text", std::string(std::size_t{4} << 20U, 'x')}};  // more than a pipe holds
  const auto stuck = test::run(ctx, (*client)->request("tools/call", params, Clock::now() + 200ms));
  CHECK(stuck.error_or("").starts_with("can't write to the upstream"));
  CHECK((*client)->closed());
}

TEST_CASE("stdio: a missing command or a silent server fails cleanly") {
  asio::io_context ctx;
  const auto missing = test::run(ctx, McpClient::spawn(ctx.get_executor(), "sumeru-no-such-command", {}, {}, Clock::now() + 5s));
  CHECK(missing.error_or("") == "No such file or directory (os error 2)");
  const auto started = Clock::now();
  const auto silent = test::run(ctx, McpClient::spawn(ctx.get_executor(), "sleep", {"30"}, {}, Clock::now() + 200ms));
  CHECK(silent.error_or("") == "request timed out");
  CHECK(Clock::now() - started < 5s);
}

/// @param ctx io context. @param fake server state. @param acceptor its listener.
/// @return a client dialed to it (the server keeps serving in the background).
Result<Client> dial_fake(asio::io_context& ctx, test::FakeHttpMcp& fake, test::tcp::acceptor& acceptor,
                         HttpClient& http, std::optional<std::string> bearer = std::nullopt) {
  auto handle = [&fake](test::tcp::socket& socket, const test::Request& request) -> Task<void> {
    co_await fake.answer(socket, request);
  };
  asio::co_spawn(ctx, test::serve(acceptor, handle, 1000), asio::detached);
  return test::run(ctx, McpClient::dial(http, test::url(acceptor, "/mcp"), {{"X-Api", "k"}}, std::move(bearer),
                                        Clock::now() + 10s));
}

TEST_CASE("http: JSON and SSE replies, sessions, protocol header, pagination and concurrency") {
  for (const bool sse : {false, true}) {
    CAPTURE(sse);
    asio::io_context ctx;
    auto acceptor = test::listen(ctx);
    test::FakeHttpMcp fake{.sse = sse};
    HttpClient http{ctx.get_executor()};
    const auto client = dial_fake(ctx, fake, acceptor, http);
    REQUIRE_MESSAGE(client.has_value(), client.error_or(""));
    CHECK(fake.current == "s1");
    const auto tools = test::run(ctx, (*client)->list_tools());
    CHECK_MESSAGE((names(tools.value_or(std::vector<Json>{})) == std::vector<std::string>{"a", "b"}), tools.error_or(""));
    const auto called = test::run(ctx, (*client)->call_tool("hello", std::nullopt));
    CHECK(first_text(called.value_or(Json{})) == "hello");
    std::vector<int> order;
    const auto done = test::run(ctx, concurrently(ctx.get_executor(), *client, {{"x", Json{}}, {"y", Json{}}, {"z", Json{}}}, order));
    CHECK(done.value_or(false));
    CHECK(order.size() == 3);
    CHECK(fake.methods == std::vector<std::string>{"initialize", "notifications/initialized", "tools/list", "tools/list",
                                                   "tools/call", "tools/call", "tools/call", "tools/call"});
    std::ignore = test::run(ctx, [&]() -> Task<Result<bool>> { co_return (co_await (*client)->close(2s)).has_value(); }());
    CHECK(fake.deletes == 1);
    CHECK(fake.pongs == (sse ? 7 : 0));  // initialize, two lists, four calls
    CHECK((*client)->closed());
  }
}

TEST_CASE("http: an expired session (404) is re-initialized once and the request replayed") {
  asio::io_context ctx;
  auto acceptor = test::listen(ctx);
  test::FakeHttpMcp fake;
  HttpClient http{ctx.get_executor()};
  const auto client = dial_fake(ctx, fake, acceptor, http);
  REQUIRE_MESSAGE(client.has_value(), client.error_or(""));
  fake.current = "expired";
  const auto called = test::run(ctx, (*client)->call_tool("again", std::nullopt));
  CHECK_MESSAGE(first_text(called.value_or(Json{})) == "again", called.error_or(""));
  CHECK(fake.current == "s2");
}

TEST_CASE("http: 401 errors carry the texts the pool looks for") {
  for (const bool challenge : {true, false}) {
    asio::io_context ctx;
    auto acceptor = test::listen(ctx);
    test::FakeHttpMcp fake{.reject_all = 1, .www_authenticate = challenge};
    HttpClient http{ctx.get_executor()};
    const auto client = dial_fake(ctx, fake, acceptor, http, "token");
    const auto error = client.error_or("");
    CHECK(error == (challenge ? "Send message error Auth required, when send initialize request"
                              : "Send message error unexpected server response: HTTP 401 Unauthorized: nope, when send "
                                "initialize request"));
  }
  asio::io_context ctx;
  auto acceptor = test::listen(ctx);
  test::FakeHttpMcp fake{.unauthorized_calls = 1};
  HttpClient http{ctx.get_executor()};
  const auto client = dial_fake(ctx, fake, acceptor, http);
  REQUIRE(client.has_value());
  const auto denied = test::run(ctx, (*client)->call_tool("x", std::nullopt));
  CHECK(denied.error_or("") == "Transport send error: Auth required");
}

TEST_CASE("http: reserved custom headers are refused") {
  asio::io_context ctx;
  HttpClient http{ctx.get_executor()};
  const auto client = test::run(ctx, McpClient::dial(http, "http://127.0.0.1:1/mcp", {{"Accept", "x"}}, std::nullopt,
                                                     Clock::now() + 1s));
  CHECK(client.error_or("") == "Header name 'Accept' is reserved and conflicts with default headers");
}

}  // namespace
}  // namespace sumeru
