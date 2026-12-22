#pragma once
// OAuth internals shared by oauth/*.cpp and their tests (port of src-tauri/src/oauth.rs helpers).

#include "app/services.hpp"
#include "core/async.hpp"
#include "core/core.hpp"
#include "oauth/oauth.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sumeru::oauth {

/// RFC 9728 protected-resource metadata (the fields sumeru reads).
struct ProtectedResource {
  std::vector<std::string> authorization_servers{};
  std::vector<std::string> scopes_supported{};
  std::optional<std::string> resource_name{};
};

/// RFC 8414 authorization-server metadata. The two endpoints are required.
struct AuthServerMeta {
  std::string authorization_endpoint{};
  std::string token_endpoint{};
  std::optional<std::string> registration_endpoint{};
  std::vector<std::string> scopes_supported{};
  std::vector<std::string> code_challenge_methods_supported{};
  std::vector<std::string> token_endpoint_auth_methods_supported{};
};

struct Discovery {
  ProtectedResource resource{};
  AuthServerMeta meta{};
};

struct Client {
  std::string id{};
  std::optional<std::string> secret{};
  std::optional<std::string> callback{};  ///< also registered for this address; kRedirectUri: the user's own app
};

struct IssuedTokens {
  std::string access_token{};
  std::optional<std::string> refresh_token{};
};

/// Inputs of the browser authorization URL.
struct AuthorizeUrl {
  std::string endpoint{};
  std::string client_id{};
  std::vector<std::string> scopes{};
  std::string challenge{};
  std::string state{};
  std::string resource{};  ///< the MCP URL (RFC 8707 resource indicator)
  bool fresh_login = false;
  std::string redirect{kRedirectUri};
};

inline constexpr std::string_view kUnavailable = "the sign-in server is unavailable: ";

using Form = std::vector<std::pair<std::string, std::string>>;

/// @param mcp_url MCP URL. @return protected-resource metadata URLs to try, in order (Slack's
/// first for Slack hosts, then path-aware, then the origin's); an error when it doesn't parse.
Result<std::vector<std::string>> discovery_urls(std::string_view mcp_url);

/// @param issuer authorization server URL. @return its RFC 8414 metadata URL.
Result<std::string> auth_server_metadata_url(std::string_view issuer);

/// @param url any URL. @return its lowercased host (IPv6 in brackets); nullopt when it has none
/// or doesn't parse.
std::optional<std::string> url_host(std::string_view url);

/// @param url MCP URL. @param resource_name advertised name. @return the UI sign-in label.
std::string sign_in_label(std::string_view url, const std::optional<std::string>& resource_name);

/// @param methods token endpoint auth methods. @param dcr_client the client comes from DCR (not
/// the user's own). @return true when a client secret is required (DCR servers decide per client).
bool client_secret_required(const std::vector<std::string>& methods, bool dcr_client);

/// @param id client id to use. @param client_secret supplied secret. @param saved_id saved client
/// id. @param saved_secret saved secret. @return the supplied secret, else the saved one when the
/// saved id is `id`.
std::optional<std::string> secret_for_client_id(std::string_view id, std::optional<std::string> client_secret,
                                                const std::optional<std::string>& saved_id,
                                                std::optional<std::string> saved_secret);

/// @param in endpoint and parameters. @return the browser authorization URL (PKCE S256 +
/// resource indicator, `prompt=login` when fresh_login); an error when the endpoint doesn't parse.
Result<std::string> build_authorize_url(const AuthorizeUrl& in);

/// @param verifier PKCE verifier. @return its S256 challenge (base64url SHA-256).
std::string pkce_challenge(std::string_view verifier);

/// @param bytes random bytes to draw (OpenSSL RAND_bytes). @return them as unpadded base64url.
Result<std::string> random_token(std::size_t bytes);

/// @param services app services. @param url MCP URL. @return discovered metadata; nullopt when
/// the MCP doesn't advertise OAuth; an error when the authorization server metadata fails.
Task<Result<std::optional<Discovery>>> discover(Services& services, std::string url);

/// @param services app services. @param endpoint DCR registration endpoint. @param callback an address to
/// register besides kRedirectUri, if any. @return a new public client.
Task<Result<Client>> register_client(Services& services, std::string endpoint, std::optional<std::string> callback);

/// @param services app services. @param endpoint token endpoint. @param form grant fields.
/// @return the access token and any refresh token (also from Slack's `authed_user`), or a redacted error,
/// starting with kUnavailable when the provider didn't answer or failed (no reply, 429, 5xx).
Task<Result<IssuedTokens>> token_request(Services& services, std::string endpoint, Form form);

/// Serves the loopback callback on 127.0.0.1:7342 until the first callback, 300 s, or the calling
/// coroutine's cancellation; the listener closes when this returns.
/// @param services app services. @param auth_url provider URL. @param state expected state.
/// @param open_browser open it (it opens anyway when `sign_in` didn't take the URL).
/// @param sign_in receives the URL when not null. @return the authorization code.
Task<Result<std::string>> wait_for_code(Services& services, std::string auth_url, std::string state,
                                        bool open_browser, SignInChannel* sign_in);

}  // namespace sumeru::oauth
