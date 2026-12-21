#pragma once
// Secrets vault: every secret in ONE keychain item (service "sumeru", account "vault") holding a
// JSON object {user id: value}, exactly as the Rust engine stored it. The first load migrates
// legacy one-item-per-secret entries into it. `vault.lock` in the config dir serializes rewrites
// across processes. All methods block (keychain prompts, the 10-minute vault lock) and are
// thread-safe: call them through `off_worker` from the engine thread.
//
// Keychain user ids (must not change):  endpoint-token (Default key token), key:<id>,
// env:<mcp>:<name>, hdr:<mcp>:<name>, hdr:<mcp>:authorization_bearer, oauth:<mcp>:client_id,
// oauth:<mcp>:client_secret, oauth:<mcp>:refresh_token, oauthhost:<host>:client_id,
// oauthhost:<host>:client_secret. Each <part> escapes `%` as %25 and `:` as %3A.

#include "config/config.hpp"
#include "core/core.hpp"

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

class Secrets {
 public:
  /// @param backend keychain or memory. @param dir config dir (holds vault.lock).
  /// @param service keychain service name ("sumeru"; tests use their own).
  Secrets(SecretBackend backend, std::filesystem::path dir, std::string service = "sumeru");

  /// @return ok once the vault is re-read, picking up other processes' writes.
  Status reload();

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
  /// @return ok after one write.
  Status store_oauth_client(std::string_view mcp_id, std::string_view client_id,
                            std::optional<std::string_view> client_secret);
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
  /// @param mcp_id MCP id. @return true when a bearer or refresh token is stored.
  Result<bool> oauth_session_present(std::string_view mcp_id);
  /// @param mcp_id MCP id. @return ok after deleting its OAuth client id, secret and refresh token.
  Status delete_oauth(std::string_view mcp_id);

 private:
  // Implementation-owned (config module): the cached vault, its mutex, the memory store.
  SecretBackend backend_;
  std::filesystem::path dir_;
  std::string service_;
  std::mutex mutex_;
  std::optional<std::map<std::string, std::string>> cache_;
  std::map<std::string, std::string> memory_;
};

}  // namespace sumeru
