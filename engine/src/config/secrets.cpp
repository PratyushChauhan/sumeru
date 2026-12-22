// Secrets vault: the vault functions of src-tauri/src/config.rs (load_vault, vault_get, edit_vault).
#include "config/secrets.hpp"

#include "config/keychain.hpp"
#include "core/json.hpp"

#include <algorithm>
#include <chrono>
#include <future>
#include <memory>
#include <utility>
#include <variant>

namespace sumeru {
namespace {

/// Keychain user of the legacy Default key token.
constexpr std::string_view kTokenUser = "endpoint-token";
/// Keychain user of the one item holding every secret as a JSON map (user id -> value).
constexpr std::string_view kVaultUser = "vault";
/// Longest wait for `vault.lock`: covers a slow migration prompt in another process.
constexpr std::chrono::minutes kVaultWait{10};
/// A keychain call normally takes milliseconds; past this it is waiting for a person.
constexpr std::chrono::milliseconds kPromptAfter{2000};

/// @return the steady clock in ms.
std::int64_t steady_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

/// @param value user-id fragment. @return it with `%` as %25 and `:` as %3A.
std::string encode_part(std::string_view value) {
  std::string out;
  for (const char c : value) {
    out += c == '%' ? "%25" : c == ':' ? "%3A" : std::string(1, c);
  }
  return out;
}

/// @param kind env, hdr, oauth or oauthhost. @param owner mcp id or host. @param key name.
/// @return the user id `<kind>:<owner>:<key>`, parts escaped.
std::string secret_user(std::string_view kind, std::string_view owner, std::string_view key) {
  return std::string{kind} + ":" + encode_part(owner) + ":" + encode_part(key);
}

/// @param key_id API key id. @return its token's user id (Default keeps the legacy one).
std::string token_user(std::string_view key_id) {
  return key_id == kDefaultKeyId ? std::string{kTokenUser} : "key:" + encode_part(key_id);
}

/// @param mcp_id MCP id. @return the user id of its upstream bearer.
std::string bearer_user(std::string_view mcp_id) { return secret_user("hdr", mcp_id, "authorization_bearer"); }

/// Secret names a server record declares.
struct KeySets {
  std::vector<std::string> env;
  std::vector<std::string> headers;
  bool bearer = false;
};

/// @param server a record. @return its env keys, header keys and bearer flag.
KeySets key_sets(const McpServer& server) {
  if (const auto* io = std::get_if<StdioTransport>(&server.transport)) {
    return {io->env_keys, {}, false};
  }
  const auto* http = std::get_if<HttpTransport>(&server.transport);
  return http != nullptr ? KeySets{{}, http->header_keys, http->has_bearer} : KeySets{};
}

/// @param from names. @param keep names to leave out. @return names in `from` but not in `keep`.
std::vector<std::string> minus(const std::vector<std::string>& from, const std::vector<std::string>& keep) {
  std::vector<std::string> out;
  std::ranges::copy_if(from, std::back_inserter(out), [&](const auto& k) { return std::ranges::find(keep, k) == keep.end(); });
  return out;
}

}  // namespace

Secrets::Secrets(SecretBackend backend, std::filesystem::path dir, std::string service)
    : backend_{backend}, dir_{std::move(dir)}, service_{std::move(service)} {}

Secrets::StoreLock::StoreLock(Secrets& secrets) : held{secrets.store_}, since{&secrets.since_} { *since = steady_ms(); }

Secrets::StoreLock::~StoreLock() {
  if (held.owns_lock()) {  // not moved from
    *since = 0;
  }
}

bool Secrets::waiting() const {
  const auto since = since_.load();
  return since != 0 && steady_ms() - since > kPromptAfter.count();
}

Result<Secrets::StoreLock> Secrets::lock_vault() {
  StoreLock out{*this};
  if (backend_ == SecretBackend::keychain) {
    auto lock = lock_file(dir_, "vault.lock", kVaultWait);
    if (!lock) {
      return fail("couldn't lock the secret vault (" + lock.error().message + "); retry");
    }
    out.file.emplace(std::move(*lock));
  }
  return out;
}

Result<std::optional<std::string>> Secrets::item_get(const std::string& account) const {
  if (backend_ == SecretBackend::keychain) {
    return keychain::get(service_, account);
  }
  const auto it = memory_.find(account);
  return it == memory_.end() ? std::nullopt : std::optional{it->second};
}

Status Secrets::item_set(const std::string& account, const std::string& value) {
  if (backend_ == SecretBackend::keychain) {
    return keychain::set(service_, account, value);
  }
  memory_.insert_or_assign(account, value);
  return {};
}

Status Secrets::item_remove(const std::string& account) {
  if (backend_ == SecretBackend::keychain) {
    return keychain::remove(service_, account);
  }
  memory_.erase(account);
  return {};
}

Result<std::vector<std::string>> Secrets::item_accounts() const {
  if (backend_ == SecretBackend::keychain) {
    return keychain::accounts(service_);
  }
  std::vector<std::string> out;
  std::ranges::transform(memory_, std::back_inserter(out), [](const auto& item) { return item.first; });
  return out;
}

Result<Secrets::Vault> Secrets::load_vault() {
  const std::string vault{kVaultUser};
  const auto json = item_get(vault);
  if (!json) {
    return fail(json.error());
  }
  if (const auto& text = *json) {
    return parse_json<std::map<std::string, std::string>>(*text);
  }
  auto users = item_accounts();
  if (!users) {
    return fail(users.error());
  }
  std::erase(*users, vault);
  std::map<std::string, std::string> map;
  for (const auto& user : *users) {  // any unreadable legacy item aborts (retried next launch)
    auto value = item_get(user);
    if (!value) {
      return fail(value.error());
    }
    if (*value) {
      map.insert_or_assign(user, std::move(**value));
    }
  }
  const auto text = to_json(map);
  if (!text) {
    return fail(text.error());
  }
  if (auto written = item_set(vault, *text); !written) {
    return fail(written.error());
  }
  for (const auto& user : *users) {  // best effort, as Rust: the vault already holds the values
    log_err("delete legacy keychain item", item_remove(user));
  }
  return map;
}

void Secrets::set_cache(Vault map) {
  const std::lock_guard guard{mutex_};
  for (const auto& [user, value] : unsaved_) {
    map.insert_or_assign(user, value);
  }
  cache_ = std::move(map);
}

Status Secrets::reload() {
  const auto lock = lock_vault();
  if (!lock) {
    return fail(lock.error());
  }
  auto map = load_vault();
  if (!map) {
    return fail(map.error());
  }
  set_cache(std::move(*map));
  return {};
}

Status Secrets::reload_soon(asio::thread_pool& writer) {
  {
    const std::unique_lock guard{mutex_};
    if (!cache_) {
      return {};  // the first read loads it
    }
  }
  if (waiting()) {
    return {};
  }
  const auto done = std::make_shared<std::promise<Status>>();
  auto reloaded = done->get_future();
  asio::post(writer, [this, done] { done->set_value(reload()); });
  return reloaded.wait_for(kPromptAfter + std::chrono::milliseconds{100}) == std::future_status::ready ? reloaded.get() : Status{};
}

MaybeSecret Secrets::vault_get(const std::string& user) {
  const auto cached = [this] {
    const std::lock_guard guard{mutex_};
    return cache_.has_value();
  };
  if (!cached()) {
    const auto lock = lock_vault();
    if (!lock) {
      return fail(lock.error());
    }
    if (!cached()) {  // still cold: no other thread loaded it meanwhile
      auto map = load_vault();
      if (!map) {
        return fail(map.error());
      }
      set_cache(std::move(*map));
    }
  }
  const std::lock_guard guard{mutex_};
  if (!cache_) {
    return std::nullopt;  // unreachable: nothing clears a loaded cache
  }
  const auto it = cache_->find(user);
  return it == cache_->end() || it->second.empty() ? std::nullopt : std::optional{it->second};
}

Status Secrets::edit_vault(const Edits& edits) {
  const auto lock = lock_vault();
  if (!lock) {
    return fail(lock.error());
  }
  auto map = load_vault();
  if (!map) {
    return fail(map.error());
  }
  const auto before = *map;
  const auto held = [this] {
    const std::lock_guard guard{mutex_};
    return unsaved_;
  }();
  for (const auto& [user, value] : held) {
    map->insert_or_assign(user, value);
  }
  for (const auto& [user, value] : edits) {
    if (value) {
      map->insert_or_assign(user, *value);
    } else {
      map->erase(user);
    }
  }
  if (*map != before) {
    const auto text = to_json(*map);
    if (!text) {
      return fail(text.error());
    }
    if (auto written = item_set(std::string{kVaultUser}, *text); !written) {
      return fail(written.error());
    }
  }
  {
    const std::lock_guard guard{mutex_};
    std::erase_if(unsaved_, [&held](const auto& item) {  // keep any held since
      const auto it = held.find(item.first);
      return it != held.end() && it->second == item.second;
    });
  }
  set_cache(std::move(*map));
  return {};
}

void Secrets::hold_tokens(std::string_view mcp_id, const std::string& access, const std::optional<std::string>& refresh) {
  const std::lock_guard guard{mutex_};
  const auto hold = [this](const std::string& user, const std::string& value) {
    unsaved_.insert_or_assign(user, value);
    if (cache_) {
      cache_->insert_or_assign(user, value);
    }
  };
  hold(bearer_user(mcp_id), access);
  if (refresh) {
    hold(secret_user("oauth", mcp_id, "refresh_token"), *refresh);
  }
}

Result<std::string> Secrets::ensure_key_token(std::string_view key_id) {
  const auto token = vault_get(token_user(key_id));
  if (!token) {
    return fail(token.error());
  }
  return *token ? Result<std::string>{**token} : rotate_key_token(key_id);
}

Result<std::string> Secrets::rotate_key_token(std::string_view key_id) {
  auto token = generate_token();
  if (!token) {
    return fail(token.error());
  }
  if (auto stored = edit_vault({{token_user(key_id), *token}}); !stored) {
    return fail(stored.error());
  }
  return token;
}

Status Secrets::delete_key_token(std::string_view key_id) { return edit_vault({{token_user(key_id), std::nullopt}}); }

Result<KeyTokens> Secrets::key_tokens(const AppConfig& config) {
  KeyTokens out;
  for (const auto& key : config.keys) {
    auto token = ensure_key_token(key.id);
    if (!token) {
      return fail(token.error());
    }
    out.emplace_back(key.id, std::move(*token));
  }
  return out;
}

Status Secrets::store(std::string_view mcp_id, const SecretMap& secrets) {
  Edits edits;
  const auto add = [&edits](std::string user, const std::string& value) {
    if (!value.empty()) {  // empty values are never stored
      edits.emplace_back(std::move(user), value);
    }
  };
  for (const auto& [name, value] : secrets.env) {
    add(secret_user("env", mcp_id, name), value);
  }
  for (const auto& [name, value] : secrets.headers) {
    add(secret_user("hdr", mcp_id, name), value);
  }
  add(bearer_user(mcp_id), secrets.bearer.value_or(""));
  return edit_vault(edits);
}

Status Secrets::remove(std::string_view mcp_id, const std::vector<std::string>& env_keys,
                       const std::vector<std::string>& header_keys, bool with_bearer) {
  Edits edits;
  const auto drop = [&](std::string_view kind, const std::vector<std::string>& names) {
    std::ranges::transform(names, std::back_inserter(edits), [&](const std::string& name) {
      return Edits::value_type{secret_user(kind, mcp_id, name), std::nullopt};
    });
  };
  drop("env", env_keys);
  drop("hdr", header_keys);
  if (with_bearer) {
    edits.emplace_back(bearer_user(mcp_id), std::nullopt);
  }
  return edit_vault(edits);
}

Status Secrets::prune(const McpServer& previous, const McpServer& next) {
  const auto old_keys = key_sets(previous);
  const auto new_keys = key_sets(next);
  return remove(previous.id, minus(old_keys.env, new_keys.env), minus(old_keys.headers, new_keys.headers),
                old_keys.bearer && !new_keys.bearer);
}

MaybeSecret Secrets::env(std::string_view mcp_id, std::string_view name) { return vault_get(secret_user("env", mcp_id, name)); }
MaybeSecret Secrets::header(std::string_view mcp_id, std::string_view name) { return vault_get(secret_user("hdr", mcp_id, name)); }
MaybeSecret Secrets::bearer(std::string_view mcp_id) { return vault_get(bearer_user(mcp_id)); }

Status Secrets::store_bearer(std::string_view mcp_id, std::string_view token) {
  return edit_vault({{bearer_user(mcp_id), std::string{token}}});
}

namespace {
/// @param kind oauth or oauthhost. @param owner mcp id or host. @param id client id.
/// @param secret client secret; empty or absent removes the stored one. @return the vault edits.
std::vector<std::pair<std::string, std::optional<std::string>>> client_edits(std::string_view kind, std::string_view owner,
                                                                             std::string_view id,
                                                                             std::optional<std::string_view> secret) {
  const bool keep = secret && !secret->empty();
  return {{secret_user(kind, owner, "client_id"), std::string{id}},
          {secret_user(kind, owner, "client_secret"), keep ? std::optional{std::string{*secret}} : std::nullopt}};
}
}  // namespace

Status Secrets::store_oauth_client(std::string_view mcp_id, std::string_view client_id,
                                   std::optional<std::string_view> client_secret, const std::optional<std::string>& callback) {
  auto edits = client_edits("oauth", mcp_id, client_id, client_secret);
  edits.emplace_back(secret_user("oauth", mcp_id, "client_callback"), callback);
  return edit_vault(edits);
}
MaybeSecret Secrets::oauth_client_callback(std::string_view mcp_id) {
  return vault_get(secret_user("oauth", mcp_id, "client_callback"));
}
MaybeSecret Secrets::oauth_client_id(std::string_view mcp_id) { return vault_get(secret_user("oauth", mcp_id, "client_id")); }
MaybeSecret Secrets::oauth_client_secret(std::string_view mcp_id) {
  return vault_get(secret_user("oauth", mcp_id, "client_secret"));
}

Status Secrets::store_oauth_host_client(std::string_view host, std::string_view client_id,
                                        std::optional<std::string_view> client_secret) {
  return edit_vault(client_edits("oauthhost", host, client_id, client_secret));
}
MaybeSecret Secrets::oauth_host_client_id(std::string_view host) {
  return vault_get(secret_user("oauthhost", host, "client_id"));
}
MaybeSecret Secrets::oauth_host_client_secret(std::string_view host) {
  return vault_get(secret_user("oauthhost", host, "client_secret"));
}

Status Secrets::store_oauth_refresh(std::string_view mcp_id, std::string_view refresh_token) {
  return edit_vault({{secret_user("oauth", mcp_id, "refresh_token"), std::string{refresh_token}}});
}
MaybeSecret Secrets::oauth_refresh(std::string_view mcp_id) {
  return vault_get(secret_user("oauth", mcp_id, "refresh_token"));
}

Result<bool> Secrets::oauth_session_present(std::string_view mcp_id) {
  const auto bearer_token = bearer(mcp_id);
  if (!bearer_token || *bearer_token) {
    return bearer_token ? Result<bool>{true} : fail(bearer_token.error());
  }
  const auto refresh = oauth_refresh(mcp_id);
  return refresh ? Result<bool>{refresh->has_value()} : fail(refresh.error());
}

Status Secrets::delete_oauth(std::string_view mcp_id) {
  return edit_vault({{secret_user("oauth", mcp_id, "client_id"), std::nullopt},
                     {secret_user("oauth", mcp_id, "client_secret"), std::nullopt},
                     {secret_user("oauth", mcp_id, "client_callback"), std::nullopt},
                     {secret_user("oauth", mcp_id, "refresh_token"), std::nullopt}});
}

}  // namespace sumeru
