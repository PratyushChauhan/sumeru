#pragma once
// Browser OAuth for HTTP MCP servers: protected-resource + authorization-server discovery, PKCE
// S256, Dynamic Client Registration, a loopback callback on 127.0.0.1:7342, refresh tokens.

#include "app/services.hpp"
#include "core/async.hpp"
#include "core/core.hpp"

#include <boost/asio/experimental/channel.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sumeru {

inline constexpr std::string_view kRedirectUri = "http://127.0.0.1:7342/oauth/callback";

/// Starts a `refresh` error that only signing in again fixes.
inline constexpr std::string_view kExpired = "session expired; sign in again";

/// Receives the authorize URL so terminal callers (the CLI) can print it. Senders use try_send
/// and never wait; give it a capacity of at least 1.
using SignInChannel = asio::experimental::channel<void(boost::system::error_code, std::string)>;

/// Result of `probe_mcp_auth` (serialized to the UIs as is).
struct AuthProbe {
  bool oauth = false;
  std::string label;
  std::optional<std::string> authorization_server;
  std::vector<std::string> scopes;
  bool supports_dcr = false;  ///< the AS supports Dynamic Client Registration
  bool needs_client_id = false;
  bool has_saved_client = false;
  bool connected = false;
};

/// @param services app services. @param url MCP URL. @param mcp_id id for saved-client lookup.
/// @return the probe; an error if discovery or the keychain fails.
Task<Result<AuthProbe>> probe(Services& services, std::string url, std::optional<std::string> mcp_id);

struct AuthorizeRequest {
  std::string url;
  std::string mcp_id;
  std::optional<std::string> client_id;      ///< caller-supplied (blank = none)
  std::optional<std::string> client_secret;  ///< caller-supplied (blank = none)
  bool fresh_login = false;                  ///< adds prompt=login (another account on the same URL)
  bool open_browser = true;                  ///< false: only report the URL through `sign_in`
  std::optional<std::string> callback{};     ///< https address that reaches kRedirectUri from other devices
};

/// One browser sign-in at a time (later calls wait). Stops, closing the callback listener, when
/// its coroutine is cancelled (the CLI hung up) or after 300 s. It turns the calling coroutine's
/// throw_if_cancelled off and leaves it off: with exceptions off a cancelled caller would otherwise
/// abort at its next co_await.
/// @param services app services. @param request what to sign in to. @param sign_in receives the
/// authorize URL when not null. @return ok after the access token is stored as the bearer and any
/// refresh token and client are saved; "sign-in cancelled" when cancelled.
Task<Status> authorize(Services& services, AuthorizeRequest request, SignInChannel* sign_in);

/// @param services app services. @param url MCP URL. @param mcp_id MCP id.
/// @return true after trading the saved refresh token for a new bearer; false when no refresh
/// token or client is saved; an error starting with kExpired when the refresh is rejected.
Task<Result<bool>> refresh(Services& services, std::string url, std::string mcp_id);

}  // namespace sumeru
