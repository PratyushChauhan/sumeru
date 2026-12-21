#pragma once
// Shared by api_test and cli_test: an App on its own engine thread, temp dirs, and golden-file
// matching with ${uuidN} / ${token} placeholders (tests/golden/api/README.md).

#include "api/internal.hpp"
#include "app/app.hpp"

#include <doctest/doctest.h>

#include <cctype>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <memory>
#include <random>
#include <source_location>
#include <sstream>
#include <string>
#include <thread>

namespace sumeru::test {

/// @return a fresh, empty temp directory (short enough for a Unix socket path inside it).
inline std::filesystem::path temp_dir() {
  std::random_device rd;
  auto dir = std::filesystem::temp_directory_path() / ("sumeru-api-" + std::to_string(rd()));
  std::filesystem::create_directories(dir);
  return dir;
}

/// @return tests/golden/api in the source tree.
inline std::filesystem::path golden_dir() {
  return std::filesystem::path{std::source_location::current().file_name()}.parent_path() / "golden" / "api";
}

/// @param path a file. @return its contents (empty when unreadable).
inline std::string read_file(const std::filesystem::path& path) {
  std::ifstream in{path};
  std::stringstream text;
  text << in.rdbuf();
  return text.str();
}

/// Values the placeholders stood for, bound on first match.
using Bindings = std::map<std::string, std::string>;

/// @param expected golden text with ${uuidN} (36 chars) and ${token} (64 hex) placeholders.
/// @param actual what C++ produced. @param bound placeholder values (new ones are added).
/// @return true when they match, each ${uuidN} standing for one value throughout.
inline bool matches(std::string_view expected, std::string_view actual, Bindings& bound) {
  std::size_t at = 0;
  for (std::size_t i = 0; i < expected.size();) {  // one expected char or placeholder per turn
    if (expected.substr(i).starts_with("${")) {
      const auto end = expected.find('}', i);
      const auto name = std::string{expected.substr(i + 2, end - i - 2)};
      const std::size_t width = name == "token" ? 64 : 36;
      const auto value = std::string{actual.substr(std::min(at, actual.size()), width)};
      const bool shaped = value.size() == width && std::ranges::all_of(value, [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0 || c == '-'; });
      if (!shaped || (name != "token" && bound.contains(name) && bound[name] != value)) {
        return false;
      }
      if (name != "token") {
        bound[name] = value;
      }
      at += width;
      i = end + 1;
    } else if (at < actual.size() && actual[at] == expected[i]) {
      ++at;
      ++i;
    } else {
      return false;
    }
  }
  return at == actual.size();
}

/// @param text golden text. @param bound placeholder values. @return text with them filled in.
inline std::string fill(std::string text, const Bindings& bound) {
  for (const auto& [name, value] : bound) {
    const auto placeholder = "${" + name + "}";
    for (auto at = text.find(placeholder); at != std::string::npos; at = text.find(placeholder, at + value.size())) {
      text.replace(at, placeholder.size(), value);
    }
  }
  return text;
}

/// An App (memory secrets, fresh config dir) on its own engine thread.
struct Engine {
  /// @param where the config dir to use (created by the caller).
  explicit Engine(std::filesystem::path where = temp_dir())
      : dir{std::move(where)}, app{App::create(ctx, dir, SecretBackend::memory).value_or(nullptr)} {
    REQUIRE(app != nullptr);
    thread = std::thread{[this] { ctx.run(); }};
  }
  Engine(const Engine&) = delete;
  Engine& operator=(const Engine&) = delete;
  ~Engine() {
    guard.reset();
    ctx.stop();
    thread.join();
    app.reset();
  }

  /// @param task a coroutine on the engine thread. @return its result, waiting for it here.
  template <class T>
  T run(Task<T> task) {
    std::promise<T> done;
    auto result = done.get_future();
    asio::co_spawn(ctx, std::move(task), [&done](const std::exception_ptr&, T value) { done.set_value(std::move(value)); });
    return result.get();
  }

  /// @param line a request line. @return the engine's reply line.
  std::string ask(std::string line) { return run(handle_line(*app, std::move(line), nullptr)); }

  /// Serves engine.sock as an engine that owns the store does. @param lock the store lock (or a dummy).
  /// @return true once the socket is listening.
  bool serve_socket(FileLock lock) {
    asio::co_spawn(ctx, sumeru::serve_socket(*app, std::move(lock)), asio::detached);
    for (int i = 0; i < 500 && !std::filesystem::is_socket(dir / kSocketName); ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    return std::filesystem::is_socket(dir / kSocketName);
  }

  std::filesystem::path dir;
  asio::io_context ctx;
  asio::executor_work_guard<asio::io_context::executor_type> guard = asio::make_work_guard(ctx);
  std::unique_ptr<App> app;
  std::thread thread;
};

}  // namespace sumeru::test
