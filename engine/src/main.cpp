// `sumeru` entry point: the CLI (`servers …`, `keys …`), stdio MCP (`mcp-stdio`), and the JSON
// engine the desktop UIs drive over pipes (`engine`).

#include "api/api.hpp"
#include "app/app.hpp"
#include "cli/cli.hpp"
#include "core/core.hpp"
#include "gateway/gateway.hpp"

#include <algorithm>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <span>
#include <string>
#include <system_error>
#include <tuple>
#include <vector>
#if defined(__linux__)
#include <cerrno>
#include <unistd.h>
#endif

namespace {

using namespace sumeru;

/// @param who command name for messages. @return the created config dir, or exits with 1.
std::filesystem::path config_dir_or_exit(std::string_view who) {
  auto dir = config_dir();
  if (!dir) {
    log_error(who, dir.error());
    std::exit(1);  // NOLINT(concurrency-mt-unsafe) -- single-threaded at this point
  }
  std::error_code ec;
  std::filesystem::create_directories(*dir, ec);
  if (ec) {
    log_error(who, "failed to create config directory: " + ec.message());
    std::exit(1);  // NOLINT(concurrency-mt-unsafe) -- single-threaded at this point
  }
  return *dir;
}

/// Exits without joining worker threads: one may be blocked on a keychain prompt or vault.lock
/// (Rust's shutdown_background). @param code exit status. @return never.
[[noreturn]] void quick_exit(int code) {
  // NOLINTNEXTLINE(cert-err33-c) -- nothing left to report a failed flush to
  std::fflush(stdout);
  std::_Exit(code);
}

/// DNS lookups block a thread each; with Asio's default of one, a slow lookup stalls every upstream.
constexpr std::string_view kIoConfig = "resolver.threads=8";

/// @param args arguments after `sumeru` (`--key <name|id>` picks the API key; default: Default).
/// @param backend secret store. @return exit code after the MCP stdio session ends.
int run_mcp_stdio(std::span<const std::string> args, SecretBackend backend) {
  std::string key_arg{kDefaultKeyId};
  if (const auto it = std::ranges::find(args, "--key"); it != args.end() && std::next(it) != args.end()) {
    key_arg = *std::next(it);
  }
  const auto dir = config_dir_or_exit("mcp-stdio");
  asio::io_context ctx{asio::config_from_string{std::string{kIoConfig}}};
  auto app = App::create(ctx, dir, backend);
  if (!app) {
    log_error("mcp-stdio", app.error());
    return 1;
  }
  const ApiKey* key = (*app)->config.find_key(key_arg);
  if (key == nullptr) {
    log_error("mcp-stdio", "unknown key \"" + key_arg + "\"");
    return 1;
  }
  Status served = fail("stdio session did not finish");
  asio::co_spawn(ctx, serve_stdio(**app, key->id), [&](const std::exception_ptr&, Status done) {
    served = std::move(done);
    ctx.stop();
  });
  ctx.run();
  log_err("mcp-stdio", served);
  (*app)->finish_writes();
  quick_exit(served ? 0 : 1);
}

/// @param backend secret store. @return never: runs `sumeru engine` until stdin closes.
[[noreturn]] void run_engine(SecretBackend backend) {
  const auto dir = config_dir_or_exit("engine");
  asio::io_context ctx{asio::config_from_string{std::string{kIoConfig}}};
  auto app = App::create(ctx, dir, backend);
  if (!app) {
    log_error("engine", app.error());
    quick_exit(1);
  }
  asio::co_spawn(ctx, serve_engine(**app), [&ctx](const std::exception_ptr&) { ctx.stop(); });
  ctx.run();
  (*app)->finish_writes();
  quick_exit(0);
}

}  // namespace

int main(int argc, char** argv) {
  // A peer that closes its pipe or socket (the UI, an MCP client, a stdio upstream) must make
  // writes fail with EPIPE, not kill the process (as in Rust).
  std::ignore = std::signal(SIGPIPE, SIG_IGN);  // SIG_IGN can't fail for SIGPIPE
  const std::span<char*> raw{argv, static_cast<std::size_t>(argc)};
  const std::vector<std::string> args(std::next(raw.begin()), raw.end());
  const char* secrets_env = std::getenv("SUMERU_SECRETS");  // NOLINT(concurrency-mt-unsafe) -- no setenv anywhere
  const bool memory = secrets_env != nullptr && std::string_view{secrets_env} == "memory";
  const auto backend = memory ? SecretBackend::memory : SecretBackend::keychain;

  const auto command = std::ranges::find_if(args, [](const std::string& a) { return !a.starts_with('-'); });
  if (command != args.end() && (*command == "servers" || *command == "keys")) {
    return run_cli(args);
  }
  if (std::ranges::find(args, "mcp-stdio") != args.end()) {
    return run_mcp_stdio(args, backend);
  }
  if (!args.empty() && args.front() == "engine") {
    run_engine(backend);
  }
#if defined(__linux__)
  // No recognized command opens the desktop app (Rust's default): exec the sibling `sumeru-gui`
  // with the same arguments (e.g. `--hidden`). Headless installs have none and print the usage.
  std::error_code ec;
  const auto gui = std::filesystem::read_symlink("/proc/self/exe", ec).parent_path() / "sumeru-gui";
  if (!ec && std::filesystem::exists(gui, ec)) {
    // NOLINTNEXTLINE(clang-analyzer-optin.taint.GenericTaint) -- passes our own argv on to our own sibling binary
    execv(gui.c_str(), argv);
    log_error("gui", "can't start " + gui.string() + ": " + std::system_category().message(errno));
    return 1;
  }
#endif
  log_error("usage", "run `sumeru mcp-stdio`, `sumeru servers`, `sumeru keys` or `sumeru engine`");
  return 2;
}
