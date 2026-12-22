// Port of the tests in src-tauri/src/cli.rs, and a replay of the Rust CLI's output
// (tests/golden/api/cli.json, see its README) against the C++ `sumeru` binary.
#include "api_fixture.hpp"
#include "cli/internal.hpp"
#include "config/lock.hpp"
#include "net_fixture.hpp"
#include "oauth/oauth.hpp"

#include <boost/process/v2/process.hpp>
#include <boost/process/v2/environment.hpp>
#include <boost/process/v2/stdio.hpp>
#include <fcntl.h>
#include <unistd.h>

#include <csignal>
#include <cstdlib>
#include <format>
#include <tuple>
#include <optional>
#include <vector>

namespace sumeru::golden_api {

struct CliRun {
  std::vector<std::string> args;
  std::optional<std::string> input;
  int exit = 0;
  std::string out;
  std::string err;
};
struct CliSessions {
  std::vector<CliRun> socket;
  std::vector<CliRun> direct;
};

}  // namespace sumeru::golden_api

template <>
struct glz::meta<sumeru::golden_api::CliRun> {
  using T = sumeru::golden_api::CliRun;
  static constexpr auto value =
      glz::object("args", &T::args, "stdin", &T::input, "exit", &T::exit, "stdout", &T::out, "stderr", &T::err);
};

namespace sumeru {
namespace {

using cli::Args;
using cli::Output;

/// @param words space-separated args. @return them as a vector.
std::vector<std::string> words(std::string_view text) {
  std::vector<std::string> out;
  for (std::size_t start = 0; start <= text.size();) {  // one word per turn
    const auto end = std::min(text.find(' ', start), text.size());
    out.emplace_back(text.substr(start, end - start));
    start = end + 1;
  }
  return out;
}

/// @param dir config dir. @param command words. @return the command's JSON result or error.
Result<Value> sumeru(const std::filesystem::path& dir, std::string_view command) {
  const auto args = words(command);
  return cli::run_in(dir, args).transform([](const Output& out) { return out.first; });
}

/// @param command words. @return the parsed args (empty on error).
Args args(std::string_view command) { return Args::parse(words(command)).value_or(Args{}); }

TEST_CASE("reports exit codes and json errors") {
  const Result<Output> ok = Output{Value{{"id", "x"}}, "added x"};
  CHECK(cli::report(ok, false) == std::pair<int, std::string>{0, "added x"});
  CHECK(cli::report(ok, true) == std::pair<int, std::string>{0, R"({"id":"x"})"});
  CHECK(cli::report(fail("no key"), false) == std::pair<int, std::string>{1, "sumeru: no key"});
  CHECK(cli::report(fail("no key"), true) == std::pair<int, std::string>{1, R"({"error":"no key"})"});
}

TEST_CASE("parses options, flags and rejects unknown") {
  const auto a = Args::parse(words("servers add --name=A --url u --header X=1 --header Y=2 --json"));
  REQUIRE(a.has_value());
  CHECK(a->pos == std::vector<std::string>{"servers", "add"});
  CHECK((a->opt("name") == "A" && a->opt("url") == "u"));
  CHECK(a->all("header") == std::vector<std::string>{"X=1", "Y=2"});
  CHECK((a->flag("json") && !a->flag("disabled")));
  CHECK(Args::parse(words("servers add --name")).error_or("").contains("needs a value"));
  CHECK(Args::parse(words("keys list --nope")).error_or("").contains("unknown option"));
  auto novalue = args("servers add --header novalue");
  CHECK_FALSE(cli::pairs(novalue, "header").has_value());
  const auto dir = test::temp_dir();
  CHECK(sumeru(dir, "keys frob").error_or("").starts_with("usage"));
  CHECK_MESSAGE(!std::filesystem::exists(dir / "engine.lock"), "usage errors must not open the store");
}

TEST_CASE("server verbs make one atomic call and bad adds fail") {
  const Value server{{"enabled", false}, {"id", "g"}, {"name", "G"},
                     {"transport", Value{{"has_bearer", false}, {"kind", "http"}, {"url", "https://g.example/mcp"}}}};
  for (const auto& [command, method, said] : {std::tuple{"servers login g --no-browser", "start_mcp_oauth", "signed in to G"},
                                               std::tuple{"servers disable G", "set_server_enabled", "disabled G"}}) {
    std::vector<std::string> calls;
    auto record = [&](std::string_view m, const Value&) -> Result<Value> {
      calls.emplace_back(m);
      return Value(Value::array_t{server});
    };
    auto a = args(command);
    const auto out = cli::exec(a, record);
    REQUIRE(out.has_value());
    CHECK(string_of(field(out->first, "id")) == "g");
    CHECK(out->second == said);
    CHECK_MESSAGE((calls == std::vector<std::string>{"list_servers", method}), "one atomic call, no stale re-save");
  }
  auto unused = [](std::string_view, const Value&) -> Result<Value> {
    FAIL("no call expected");
    return fail("unused");
  };
  for (const auto* bad : {"servers add --name A --url https://a.example --env K=1", "servers add --name A --command /bin/x --header K=1",
                          "servers add --name A --url u --header K="}) {
    auto a = args(bad);
    CHECK_MESSAGE(!cli::exec(a, unused).has_value(), bad);
  }
  CHECK(Args::parse(words("servers add --name --json")).error_or("").contains("needs a value"));
  CHECK(args("servers add --arg --root").all("arg") == std::vector<std::string>{"--root"});
}

/// @param dir config dir. @return the new Granola server's id; a duplicate name is rejected.
std::string add_granola(const std::filesystem::path& dir) {
  const auto added = sumeru(dir, "servers add --name Granola --url https://mcp.granola.ai/mcp --header X-Team=t1 --json");
  REQUIRE(added.has_value());
  const auto file = test::read_file(dir / "servers.json");
  CHECK_MESSAGE((file.contains("X-Team") && !file.contains("t1")), "secret values stay off disk");
  CHECK_FALSE(sumeru(dir, "servers add --name granola --url https://x.example/mcp").has_value());
  return string_of(field(added.value_or(Value(nullptr)), "id"));
}

/// @param dir config dir (engine socket or direct store). @return after asserting the agent flow: add
/// a server, add a key, grant it, list the key's servers, read the token, disable, revoke, remove.
void agent_flow(const std::filesystem::path& dir) {
  const auto id = add_granola(dir);
  CHECK(sumeru(dir, "keys add doppl").has_value());
  auto servers_of = [&](std::string_view command) {
    return write_value(field(list(sumeru(dir, command).value_or(Value(nullptr)))[0], "servers"));
  };
  CHECK(servers_of("keys list doppl") == "[]");
  CHECK(write_value(field(sumeru(dir, "keys grant DOPPL granola").value_or(Value(nullptr)), "servers")) ==
        R"([{"id":")" + id + R"(","name":"Granola"}])");
  const auto listed = sumeru(dir, "keys list doppl").value_or(Value(nullptr));
  CHECK(string_of(field(list(field(list(listed)[0], "servers"))[0], "name")) == "Granola");
  CHECK_MESSAGE(!list(listed)[0].contains("token"), "keys list never shows tokens");
  CHECK(string_of(field(sumeru(dir, "keys token doppl").value_or(Value(nullptr)), "token")).size() == 64);
  CHECK(sumeru(dir, "keys manage doppl on").has_value());
  CHECK(write_value(field(list(sumeru(dir, "keys list doppl").value_or(Value(nullptr)))[0], "manage")) == "true");
  CHECK(sumeru(dir, "keys manage doppl off").has_value());
  CHECK_FALSE(list(sumeru(dir, "keys list doppl").value_or(Value(nullptr)))[0].contains("manage"));
  CHECK_FALSE(sumeru(dir, "keys manage doppl yes").has_value());
  CHECK(sumeru(dir, "servers disable Granola").has_value());
  CHECK(write_value(field(list(sumeru(dir, "servers list").value_or(Value(nullptr)))[0], "enabled")) == "false");
  CHECK(sumeru(dir, "servers enable Granola").has_value());
  CHECK(sumeru(dir, "keys revoke doppl Granola").has_value());
  CHECK(servers_of("keys list doppl") == "[]");
  CHECK(sumeru(dir, "keys grant doppl Granola").has_value());
  CHECK(sumeru(dir, "servers remove granola").has_value());
  CHECK(write_value(sumeru(dir, "servers list").value_or(Value(nullptr))) == "[]");
  CHECK(servers_of("keys list doppl") == "[]");
  CHECK(sumeru(dir, "keys token nobody").error_or("").contains("no key named"));
  CHECK(sumeru(dir, "servers login nothing").error_or("").contains("no server named"));
  const auto address = [&](std::string_view command) { return string_of(field(sumeru(dir, command).value_or(Value(nullptr)), "callback_url")); };
  CHECK(address("servers callback https://mac.example.ts.net:7342") == "https://mac.example.ts.net:7342/oauth/callback");
  CHECK(address("servers callback") == "https://mac.example.ts.net:7342/oauth/callback");
  CHECK(address("servers callback off").empty());
}

/// An engine that owns the store and serves engine.sock, as `sumeru engine` does.
struct SocketEngine : test::Engine {
  SocketEngine() {
    auto lock = lock_store(dir, std::chrono::milliseconds{0});
    REQUIRE(lock.has_value());
    REQUIRE(run(app->reload_tokens()).has_value());
    REQUIRE(serve_socket(std::move(*lock)));
  }
};

TEST_CASE("manages servers and keys through the engine socket") {
  SocketEngine engine;
  // The engine owns the lock, so every call below must have gone through its socket.
  CHECK_FALSE(lock_store(engine.dir, std::chrono::milliseconds{0}).has_value());
  agent_flow(engine.dir);
  const auto keys = engine.run(dispatch(*engine.app, "list_keys", "", nullptr)).value_or("");
  CHECK_MESSAGE(keys.contains(R"("name":"doppl")"), "engine memory is current");
}

TEST_CASE("parallel CLI edits are all kept") {
  SocketEngine engine;
  auto each = [&](auto command) {
    std::vector<std::thread> threads;
    for (int i = 0; i < 20; ++i) {
      threads.emplace_back([&, i] { CHECK(sumeru(engine.dir, command(i)).has_value()); });
    }
    for (auto& t : threads) {
      t.join();
    }
  };
  each([](int i) { return std::format("servers add --name s{} --url https://s{}.example/mcp", i, i); });
  CHECK(sumeru(engine.dir, "keys add k").has_value());
  each([](int i) { return std::format("keys grant k s{}", i); });
  CHECK(list(sumeru(engine.dir, "servers list").value_or(Value(nullptr))).size() == 20);
  CHECK(list(field(list(sumeru(engine.dir, "keys list k").value_or(Value(nullptr)))[0], "servers")).size() == 20);
}

TEST_CASE("edits the store directly when no engine runs") {
  REQUIRE(::setenv("SUMERU_SECRETS", "memory", 1) == 0);
  const auto dir = test::temp_dir();
  agent_flow(dir);
  CHECK_MESSAGE(lock_store(dir, std::chrono::milliseconds{0}).has_value(), "lock released after use");
}

/// The fake OAuth provider: metadata, Dynamic Client Registration and tokens (`at` / `rt`).
/// @param acceptor its listener (kept alive here). @param base its URL. @return after 32 connections.
// cppcheck-suppress passedByValue -- a coroutine: its copy must outlive the caller's argument
Task<void> fake_provider(std::shared_ptr<test::tcp::acceptor> acceptor, std::string base) {
  co_await test::serve(*acceptor, [base](test::tcp::socket& socket, const test::Request& request) -> Task<void> {
    const std::string target{request.target()};
    std::string body = R"({"error":"not_found"})";
    if (target == "/.well-known/oauth-protected-resource/mcp") {
      body = R"({"authorization_servers":[")" + base + R"("]})";
    } else if (target == "/.well-known/oauth-authorization-server") {
      body = R"({"authorization_endpoint":")" + base + R"(/authorize","token_endpoint":")" + base +
             R"(/token","registration_endpoint":")" + base + R"(/register","code_challenge_methods_supported":["S256"]})";
    } else if (target == "/register") {
      body = R"({"client_id":"cid"})";
    } else if (target == "/token") {
      body = R"({"access_token":"at","refresh_token":"rt"})";
    }
    co_await test::respond(socket, body.contains("not_found") ? 404 : 200, body, "application/json");
  }, 32);
}

/// @param path socket path. @param line one request line. @return a connected CLI socket that sent it.
std::unique_ptr<asio::local::stream_protocol::socket> start_request(asio::io_context& io, const std::filesystem::path& path,
                                                                     const std::string& line) {
  auto socket = std::make_unique<asio::local::stream_protocol::socket>(io);
  boost::system::error_code ec;
  std::ignore = socket->connect({path.string()}, ec);
  asio::write(*socket, asio::buffer(line + "\n"), ec);
  return socket;
}

/// @param socket a CLI socket. @param buffer bytes read past earlier lines. @return its next line as JSON.
Value next_line(asio::local::stream_protocol::socket& socket, std::string& buffer) {
  boost::system::error_code ec;
  const auto length = asio::read_until(socket, asio::dynamic_buffer(buffer), '\n', ec);
  auto line = parse_json<Value>(buffer.substr(0, length)).value_or(Value(nullptr));
  buffer.erase(0, length);
  return line;
}

// Listens on 127.0.0.1:7342 (the OAuth callback), as a sign-in in the app does.
TEST_CASE("login streams the sign-in URL then stores tokens") {
  std::ignore = std::signal(SIGPIPE, SIG_IGN);
  SocketEngine engine;
  auto acceptor = std::make_shared<test::tcp::acceptor>(test::listen(engine.ctx));
  const auto base = test::url(*acceptor, "");
  asio::co_spawn(engine.ctx, fake_provider(acceptor, base), asio::detached);
  const auto added = sumeru(engine.dir, "servers add --name Fake --url " + base + "/mcp");
  const auto id = string_of(field(added.value_or(Value(nullptr)), "id"));
  const auto line = write_value(Value{{"id", 1}, {"method", "start_mcp_oauth"},
                                      {"params", Value{{"id", id}, {"noBrowser", true}, {"url", base + "/mcp"}}}});
  asio::io_context io;
  std::string buffer;
  {
    auto dropped = start_request(io, engine.dir / kSocketName, line);
    std::ignore = next_line(*dropped, buffer);  // Ctrl-C mid sign-in: the engine drops it, so a retry is not stuck
  }
  buffer.clear();
  auto conn = start_request(io, engine.dir / kSocketName, line);
  const auto url = string_of(field(next_line(*conn, buffer), "sign_in_url"));
  CHECK_MESSAGE(url.starts_with(base + "/authorize?"), url);
  const auto state_at = url.find("state=") + 6;
  const auto state = url.substr(state_at, url.find('&', state_at) - state_at);
  test::tcp::socket callback{io};
  boost::system::error_code ec;
  std::ignore = callback.connect({asio::ip::make_address_v4("127.0.0.1"), 7342}, ec);
  asio::write(callback, asio::buffer("GET /oauth/callback?code=c&state=" + state + " HTTP/1.1\r\nHost: 127.0.0.1:7342\r\nConnection: close\r\n\r\n"), ec);
  CHECK(write_value(next_line(*conn, buffer)) == R"({"id":1,"result":null})");
  CHECK(engine.run(off_worker(engine.app->workers, [&] { return engine.app->secrets.bearer(id); })).value_or(std::nullopt) == "at");
  CHECK(engine.run(off_worker(engine.app->workers, [&] { return engine.app->secrets.oauth_refresh(id); })).value_or(std::nullopt) == "rt");
  const auto listed = sumeru(engine.dir, "servers list").value_or(Value(nullptr));
  CHECK_MESSAGE(write_value(field(field(list(listed)[0], "transport"), "has_bearer")) == "true", "gateway now sends the token");
}

/// @param dir config dir. @param run a recorded CLI run (args and stdin). @param bound placeholder values.
/// @return the C++ binary's exit code, stdout and stderr for the same args and stdin (memory secrets).
golden_api::CliRun run_binary(const std::filesystem::path& dir, const golden_api::CliRun& run, const test::Bindings& bound) {
  const auto io = test::temp_dir();
  { std::ofstream{io / "in"} << run.input.value_or(""); }
  std::vector<std::string> argv(run.args.size());
  std::ranges::transform(run.args, argv.begin(), [&bound](const std::string& arg) { return test::fill(arg, bound); });
  // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg) -- POSIX open
  const int in = ::open((io / "in").c_str(), O_RDONLY | O_CLOEXEC);
  const int out = ::open((io / "out").c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
  const int err = ::open((io / "err").c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
  // NOLINTEND(cppcoreguidelines-pro-type-vararg)
  asio::io_context ctx;
  boost::system::error_code ec;
  const std::vector<std::string> env{"SUMERU_CONFIG_DIR=" + dir.string(), "SUMERU_SECRETS=memory"};
  auto proc = boost::process::default_process_launcher{}(ctx.get_executor(), ec, boost::process::filesystem::path{SUMERU_TEST_BINARY},
                                                          argv, boost::process::process_stdio{.in = in, .out = out, .err = err},
                                                          boost::process::process_environment{env});
  const int code = ec ? -1 : proc.wait(ec);
  for (const int fd : {in, out, err}) {
    ::close(fd);  // test files: a close error changes nothing checked here
  }
  golden_api::CliRun result{run.args, run.input, code, test::read_file(io / "out"), test::read_file(io / "err")};
  std::filesystem::remove_all(io);
  return result;
}

/// @param dir config dir. @param runs recorded runs. @return after checking each against the binary.
void replay(const std::filesystem::path& dir, const std::vector<golden_api::CliRun>& runs) {
  test::Bindings bound;
  for (const auto& want : runs) {
    const auto got = run_binary(dir, want, bound);
    std::string shown;
    for (const auto& arg : want.args) {
      shown += arg + " ";
    }
    CHECK_MESSAGE(got.exit == want.exit, shown);
    CHECK_MESSAGE(test::matches(want.out, got.out, bound), shown, "\n  want ", want.out, "\n  got  ", got.out);
    CHECK_MESSAGE(test::matches(want.err, got.err, bound), shown, "\n  want ", want.err, "\n  got  ", got.err);
  }
}

TEST_CASE("CLI output matches the Rust CLI through the engine socket and directly (golden)") {
  const auto sessions = parse_json<golden_api::CliSessions>(test::read_file(test::golden_dir() / "cli.json"));
  REQUIRE(sessions.has_value());
  {
    SocketEngine engine;
    replay(engine.dir, sessions->socket);
  }
  replay(test::temp_dir(), sessions->direct);
}

}  // namespace
}  // namespace sumeru
