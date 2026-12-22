// Port of the tests in src-tauri/src/gateway.rs, plus golden replays of exchanges recorded from the
// Rust gateway (tests/golden/gateway, see its README) and the lifecycle and limits.
#include "app/app.hpp"
#include "core/version.hpp"
#include "gateway/gateway.hpp"
#include "gateway/mcp.hpp"
#include "gateway/server.hpp"

#include <doctest/doctest.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <random>
#include <source_location>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

namespace sumeru::golden {

struct HttpRequestCase {
  std::string method;
  std::string path;
  std::vector<std::vector<std::string>> headers;
  std::optional<std::string> body;
};
struct HttpResponseCase {
  unsigned status = 0;
  std::vector<std::vector<std::string>> headers;
  std::string body;
};
struct HttpCase {
  std::string name;
  HttpRequestCase request;
  HttpResponseCase response;
  bool needs_pool = false;
};
struct StdioStep {
  std::string send;
  std::optional<std::vector<std::string>> recv;  ///< null: the Rust server had already exited
};
struct StdioCase {
  std::string name;
  std::vector<std::string> args;
  std::vector<StdioStep> steps;
  int exit = 0;
};

}  // namespace sumeru::golden

namespace sumeru {
namespace {

using tcp = asio::ip::tcp;
constexpr std::string_view kDefaultToken = "test-token";
constexpr std::string_view kScopedToken = "scoped-token";
constexpr std::string_view kGoldenVersion = R"("serverInfo":{"name":"sumeru","version":"0.4.6"})";  // as recorded

/// @return a fresh, empty temp directory.
std::filesystem::path temp_dir() {
  std::random_device rd;
  auto dir = std::filesystem::temp_directory_path() / ("sumeru-gateway-test-" + std::to_string(rd()));
  std::filesystem::create_directories(dir);
  return dir;
}

/// @return tests/golden/gateway in the source tree.
std::filesystem::path golden_dir() {
  return std::filesystem::path{std::source_location::current().file_name()}.parent_path() / "golden" / "gateway";
}

/// @param path a file. @return its contents (empty when unreadable).
std::string read_file(const std::filesystem::path& path) {
  std::ifstream in{path};
  std::stringstream text;
  text << in.rdbuf();
  return text.str();
}

/// @param text text. @param from what to replace. @param to replacement. @return text with every `from` replaced.
std::string replace_all(std::string text, std::string_view from, std::string_view to) {
  for (auto at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size())) {
    text.replace(at, from.size(), to);
  }
  return text;
}

/// @param id MCP id. @return an enabled stdio MCP.
McpServer stdio_server(const std::string& id) { return McpServer{id, id, true, StdioTransport{"/bin/true", {}, {}}}; }

/// @return stdio MCPs `a` and `b`, the Default key, and a "scoped" key that may only reach `a`.
AppConfig scoped_config() {
  AppConfig config{{stdio_server("a"), stdio_server("b")}, {}};
  config.keys.push_back(ApiKey{std::string{kDefaultKeyId}, "Default", KeyMode::exclude, {}});
  config.keys.push_back(ApiKey{"scoped", "Scoped", KeyMode::include, {"a"}});
  return config;
}

/// An App on its own engine thread, with TEST/SCOPED tokens for the Default and "scoped" keys.
struct Harness {
  /// @param config initial config.
  explicit Harness(AppConfig config) : app{ctx, temp_dir(), SecretBackend::memory, std::move(config)} {
    app.tokens = {{std::string{kDefaultKeyId}, std::string{kDefaultToken}}, {"scoped", std::string{kScopedToken}}};
    thread = std::thread{[this] { ctx.run(); }};
  }
  Harness(const Harness&) = delete;
  Harness& operator=(const Harness&) = delete;
  ~Harness() {
    log_err("test stop", run(stop_gateway(app)));
    guard.reset();
    ctx.stop();
    thread.join();
  }

  /// @param task a coroutine on the engine thread. @return its result, waiting for it here.
  template <class T>
  T run(Task<T> task) {
    std::promise<T> done;
    auto result = done.get_future();
    asio::co_spawn(ctx, std::move(task), [&done](const std::exception_ptr&, T value) { done.set_value(std::move(value)); });
    return result.get();
  }

  /// @return the gateway's port after starting it on 127.0.0.1:0 (0 on failure).
  unsigned short start() {
    const auto port = run(start_gateway_at(app, {asio::ip::address_v4::loopback(), 0}));
    CHECK(port.has_value());
    return port.value_or(0);
  }

  asio::io_context ctx;
  asio::executor_work_guard<asio::io_context::executor_type> guard = asio::make_work_guard(ctx);
  App app;
  std::thread thread;
};

/// @param port server port. @param raw request bytes. @param until stop reading once this arrives.
/// @param out the response bytes. @return after the server closes, `until` arrives, or 5 s.
Task<void> talk(tcp::socket& socket, unsigned short port, std::string raw, std::string until, std::string& out) {
  if (std::get<0>(co_await socket.async_connect({asio::ip::address_v4::loopback(), port}, use)) ||
      std::get<0>(co_await asio::async_write(socket, asio::buffer(raw), use))) {
    co_return;
  }
  std::array<char, 4096> chunk{};
  for (int i = 0; i < 10000; ++i) {  // bounded: 40 MB at most
    const auto [error, size] = co_await socket.async_read_some(asio::buffer(chunk), use);
    out.append(chunk.data(), size);
    if (error || (!until.empty() && out.contains(until))) {
      co_return;
    }
  }
}

/// @param port server port. @param raw request. @param until see talk. @return the raw response.
std::string exchange(unsigned short port, std::string raw, std::string until = {}) {
  asio::io_context io;
  tcp::socket socket{io};
  std::string out;
  asio::co_spawn(io, talk(socket, port, std::move(raw), std::move(until), out), asio::detached);
  io.run_for(std::chrono::seconds{5});
  return out;
}

struct Reply {
  unsigned status = 0;
  std::vector<std::pair<std::string, std::string>> headers;  ///< lowercase names, in order
  std::string body;

  /// @param name lowercase header name. @return its value, or empty.
  [[nodiscard]] std::string header(std::string_view name) const {
    const auto it = std::ranges::find(headers, name, &std::pair<std::string, std::string>::first);
    return it == headers.end() ? std::string{} : it->second;
  }
};

/// @param raw an HTTP/1.1 response. @return its status, headers and (still chunked) body.
Reply parse_reply(const std::string& raw) {
  Reply reply;
  const auto end = raw.find("\r\n\r\n");
  std::istringstream head{raw.substr(0, end)};
  std::string line;
  std::getline(head, line);
  for (std::size_t i = 9; i < 12 && i < line.size() && std::isdigit(static_cast<unsigned char>(line[i])) != 0; ++i) {
    reply.status = reply.status * 10 + static_cast<unsigned>(line[i] - '0');
  }
  while (std::getline(head, line)) {
    const auto colon = line.find(": ");
    std::string name = line.substr(0, colon);
    std::ranges::transform(name, name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    reply.headers.emplace_back(name, line.substr(colon + 2, line.size() - colon - 2 - (line.ends_with('\r') ? 1 : 0)));
  }
  reply.body = end == std::string::npos ? std::string{} : raw.substr(end + 4);
  return reply;
}

/// @param method verb. @param path target. @param headers in order. @param body body, if any.
/// @return the raw request with Content-Length and `Connection: close`.
std::string raw_request(std::string_view method, std::string_view path,
                        const std::vector<std::pair<std::string, std::string>>& headers,
                        const std::optional<std::string>& body) {
  std::string raw = std::string{method} + " " + std::string{path} + " HTTP/1.1\r\n";
  for (const auto& [name, value] : headers) {
    raw += name + ": " + value + "\r\n";
  }
  if (body) {
    raw += "Content-Length: " + std::to_string(body->size()) + "\r\n";
  }
  return raw + "Connection: close\r\n\r\n" + body.value_or("");
}

/// @param port server port. @param token bearer. @param body JSON-RPC message. @return the reply.
Reply post(unsigned short port, std::string_view token, const std::string& body) {
  return parse_reply(exchange(port, raw_request("POST", "/mcp",
                                                {{"Host", "127.0.0.1:7341"},
                                                 {"Authorization", "Bearer " + std::string{token}},
                                                 {"Accept", "application/json, text/event-stream"},
                                                 {"Content-Type", "application/json"},
                                                 {"MCP-Protocol-Version", "2025-06-18"}},
                                                body)));
}

/// @param port server port. @param token bearer. @param name tool. @param args arguments JSON.
/// @return the tools/call reply.
Reply call(unsigned short port, std::string_view token, std::string_view name, std::string_view args) {
  return post(port, token,
              R"({"jsonrpc":"2.0","id":9,"method":"tools/call","params":{"name":")" + std::string{name} +
                  R"(","arguments":)" + std::string{args} + "}}");
}

/// @param body a JSON-RPC response. @return its parsed value (null when not JSON).
Json parsed(const std::string& body) { return parse_json<Json>(body).value_or(Json{}); }

/// @param value a JSON value. @param key a key path. @return the member, or nullptr.
const Json* at(const Json& value, std::initializer_list<std::string_view> path) {
  const Json* node = &value;
  for (const auto key : path) {
    const auto* object = node->get_if<Json::object_t>();
    if (object == nullptr) {
      return nullptr;
    }
    const auto it = object->find(key);
    if (it == object->end()) {
      return nullptr;
    }
    node = &it->second;
  }
  return node;
}

/// @param reply a tools/call reply. @return the `id` of each MCP in structuredContent.mcps.
std::vector<std::string> mcp_ids(const Reply& reply) {
  std::vector<std::string> ids;
  const auto body = parsed(reply.body);
  if (const auto* mcps = at(body, {"result", "structuredContent", "mcps"}); mcps != nullptr && mcps->is_array()) {
    for (const auto& mcp : mcps->get_array()) {
      const auto* id = at(mcp, {"id"});
      ids.push_back(id != nullptr && id->is_string() ? id->get_string() : std::string{});
    }
  }
  return ids;
}

/// @param reply a tools/call reply. @return structuredContent.error, or empty.
std::string tool_error(const Reply& reply) {
  const auto body = parsed(reply.body);
  const auto* error = at(body, {"result", "structuredContent", "error"});
  return error != nullptr && error->is_string() ? error->get_string() : std::string{};
}

TEST_CASE("bearer matching is exact") {
  const KeyTokens key{{"k", "secret-token"}};
  CHECK(mcp::key_for_bearer("Bearer secret-token", key) == std::optional<std::string>{"k"});
  CHECK(mcp::key_for_bearer("bearer secret-token", key) == std::optional<std::string>{"k"});
  CHECK_FALSE(mcp::key_for_bearer("Bearer secret-token", {{"k", "other"}}).has_value());
  CHECK_FALSE(mcp::key_for_bearer("Bearer secret-tokens", key).has_value());
  CHECK_FALSE(mcp::key_for_bearer("BEARER secret-token", key).has_value());
  CHECK_FALSE(mcp::key_for_bearer("", key).has_value());
}

TEST_CASE("tools/list lists the gateway tools") {
  const auto tools = parse_json<std::vector<Json>>(mcp::tools_json());
  REQUIRE(tools.has_value());
  std::vector<std::string> names;
  for (const auto& tool : *tools) {
    const auto* name = at(tool, {"name"});
    names.push_back(name != nullptr && name->is_string() ? name->get_string() : std::string{});
  }
  CHECK(names == std::vector<std::string>{"execute_mcp_tool", "list_mcp_tools", "list_mcps", "sign_in_mcp"});
}

TEST_CASE("cursor_safe wraps array structured content") {
  const auto raw = parse_json<Json>(R"({"content":[],"structuredContent":[1,2]})");
  REQUIRE(raw.has_value());
  const auto safe = to_json(mcp::cursor_safe_tool_result(*raw));
  CHECK(safe.value_or("") == R"({"content":[],"structuredContent":{"result":[1,2]}})");
  const auto object = parse_json<Json>(R"({"structuredContent":{"ok":true}})");
  REQUIRE(object.has_value());
  CHECK(to_json(mcp::cursor_safe_tool_result(*object)).value_or("") == R"({"structuredContent":{"ok":true}})");
}

TEST_CASE("names are escaped as serde_json escapes them") {
  // serde_json: \" \\ \n \t, other controls as \u00xx; '/', DEL and UTF-8 stay raw. (glaze's hex
  // digits are uppercase: \u001F where serde writes \u001f; both are the same JSON string.)
  Harness h{AppConfig{{McpServer{"a", "q\"\\\n\t\x01\x7f\xc3\xa9/", true, StdioTransport{"/bin/true", {}, {}}}},
                      {ApiKey{std::string{kDefaultKeyId}, "Default", KeyMode::exclude, {}}}}};
  const auto listed = call(h.start(), kDefaultToken, "list_mcps", "{}");
  CHECK(listed.body.contains(R"("structuredContent":{"mcps":[{"enabled":true,"id":"a","name":"q\"\\\n\t\u0001)"
                             "\x7f\xc3\xa9/\""));
}

TEST_CASE("tools/list returns the gateway tools over HTTP") {
  Harness h{scoped_config()};
  const auto port = h.start();
  const auto init = post(port, kDefaultToken,
                         R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18",)"
                         R"("capabilities":{},"clientInfo":{"name":"sumeru-test","version":"0"}}})");
  CHECK(init.status == 200);
  CHECK(init.header("content-type") == "application/json");
  CHECK(post(port, kDefaultToken, R"({"jsonrpc":"2.0","method":"notifications/initialized"})").status == 202);
  const auto sse = parse_reply(exchange(port,
                                        "GET /mcp HTTP/1.1\r\nHost: 127.0.0.1:7341\r\nAuthorization: Bearer test-token\r\n"
                                        "Accept: text/event-stream\r\n\r\n",
                                        ": connected\n\n\r\n"));
  CHECK(sse.status == 200);
  const auto started = std::chrono::steady_clock::now();
  const auto list = post(port, kDefaultToken, R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})");
  CHECK(list.status == 200);
  CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds{2});
  CHECK(list.body == R"({"jsonrpc":"2.0","id":2,"result":{"tools":)" + std::string{mcp::tools_json()} + "}}");
  CHECK(post(port, kDefaultToken, R"({"jsonrpc":"2.0","id":3,"method":"ping"})").status == 200);
  const auto listed = call(port, kDefaultToken, "list_mcps", "{}");
  CHECK(listed.status == 200);
  const auto body = parsed(listed.body);
  const auto* is_error = at(body, {"result", "isError"});
  CHECK((is_error != nullptr && is_error->is_boolean() && !is_error->get<bool>()));
}

TEST_CASE("a scoped key filters and blocks MCPs") {
  Harness h{scoped_config()};
  const auto port = h.start();
  CHECK(mcp_ids(call(port, kDefaultToken, "list_mcps", "{}")) == std::vector<std::string>{"a", "b"});
  CHECK(mcp_ids(call(port, kScopedToken, "list_mcps", "{}")) == std::vector<std::string>{"a"});
  const std::string blocked = R"({"mcp_id":"b","tool_name":"x"})";
  CHECK(tool_error(call(port, kScopedToken, "list_mcp_tools", blocked)) == "unknown mcp_id");
  CHECK(tool_error(call(port, kScopedToken, "execute_mcp_tool", blocked)) == "unknown mcp_id");
  CHECK(tool_error(call(port, kScopedToken, "sign_in_mcp", R"({"mcp_id":"b"})")) == "unknown mcp_id");
  CHECK(call(port, "wrong-token", "list_mcps", "{}").status == 401);
  // In scope, the pool answers; its errors come back as a structured tool error.
  CHECK_FALSE(tool_error(call(port, kScopedToken, "list_mcp_tools", R"({"mcp_id":"a"})")).empty());
  CHECK_FALSE(tool_error(call(port, kScopedToken, "execute_mcp_tool", R"({"mcp_id":"a","tool_name":"x"})")).empty());
}

TEST_CASE("the stdio key scopes without HTTP") {
  asio::io_context ctx;
  const App app{ctx, temp_dir(), SecretBackend::memory, scoped_config()};
  CHECK(mcp::scoped(app, "scoped", "a").has_value());
  CHECK_FALSE(mcp::scoped(app, "scoped", "b").has_value());
  CHECK(mcp::scoped(app, kDefaultKeyId, "b").has_value());
  CHECK_FALSE(mcp::scoped(app, "", "a").has_value());
  CHECK_FALSE(mcp::scoped(app, "scoped", "zzz").has_value());
}

/// @param recorded a Rust reply. @return it with today's version and the tools added since.
std::string as_now(std::string recorded) {
  constexpr std::string_view kLastTool = R"("inputSchema":{"properties":{},"type":"object"}}])";
  const auto tools = mcp::tools_json();
  const auto added = tools.substr(tools.find(kLastTool.substr(0, kLastTool.size() - 1)));
  return replace_all(replace_all(std::move(recorded), kLastTool, added), kGoldenVersion,
                     R"("serverInfo":{"name":"sumeru","version":")" + std::string{kVersion} + "\"}");
}

/// @param port gateway port. @param c a recorded case. @return nothing; checks the C++ reply matches.
void replay(unsigned short port, const golden::HttpCase& c) {
  std::vector<std::pair<std::string, std::string>> headers;
  for (const auto& header : c.request.headers) {
    REQUIRE(header.size() == 2);
    headers.emplace_back(header[0], replace_all(replace_all(header[1], "${DEFAULT}", kDefaultToken), "${SCOPED}", kScopedToken));
  }
  const bool sse = c.request.method == "GET" && c.response.status == 200;
  const auto reply = parse_reply(exchange(port, raw_request(c.request.method, c.request.path, headers, c.request.body),
                                          sse ? ": connected\n\n\r\n" : ""));
  CAPTURE(c.name);
  CHECK(reply.status == c.response.status);
  const auto expected = as_now(c.response.body);
  std::vector<std::pair<std::string, std::string>> want(c.response.headers.size());
  std::ranges::transform(c.response.headers, want.begin(), [&](const std::vector<std::string>& header) {
    const bool sized = header.at(0) == "content-length" && header.at(1) == std::to_string(c.response.body.size());
    return std::pair{header.at(0), sized ? std::to_string(expected.size()) : header.at(0) == "date" ? "<volatile>" : header.at(1)};
  });
  auto got = reply.headers;
  std::ranges::for_each(got, [](auto& header) { header.second = header.first == "date" ? "<volatile>" : header.second; });
  std::ranges::sort(want);
  std::ranges::sort(got);
  CHECK(got == want);
  auto lower = [](std::string text) {
    std::ranges::transform(text, text.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return text;
  };
  CHECK((sse ? lower(reply.body) : reply.body) == (sse ? lower(expected) : expected));
}

TEST_CASE("HTTP exchanges match the Rust gateway (golden)") {
  const auto cases = parse_json<std::vector<golden::HttpCase>>(read_file(golden_dir() / "http.json"));
  REQUIRE(cases.has_value());
  auto config = load_config(golden_dir());
  REQUIRE(config.has_value());
  // MCP `a` was recorded against capture/upstream.py (see the README).
  REQUIRE((!config->servers.empty() && config->servers.front().id == "a"));
  config->servers.front().transport = StdioTransport{"python3", {"-I", (golden_dir() / "capture" / "upstream.py").string()}, {}};
  Harness h{*config};
  const auto port = h.start();
  std::size_t replayed = 0;
  for (const auto& c : *cases) {
    if (c.name == "list_mcp_tools_unreachable") {  // reqwest/rmcp error text: checked below by kind only
      CHECK(tool_error(call(port, kDefaultToken, "list_mcp_tools", R"({"mcp_id":"b"})")).starts_with("Send message error"));
      continue;
    }
    replay(port, c);
    ++replayed;
  }
  CHECK(replayed == cases->size() - 1);
  // Not recorded: integers beyond a double's 53 bits stay exact (serde_json kept them too).
  const auto big = call(port, kDefaultToken, "execute_mcp_tool",
                        R"({"mcp_id":"a","tool_name":"echo","arguments":{"id":1234567890123456789,"u":18446744073709551615}})");
  CHECK(big.body.contains(R"({\"id\": 1234567890123456789, \"u\": 18446744073709551615})"));
}

/// @param fd readable fd. @param want lines expected. @return the lines read (waits up to 2 s for
/// `want`, then 150 ms more for any extra).
std::vector<std::string> read_lines(int fd, std::size_t want) {
  std::vector<std::string> lines;
  std::string partial;
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
  while (std::chrono::steady_clock::now() < deadline) {
    if (lines.size() >= want) {
      deadline = std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds{150});
    }
    pollfd ready{fd, POLLIN, 0};
    if (::poll(&ready, 1, 20) <= 0) {
      continue;
    }
    std::array<char, 4096> chunk{};
    const auto size = ::read(fd, chunk.data(), chunk.size());
    if (size <= 0) {
      break;
    }
    partial.append(chunk.data(), static_cast<std::size_t>(size));
    for (auto end = partial.find('\n'); end != std::string::npos; end = partial.find('\n')) {
      lines.push_back(partial.substr(0, end));
      partial.erase(0, end + 1);
    }
  }
  return lines;
}

/// @param h harness. @param c a recorded session. @return nothing; checks the C++ session matches.
void replay_stdio(Harness& h, const golden::StdioCase& c) {
  CAPTURE(c.name);
  std::array<int, 2> to_server{};
  std::array<int, 2> from_server{};
  REQUIRE(::pipe(to_server.data()) == 0);
  REQUIRE(::pipe(from_server.data()) == 0);
  const ApiKey* key = h.app.config.find_key(c.args.size() == 2 ? c.args[1] : std::string{kDefaultKeyId});
  REQUIRE(key != nullptr);
  std::promise<Status> done;
  auto result = done.get_future();
  asio::co_spawn(h.ctx, serve_stdio_fds(h.app, key->id, to_server[0], from_server[1]),
                 [&done](const std::exception_ptr&, Status status) { done.set_value(std::move(status)); });
  for (const auto& step : c.steps) {
    if (!step.recv) {
      break;  // the Rust server had exited after the previous step: this write failed
    }
    const std::string line = step.send + "\n";
    CHECK(::write(to_server[1], line.data(), line.size()) == static_cast<ssize_t>(line.size()));
    auto want = *step.recv;
    for (auto& text : want) {
      text = as_now(std::move(text));
    }
    CHECK(read_lines(from_server[0], want.size()) == want);
  }
  ::close(to_server[1]);
  CHECK(result.wait_for(std::chrono::seconds{5}) == std::future_status::ready);
  CHECK(result.get().has_value() == (c.exit == 0));
  ::close(from_server[0]);
}

TEST_CASE("stdio sessions match the Rust gateway (golden)") {
  const auto cases = parse_json<std::vector<golden::StdioCase>>(read_file(golden_dir() / "stdio.json"));
  REQUIRE(cases.has_value());
  const auto config = load_config(golden_dir());
  REQUIRE(config.has_value());
  Harness h{*config};
  for (const auto& c : *cases) {
    if (c.name != "unknown_key") {  // `--key` lookup happens in main.cpp before serve_stdio
      replay_stdio(h, c);
    }
  }
}

TEST_CASE("stop ends SSE streams within 3 s, clears the gateway, and restarts") {
  Harness h{scoped_config()};
  const auto port = h.start();
  CHECK(h.app.gateway.running);
  auto stream = std::async(std::launch::async, [port] {
    return exchange(port, "GET /mcp HTTP/1.1\r\nHost: localhost\r\nAuthorization: Bearer test-token\r\n\r\n");
  });
  std::this_thread::sleep_for(std::chrono::milliseconds{200});
  const auto started = std::chrono::steady_clock::now();
  CHECK(h.run(stop_gateway(h.app)).has_value());
  CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds{3});
  CHECK_FALSE(h.app.gateway.running);
  CHECK(stream.wait_for(std::chrono::seconds{2}) == std::future_status::ready);
  CHECK(stream.get().contains(": connected\n\n"));
  CHECK(exchange(port, "GET /mcp HTTP/1.1\r\n\r\n").empty());
  const auto again = h.start();
  CHECK(post(again, kDefaultToken, R"({"jsonrpc":"2.0","id":1,"method":"ping"})").status == 200);
}

TEST_CASE("a taken port fails with the Rust error text") {
  Harness h{scoped_config()};
  asio::io_context io;
  tcp::acceptor taken{io};
  boost::system::error_code error;
  const tcp::endpoint any{asio::ip::address_v4::loopback(), 0};
  const bool failed = taken.open(any.protocol(), error) || taken.bind(any, error) || taken.listen(1, error);
  REQUIRE_FALSE(failed);
  const auto port = taken.local_endpoint(error).port();
  const auto started = h.run(start_gateway_at(h.app, {asio::ip::address_v4::loopback(), port}));
  REQUIRE_FALSE(started.has_value());
  CHECK(started.error() == "127.0.0.1:" + std::to_string(port) + " already in use (quit the other sumeru, then Resume)");
  CHECK_FALSE(h.app.gateway.running);
}

TEST_CASE("keep-alive connections answer pipelined requests in order") {
  Harness h{scoped_config()};
  const std::string ping = R"({"jsonrpc":"2.0","id":1,"method":"ping"})";
  const std::string first = "POST /mcp HTTP/1.1\r\nHost: localhost\r\nAuthorization: Bearer test-token\r\n"
                            "Accept: application/json, text/event-stream\r\nContent-Type: application/json\r\n"
                            "Content-Length: " + std::to_string(ping.size()) + "\r\n\r\n" + ping;
  const auto second = raw_request("POST", "/mcp", {{"Host", "localhost"}, {"Authorization", "Bearer test-token"}}, ping);
  const auto raw = exchange(h.start(), first + second);
  const auto split = raw.find("HTTP/1.1", 1);
  REQUIRE(split != std::string::npos);
  const auto one = parse_reply(raw.substr(0, split));
  CHECK(one.status == 200);
  CHECK(one.header("connection").empty());
  CHECK(one.body == R"({"jsonrpc":"2.0","id":1,"result":{}})");
  CHECK(parse_reply(raw.substr(split)).status == 406);  // no Accept on the second
}

TEST_CASE("request limits: oversized bodies and headers are refused") {
  Harness h{scoped_config()};
  const auto port = h.start();
  const auto big = parse_reply(exchange(port, "POST /mcp HTTP/1.1\r\nHost: localhost\r\nAuthorization: Bearer test-token\r\n"
                                              "Content-Length: 99999999\r\n\r\n"));
  CHECK(big.status == 413);
  const auto huge_header = parse_reply(exchange(port, "POST /mcp HTTP/1.1\r\nX: " + std::string(40000, 'a') + "\r\n\r\n"));
  CHECK(huge_header.status == 431);
  CHECK(parse_reply(exchange(port, "NONSENSE\r\n\r\n")).status == 400);
}

}  // namespace
}  // namespace sumeru
