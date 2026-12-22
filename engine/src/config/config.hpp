#pragma once
// Persisted MCP definitions (servers.json) and their validation. The JSON shape must stay
// byte-compatible with what the Rust engine wrote, so existing installs keep their config.

#include "core/core.hpp"
#include "core/json.hpp"

#include <array>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace sumeru {

/// Id of the built-in key that reaches every MCP; its token is the legacy `endpoint-token`.
inline constexpr std::string_view kDefaultKeyId = "default";
inline constexpr std::string_view kEndpointUrl = "http://127.0.0.1:7341/mcp";
inline constexpr std::string_view kBindHost = "127.0.0.1";
inline constexpr unsigned short kBindPort = 7341;

/// `{"kind": "stdio", "command", "args", "env_keys"}`: env values live in the keychain.
struct StdioTransport {
  std::string command;
  std::vector<std::string> args;
  std::vector<std::string> env_keys;
};

/// `{"kind": "http", "url", "header_keys", "has_bearer"}`: header and bearer values live in the keychain.
struct HttpTransport {
  std::string url;
  std::vector<std::string> header_keys;
  bool has_bearer = false;
};

using McpTransport = std::variant<StdioTransport, HttpTransport>;

struct McpServer {
  std::string id;
  std::string name;
  bool enabled = true;
  McpTransport transport;
};

/// How an API key's `mcp_ids` list is read.
enum class KeyMode {
  exclude,  ///< every MCP except those listed (new MCPs are reachable); the default
  include,  ///< only the MCPs listed
};

/// Endpoint API key scope; its token lives in the keychain.
struct ApiKey {
  std::string id;
  std::string name;
  KeyMode mode = KeyMode::exclude;
  std::vector<std::string> mcp_ids;
  /// Its agents may change Sumeru (`manage_sumeru`). Only the user turns this on, in the app or CLI.
  std::optional<bool> manage{};

  /// @param mcp_id an MCP id. @return true when this key may reach it.
  [[nodiscard]] bool allows(std::string_view mcp_id) const;
  /// @param mcp_id an MCP id. @param allow whether to reach it. @return nothing; scope updated for either mode.
  void set_access(std::string_view mcp_id, bool allow);
};

struct AppConfig {
  std::vector<McpServer> servers;
  std::vector<ApiKey> keys;
  /// Where a browser on another device reaches the OAuth callback, e.g. a private Tailscale address
  /// (`https://…/oauth/callback`); unset: only this computer's browser does.
  std::optional<std::string> callback_url{};

  /// @param id_or_name key id, or name ignoring case and surrounding spaces. @return the key, if any.
  [[nodiscard]] const ApiKey* find_key(std::string_view id_or_name) const;
};

/// Secret values sent with an upsert/test; stored in the keychain, never in servers.json.
struct SecretMap {
  std::map<std::string, std::string> env;
  std::map<std::string, std::string> headers;
  std::optional<std::string> bearer;
};

/// @param dir config dir. @return config from servers.json (empty when missing), with a Default
/// key inserted first when absent; or a read/parse error.
Result<AppConfig> load_config(const std::filesystem::path& dir);

/// @param dir config dir. @param config what to save. @return ok after an atomic write
/// (temp file + fsync + rename) leaving servers.json mode 0600.
Status save_config(const std::filesystem::path& dir, const AppConfig& config);

/// @param server candidate. @return ok, or "name is required", "id is required", "command is
/// required", "command must be an executable path, not a shell string", or a URL error.
Status validate_server(const McpServer& server);

/// @param config current config. @param key candidate. @return ok, or an empty/duplicate-name error.
Status validate_key(const AppConfig& config, const ApiKey& key);

/// @param config current config. @param server candidate. @param replacing whether it replaces an
/// entry. @return ok, or "duplicate mcp id" / "another MCP already uses this name".
Status validate_unique(const AppConfig& config, const McpServer& server, bool replacing);

/// @param raw URL. @return ok for https, or http on 127.0.0.1/localhost/::1, without credentials.
Status validate_http_url(std::string_view raw);

/// @param server a server. @return its transport as JSON, to notice changes that need a reconnect.
std::string transport_fingerprint(const McpServer& server);

/// @param text error text. @return the text with each value after "bearer ", "authorization=" or
/// "api_key=" (any case, up to whitespace or `"',;&`) masked as `***`.
std::string redact(std::string_view text);

/// @return 64 hex chars from 32 random bytes (OpenSSL RAND_bytes), or an error if RNG fails.
Result<std::string> generate_token();

/// @return a random RFC 4122 version-4 UUID string, or an error if RNG fails.
Result<std::string> new_uuid();

/// @param server a server. @return "stdio" or "http".
std::string_view transport_kind(const McpServer& server);

}  // namespace sumeru

template <>
struct glz::meta<sumeru::McpTransport> {
  static constexpr std::string_view tag = "kind";
  static constexpr std::array ids{"stdio", "http"};
};

template <>
struct glz::meta<sumeru::KeyMode> {
  using enum sumeru::KeyMode;
  static constexpr auto value = glz::enumerate(exclude, include);
};
