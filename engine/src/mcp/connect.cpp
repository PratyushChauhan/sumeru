// pool.rs `connect` and `load_secrets`: secrets, then spawn/dial + initialize, within a limit.
#include "config/secrets.hpp"
#include "mcp/mcp.hpp"

namespace sumeru::mcp {
namespace {

using Clock = McpClient::Clock;

/// Env vars or headers as (key, value), and the bearer.
struct Loaded {
  Headers values;
  std::optional<std::string> bearer;
};

/// Blocking (keychain, vault lock): run it through off_worker. Secretless servers never touch the
/// keychain; others re-read the vault first, since another process may have saved new secrets.
/// @param services app services. @param id MCP id. @param transport its transport. @return its secrets.
Result<Loaded> load_secrets(const Services& services, const std::string& id, const McpTransport& transport) {
  const auto* stdio = std::get_if<StdioTransport>(&transport);
  const auto* http = std::get_if<HttpTransport>(&transport);
  const auto& keys = stdio != nullptr ? stdio->env_keys : http->header_keys;
  const bool has_bearer = http != nullptr && http->has_bearer;
  Loaded out;
  if (keys.empty() && !has_bearer) {
    return out;
  }
  auto& secrets = services.secrets;
  if (auto reloaded = secrets.reload_soon(services.vault_writer); !reloaded) {
    return fail(reloaded.error());
  }
  for (const auto& key : keys) {
    auto value = stdio != nullptr ? secrets.env(id, key) : secrets.header(id, key);
    if (!value) {
      return fail(value.error());
    }
    if (*value) {
      out.values.emplace_back(key, std::move(**value));
    }
  }
  if (has_bearer) {
    auto bearer = secrets.bearer(id);
    if (!bearer) {
      return fail(bearer.error());
    }
    out.bearer = std::move(*bearer);
  }
  return out;
}

/// @param services app services. @param server server. @param deadline attempt deadline.
/// @return a connected client, or the (redacted) error.
// cppcheck-suppress passedByValue -- a coroutine must own its arguments across suspensions
Task<Result<std::shared_ptr<McpClient>>> attempt(Services services, McpServer server, Clock::time_point deadline) {
  auto loaded = co_await off_worker(services.workers, [&services, &server] {
    return load_secrets(services, server.id, server.transport);
  });
  if (!loaded) {
    co_return fail(loaded.error());
  }
  if (const auto* stdio = std::get_if<StdioTransport>(&server.transport)) {
    auto client = co_await McpClient::spawn(services.exec, stdio->command, stdio->args, std::move(loaded->values),
                                            deadline);
    co_return client ? std::move(client) : fail(redact(client.error()));
  }
  const auto& http = std::get<HttpTransport>(server.transport);
  if (auto valid = validate_http_url(http.url); !valid) {
    co_return fail(valid.error());
  }
  auto client = co_await McpClient::dial(services.http, http.url, std::move(loaded->values), std::move(loaded->bearer),
                                         deadline);
  co_return client ? std::move(client) : fail(redact(client.error()));
}

/// Where a detached attempt leaves its result for the waiting connect().
struct Outcome {
  explicit Outcome(const asio::any_io_executor& exec) : timer{exec} {}
  asio::steady_timer timer;
  std::optional<Result<std::shared_ptr<McpClient>>> value;
};

}  // namespace

// cppcheck-suppress passedByValue -- a coroutine must own its arguments across suspensions
Task<Result<std::shared_ptr<McpClient>>> connect(Services services, McpServer server, std::chrono::milliseconds limit) {
  // The attempt runs detached so the limit holds even while a keychain read blocks a worker
  // thread; a late result is dropped (killing its child) when the attempt finally ends.
  auto outcome = std::make_shared<Outcome>(services.exec);
  outcome->timer.expires_after(limit);
  const auto deadline = Clock::now() + limit;
  asio::co_spawn(services.exec, attempt(services, server, deadline),
                 [outcome](const std::exception_ptr&, Result<std::shared_ptr<McpClient>> result) {
                   outcome->value = std::move(result);
                   outcome->timer.cancel();
                 });
  if (!outcome->value) {
    std::ignore = co_await outcome->timer.async_wait(use);  // ends early when the attempt finishes
  }
  if (outcome->value) {
    co_return std::move(*outcome->value);
  }
  co_return fail(server.name + " did not finish connecting within " + format_duration(limit) +
                 (services.secrets.waiting() ? ". " + std::string{kKeychainPrompt} : ""));
}

}  // namespace sumeru::mcp
