// OAuth helpers and HTTP calls: discovery (RFC 9728 + RFC 8414), DCR, token requests, PKCE.
#include "config/config.hpp"
#include "core/json.hpp"
#include "net/http.hpp"
#include "oauth/detail.hpp"

#include <boost/beast/http/status.hpp>
#include <boost/url.hpp>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <span>

namespace sumeru::oauth {

struct RegistrationResponse {
  std::optional<std::string> client_id{};
  std::optional<std::string> client_secret{};
};

struct SlackAuthedUser {
  std::optional<std::string> access_token{};
  std::optional<std::string> refresh_token{};
};

struct TokenResponse {
  std::optional<std::string> access_token{};
  std::optional<std::string> refresh_token{};
  std::optional<bool> ok{};
  std::optional<std::string> error{};
  std::optional<std::string> error_description{};
  std::optional<SlackAuthedUser> authed_user{};
};

namespace {

namespace bhttp = boost::beast::http;

constexpr auto kTimeout = std::chrono::seconds{30};
constexpr int kMaxRedirects = 5;

/// Origin, slash-trimmed path and host of a URL, normalized as WHATWG URL parsing does.
struct UrlParts {
  std::string origin{};
  std::string path{};
  std::string host{};
};

/// @param raw absolute URL. @return its parts, or the parse error.
Result<UrlParts> url_parts(std::string_view raw) {
  const auto parsed = boost::urls::parse_uri(raw);
  if (!parsed) {
    return fail(parsed.error().message());
  }
  boost::urls::url url{*parsed};
  url.normalize();
  const std::string scheme{url.scheme()};
  std::string host{url.encoded_host()};
  std::ranges::transform(host, host.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  const std::string port{url.port()};
  const bool default_port = port.empty() || (scheme == "http" && port == "80") || (scheme == "https" && port == "443");
  std::string_view path = url.encoded_path();
  path.remove_prefix(std::min(path.find_first_not_of('/'), path.size()));
  path.remove_suffix(path.size() - std::min(path.find_last_not_of('/') + 1, path.size()));
  return UrlParts{.origin = scheme + "://" + host + (default_port ? "" : ":" + port), .path = std::string{path}, .host = host};
}

/// @param code HTTP status. @return e.g. "404 Not Found", as reqwest prints a status.
std::string status_text(unsigned code) {
  const auto status = bhttp::int_to_status(code);
  const auto reason = status == bhttp::status::unknown ? boost::core::string_view{"<unknown status code>"}
                                                       : bhttp::obsolete_reason(status);
  return std::to_string(code) + " " + std::string{reason.data(), reason.size()};
}

/// @param code HTTP status. @return true for 2xx.
bool success(unsigned code) { return code >= 200 && code < 300; }

/// @param bytes data. @return unpadded base64url.
std::string base64url(std::span<const unsigned char> bytes) {
  std::vector<unsigned char> encoded(4 * ((bytes.size() + 2) / 3) + 1);
  const int length = EVP_EncodeBlock(encoded.data(), bytes.data(), static_cast<int>(bytes.size()));
  std::string out(encoded.begin(), encoded.begin() + std::max(length, 0));
  std::ranges::replace(out, '+', '-');
  std::ranges::replace(out, '/', '_');
  std::erase(out, '=');
  return out;
}

/// @param base request URL. @param location Location header. @return the absolute redirect target.
std::optional<std::string> redirect_target(std::string_view base, std::string_view location) {
  const auto from = boost::urls::parse_uri(base);
  const auto ref = boost::urls::parse_uri_reference(location);
  boost::urls::url out;
  if (!from || !ref || !boost::urls::resolve(*from, *ref, out)) {
    return std::nullopt;
  }
  return std::string{out.buffer()};
}

/// Sends a request with the timeouts and redirect policy (at most 5, 303 and POST 301/302 become
/// GET) Rust's reqwest client used. @param services app services. @param request what to send.
/// @return the final response, or a transport error.
Task<Result<HttpResponse>> send(Services& services, HttpRequest request) {
  request.timeout = kTimeout;
  for (int hop = 0; hop <= kMaxRedirects; ++hop) {
    auto response = co_await services.http.fetch(request);
    const auto status = response ? response->status : 0;
    if (!response || (status != 301 && status != 302 && status != 303 && status != 307 && status != 308)) {
      co_return response;
    }
    const auto next = redirect_target(request.url, response->header("Location").value_or(""));
    if (!next) {
      co_return response;
    }
    if (status == 303 || (status != 307 && status != 308 && request.method == bhttp::verb::post)) {
      request.method = bhttp::verb::get;
      request.body.clear();
      std::erase_if(request.headers, [](const auto& header) { return header.first == "Content-Type"; });
    }
    request.url = *next;
  }
  co_return fail("error following redirect for url (" + request.url + "): too many redirects");
}

/// @param services app services. @param url where to. @return the response to a GET.
Task<Result<HttpResponse>> get(Services& services, std::string url) {
  co_return co_await send(services, HttpRequest{.url = std::move(url)});
}

/// @param body AS metadata JSON. @return the metadata, or a parse/missing-endpoint error.
Result<AuthServerMeta> parse_meta(std::string_view body) {
  auto meta = parse_json<AuthServerMeta>(body);
  if (meta && meta->authorization_endpoint.empty()) {
    return fail("missing field `authorization_endpoint`");
  }
  if (meta && meta->token_endpoint.empty()) {
    return fail("missing field `token_endpoint`");
  }
  return meta;
}

/// @param services app services. @param candidates metadata URLs in order. @return the first
/// that answers 2xx with authorization servers; nullopt when none does.
Task<std::optional<ProtectedResource>> first_resource(Services& services, std::vector<std::string> candidates) {
  for (auto& candidate : candidates) {  // at most 3
    const auto response = co_await get(services, std::move(candidate));
    if (!response || !success(response->status)) {
      continue;  // not advertised here: try the next one
    }
    auto body = parse_json<ProtectedResource>(response->body);
    if (body && !body->authorization_servers.empty()) {
      co_return std::move(*body);
    }
  }
  co_return std::nullopt;
}

/// @param parsed token endpoint response. @param status its HTTP status. @param body its text.
/// @return the issued tokens, or the provider's error.
Result<IssuedTokens> issued(TokenResponse parsed, unsigned status, const std::string& body) {
  if (parsed.ok == false || parsed.error) {
    const auto detail = parsed.error_description ? *parsed.error_description : parsed.error.value_or(body);
    return fail("token exchange failed: " + redact(detail));
  }
  if (!success(status) && !parsed.access_token) {
    return fail("token exchange HTTP " + status_text(status) + ": " + redact(body));
  }
  const SlackAuthedUser user = parsed.authed_user.value_or(SlackAuthedUser{});
  auto access = parsed.access_token ? parsed.access_token : user.access_token;
  if (!access) {
    return fail("token response missing access_token");
  }
  return IssuedTokens{.access_token = std::move(*access),
                      .refresh_token = parsed.refresh_token ? parsed.refresh_token : user.refresh_token};
}

}  // namespace

Result<std::vector<std::string>> discovery_urls(std::string_view mcp_url) {
  const auto parts = url_parts(mcp_url);
  if (!parts) {
    return fail(parts.error());
  }
  std::vector<std::string> out;
  if (parts->host.find("slack") != std::string::npos) {
    out.emplace_back("https://mcp.slack.com/.well-known/oauth-protected-resource");
  }
  if (!parts->path.empty()) {
    out.push_back(parts->origin + "/.well-known/oauth-protected-resource/" + parts->path);
  }
  out.push_back(parts->origin + "/.well-known/oauth-protected-resource");
  const auto repeats = std::ranges::unique(out);
  out.erase(repeats.begin(), repeats.end());
  return out;
}

Result<std::string> auth_server_metadata_url(std::string_view issuer) {
  const auto parts = url_parts(issuer);
  if (!parts) {
    return fail(parts.error());
  }
  const auto base = parts->origin + "/.well-known/oauth-authorization-server";
  return parts->path.empty() ? base : base + "/" + parts->path;
}

std::optional<std::string> url_host(std::string_view url) {
  auto parts = url_parts(url);
  return parts && !parts->host.empty() ? std::optional<std::string>{std::move(parts->host)} : std::nullopt;
}

std::string sign_in_label(std::string_view url, const std::optional<std::string>& resource_name) {
  if (url_host(url).value_or("").find("slack") != std::string::npos) {
    return "Sign in with Slack";
  }
  if (resource_name && !resource_name->empty()) {
    return "Sign in with " + *resource_name;
  }
  return "Sign in";
}

bool client_secret_required(const std::vector<std::string>& methods, bool dcr_client) {
  if (methods.empty() || dcr_client) {
    return false;
  }
  const bool allows_none = std::ranges::contains(methods, std::string_view{"none"});
  const bool wants_secret = std::ranges::any_of(methods, [](const std::string& m) { return m.contains("client_secret"); });
  return wants_secret && !allows_none;
}

std::optional<std::string> secret_for_client_id(std::string_view id, std::optional<std::string> client_secret,
                                                const std::optional<std::string>& saved_id,
                                                std::optional<std::string> saved_secret) {
  if (client_secret) {
    return client_secret;
  }
  return saved_id == id ? saved_secret : std::nullopt;
}

Result<std::string> build_authorize_url(const AuthorizeUrl& in) {
  auto parsed = boost::urls::parse_uri(in.endpoint);
  if (!parsed) {
    return fail(parsed.error().message());
  }
  Form query{{"response_type", "code"}, {"client_id", in.client_id}, {"redirect_uri", in.redirect},
             {"state", in.state}, {"code_challenge", in.challenge}, {"code_challenge_method", "S256"}};
  if (!in.scopes.empty()) {
    std::string scope;
    for (const auto& s : in.scopes) {
      scope += (scope.empty() ? "" : " ") + s;
    }
    query.emplace_back("scope", scope);
  }
  query.emplace_back("resource", in.resource);
  if (in.fresh_login) {
    query.emplace_back("prompt", "login");
  }
  boost::urls::url url{*parsed};
  const std::string existing{url.encoded_query()};
  url.set_encoded_query(existing + (existing.empty() ? "" : "&") + form_encode(query));
  return std::string{url.buffer()};
}

std::string pkce_challenge(std::string_view verifier) {
  std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
  unsigned int length = 0;
  if (EVP_Digest(verifier.data(), verifier.size(), digest.data(), &length, EVP_sha256(), nullptr) != 1) {
    return {};  // only on allocation failure; the server then rejects the sign-in
  }
  return base64url(std::span{digest}.first(length));
}

Result<std::string> random_token(std::size_t bytes) {
  std::vector<unsigned char> buffer(bytes);
  if (RAND_bytes(buffer.data(), static_cast<int>(buffer.size())) != 1) {
    return fail("the system random number generator failed");
  }
  return base64url(buffer);
}

// cppcheck-suppress passedByValue -- a coroutine must own its arguments across suspensions
Task<Result<std::optional<Discovery>>> discover(Services& services, std::string url) {
  auto candidates = discovery_urls(url);
  if (!candidates) {
    co_return fail(candidates.error());
  }
  auto resource = co_await first_resource(services, std::move(*candidates));
  if (!resource) {
    co_return std::optional<Discovery>{};
  }
  const auto meta_url = auth_server_metadata_url(resource->authorization_servers.front());
  if (!meta_url) {
    co_return fail(meta_url.error());
  }
  const auto response = co_await get(services, *meta_url);
  if (!response) {
    co_return fail(redact(response.error()));
  }
  if (!success(response->status)) {
    co_return fail("authorization server metadata HTTP " + status_text(response->status));
  }
  auto meta = parse_meta(response->body);
  if (!meta) {
    co_return fail(redact(meta.error()));
  }
  co_return Discovery{.resource = std::move(*resource), .meta = std::move(*meta)};
}

// cppcheck-suppress passedByValue -- a coroutine must own its arguments across suspensions
Task<Result<Client>> register_client(Services& services, std::string endpoint, std::optional<std::string> callback) {
  Json::array_t redirects{std::string{kRedirectUri}};
  if (callback) {
    redirects.emplace_back(*callback);
  }
  auto body = to_json(Json{{"client_name", "sumeru"},
                           {"redirect_uris", std::move(redirects)},
                           {"grant_types", Json::array_t{"authorization_code", "refresh_token"}},
                           {"response_types", Json::array_t{"code"}},
                           {"token_endpoint_auth_method", "none"},
                           {"application_type", "native"}});
  if (!body) {
    co_return fail(body.error());
  }
  const auto response = co_await send(services, HttpRequest{.method = bhttp::verb::post, .url = std::move(endpoint),
                                                            .headers = {{"Content-Type", "application/json"}},
                                                            .body = std::move(*body)});
  if (!response) {
    co_return fail(redact(response.error()));
  }
  if (!success(response->status)) {
    co_return fail("client registration failed (" + status_text(response->status) + "): " + redact(response->body));
  }
  auto reg = parse_json<RegistrationResponse>(response->body);
  if (!reg || !reg->client_id) {
    co_return fail(redact(reg ? std::string{"missing field `client_id`"} : reg.error()));
  }
  co_return Client{.id = std::move(*reg->client_id), .secret = std::move(reg->client_secret), .callback = std::move(callback)};
}

// cppcheck-suppress passedByValue -- a coroutine must own its arguments across suspensions
Task<Result<IssuedTokens>> token_request(Services& services, std::string endpoint, Form form) {
  const auto response = co_await send(
      services, HttpRequest{.method = bhttp::verb::post, .url = std::move(endpoint),
                            .headers = {{"Content-Type", "application/x-www-form-urlencoded"}},
                            .body = form_encode(form)});
  if (!response || response->status == 429 || response->status >= 500) {
    co_return fail(std::string{kUnavailable} + (response ? "token exchange HTTP " + status_text(response->status) + ": " + redact(response->body)
                                                         : redact(response.error())));
  }
  auto parsed = parse_json<TokenResponse>(response->body);
  if (!parsed) {
    co_return fail(redact(parsed.error() + ": " + response->body));
  }
  co_return issued(std::move(*parsed), response->status, response->body);
}

}  // namespace sumeru::oauth
