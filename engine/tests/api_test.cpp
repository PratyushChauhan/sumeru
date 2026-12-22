// Port of the tests in src-tauri/src/api.rs, a replay of the Rust engine's replies
// (tests/golden/api/engine.json, see its README), the stdio loop and the engine.sock server.
#include "api_fixture.hpp"
#include "secrets_peer.hpp"

#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <csignal>
#include <tuple>
#include <vector>

namespace sumeru::golden_api {

struct EngineStep {
  std::string send;
  std::optional<std::string> recv;
  bool lenient = false;
};

}  // namespace sumeru::golden_api

namespace sumeru {
namespace {

using test::Engine;

/// @param reply a reply line. @return it parsed (null when it isn't JSON).
Value parsed(const std::string& reply) { return parse_json<Value>(reply).value_or(Value(nullptr)); }

TEST_CASE("dispatch lists and rejects unknown") {
  Engine e;
  CHECK(e.run(dispatch(*e.app, "list_servers", "", nullptr)) == Result<std::string>{"[]"});
  CHECK(e.run(dispatch(*e.app, "nope", "null", nullptr)).error_or("") == R"(unknown method "nope")");
  CHECK(e.run(dispatch(*e.app, "remove_server", "{}", nullptr)).error_or("").starts_with("invalid params"));
  CHECK(e.run(dispatch(*e.app, "remove_key", R"({"id":"default"})", nullptr)).error_or("").contains("cannot be deleted"));
}

TEST_CASE("status says when the keychain is waiting for the user") {
  Engine e;
  CHECK_FALSE(e.run(dispatch(*e.app, "get_status", "", nullptr)).value_or("").contains("notice"));
  SecretsTestPeer::since(e.app->secrets) = 1;  // a keychain call began long ago
  CHECK(e.run(dispatch(*e.app, "get_status", "", nullptr)).value_or("").contains(kKeychainPrompt));
}

TEST_CASE("the sign-in address for other devices is checked, saved and cleared") {
  Engine e;
  const auto set = [&e](const std::string& url) { return e.run(dispatch(*e.app, "set_callback_url", R"({"url":")" + url + "\"}", nullptr)); };
  for (const auto* bad : {"http://mac.ts.net", "mac.ts.net", "https://u:p@mac.ts.net", "https://mac.ts.net/x", "https://mac.ts.net?x=1"}) {
    CHECK_MESSAGE(set(bad).error_or("").starts_with("the sign-in address must"), bad);
  }
  CHECK(set("https://mac.ts.net:7342/") == Result<std::string>{R"("https://mac.ts.net:7342/oauth/callback")"});
  CHECK(e.run(dispatch(*e.app, "get_status", "", nullptr)).value_or("").contains(R"("callback_url":"https://mac.ts.net:7342/oauth/callback")"));
  CHECK(load_config(e.dir).value_or(AppConfig{}).callback_url == "https://mac.ts.net:7342/oauth/callback");
  CHECK(set("") == Result<std::string>{"null"});
  CHECK(!test::read_file(e.dir / "servers.json").contains("callback_url"));
}

TEST_CASE("engine lines echo ids") {
  Engine e;
  const auto ok = parsed(e.ask(R"({"id":7,"method":"list_keys"})"));
  CHECK(write_value(field(ok, "id")) == "7");
  CHECK(string_of(field(list(field(ok, "result"))[0], "id")) == kDefaultKeyId);
  const auto err = parsed(e.ask(R"({"id":"x","method":"nope"})"));
  CHECK(string_of(field(err, "id")) == "x");
  CHECK(string_of(field(err, "error")).contains("unknown method"));
  const auto bad = parsed(e.ask("not json"));
  CHECK((field(bad, "id").is_null() && field(bad, "error").is_string()));
}

TEST_CASE("serde-compatible messages and sorted replies") {
  Engine e;
  CHECK(e.ask(R"({"id":{"b":1,"a":[2]},"method":"list_servers"})") == R"({"id":{"a":[2],"b":1},"result":[]})");
  CHECK(e.ask(R"({"id":18446744073709551615,"method":"nope"})") == R"({"error":"unknown method \"nope\"","id":18446744073709551615})");
  CHECK(e.ask(R"({"id":1,"method":"remove_server"})") == R"({"error":"invalid params: invalid type: null, expected struct IdParam","id":1})");
  CHECK(e.ask(R"({"id":1,"method":"open_url","params":{"url":"ftp://x"}})") == R"({"error":"only http(s), cursor, and vscode URLs can be opened","id":1})");
  CHECK(debug_quote("a\"b\\\n\x01") == R"("a\"b\\\n\u{1}")");
  CHECK(e.run(dispatch(*e.app, "mcp_stdio_command", "", nullptr)).value_or("").contains("/"));
}

TEST_CASE("engine replies match the Rust engine (golden)") {
  const auto steps = parse_json<std::vector<golden_api::EngineStep>>(test::read_file(test::golden_dir() / "engine.json"));
  REQUIRE(steps.has_value());
  Engine e;
  REQUIRE(e.run(e.app->reload_tokens()).has_value());  // as autostart_gateway does
  test::Bindings bound;
  for (const auto& step : steps.value_or(std::vector<golden_api::EngineStep>{})) {
    const auto reply = e.ask(test::fill(step.send, bound));
    const auto expected = step.recv.value_or("");
    if (step.lenient) {  // the error's prefix ("invalid request: ") and the id only
      const auto want = parsed(expected);
      const auto got = parsed(reply);
      const auto prefix = string_of(field(want, "error")).substr(0, string_of(field(want, "error")).find(": ") + 2);
      CHECK_MESSAGE(string_of(field(got, "error")).starts_with(prefix), step.send, " -> ", reply);
      CHECK_MESSAGE(write_value(field(got, "id")) == write_value(field(want, "id")), step.send);
    } else {
      CHECK_MESSAGE(test::matches(expected, reply, bound), step.send, "\n  want ", expected, "\n  got  ", reply);
    }
  }
}

TEST_CASE("own_store waits for the store lock, then reloads the config and serves engine.sock") {
  Engine e;
  auto lock = lock_store(e.dir, std::chrono::milliseconds{0});
  REQUIRE(lock.has_value());
  std::optional<FileLock> cli;  // a CLI editing the store directly
  cli.emplace(std::move(*lock));
  CHECK_FALSE(e.run(own_store(*e.app, std::chrono::milliseconds{200})));
  CHECK_FALSE(std::filesystem::exists(e.dir / kSocketName));
  AppConfig edited = e.app->config;
  edited.servers.push_back(McpServer{"x", "X", true, StdioTransport{"/bin/true", {}, {}}});
  REQUIRE(save_config(e.dir, edited).has_value());
  cli.reset();
  CHECK(e.run(own_store(*e.app, std::chrono::seconds{5})));
  CHECK(e.run(dispatch(*e.app, "list_servers", "", nullptr)).value_or("").contains(R"("id":"x")"));
  for (int i = 0; i < 500 && !std::filesystem::is_socket(e.dir / kSocketName); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
  }
  CHECK(std::filesystem::is_socket(e.dir / kSocketName));
  CHECK_FALSE(lock_store(e.dir, std::chrono::milliseconds{0}).has_value());
}

/// @param fd readable fd. @param lines how many lines to read. @return them (stops early at EOF or after 10 s).
std::vector<std::string> read_lines(int fd, std::size_t lines) {
  std::string data;
  std::array<char, 4096> chunk{};
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
  while (static_cast<std::size_t>(std::ranges::count(data, '\n')) < lines && std::chrono::steady_clock::now() < deadline) {
    const auto n = ::read(fd, chunk.data(), chunk.size());
    if (n <= 0) {
      break;
    }
    data.append(chunk.data(), static_cast<std::size_t>(n));
  }
  std::vector<std::string> out;
  for (std::size_t start = 0; start < data.size();) {
    const auto end = data.find('\n', start);
    out.push_back(data.substr(start, end - start));
    start = end == std::string::npos ? data.size() : end + 1;
  }
  return out;
}

TEST_CASE("stdio loop answers every line, skips blanks, refuses huge lines, ends at EOF") {
  std::ignore = std::signal(SIGPIPE, SIG_IGN);  // as main.cpp
  Engine e;
  std::array<int, 2> to_engine{};
  std::array<int, 2> from_engine{};
  REQUIRE(::pipe(to_engine.data()) == 0);
  REQUIRE(::pipe(from_engine.data()) == 0);
  std::promise<void> ended;
  asio::co_spawn(e.ctx, serve_engine_fds(*e.app, to_engine[0], from_engine[1]), [&ended](const std::exception_ptr&) { ended.set_value(); });
  std::string input = "{\"id\":1,\"method\":\"list_servers\"}\n\n   \r\n{\"id\":2,\"method\":\"nope\"}\r\n";
  input += std::string(kMaxLine + 10, ' ') + "\n" + R"({"id":3,"method":"list_servers"})";  // last line: no newline
  std::thread writer{[&] {
    std::string_view rest{input};
    while (!rest.empty()) {  // bounded: each pass writes ≥1 byte or stops
      const auto n = ::write(to_engine[1], rest.data(), rest.size());
      if (n <= 0) {
        break;
      }
      rest.remove_prefix(static_cast<std::size_t>(n));
    }
    ::close(to_engine[1]);
  }};
  auto lines = read_lines(from_engine[0], 4);
  writer.join();
  ended.get_future().wait();
  ::close(from_engine[0]);
  std::ranges::sort(lines);  // replies are written as requests finish
  CHECK(lines == std::vector<std::string>{R"({"error":"invalid request: line longer than 16 MiB","id":null})",
                                          R"({"error":"unknown method \"nope\"","id":2})", R"({"id":1,"result":[]})",
                                          R"({"id":3,"result":[]})"});
}

/// @param path socket path. @return a connected fd (-1 on failure).
int connect_to(const std::filesystem::path& path) {
  const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  const asio::local::stream_protocol::endpoint endpoint{path.string()};
  if (fd >= 0 && ::connect(fd, endpoint.data(), static_cast<socklen_t>(endpoint.size())) != 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

TEST_CASE("engine.sock replaces a stale socket, is private, and answers request lines") {
  std::ignore = std::signal(SIGPIPE, SIG_IGN);
  const auto dir = test::temp_dir();
  { std::ofstream stale{dir / kSocketName}; }  // a stale file where the socket goes
  Engine e{dir};
  REQUIRE(e.serve_socket(FileLock{-1}));
  struct stat info{};
  REQUIRE(::stat((dir / kSocketName).c_str(), &info) == 0);
  CHECK(S_ISSOCK(info.st_mode));
  CHECK((info.st_mode & 0777U) == 0600U);
  REQUIRE(::stat(dir.c_str(), &info) == 0);
  CHECK((info.st_mode & 0777U) == 0700U);
  const int fd = connect_to(dir / kSocketName);
  REQUIRE(fd >= 0);
  const std::string requests = "{\"id\":1,\"method\":\"list_servers\"}\n{\"id\":2,\"method\":\"nope\"}\n";
  CHECK(::write(fd, requests.data(), requests.size()) == static_cast<ssize_t>(requests.size()));
  CHECK(read_lines(fd, 2) == std::vector<std::string>{R"({"id":1,"result":[]})", R"({"error":"unknown method \"nope\"","id":2})"});
  ::close(fd);
}

}  // namespace
}  // namespace sumeru
