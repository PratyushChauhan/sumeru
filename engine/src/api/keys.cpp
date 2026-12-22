// API key commands of the app API (api.rs): list, upsert, remove, scope, rotate.
#include "api/internal.hpp"

#include <algorithm>
#include <utility>

namespace sumeru::api_wire {

struct UpsertKey {
  std::optional<std::string> id;
  std::string name;
  KeyMode mode = KeyMode::exclude;
  std::vector<std::string> mcpIds;
  std::optional<bool> manage;  ///< absent: unchanged
};
struct KeyAccess {
  std::string keyId;
  std::string mcpId;
  bool allow = false;
};
struct KeyManage {
  std::string id;
  bool manage = false;
};

}  // namespace sumeru::api_wire

namespace sumeru::api {

namespace {

/// @param text any text. @return it without surrounding whitespace.
std::string trim(std::string_view raw) {
  constexpr std::string_view space = " \t\n\r\v\f";
  const auto first = raw.find_first_not_of(space);
  return first == std::string_view::npos ? std::string{} : std::string{raw.substr(first, raw.find_last_not_of(space) - first + 1)};
}

}  // namespace

Value list_keys(const App& app) {
  Value::array_t out;
  for (const auto& key : app.config.keys) {
    const auto token = std::ranges::find(app.tokens, key.id, &KeyTokens::value_type::first);
    Value::array_t ids{key.mcp_ids.begin(), key.mcp_ids.end()};
    Value entry{{"id", key.id},
                {"mcp_ids", std::move(ids)},
                {"mode", key.mode == KeyMode::include ? "include" : "exclude"},
                {"name", key.name},
                {"token", token == app.tokens.end() ? std::string{} : token->second}};
    if (key.manage.value_or(false)) {
      entry["manage"] = true;
    }
    out.push_back(std::move(entry));
  }
  return Value(std::move(out));
}

Task<Result<Value>> upsert_key(App& app, const std::string& params) {
  const auto a = params_as<api_wire::UpsertKey>(params, "UpsertKey", {"name", "mode", "mcpIds"});
  if (!a) {
    co_return fail(a.error());
  }
  auto id = a->id && !a->id->empty() ? Result<std::string>{*a->id} : new_uuid();
  if (!id) {
    co_return fail(id.error());
  }
  ApiKey key{*id, trim(a->name), a->mode, a->mcpIds, a->manage};
  const auto saved = co_await edit_config(app, [&key, &a](AppConfig& cfg) -> Status {
    if (auto valid = validate_key(cfg, key); !valid) {
      return valid;
    }
    const auto it = std::ranges::find(cfg.keys, key.id, &ApiKey::id);
    if (it == cfg.keys.end()) {
      cfg.keys.push_back(key);
    } else {
      key.manage = a->manage ? a->manage : it->manage;
      *it = key;
    }
    return {};
  });
  if (!saved) {
    co_return fail(saved.error());
  }
  if (auto reloaded = co_await app.reload_tokens(); !reloaded) {
    co_return fail(reloaded.error());
  }
  co_return Value(key.id);
}

Task<Result<Value>> set_key_access(App& app, const std::string& params) {
  const auto a = params_as<api_wire::KeyAccess>(params, "KeyAccess", {"keyId", "mcpId", "allow"});
  if (!a) {
    co_return fail(a.error());
  }
  const auto done = co_await edit_config(app, [&a](AppConfig& cfg) -> Status {
    if (std::ranges::find(cfg.servers, a->mcpId, &McpServer::id) == cfg.servers.end()) {
      return fail("unknown mcp");
    }
    const auto key = std::ranges::find(cfg.keys, a->keyId, &ApiKey::id);
    if (key == cfg.keys.end()) {
      return fail("unknown key");
    }
    key->set_access(a->mcpId, a->allow);
    return {};
  });
  co_return done ? Result<Value>{Value(nullptr)} : fail(done.error());
}

Task<Result<Value>> set_key_manage(App& app, const std::string& params) {
  const auto a = params_as<api_wire::KeyManage>(params, "KeyManage", {"id", "manage"});
  if (!a) {
    co_return fail(a.error());
  }
  const auto done = co_await edit_config(app, [&a](AppConfig& cfg) -> Status {
    const auto key = std::ranges::find(cfg.keys, a->id, &ApiKey::id);
    if (key == cfg.keys.end()) {
      return fail("unknown key");
    }
    key->manage = a->manage;
    return {};
  });
  co_return done ? Result<Value>{Value(nullptr)} : fail(done.error());
}

Task<Result<Value>> remove_key(App& app, const std::string& params) {
  const auto a = params_as<api_wire::IdParam>(params, "IdParam", {"id"});
  if (!a) {
    co_return fail(a.error());
  }
  if (a->id == kDefaultKeyId) {
    co_return fail("the Default key cannot be deleted");
  }
  const auto removed = co_await edit_config(app, [&a](AppConfig& cfg) -> Status {
    std::erase_if(cfg.keys, [&a](const ApiKey& k) { return k.id == a->id; });
    return {};
  });
  if (!removed) {
    co_return fail(removed.error());
  }
  if (auto deleted = co_await off_worker(app.vault_writer, [&app, &a] { return app.secrets.delete_key_token(a->id); }); !deleted) {
    co_return fail(deleted.error());
  }
  const auto reloaded = co_await app.reload_tokens();
  co_return reloaded ? Result<Value>{Value(nullptr)} : fail(reloaded.error());
}

Task<Result<Value>> rotate_key(App& app, const std::string& params) {
  const auto a = params_as<api_wire::IdParam>(params, "IdParam", {"id"});
  if (!a) {
    co_return fail(a.error());
  }
  auto token = co_await off_worker(app.vault_writer, [&app, &a] { return app.secrets.rotate_key_token(a->id); });
  if (!token) {
    co_return fail(token.error());
  }
  if (auto reloaded = co_await app.reload_tokens(); !reloaded) {
    co_return fail(reloaded.error());
  }
  co_return Value(std::move(*token));
}

}  // namespace sumeru::api
