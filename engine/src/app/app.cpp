#include "app/app.hpp"

#include <algorithm>
#include <chrono>
#include <future>
#include <utility>

namespace sumeru {

Result<std::unique_ptr<App>> App::create(asio::io_context& ctx, std::filesystem::path dir, SecretBackend backend) {
  auto loaded = load_config(dir);
  if (!loaded) {
    return fail(loaded.error());
  }
  return std::make_unique<App>(ctx, std::move(dir), backend, std::move(*loaded));
}

App::App(asio::io_context& io, std::filesystem::path config_path, SecretBackend backend, AppConfig initial)
    : ctx{io},
      sign_ins{io.get_executor()},
      dir{std::move(config_path)},
      secrets{backend, dir},
      http{io.get_executor()},
      services{io.get_executor(), workers, vault_writer, secrets, http, sign_ins},
      config{std::move(initial)},
      pool{services},
      lifecycle{io.get_executor()},
      edits{io.get_executor()},
      reloads{io.get_executor()} {}

App::~App() = default;

std::string App::default_token() const {
  const auto it = std::ranges::find(tokens, kDefaultKeyId, [](const auto& pair) { return std::string_view{pair.first}; });
  return it == tokens.end() ? std::string{} : it->second;
}

std::optional<McpServer> App::find(std::string_view id) const {
  const auto it = std::ranges::find(config.servers, id, [](const McpServer& s) { return std::string_view{s.id}; });
  return it == config.servers.end() ? std::nullopt : std::optional<McpServer>{*it};
}

Task<Status> App::reload_tokens() {
  const auto one = co_await reloads.lock(AsyncMutex::Clock::duration::max());
  if (!one) {
    co_return fail("too many token reloads are waiting");
  }
  auto loaded = co_await off_worker(vault_writer, [this, snapshot = config] { return secrets.key_tokens(snapshot); });
  if (!loaded) {
    co_return fail(loaded.error());
  }
  tokens = std::move(*loaded);
  co_return Status{};
}

void App::finish_writes() {
  const auto done = std::make_shared<std::promise<void>>();
  const auto written = done->get_future();
  asio::post(vault_writer, [done] { done->set_value(); });
  if (written.wait_for(std::chrono::seconds{3}) != std::future_status::ready) {
    log_error("exiting", "a keychain write is still waiting");
  }
}

}  // namespace sumeru
