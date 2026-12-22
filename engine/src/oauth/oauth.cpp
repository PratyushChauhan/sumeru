// Browser OAuth for HTTP MCP servers (port of src-tauri/src/oauth.rs): probe, sign-in, refresh.
#include "oauth/oauth.hpp"

#include "config/config.hpp"
#include "config/secrets.hpp"
#include "oauth/detail.hpp"

#include <algorithm>
#include <cctype>

namespace sumeru {
namespace {

using oauth::AuthServerMeta;
using oauth::Client;

/// @param services app services. @param call `(Secrets&) -> Result` keychain call.
/// @return awaitable of its result, run on the worker pool (Secrets calls block).
template <class F>
auto vault(Services& services, F call) {
  return off_worker(services.workers, [&secrets = services.secrets, call = std::move(call)] { return call(secrets); });
}

/// As `vault`, for calls that write.
template <class F>
auto write_vault(Services& services, F call) {
  return off_worker(services.vault_writer, [&secrets = services.secrets, call = std::move(call)] { return call(secrets); });
}

/// @param value caller input. @return it, unless absent or only whitespace.
std::optional<std::string> non_blank(std::optional<std::string> value) {
  const bool blank = !value || std::ranges::all_of(*value, [](unsigned char c) { return std::isspace(c) != 0; });
  return blank ? std::nullopt : value;
}

/// @param found discovery. @return the resource's scopes, else the authorization server's.
std::vector<std::string> scopes(const oauth::Discovery& found) {
  return found.resource.scopes_supported.empty() ? found.meta.scopes_supported : found.resource.scopes_supported;
}

/// @param services app services. @param url MCP URL. @return the host-scoped client id saved for
/// its host; nullopt when none (or the URL has no host); an error when the keychain fails.
Task<MaybeSecret> host_client_id(Services& services, const std::string& url) {
  const auto host = oauth::url_host(url);
  if (!host) {
    co_return std::nullopt;
  }
  co_return co_await vault(services, [&host](Secrets& s) { return s.oauth_host_client_id(*host); });
}

/// @param services app services. @param url MCP URL. @param mcp_id MCP id. @param meta AS
/// metadata. @param client_id supplied id. @param client_secret supplied secret.
/// @return the user's own, saved, host-scoped or newly registered (DCR) client.
Task<Result<Client>> resolve_client(Services& services, const std::string& url, const std::string& mcp_id,
                                    const AuthServerMeta& meta, std::optional<std::string> client_id,
                                    std::optional<std::string> client_secret) {
  const auto saved_id = co_await vault(services, [&mcp_id](Secrets& s) { return s.oauth_client_id(mcp_id); });
  if (!saved_id) {
    co_return fail(saved_id.error());
  }
  if (client_id || *saved_id) {
    MaybeSecret saved_secret{std::nullopt};
    if (!client_secret) {
      saved_secret = co_await vault(services, [&mcp_id](Secrets& s) { return s.oauth_client_secret(mcp_id); });
    }
    if (!saved_secret) {
      co_return fail(saved_secret.error());
    }
    auto id = client_id ? std::move(*client_id) : saved_id->value_or("");
    auto secret = oauth::secret_for_client_id(id, std::move(client_secret), client_id ? *saved_id : std::optional<std::string>{id},
                                              std::move(*saved_secret));
    auto callback = client_id ? MaybeSecret{std::string{kRedirectUri}}
                              : co_await vault(services, [&mcp_id](Secrets& s) { return s.oauth_client_callback(mcp_id); });
    if (!callback) {
      co_return fail(callback.error());
    }
    co_return Client{.id = std::move(id), .secret = std::move(secret), .callback = std::move(*callback)};
  }
  const auto host_id = co_await host_client_id(services, url);
  if (!host_id) {
    co_return fail(host_id.error());
  }
  if (*host_id) {
    const auto host = oauth::url_host(url).value_or("");
    MaybeSecret secret{client_secret};
    if (!client_secret) {
      secret = co_await vault(services, [&host](Secrets& s) { return s.oauth_host_client_secret(host); });
    }
    if (!secret) {
      co_return fail(secret.error());
    }
    co_return Client{.id = **host_id, .secret = std::move(*secret)};
  }
  if (meta.registration_endpoint) {
    co_return co_await oauth::register_client(services, *meta.registration_endpoint, std::nullopt);
  }
  co_return fail(
      "this server does not support automatic registration. Add your OAuth Client ID under Advanced (bring your own "
      "app), then Sign in again");
}

/// Providers only redirect to registered addresses, so ending a sign-in at `request.callback` may
/// take a new client. @param services app services. @param request sign-in request. @param meta AS metadata.
/// @return that client; nullopt to use the usual one (it already covers the address, it is the user's
/// own app, or the provider refused the address: then the sign-in ends at kRedirectUri).
Task<std::optional<Client>> remote_client(Services& services, const AuthorizeRequest& request, const AuthServerMeta& meta) {
  if (!request.callback || !meta.registration_endpoint || non_blank(request.client_id)) {
    co_return std::nullopt;
  }
  const auto covers = co_await vault(services, [&request](Secrets& s) { return s.oauth_client_callback(request.mcp_id); });
  const auto secret = co_await vault(services, [&request](Secrets& s) { return s.oauth_client_secret(request.mcp_id); });
  if (!covers || !secret || *covers == request.callback || *covers == kRedirectUri || (!*covers && *secret)) {
    co_return std::nullopt;
  }
  auto client = co_await oauth::register_client(services, *meta.registration_endpoint, request.callback);
  if (!client) {
    log_error("the provider refused the sign-in address", client.error());
    co_return std::nullopt;
  }
  co_return std::move(*client);
}

/// @param services app services. @param request sign-in request. @param meta AS metadata.
/// @return the client to sign in with; an error when resolving fails or a required secret is missing.
Task<Result<Client>> checked_client(Services& services, const AuthorizeRequest& request, const AuthServerMeta& meta) {
  if (auto remote = co_await remote_client(services, request, meta)) {
    co_return std::move(*remote);
  }
  auto client_id = non_blank(request.client_id);
  const bool own_client = client_id.has_value();
  auto client = co_await resolve_client(services, request.url, request.mcp_id, meta, std::move(client_id),
                                        non_blank(request.client_secret));
  if (client && oauth::client_secret_required(meta.token_endpoint_auth_methods_supported,
                                              meta.registration_endpoint && !own_client) &&
      client->secret.value_or("").empty()) {
    co_return fail("this MCP requires an OAuth client secret");
  }
  co_return client;
}

/// @param services app services. @param url MCP URL. @param mcp_id MCP id. @param client client.
/// @return ok after saving the client for the MCP (and, best effort, for its host).
Task<Status> persist_client(Services& services, const std::string& url, const std::string& mcp_id, const Client& client) {
  const auto secret = client.secret ? std::optional<std::string_view>{*client.secret} : std::nullopt;
  const auto saved = co_await write_vault(services, [&](Secrets& s) { return s.store_oauth_client(mcp_id, client.id, secret, client.callback); });
  if (!saved) {
    co_return fail(saved.error());
  }
  if (const auto host = oauth::url_host(url)) {
    // Host reuse is a convenience; the per-MCP client above is what sign-in depends on.
    const auto shared = co_await write_vault(services, [&](Secrets& s) { return s.store_oauth_host_client(*host, client.id, secret); });
    log_err("can't save the OAuth client for the host", shared);
  }
  co_return Status{};
}

/// @param services app services. @return after saving held tokens; a failure is logged (they stay
/// usable, and the next vault write tries again).
Task<void> save_held(Services services) {
  log_err("can't save a renewed sign-in", co_await write_vault(services, [](Secrets& s) { return s.save_held(); }));
}

/// Another Sumeru process (mcp-stdio) may have renewed the sign-in first, retiring our refresh token.
/// @param services app services. @param mcp_id MCP id. @param used the refresh token that was rejected.
/// @return true when the stored one is newer (its bearer is too).
Task<bool> renewed_elsewhere(Services& services, const std::string& mcp_id, const std::string& used) {
  const auto now = co_await vault(services, [&](Secrets& s) {
    const auto reread = s.reload_soon(services.vault_writer);
    return reread ? s.oauth_refresh(mcp_id) : fail(reread.error());
  });
  co_return now && *now && **now != used;
}

/// @param error why a refresh failed. @param refused whether the provider refused it: only then does the
/// user have to sign in again; anything else may work next time. @return the error for the user.
std::unexpected<std::string> not_renewed(const std::string& error, bool refused = false) {
  return fail(std::string{refused ? kExpired : "couldn't renew the sign-in"} + " (" + error + ")");
}

/// The PKCE secrets and URL of one browser round trip.
struct Round {
  std::string redirect{};
  std::string verifier{};
  std::string state{};
  std::string url{};
};

/// @param found discovery. @param client client. @param request sign-in request.
/// @return a fresh verifier and state and the authorize URL; an error when RNG or the URL fails.
Result<Round> start_round(const oauth::Discovery& found, const Client& client, const AuthorizeRequest& request) {
  auto verifier = oauth::random_token(32);
  auto state = oauth::random_token(24);
  if (!verifier || !state) {
    return fail(verifier ? state.error() : verifier.error());
  }
  auto redirect = request.callback && client.callback == request.callback ? *request.callback : std::string{kRedirectUri};
  auto url = oauth::build_authorize_url({.endpoint = found.meta.authorization_endpoint, .client_id = client.id,
                                         .scopes = scopes(found), .challenge = oauth::pkce_challenge(*verifier),
                                         .state = *state, .resource = request.url, .fresh_login = request.fresh_login,
                                         .redirect = redirect});
  if (!url) {
    return fail(url.error());
  }
  return Round{.redirect = std::move(redirect), .verifier = std::move(*verifier), .state = std::move(*state), .url = std::move(*url)};
}

/// @param services app services. @param request sign-in request. @param found discovery.
/// @param sign_in URL receiver. @return ok after the code is exchanged and everything is saved.
Task<Status> sign_in_with(Services& services, const AuthorizeRequest& request, const oauth::Discovery& found,
                          SignInChannel* sign_in) {
  const auto& methods = found.meta.code_challenge_methods_supported;
  if (!methods.empty() && !std::ranges::any_of(methods, [](std::string m) {
        std::ranges::transform(m, m.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        return m == "S256";
      })) {
    co_return fail("authorization server does not support PKCE S256");
  }
  const auto client = co_await checked_client(services, request, found.meta);
  if (!client) {
    co_return fail(client.error());
  }
  auto round = start_round(found, *client, request);
  if (!round) {
    co_return fail(round.error());
  }
  const auto code = co_await oauth::wait_for_code(services, round->url, round->state, request.open_browser, sign_in);
  if (!code) {
    co_return fail(code.error());
  }
  oauth::Form form{{"grant_type", "authorization_code"}, {"code", *code}, {"redirect_uri", round->redirect},
                   {"client_id", client->id}, {"code_verifier", round->verifier}, {"resource", request.url}};
  if (client->secret) {
    form.emplace_back("client_secret", *client->secret);
  }
  const auto tokens = co_await oauth::token_request(services, found.meta.token_endpoint, std::move(form));
  if (!tokens) {
    co_return fail(tokens.error());
  }
  if (auto saved = co_await persist_client(services, request.url, request.mcp_id, *client); !saved) {
    co_return saved;
  }
  services.secrets.hold_tokens(request.mcp_id, tokens->access_token, tokens->refresh_token);
  co_return co_await write_vault(services, [](Secrets& s) { return s.save_held(); });
}

}  // namespace

// cppcheck-suppress passedByValue -- a coroutine must own its arguments across suspensions
Task<Result<AuthProbe>> probe(Services& services, std::string url, std::optional<std::string> mcp_id) {
  if (auto valid = validate_http_url(url); !valid) {
    co_return fail(valid.error());
  }
  bool connected = false;
  if (mcp_id && !mcp_id->empty()) {
    const auto present = co_await vault(services, [&mcp_id](Secrets& s) { return s.oauth_session_present(*mcp_id); });
    if (!present) {
      co_return fail(present.error());
    }
    connected = *present;
  }
  const auto found = co_await oauth::discover(services, url);
  if (!found) {
    co_return fail(found.error());
  }
  if (!*found) {
    co_return AuthProbe{.label = "Sign in", .authorization_server = {}, .scopes = {}, .connected = connected};
  }
  const auto& meta = (*found)->meta;
  MaybeSecret saved{std::nullopt};
  if (mcp_id && !mcp_id->empty()) {
    saved = co_await vault(services, [&mcp_id](Secrets& s) { return s.oauth_client_id(*mcp_id); });
  }
  if (saved && !*saved) {
    saved = co_await host_client_id(services, url);
  }
  if (!saved) {
    co_return fail(saved.error());
  }
  const bool supports_dcr = meta.registration_endpoint.has_value();
  co_return AuthProbe{.oauth = true, .label = oauth::sign_in_label(url, (*found)->resource.resource_name),
                      .authorization_server = (*found)->resource.authorization_servers.front(),
                      .scopes = scopes(**found), .supports_dcr = supports_dcr,
                      .needs_client_id = !supports_dcr && !*saved, .has_saved_client = saved->has_value(),
                      .connected = connected};
}

// cppcheck-suppress passedByValue -- a coroutine must own its arguments across suspensions
Task<Status> authorize(Services& services, AuthorizeRequest request, SignInChannel* sign_in) {
  // With exceptions off a cancelled coroutine aborts at its next co_await: turn that off (for the
  // caller too, see oauth.hpp) and stop on cancellation explicitly instead.
  co_await asio::this_coro::throw_if_cancelled(false);
  if (auto valid = validate_http_url(request.url); !valid) {
    co_return valid;
  }
  if (!non_blank(request.mcp_id)) {
    co_return fail("mcp id is required");
  }
  const auto guard = co_await services.sign_ins.lock(AsyncMutex::Clock::duration::max());
  if (!guard) {
    const auto cancel = co_await asio::this_coro::cancellation_state;
    co_return fail(cancel.cancelled() != asio::cancellation_type::none ? "sign-in cancelled" : "too many sign-ins waiting");
  }
  const auto found = co_await oauth::discover(services, request.url);
  if (!found) {
    co_return fail(found.error());
  }
  if (!*found) {
    co_return fail("this MCP does not advertise OAuth");
  }
  co_return co_await sign_in_with(services, request, **found, sign_in);
}

// cppcheck-suppress passedByValue -- a coroutine must own its arguments across suspensions
Task<Result<bool>> refresh(Services& services, std::string url, std::string mcp_id) {
  const auto token = co_await vault(services, [&mcp_id](Secrets& s) { return s.oauth_refresh(mcp_id); });
  MaybeSecret client_id{std::nullopt};
  if (token) {
    client_id = co_await vault(services, [&mcp_id](Secrets& s) { return s.oauth_client_id(mcp_id); });
  }
  if (!token || !client_id) {
    co_return not_renewed(token ? client_id.error() : token.error());
  }
  if (!*token || !*client_id) {
    co_return false;
  }
  const auto found = co_await oauth::discover(services, url);
  if (!found || !*found) {
    co_return found ? not_renewed("this MCP no longer advertises OAuth", true) : not_renewed(found.error());
  }
  oauth::Form form{{"grant_type", "refresh_token"}, {"refresh_token", **token}, {"client_id", **client_id}, {"resource", url}};
  const auto secret = co_await vault(services, [&mcp_id](Secrets& s) { return s.oauth_client_secret(mcp_id); });
  if (!secret) {
    co_return not_renewed(secret.error());
  }
  if (*secret) {
    form.emplace_back("client_secret", **secret);
  }
  const auto tokens = co_await oauth::token_request(services, (*found)->meta.token_endpoint, std::move(form));
  if (!tokens) {
    co_return co_await renewed_elsewhere(services, mcp_id, **token) ? Result<bool>{true} : not_renewed(tokens.error(), !tokens.error().starts_with(oauth::kUnavailable));
  }
  // Use them now and save alongside: a keychain prompt must not hold up the connection.
  services.secrets.hold_tokens(mcp_id, tokens->access_token, tokens->refresh_token);
  asio::co_spawn(services.exec, save_held(services), asio::detached);
  co_return true;
}

}  // namespace sumeru
