// Port of src-tauri/src/pool.rs: lazy, reusable upstream MCP clients, one slot per MCP id.
#include "pool/pool.hpp"

#include "mcp/mcp.hpp"
#include "oauth/oauth.hpp"

#include <chrono>
#include <map>
#include <tuple>

namespace sumeru {
namespace {

/// How long closing an upstream may take before it is dropped anyway.
constexpr std::chrono::seconds kCloseTimeout{2};
/// Upper bound on spawning/dialing an upstream and finishing initialize, so a silent server
/// cannot hold its pool slot (and with it invalidate/clear/stop) forever.
constexpr std::chrono::seconds kConnectTimeout{30};

constexpr std::string_view kExpired = " session expired; sign in again";

struct Cached {
  std::shared_ptr<McpClient> client;
  std::string fingerprint;
};

/// One MCP id's cached client; its mutex serializes connecting and closing.
struct Slot {
  explicit Slot(const asio::any_io_executor& exec) : mutex{exec} {}
  AsyncMutex mutex;
  std::optional<Cached> cached;
};

/// @param error upstream error text. @return true when it is an HTTP 401 ("Auth required" when the
/// 401 carries WWW-Authenticate, else "HTTP 401").
bool is_unauthorized(std::string_view error) {
  return error.find("Auth required") != std::string_view::npos || error.find("HTTP 401") != std::string_view::npos;
}

/// @param cached a client to close. @return after closing it (errors are logged).
Task<void> close_cached(Cached cached) {
  log_err("can't close an upstream", co_await cached.client->close(kCloseTimeout));
}

/// @param held a slot. @return after closing its client, once nobody is connecting through it.
Task<void> empty_slot(std::shared_ptr<Slot> held) {
  const auto guard = co_await held->mutex.lock(AsyncMutex::Clock::duration::max());
  if (auto old = std::exchange(held->cached, std::nullopt)) {
    co_await close_cached(std::move(*old));
  }
}

/// @param cached the slot's client. @param fingerprint wanted transport. @return true when it is reusable.
bool reusable(const std::optional<Cached>& cached, const std::string& fingerprint) {
  return cached && cached->fingerprint == fingerprint && !cached->client->closed();
}

}  // namespace

bool needs_sign_in(std::string_view error) { return is_unauthorized(error) || error.contains(kExpired); }

struct Pool::Impl {
  explicit Impl(Services s) : services{std::move(s)} {}

  /// @param id MCP id. @return its slot, created on first use.
  std::shared_ptr<Slot> slot(const std::string& id) {
    auto& entry = slots[id];
    if (!entry) {
      entry = std::make_shared<Slot>(services.exec);
    }
    return entry;
  }

  Task<Result<std::shared_ptr<McpClient>>> peer(const McpServer& server);
  Task<Result<bool>> refresh_bearer(const McpServer& server);

  Services services;
  std::map<std::string, std::shared_ptr<Slot>> slots;
};

/// @param server server. @return true when an OAuth refresh stored a new bearer; false when it has
/// no bearer; an error asking to sign in again when the refresh is rejected.
Task<Result<bool>> Pool::Impl::refresh_bearer(const McpServer& server) {
  const auto* http = std::get_if<HttpTransport>(&server.transport);
  if (http == nullptr || !http->has_bearer) {
    co_return false;
  }
  auto refreshed = co_await refresh(services, http->url, server.id);
  if (!refreshed) {
    co_return fail(server.name + std::string{kExpired} + " (" + refreshed.error() + ")");
  }
  co_return *refreshed;
}

/// @param server server. @return the live client for it, connecting (or reconnecting after a
/// transport change or a closed transport) when needed.
Task<Result<std::shared_ptr<McpClient>>> Pool::Impl::peer(const McpServer& server) {
  if (!server.enabled) {
    co_return fail("mcp is disabled");
  }
  const auto fingerprint = transport_fingerprint(server);
  const auto held = slot(server.id);
  auto guard = co_await held->mutex.lock(AsyncMutex::Clock::duration::max());
  if (!guard) {
    co_return fail("too many requests waiting for " + server.name);
  }
  if (held->cached && reusable(held->cached, fingerprint)) {
    co_return held->cached->client;
  }
  if (auto old = std::exchange(held->cached, std::nullopt)) {
    co_await close_cached(std::move(*old));  // still holding the slot: nobody connects meanwhile
  }
  auto client = co_await mcp::connect(services, server, kConnectTimeout);
  if (!client && is_unauthorized(client.error())) {
    const auto refreshed = co_await refresh_bearer(server);
    if (!refreshed) {
      co_return fail(refreshed.error());
    }
    if (*refreshed) {
      client = co_await mcp::connect(services, server, kConnectTimeout);
    }
  }
  if (!client) {
    co_return fail(client.error());
  }
  held->cached = Cached{*client, fingerprint};
  co_return *client;
}

Pool::Pool(Services services) : impl_{std::make_unique<Impl>(std::move(services))} {}
Pool::~Pool() = default;

Task<Result<std::vector<Json>>> Pool::list_tools(const McpServer& server) {
  auto client = co_await impl_->peer(server);
  if (!client) {
    co_return fail(client.error());
  }
  auto tools = co_await (*client)->list_tools();
  if (tools) {
    co_return tools;
  }
  co_await invalidate(server.id);
  auto again = co_await impl_->peer(server);
  if (!again) {
    co_return fail(again.error());
  }
  auto retried = co_await (*again)->list_tools();
  if (!retried) {
    co_return fail(redact(tools.error() + "; retry: " + retried.error()));
  }
  co_return retried;
}

// cppcheck-suppress passedByValue -- a coroutine must own its arguments across suspensions
Task<Result<Json>> Pool::call_tool(const McpServer& server, std::string tool_name, std::optional<Json> arguments) {
  auto client = co_await impl_->peer(server);
  if (!client) {
    co_return fail(client.error());
  }
  auto result = co_await (*client)->call_tool(tool_name, arguments);
  // The upstream rejected the request, so a retry after a reconnect is safe.
  if (!result && is_unauthorized(result.error())) {
    co_await invalidate(server.id);
    auto again = co_await impl_->peer(server);
    if (!again) {
      co_return fail(again.error());
    }
    result = co_await (*again)->call_tool(std::move(tool_name), std::move(arguments));
  }
  co_return result ? std::move(result) : fail(redact(result.error()));
}

// cppcheck-suppress passedByValue -- a coroutine must own its arguments across suspensions
Task<void> Pool::invalidate(std::string id) {
  const auto found = impl_->slots.find(id);
  if (found == impl_->slots.end()) {
    co_return;
  }
  const auto held = found->second;
  impl_->slots.erase(found);
  co_await empty_slot(held);
}

Task<void> Pool::clear() {
  const auto slots = std::exchange(impl_->slots, {});
  // All at once: each server may take kCloseTimeout to exit. The last one to finish ends the wait.
  auto left = std::make_shared<std::size_t>(slots.size());
  auto done = std::make_shared<asio::steady_timer>(impl_->services.exec, asio::steady_timer::time_point::max());
  for (const auto& [id, held] : slots) {
    asio::co_spawn(impl_->services.exec, empty_slot(held), [left, done](const std::exception_ptr&) {
      if (--*left == 0) {
        done->cancel();
      }
    });
  }
  if (*left > 0) {
    std::ignore = co_await done->async_wait(use);
  }
}

}  // namespace sumeru
