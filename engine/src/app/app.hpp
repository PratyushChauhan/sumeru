#pragma once
// Process-wide engine state. Lives on the engine thread; members are touched only from there
// (blocking work goes through `off_worker(app.workers, ...)`).

#include "app/services.hpp"
#include "config/config.hpp"
#include "config/secrets.hpp"
#include "core/async.hpp"
#include "core/core.hpp"
#include "gateway/state.hpp"
#include "net/http.hpp"
#include "pool/pool.hpp"

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace sumeru {

struct AgentSignIn;  // api/sign_in.cpp

class App {
 public:
  /// @param ctx engine io_context. @param dir config dir (must exist). @param backend secret store.
  /// @return app state with servers.json loaded and no key tokens yet (see `reload_tokens`).
  static Result<std::unique_ptr<App>> create(asio::io_context& ctx, std::filesystem::path dir, SecretBackend backend);

  /// @param ctx engine io_context. @param dir config dir. @param backend secret store.
  /// @param config initial config (tests build App directly with this).
  App(asio::io_context& ctx, std::filesystem::path dir, SecretBackend backend, AppConfig config);
  App(const App&) = delete;
  App& operator=(const App&) = delete;
  ~App();

  /// @return the Default key's token, or empty before tokens load (used for health probes).
  [[nodiscard]] std::string default_token() const;

  /// @param id MCP id. @return a copy of that server, if configured.
  [[nodiscard]] std::optional<McpServer> find(std::string_view id) const;

  /// One at a time, without blocking the engine thread on a keychain prompt.
  /// @return ok after every key's token is re-read (creating missing ones) into `tokens`.
  Task<Status> reload_tokens();

  /// Call before exiting: a renewed sign-in may still be on its way to the keychain.
  /// @return after queued vault writes finish; 3 s at most, as one may be stuck behind a prompt.
  void finish_writes();

  asio::io_context& ctx;
  asio::thread_pool workers{4};
  AsyncMutex sign_ins;  ///< one browser OAuth sign-in at a time
  std::filesystem::path dir;
  Secrets secrets;
  asio::thread_pool vault_writer{1};  ///< every Secrets write (after `secrets`: joined first)
  HttpClient http;
  Services services;
  AppConfig config;
  KeyTokens tokens;  ///< (key id, token); empty in stdio mode
  Pool pool;
  GatewayState gateway;
  AsyncMutex lifecycle;  ///< serializes gateway start/stop
  AsyncMutex edits;      ///< serializes config edits (read-modify-save) from the UIs and CLI
  AsyncMutex reloads;    ///< serializes token reloads
  std::shared_ptr<AgentSignIn> agent_sign_in{};  ///< the sign-in an agent started, if any
  bool exiting = false;
};

}  // namespace sumeru
