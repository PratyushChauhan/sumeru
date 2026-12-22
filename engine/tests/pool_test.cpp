#include "pool/pool.hpp"

#include "config/secrets.hpp"
#include "mcp/mcp.hpp"
#include "mcp_fixture.hpp"
#include "net/http.hpp"

#include <doctest/doctest.h>

#include <string>
#include <vector>

namespace sumeru {
namespace {

using namespace std::chrono_literals;

/// Everything a Pool needs, on one io_context. Secrets use the memory backend.
struct Harness {
  asio::io_context ctx;
  asio::thread_pool workers{1};
  Secrets secrets{SecretBackend::memory, std::filesystem::temp_directory_path()};
  HttpClient http{ctx.get_executor()};
  AsyncMutex flows{ctx.get_executor()};
  asio::thread_pool writer{1};
  Services services{ctx.get_executor(), workers, writer, secrets, http, flows};
  Pool pool{services};
};

/// @param id MCP id. @param name display name. @param transport transport. @return an enabled server.
McpServer server(std::string id, std::string name, McpTransport transport) {
  return McpServer{.id = std::move(id), .name = std::move(name), .enabled = true, .transport = std::move(transport)};
}

/// @param script fake stdio server. @param extra its extra arg. @return a server running it.
McpServer python(const test::StdioScript& script, const std::string& extra = {}) {
  return server("py", "Py", StdioTransport{.command = "python3", .args = script.args(extra), .env_keys = {}});
}

/// @param tools tool objects. @return how many there are, or -1 on error.
long count(const Result<std::vector<Json>>& tools) { return tools ? static_cast<long>(tools->size()) : -1; }

/// @param h harness. @param fake server state. @param acceptor its listener. @return an HTTP server for it.
McpServer serve_http(Harness& h, test::FakeHttpMcp& fake, test::tcp::acceptor& acceptor) {
  auto handle = [&fake](test::tcp::socket& socket, const test::Request& request) -> Task<void> {
    co_await fake.answer(socket, request);
  };
  asio::co_spawn(h.ctx, test::serve(acceptor, handle, 1000), asio::detached);
  return server("web", "Web", HttpTransport{.url = test::url(acceptor, "/mcp"), .header_keys = {}, .has_bearer = false});
}

TEST_CASE("silent_stdio_server_times_out_instead_of_hanging") {
  Harness h;
  const auto silent = server("silent", "Silent", StdioTransport{.command = "sleep", .args = {"60"}, .env_keys = {}});
  const auto started = std::chrono::steady_clock::now();
  const auto client = test::run(h.ctx, mcp::connect(h.services, silent, 300ms));
  CHECK(client.error_or("") == "Silent did not finish connecting within 300ms");
  CHECK(std::chrono::steady_clock::now() - started < 3s);
}

TEST_CASE("a disabled server is refused") {
  Harness h;
  auto off = server("off", "Off", StdioTransport{.command = "true", .args = {}, .env_keys = {}});
  off.enabled = false;
  CHECK(test::run(h.ctx, h.pool.list_tools(off)).error_or("") == "mcp is disabled");
  CHECK(test::run(h.ctx, h.pool.call_tool(off, "x", std::nullopt)).error_or("") == "mcp is disabled");
}

TEST_CASE("clients are cached per id and reconnect when the transport changes or closes") {
  Harness h;
  test::StdioScript script;
  CHECK(count(test::run(h.ctx, h.pool.list_tools(python(script)))) == 2);
  CHECK(count(test::run(h.ctx, h.pool.list_tools(python(script)))) == 2);
  CHECK(script.spawns() == 1);
  CHECK(count(test::run(h.ctx, h.pool.list_tools(python(script, "changed")))) == 2);
  CHECK(script.spawns() == 2);
  // A dead child is not retried by call_tool (not a 401), but the next use reconnects.
  CHECK(test::run(h.ctx, h.pool.call_tool(python(script, "changed"), "exit", std::nullopt)).error_or("") == "Transport closed");
  CHECK(count(test::run(h.ctx, h.pool.list_tools(python(script, "changed")))) == 2);
  CHECK(script.spawns() == 3);
  std::ignore = test::run(h.ctx, [&]() -> Task<Result<bool>> {
    co_await h.pool.clear();
    co_return true;
  }());
}

TEST_CASE("list_tools retries once after a reconnect") {
  Harness h;
  test::StdioScript script;
  const auto tools = test::run(h.ctx, h.pool.list_tools(python(script, "fail-first-list")));
  CHECK_MESSAGE(count(tools) == 2, tools.error_or(""));
  CHECK(script.spawns() == 2);
}

TEST_CASE("call_tool retries only on HTTP 401, once") {
  for (const int rejections : {1, 2}) {
    CAPTURE(rejections);
    Harness h;
    auto acceptor = test::listen(h.ctx);
    test::FakeHttpMcp fake{.unauthorized_calls = rejections};
    const auto web = serve_http(h, fake, acceptor);
    const auto result = test::run(h.ctx, h.pool.call_tool(web, "hello", std::nullopt));
    CHECK(result.has_value() == (rejections == 1));
    CHECK(result.error_or("") == (rejections == 1 ? "" : "Transport send error: Auth required"));
    CHECK(fake.sessions == 2);
    CHECK(fake.deletes == 1);  // the rejected client was closed before reconnecting
  }
}

TEST_CASE("a 401 at connect without an OAuth bearer is reported as is") {
  Harness h;
  auto acceptor = test::listen(h.ctx);
  test::FakeHttpMcp fake{.reject_all = 1};
  const auto web = serve_http(h, fake, acceptor);
  CHECK(test::run(h.ctx, h.pool.list_tools(web)).error_or("") == "Send message error Auth required, when send initialize request");
}

TEST_CASE("connect errors are redacted") {
  Harness h;
  auto acceptor = test::listen(h.ctx);
  auto handle = [](test::tcp::socket& socket, const test::Request&) -> Task<void> {
    co_await test::respond(socket, 500, "upstream said Bearer abc123 is bad");
  };
  asio::co_spawn(h.ctx, test::serve(acceptor, handle, 10), asio::detached);
  const auto web = server("web", "Web", HttpTransport{.url = test::url(acceptor, "/mcp"), .header_keys = {}, .has_bearer = false});
  const auto error = test::run(h.ctx, h.pool.list_tools(web)).error_or("");
  CHECK(error.find("Bearer ***") != std::string::npos);
  CHECK(error.find("abc123") == std::string::npos);
}

TEST_CASE("invalidate and clear close cached clients") {
  Harness h;
  auto acceptor = test::listen(h.ctx);
  test::FakeHttpMcp fake;
  const auto web = serve_http(h, fake, acceptor);
  CHECK(count(test::run(h.ctx, h.pool.list_tools(web))) == 2);
  std::ignore = test::run(h.ctx, [&]() -> Task<Result<bool>> {
    co_await h.pool.invalidate("web");
    co_await h.pool.invalidate("unknown");
    co_return true;
  }());
  CHECK(fake.deletes == 1);
  CHECK(count(test::run(h.ctx, h.pool.list_tools(web))) == 2);
  CHECK(fake.sessions == 2);
  std::ignore = test::run(h.ctx, [&]() -> Task<Result<bool>> {
    co_await h.pool.clear();
    co_return true;
  }());
  CHECK(fake.deletes == 2);
}

TEST_CASE("clear closes servers that won't exit all at once") {
  Harness h;
  for (const char* id : {"a", "b", "c"}) {
    const auto stuck = server(id, id, StdioTransport{"python3", {"-c", std::string{test::kStubbornServer}, "list"}, {}});
    CHECK(count(test::run(h.ctx, h.pool.list_tools(stuck))) == 0);
  }
  const auto started = std::chrono::steady_clock::now();
  std::ignore = test::run(h.ctx, [&]() -> Task<Result<bool>> {
    co_await h.pool.clear();
    co_return true;
  }());
  CHECK(std::chrono::steady_clock::now() - started < 4s);  // 2 s each, one after another, would be 6 s
}

}  // namespace
}  // namespace sumeru
