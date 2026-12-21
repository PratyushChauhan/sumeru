// Linux host tests: static files, autostart entries, the engine protocol, and the engine pipe
// against tests/fake_engine.py (SUMERU_FAKE_ENGINE).
#include "engine_process.hpp"
#include "files.hpp"

#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

namespace sumeru::gui {
namespace {

/// @return a fresh, empty temp directory.
std::filesystem::path temp_dir() {
  std::random_device rd;
  auto dir = std::filesystem::temp_directory_path() / ("sumeru-gui-test-" + std::to_string(rd()));
  std::filesystem::create_directories(dir);
  return dir;
}

/// @param file path. @param text contents. @return nothing.
void write(const std::filesystem::path& file, const std::string& text) {
  std::filesystem::create_directories(file.parent_path());
  std::ofstream{file} << text;
}

TEST_CASE("serves files, index.html for directories and clean URLs, nothing outside root") {
  const auto root = temp_dir();
  write(root / "index.html", "home");
  write(root / "assets" / "app.js", "js");
  write(root / "guide.html", "guide");
  write(root / "guide" / "index.html", "guide dir");
  CHECK(read_asset(root, "/")->bytes == "home");
  CHECK(read_asset(root, "/assets/app.js")->mime == "text/javascript");
  CHECK(read_asset(root, "/guide")->bytes == "guide dir");
  CHECK(read_asset(root, "/guide.html")->bytes == "guide");
  write(root / "cli.html", "cli");
  CHECK(read_asset(root, "/cli")->bytes == "cli");
  CHECK_FALSE(read_asset(root, "/missing.js").has_value());
  CHECK_FALSE(read_asset(root, "/../index.html").has_value());
  CHECK_FALSE(read_asset(root, "/assets/../../etc/passwd").has_value());
  CHECK(mime_for("a.woff2") == "font/woff2");
  CHECK(mime_for("a.unknown") == "application/octet-stream");
}

TEST_CASE("autostart writes and removes the Tauri plugin's entry") {
  const auto file = autostart_file(temp_dir());
  CHECK(file.filename() == "sumeru.desktop");
  CHECK(autostart_entry("/opt/My Apps/sumeru").find("Exec=\"/opt/My Apps/sumeru\" --hidden\n") != std::string::npos);
  CHECK(autostart_entry("/a\"$b").find("Exec=\"/a\\\"\\$b\" --hidden") != std::string::npos);
  REQUIRE(set_autostart(file, true, "/usr/bin/sumeru").has_value());
  CHECK(std::filesystem::exists(file));
  REQUIRE(set_autostart(file, false, "").has_value());
  CHECK_FALSE(std::filesystem::exists(file));
  CHECK(set_autostart(file, false, "").has_value());  // already off
  CHECK_FALSE(set_autostart(file, true, "").has_value());
}

TEST_CASE("engine link numbers requests and matches split, out-of-order replies") {
  EngineLink link;
  auto first = link.request({"list_keys", "null"});
  auto second = link.request({"echo", R"({"a":[1,2]})"});
  REQUIRE(first.has_value());
  REQUIRE(second.has_value());
  CHECK(first->second == "{\"id\":1,\"method\":\"list_keys\",\"params\":null}\n");
  CHECK(second->second == "{\"id\":2,\"method\":\"echo\",\"params\":{\"a\":[1,2]}}\n");
  CHECK(link.feed(R"({"id":2,"res)").replies.empty());
  auto fed = link.feed("ult\":{\"a\":[1,2]}}\ngarbage\n{\"id\":1,\"error\":\"boom\"}\n{\"id\":3}\n");
  REQUIRE(fed.replies.size() == 3);
  CHECK(fed.replies[0].id == 2);
  CHECK(*fed.replies[0].result == R"({"a":[1,2]})");
  CHECK(fed.replies[1].result.error() == "boom");
  CHECK(*fed.replies[2].result == "null");
  CHECK(link.feed(std::string(kMaxLineBytes + 1, 'x')).status.has_value() == false);
  CHECK(link.feed("{\"id\":4,\"result\":true}\n").replies.size() == 1);
}

TEST_CASE("parses the page's calls") {
  auto call = parse_ui_call(R"({"method":"upsert_key","params":{"name":"x","mcpIds":[]}})");
  REQUIRE(call.has_value());
  CHECK(call->method == "upsert_key");
  CHECK(call->params == R"({"name":"x","mcpIds":[]})");
  CHECK(parse_ui_call(R"({"method":"get_status"})")->params == "null");
  CHECK_FALSE(parse_ui_call(R"({"params":1})").has_value());
  CHECK_FALSE(parse_ui_call("not json").has_value());
  CHECK(*json_string("a\"b") == R"("a\"b")");
}

/// Collects what the engine process delivers.
struct Collector {
  std::vector<EngineReply> replies;
  int exits = 0;
  /// @param reply a reply. @return nothing.
  void on_reply(EngineReply reply) { replies.push_back(std::move(reply)); }
  /// @return nothing.
  void on_engine_exit() { ++exits; }
};

/// @param done stop condition. @return whether it held within ~10 s of main loop iterations.
template <class Done>
bool spin(Done done) {
  for (int i = 0; i < 10000 && !done(); ++i) {
    if (g_main_context_iteration(nullptr, FALSE) == FALSE) {
      g_usleep(1000);
    }
  }
  return done();
}

TEST_CASE("engine process bridges a fake engine: out of order, errors, crash, restart, quit") {
  const char* fake = std::getenv("SUMERU_FAKE_ENGINE");  // NOLINT(concurrency-mt-unsafe) -- no setenv
  REQUIRE(fake != nullptr);
  Collector got;
  EngineProcess<Collector> engine{got, fake};
  auto slow = engine.send({"slow", "null"});
  auto echo = engine.send({"echo", R"({"x":"y"})"});
  auto boom = engine.send({"fail", "null"});
  REQUIRE((slow && echo && boom));
  REQUIRE(spin([&] { return got.replies.size() == 3; }));
  CHECK(got.replies[0].id == *echo);
  CHECK(*got.replies[0].result == R"({"x":"y"})");
  CHECK(got.replies[1].id == *slow);
  CHECK(*got.replies[1].result == R"("late")");
  CHECK(got.replies[2].result.error() == "boom");

  REQUIRE(engine.send({"crash", "null"}).has_value());
  REQUIRE(spin([&] { return got.exits == 1; }));
  CHECK_FALSE(engine.running());
  REQUIRE(engine.send({"get_status", "null"}).has_value());  // restarts the engine
  REQUIRE(spin([&] { return got.replies.size() == 4; }));
  CHECK(got.replies[3].result->find("\"running\":true") != std::string::npos);

  engine.close_input();
  REQUIRE(spin([&] { return got.exits == 2; }));
  CHECK_FALSE(engine.running());
}

TEST_CASE("engine process reports a missing binary") {
  Collector got;
  EngineProcess<Collector> engine{got, "/nonexistent/sumeru"};
  CHECK_FALSE(engine.start().has_value());
  CHECK_FALSE(engine.send({"get_status", "null"}).has_value());
}

}  // namespace
}  // namespace sumeru::gui
