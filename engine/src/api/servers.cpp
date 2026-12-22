// MCP server commands of the app API (api.rs): status, list, upsert, enable, remove, tests.
#include "api/internal.hpp"
#include "gateway/gateway.hpp"

#include <algorithm>
#include <format>
#include <utility>

namespace sumeru::api_wire {

struct UpsertServer {
  std::optional<std::string> id;
  std::string name;
  bool enabled = false;
  McpTransport transport;
  SecretMap secrets;
};
struct ServerEnabled {
  std::string id;
  bool enabled = false;
};
struct TestDraft {
  std::string name;
  McpTransport transport;
  SecretMap secrets;
};

}  // namespace sumeru::api_wire

namespace sumeru::api {

namespace {

/// @param app app state. @param server a server. @param oauth also delete its OAuth client and tokens.
/// @return ok after deleting the secrets its transport names.
Task<Status> delete_secrets(App& app, McpServer server, bool oauth) {
  co_return co_await off_worker(app.vault_writer, [&app, server = std::move(server), oauth]() -> Status {
    if (const auto* stdio = std::get_if<StdioTransport>(&server.transport)) {
      return app.secrets.remove(server.id, stdio->env_keys, {}, false);
    }
    const auto* http = std::get_if<HttpTransport>(&server.transport);
    auto removed = http == nullptr ? Status{} : app.secrets.remove(server.id, {}, http->header_keys, http->has_bearer);
    return removed && oauth ? app.secrets.delete_oauth(server.id) : removed;
  });
}

/// An HTTP server saved without a new bearer keeps the one already stored for its id.
/// @param app app state. @param server the server to save. @param secrets its new secrets. @return ok, or a keychain error.
Task<Status> keep_bearer(App& app, McpServer& server, const SecretMap& secrets) {
  auto* http = std::get_if<HttpTransport>(&server.transport);
  if (http == nullptr || http->has_bearer || (secrets.bearer && !secrets.bearer->empty())) {
    co_return Status{};
  }
  const auto stored = co_await off_worker(app.workers, [&app, id = server.id] { return app.secrets.bearer(id); });
  if (!stored) {
    co_return fail(stored.error());
  }
  http->has_bearer = stored->has_value();
  co_return Status{};
}

/// @param app app state. @param server validated server. @param secrets its secrets (stored first:
/// if the keychain fails, the config is left unchanged). @return the record it replaced, if any.
Task<Result<std::optional<McpServer>>> save_server(App& app, const McpServer& server, const SecretMap& secrets) {
  auto edit = co_await begin_edit(app);
  if (!edit) {
    co_return fail(edit.error());
  }
  auto& servers = edit->config.servers;
  const auto it = std::ranges::find(servers, server.id, &McpServer::id);
  if (auto unique = validate_unique(edit->config, server, it != servers.end()); !unique) {
    co_return fail(unique.error());
  }
  const auto stored = co_await off_worker(app.vault_writer, [&app, &server, &secrets] { return app.secrets.store(server.id, secrets); });
  if (!stored) {
    co_return fail(stored.error());
  }
  std::optional<McpServer> previous;
  if (it == servers.end()) {
    servers.push_back(server);
  } else {
    previous = std::exchange(*it, server);
  }
  if (auto saved = commit(app, std::move(*edit)); !saved) {
    co_return fail(saved.error());
  }
  co_return previous;
}

/// @param count tools listed. @return the test's success message.
Value connected(std::size_t count) { return Value(std::format("connected ({} tools)", count)); }

}  // namespace

Task<Result<Value>> get_status(App& app) {
  const bool running = app.gateway.running || co_await existing_endpoint_healthy(app.services, app.default_token());
  Value status{{"endpoint", std::string{kEndpointUrl}}, {"running", running}};
  if (app.config.callback_url) {
    status["callback_url"] = *app.config.callback_url;
  }
  if (app.secrets.waiting()) {
    status["notice"] = std::string{kKeychainPrompt};
  }
  co_return status;
}

Result<Value> list_servers(const App& app) { return to_value(app.config.servers); }

Task<Result<Value>> upsert_server(App& app, const std::string& params) {
  auto a = params_as<api_wire::UpsertServer>(params, "UpsertServer", {"name", "enabled", "transport", "secrets"});
  if (!a) {
    co_return fail(a.error());
  }
  auto id = a->id && !a->id->empty() ? Result<std::string>{*a->id} : new_uuid();
  if (!id) {
    co_return fail(id.error());
  }
  McpServer server{*id, a->name, a->enabled, a->transport};
  if (auto kept = co_await keep_bearer(app, server, a->secrets); !kept) {
    co_return fail(kept.error());
  }
  if (auto valid = validate_server(server); !valid) {
    co_return fail(valid.error());
  }
  const auto previous = co_await save_server(app, server, a->secrets);
  if (!previous) {
    co_return fail(previous.error());
  }
  if (*previous) {
    const auto pruned = co_await off_worker(app.vault_writer, [&app, &previous, &server] { return app.secrets.prune(**previous, server); });
    if (!pruned) {
      co_return fail(pruned.error());
    }
  }
  co_await app.pool.invalidate(*id);
  co_return Value(*id);
}

Task<Result<Value>> set_server_enabled(App& app, const std::string& params) {
  const auto a = params_as<api_wire::ServerEnabled>(params, "ServerEnabled", {"id", "enabled"});
  if (!a) {
    co_return fail(a.error());
  }
  const auto done = co_await edit_config(app, [&a](AppConfig& cfg) -> Status {
    const auto it = std::ranges::find(cfg.servers, a->id, &McpServer::id);
    if (it == cfg.servers.end()) {
      return fail("unknown mcp");
    }
    it->enabled = a->enabled;
    return {};
  });
  if (!done) {
    co_return fail(done.error());
  }
  co_await app.pool.invalidate(a->id);
  co_return Value(nullptr);
}

Task<Result<Value>> remove_server(App& app, const std::string& params) {
  const auto a = params_as<api_wire::IdParam>(params, "IdParam", {"id"});
  if (!a) {
    co_return fail(a.error());
  }
  auto removed = co_await edit_config(app, [&a](AppConfig& cfg) -> Result<McpServer> {
    const auto it = std::ranges::find(cfg.servers, a->id, &McpServer::id);
    if (it == cfg.servers.end()) {
      return fail("unknown mcp");
    }
    for (auto& key : cfg.keys) {
      std::erase(key.mcp_ids, a->id);
    }
    McpServer server = std::move(*it);
    cfg.servers.erase(it);
    return server;
  });
  if (!removed) {
    co_return fail(removed.error());
  }
  co_await app.pool.invalidate(a->id);
  log_err("secret cleanup after remove failed", co_await delete_secrets(app, std::move(*removed), true));
  co_return Value(nullptr);
}

Task<Result<Value>> test_server(App& app, const std::string& params) {
  const auto a = params_as<api_wire::IdParam>(params, "IdParam", {"id"});
  if (!a) {
    co_return fail(a.error());
  }
  const auto server = app.find(a->id);
  if (!server) {
    co_return fail("unknown mcp");
  }
  const auto tools = co_await app.pool.list_tools(*server);
  if (!tools) {
    co_return fail(redact(tools.error()));
  }
  co_return connected(tools->size());
}

Task<Result<Value>> test_draft(App& app, const std::string& params) {
  const auto a = params_as<api_wire::TestDraft>(params, "TestDraft", {"name", "transport", "secrets"});
  if (!a) {
    co_return fail(a.error());
  }
  const auto uuid = new_uuid();
  if (!uuid) {
    co_return fail(uuid.error());
  }
  const McpServer server{"draft-" + *uuid, a->name, true, a->transport};
  if (auto valid = validate_server(server); !valid) {
    co_return fail(valid.error());
  }
  const auto stored = co_await off_worker(app.vault_writer, [&app, &server, &a] { return app.secrets.store(server.id, a->secrets); });
  if (!stored) {
    co_return fail(stored.error());
  }
  const auto tools = co_await app.pool.list_tools(server);
  co_await app.pool.invalidate(server.id);
  if (auto cleaned = co_await delete_secrets(app, server, false); !cleaned) {
    co_return fail(cleaned.error());
  }
  if (!tools) {
    co_return fail(redact(tools.error()));
  }
  co_return connected(tools->size());
}

}  // namespace sumeru::api
