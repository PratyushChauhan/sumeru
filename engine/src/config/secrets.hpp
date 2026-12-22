#pragma once
// Secrets vault: every secret in ONE keychain item (service "sumeru", account "vault") holding a
// JSON object {user id: value}, exactly as the Rust engine stored it. The first load migrates
// legacy one-item-per-secret entries into it. `vault.lock` in the config dir serializes rewrites
// across processes. Methods may block (keychain prompts, the 10-minute vault lock) and are
// thread-safe: call reads through `off_worker(workers, ...)` and writes through the one-thread
// `vault_writer`, so writes stuck behind a prompt never use up the workers. Once the vault is
// loaded, reads come from memory and don't wait for writes.
//
// Keychain user ids (must not change):  endpoint-token (Default key token), key:<id>,
// env:<mcp>:<name>, hdr:<mcp>:<name>, hdr:<mcp>:authorization_bearer, oauth:<mcp>:client_id,
// oauth:<mcp>:client_secret, oauth:<mcp>:client_callback, oauth:<mcp>:refresh_token, oauthhost:<host>:client_id,
// oauthhost:<host>:client_secret. Each <part> escapes `%` as %25 and `:` as %3A.

#include "config/config.hpp"
#include "config/lock.hpp"
#include "core/async.hpp"
#include "core/core.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sumeru {

/// Where secrets live: the OS keychain, or process memory (`SUMERU_SECRETS=memory`, for tests).
enum class SecretBackend { keychain, memory };

/// (key id, bearer token) for every API key.
using KeyTokens = std::vector<std::pair<std::string, std::string>>;

/// An optional secret: nullopt when absent or empty. An error means the keychain failed, which is
/// never to be read as "absent" (callers would then delete or overwrite the real secret).
using MaybeSecret = Result<std::optional<std::string>>;

/// What to tell the user while `Secrets::waiting`.
inline constexpr std::string_view kKeychainPrompt =
    "Sumeru is waiting for your keychain: answer the prompt on its computer (on a Mac, choose Always Allow)";

class Secrets {
 public:
  /// @param backend keychain or memory. @param dir config dir (holds vault.lock).
  /// @param service keychain service name ("sumeru"; tests use their own).
  Secrets(SecretBackend backend, std::filesystem::path dir, std::string service = "sumeru");

  /// @return ok once the vault is re-read, picking up other processes' writes.
  Status reload();
  /// As `reload`, but a vault already loaded will do when the keychain keeps this waiting for 2 s
  /// (then `waiting()` is true).
  /// @param writer the vault writer. Blocks: call it on another thread. @return ok, or the read's error.
  Status reload_soon(asio::thread_pool& writer);

  /// @param key_id API key id. @return its token, generating and storing one when missing.
  Result<std::string> ensure_key_token(std::string_view key_id);
  /// @param key_id API key id. @return a new token (the old one stops working).
  Result<std::string> rotate_key_token(std::string_view key_id);
  /// @param key_id API key id. @return ok after deleting its token.
  Status delete_key_token(std::string_view key_id);
  /// @param config current config. @return every key's token, creating missing ones.
  Result<KeyTokens> key_tokens(const AppConfig& config);

  /// @param mcp_id MCP id. @param secrets env/header/bearer values (empty ones skipped). @return ok after one write.
  Status store(std::string_view mcp_id, const SecretMap& secrets);
  /// @param mcp_id MCP id. @param env_keys env names. @param header_keys header names.
  /// @param bearer also delete the bearer. @return ok when deleted or already absent.
  Status remove(std::string_view mcp_id, const std::vector<std::string>& env_keys,
                const std::vector<std::string>& header_keys, bool bearer);
  /// @param previous old record. @param next new record. @return ok after deleting secrets `next` no longer names.
  Status prune(const McpServer& previous, const McpServer& next);

  /// @param mcp_id MCP id. @param name env var. @return its value.
  MaybeSecret env(std::string_view mcp_id, std::string_view name);
  /// @param mcp_id MCP id. @param name header. @return its value.
  MaybeSecret header(std::string_view mcp_id, std::string_view name);
  /// @param mcp_id MCP id. @return its upstream bearer token.
  MaybeSecret bearer(std::string_view mcp_id);
  /// @param mcp_id MCP id. @param token new upstream bearer. @return ok after one write.
  Status store_bearer(std::string_view mcp_id, std::string_view token);

  /// @param mcp_id MCP id. @param client_id OAuth client id. @param client_secret empty or absent removes it.
  /// @param callback `Client::callback`, if any. @return ok after one write.
  Status store_oauth_client(std::string_view mcp_id, std::string_view client_id,
                            std::optional<std::string_view> client_secret, const std::optional<std::string>& callback = std::nullopt);
  MaybeSecret oauth_client_callback(std::string_view mcp_id);
  MaybeSecret oauth_client_id(std::string_view mcp_id);
  MaybeSecret oauth_client_secret(std::string_view mcp_id);
  /// @param host URL host. Otherwise as store_oauth_client, for the host-scoped client.
  Status store_oauth_host_client(std::string_view host, std::string_view client_id,
                                 std::optional<std::string_view> client_secret);
  MaybeSecret oauth_host_client_id(std::string_view host);
  MaybeSecret oauth_host_client_secret(std::string_view host);
  /// @param mcp_id MCP id. @param refresh_token token. @return ok after one write.
  Status store_oauth_refresh(std::string_view mcp_id, std::string_view refresh_token);
  MaybeSecret oauth_refresh(std::string_view mcp_id);
  /// Makes renewed tokens usable at once, before they are saved: the provider has already retired the
  /// old ones. Doesn't block. They go out with the next write, and again after a failed one.
  /// @param mcp_id MCP id. @param access new bearer. @param refresh new refresh token, if rotated.
  void hold_tokens(std::string_view mcp_id, const std::string& access, const std::optional<std::string>& refresh);
  /// @return ok after one write of everything held.
  Status save_held() { return edit_vault({}); }
  /// @return true when the keychain (or another process using it) has kept a call waiting for 2 s:
  /// almost always an unanswered prompt.
  [[nodiscard]] bool waiting() const;

  /// @param mcp_id MCP id. @return true when a bearer or refresh token is stored.
  Result<bool> oauth_session_present(std::string_view mcp_id);
  /// @param mcp_id MCP id. @return ok after deleting its OAuth client and refresh token.
  Status delete_oauth(std::string_view mcp_id);

 private:
  friend struct SecretsTestPeer;  // tests reach the memory store to stage legacy items and failures
  /// (user id, value) to set, or nullopt to delete.
  using Edits = std::vector<std::pair<std::string, std::optional<std::string>>>;
  using Vault = std::map<std::string, std::string>;

  /// The right to touch the stored vault. Move-only.
  struct StoreLock {
    /// @param secrets whose store to lock (waits for this process's other users of it).
    explicit StoreLock(Secrets& secrets);
    StoreLock(StoreLock&&) = default;
    StoreLock& operator=(StoreLock&&) = delete;
    StoreLock(const StoreLock&) = delete;
    StoreLock& operator=(const StoreLock&) = delete;
    ~StoreLock();
    std::unique_lock<std::mutex> held;
    std::optional<FileLock> file{};  ///< `vault.lock` (keychain backend only)
    std::atomic<std::int64_t>* since;
  };

  /// @return the store, with `vault.lock` (waits 10 minutes at most).
  Result<StoreLock> lock_vault();
  /// @param map a vault just read or written. @return nothing; it is now the cache, plus what is held.
  void set_cache(Vault map);
  /// @return every secret from the `vault` item, migrating legacy items first. Caller holds lock_vault.
  Result<Vault> load_vault();
  /// @param user user id. @return its non-empty value from the cache (loaded when cold).
  MaybeSecret vault_get(const std::string& user);
  /// @param edits changes applied to a fresh read. @return ok after at most one write.
  Status edit_vault(const Edits& edits);
  // Raw items of `service_` in the backend: keychain items, or `memory_` keyed by account.
  /// @param account item account. @return its value; nullopt when absent.
  Result<std::optional<std::string>> item_get(const std::string& account) const;
  /// @param account item account. @param value new value. @return ok once written.
  Status item_set(const std::string& account, const std::string& value);
  /// @param account item account. @return ok once absent.
  Status item_remove(const std::string& account);
  /// @return every item account of `service_`.
  Result<std::vector<std::string>> item_accounts() const;

  // Lock order: store_, vault.lock, mutex_. store_ guards the keychain and memory_, and is held across
  // prompts; mutex_ guards cache_ and unsaved_, and never is.
  SecretBackend backend_;
  std::filesystem::path dir_;
  std::string service_;
  std::mutex store_;
  std::atomic<std::int64_t> since_{0};  ///< steady clock ms when store_ was taken; 0 when free
  mutable std::mutex mutex_;
  std::optional<Vault> cache_;
  Vault unsaved_;  ///< held tokens not yet stored
  Vault memory_;
};

}  // namespace sumeru
