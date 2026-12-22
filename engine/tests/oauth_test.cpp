// Port of oauth.rs tests, plus end-to-end runs against a fake authorization server + protected
// resource on loopback and the real callback listener on 127.0.0.1:7342.
#include "oauth/oauth.hpp"

#include "config/secrets.hpp"
#include "core/json.hpp"
#include "mcp_fixture.hpp"
#include "net/http.hpp"
#include "net_fixture.hpp"
#include "oauth/detail.hpp"

#include <doctest/doctest.h>

#include <boost/url.hpp>

#include <map>
#include <memory>
#include <string>

namespace sumeru {
namespace {

using Fields = std::map<std::string, std::string, std::less<>>;
using cancel_type = asio::cancellation_type;

/// @param query `a=b&c=d`, percent/plus-encoded. @return the decoded fields (last one wins).
Fields decode(std::string_view query) {
  Fields out;
  const std::string ref = "?" + std::string{query};
  const auto parsed = boost::urls::parse_relative_ref(ref);
  if (parsed) {
    for (const auto& param : parsed->params()) {  // bounded by the query
      out[param.key] = param.value;
    }
  }
  return out;
}

/// @param url absolute URL. @return its decoded query fields.
Fields query_of(std::string_view url) {
  const auto parsed = boost::urls::parse_uri(url);
  return parsed ? decode(parsed->encoded_query()) : Fields{};
}

/// Fake authorization server and protected resource on one loopback port.
struct FakeAuth {
  std::string base{};
  bool dcr = true;                        ///< advertise registration_endpoint
  std::string auth_methods = "[]";        ///< token_endpoint_auth_methods_supported
  std::string token_reply = R"({"access_token":"at","refresh_token":"rt"})";
  unsigned token_status = 200;
  Fields token_form{};                    ///< the last token request
  std::string registration{};             ///< the last DCR body
  bool loopback_only = false;             ///< refuse to register https redirect addresses

  /// @param socket connection. @param request one request. @return after answering it.
  Task<void> answer(test::tcp::socket& socket, const test::Request& request) {
    const std::string target{request.target()};
    if (target == "/.well-known/oauth-protected-resource/mcp") {
      co_await test::respond(socket, 200,
                             R"({"authorization_servers":[")" + base + R"("],"scopes_supported":["read","write"],"resource_name":"Acme"})",
                             "application/json");
    } else if (target == "/.well-known/oauth-authorization-server") {
      co_await test::respond(socket, 200,
                             R"({"authorization_endpoint":")" + base + R"(/authorize","token_endpoint":")" + base +
                                 R"(/token","code_challenge_methods_supported":["S256"],"token_endpoint_auth_methods_supported":)" +
                                 auth_methods + (dcr ? R"(,"registration_endpoint":")" + base + R"(/register"})" : "}"),
                             "application/json");
    } else if (target == "/register") {
      registration = request.body();
      const bool refused = loopback_only && registration.contains("https://");
      co_await test::respond(socket, refused ? 400 : 201, refused ? "invalid_redirect_uri" : R"({"client_id":"dcr-id"})", "application/json");
    } else if (target == "/token") {
      token_form = decode(request.body());
      if (token_form["grant_type"] == "refresh_token" && token_status == 200) {
        const bool ok = token_form["refresh_token"] == "rt" && token_form["client_id"] == "cid";
        co_await test::respond(socket, ok ? 200 : 400,
                               ok ? R"({"access_token":"new","refresh_token":"rt2"})" : R"({"error":"invalid_grant"})",
                               "application/json");
      } else {
        co_await test::respond(socket, token_status, token_reply, "application/json");
      }
    } else {
      co_await test::respond(socket, 404, "");
    }
  }
};

/// Engine services, the fake server and its accept loop.
struct Env {
  Env() {
    fake.base = test::url(acceptor, "");
    asio::co_spawn(ctx, test::serve(acceptor, [this](test::tcp::socket& s, const test::Request& r) { return fake.answer(s, r); }, 1000),
                   asio::detached);
  }
  asio::io_context ctx;
  asio::thread_pool workers{1};
  Secrets secrets{SecretBackend::memory, std::filesystem::temp_directory_path()};
  HttpClient http{ctx.get_executor()};
  AsyncMutex flows{ctx.get_executor()};
  asio::thread_pool writer{1};
  Services services{ctx.get_executor(), workers, writer, secrets, http, flows};
  test::tcp::acceptor acceptor = test::listen(ctx);
  FakeAuth fake{};
};

/// What one browser round trip saw.
template <class T>
struct Played {
  std::optional<T> outcome{};  ///< the sign-in's result
  std::string url{};           ///< the URL sent on the channel
  std::string page{};          ///< the callback page (or the fetch error)
};

/// Runs `task` (a sign-in) while playing the browser: reads the URL from the channel, then hits
/// the callback with `query` ("STATE" becomes the URL's state) or, when `query` is empty, cancels
/// the sign-in. @param services app services. @param channel the sign-in's channel. @param task
/// the sign-in. @param query callback query. @return what happened.
template <class T>
Task<Result<Played<T>>> play(Services& services, SignInChannel& channel, Task<T> task, std::string query) {
  auto played = std::make_shared<Played<T>>();
  auto done = std::make_shared<asio::steady_timer>(services.exec, std::chrono::seconds{30});
  asio::cancellation_signal signal;
  asio::co_spawn(services.exec, std::move(task),
                 asio::bind_cancellation_slot(signal.slot(), [played, done](const std::exception_ptr&, T out) {
                   played->outcome = std::move(out);
                   done->cancel();
                 }));
  auto [ec, url] = co_await channel.async_receive(use);
  if (ec) {
    co_return fail("no sign-in URL: " + ec.message());
  }
  played->url = url;
  if (query.empty()) {
    signal.emit(cancel_type::terminal);
  } else {
    if (const auto at = query.find("STATE"); at != std::string::npos) {
      query.replace(at, 5, query_of(url)["state"]);
    }
    const auto page = co_await services.http.fetch(HttpRequest{.url = std::string{kRedirectUri} + "?" + query});
    played->page = page ? page->body : page.error();
  }
  if (!played->outcome) {
    std::ignore = co_await done->async_wait(use);  // woken by the sign-in finishing (or 30 s)
  }
  co_return std::move(*played);
}

/// @return true when 127.0.0.1:7342 can be bound (no sign-in holds it).
bool callback_port_free() {
  asio::io_context ctx;
  test::tcp::acceptor holder{ctx};
  boost::system::error_code ec;
  const test::tcp::endpoint endpoint{asio::ip::address_v4::loopback(), 7342};
  std::ignore = holder.open(endpoint.protocol(), ec);
  std::ignore = holder.set_option(test::tcp::acceptor::reuse_address(true), ec);
  std::ignore = holder.bind(endpoint, ec);
  return !ec;
}

constexpr std::string_view kSignedIn = "Signed in. You can close this window and return to sumeru.";

// --- oauth.rs unit tests ---

TEST_CASE("discovery_urls_include_path_aware") {
  const auto urls = oauth::discovery_urls("https://example.com/mcp").value_or(std::vector<std::string>{});
  CHECK(std::ranges::contains(urls, std::string{"https://example.com/.well-known/oauth-protected-resource/mcp"}));
  CHECK(std::ranges::contains(urls, std::string{"https://example.com/.well-known/oauth-protected-resource"}));
  CHECK(urls.front() == "https://example.com/.well-known/oauth-protected-resource/mcp");
}

TEST_CASE("discovery_urls_prefer_slack_well_known") {
  const auto urls = oauth::discovery_urls("https://mcp.slack.com/mcp").value_or(std::vector<std::string>{});
  REQUIRE(!urls.empty());
  CHECK(urls[0] == "https://mcp.slack.com/.well-known/oauth-protected-resource");
  CHECK(urls.size() == 3);  // then the path-aware and origin URLs
}

TEST_CASE("discovery_urls normalize origin and path like the url crate") {
  const auto urls = oauth::discovery_urls("HTTPS://Example.COM:443//a/b/?q=1").value_or(std::vector<std::string>{});
  CHECK(urls == std::vector<std::string>{"https://example.com/.well-known/oauth-protected-resource/a/b",
                                         "https://example.com/.well-known/oauth-protected-resource"});
  CHECK(oauth::discovery_urls("http://127.0.0.1:8080").value_or(std::vector<std::string>{}) ==
        std::vector<std::string>{"http://127.0.0.1:8080/.well-known/oauth-protected-resource"});
  CHECK(!oauth::discovery_urls("not a url").has_value());
  CHECK(oauth::url_host("https://Example.com/x") == "example.com");
  CHECK(oauth::url_host("http://[::1]:9/x") == "[::1]");
  CHECK(!oauth::url_host("nope").has_value());
}

TEST_CASE("auth_server_metadata_url_supports_path") {
  CHECK(oauth::auth_server_metadata_url("https://mcp.slack.com") == "https://mcp.slack.com/.well-known/oauth-authorization-server");
  CHECK(oauth::auth_server_metadata_url("https://auth.example.com/tenant") ==
        "https://auth.example.com/.well-known/oauth-authorization-server/tenant");
}

TEST_CASE("pkce_challenge_is_s256_shaped") {
  CHECK(oauth::pkce_challenge("dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk") == "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM");
}

TEST_CASE("random_token is unpadded base64url of fresh bytes") {
  const auto a = oauth::random_token(32);
  const auto b = oauth::random_token(32);
  REQUIRE((a && b));
  CHECK(a->size() == 43);
  CHECK(oauth::random_token(24).value_or("").size() == 32);
  CHECK(*a != *b);
  CHECK(a->find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_") == std::string::npos);
}

TEST_CASE("slack_label") {
  CHECK(oauth::sign_in_label("https://mcp.slack.com/mcp", "Slack API") == "Sign in with Slack");
  CHECK(oauth::sign_in_label("https://example.com/mcp", "Acme") == "Sign in with Acme");
  CHECK(oauth::sign_in_label("https://example.com/mcp", "") == "Sign in");
  CHECK(oauth::sign_in_label("https://example.com/mcp", std::nullopt) == "Sign in");
}

TEST_CASE("client_secret_required_from_methods") {
  using V = std::vector<std::string>;
  CHECK(!oauth::client_secret_required(V{}, false));
  CHECK(!oauth::client_secret_required(V{"none"}, false));
  CHECK(!oauth::client_secret_required(V{"none", "client_secret_post"}, false));
  CHECK(oauth::client_secret_required(V{"client_secret_post"}, false));
  CHECK(!oauth::client_secret_required(V{"client_secret_post"}, true));
}

TEST_CASE("secret_for_client_id_only_reuses_matching_saved_secret") {
  CHECK(oauth::secret_for_client_id("new-id", std::nullopt, "old-id", "old-secret") == std::nullopt);
  CHECK(oauth::secret_for_client_id("same-id", std::nullopt, "same-id", "saved") == "saved");
  CHECK(oauth::secret_for_client_id("same-id", "explicit", "same-id", "saved") == "explicit");
}

TEST_CASE("authorize_url_includes_resource_and_pkce") {
  const auto url = oauth::build_authorize_url({.endpoint = "https://slack.com/oauth/v2_user/authorize", .client_id = "cid",
                                               .scopes = {"chat:write"}, .challenge = "challenge", .state = "state123",
                                               .resource = "https://mcp.slack.com/mcp", .fresh_login = false});
  REQUIRE(url.has_value());
  CHECK(url->starts_with("https://slack.com/oauth/v2_user/authorize?response_type=code&"));
  auto pairs = query_of(*url);
  CHECK(pairs["client_id"] == "cid");
  CHECK(pairs["code_challenge_method"] == "S256");
  CHECK(pairs["resource"] == "https://mcp.slack.com/mcp");
  CHECK(pairs["scope"] == "chat:write");
  CHECK(pairs["redirect_uri"] == kRedirectUri);
  CHECK(!pairs.contains("prompt"));
}

TEST_CASE("authorize_url_forces_login_for_another_account") {
  const auto url = oauth::build_authorize_url({.endpoint = "https://a.example/authorize?x=1", .client_id = "cid",
                                               .scopes = {"a", "b"}, .challenge = "c", .state = "s",
                                               .resource = "https://a.example/mcp", .fresh_login = true});
  auto pairs = query_of(url.value_or(""));
  CHECK(pairs["prompt"] == "login");
  CHECK(pairs["x"] == "1");  // an existing query is kept
  CHECK(pairs["scope"] == "a b");
  CHECK(url.value_or("").contains("scope=a+b"));
}

// --- discovery, DCR and token requests against the fake server ---

TEST_CASE("discover finds the protected resource and its authorization server") {
  Env env;
  const auto found = test::run(env.ctx, oauth::discover(env.services, env.fake.base + "/mcp"));
  CHECK_MESSAGE((found.has_value() && found->has_value()), found.error_or(""));
  const auto [resource, meta] = found.value_or(std::nullopt).value_or(oauth::Discovery{});
  CHECK(resource.authorization_servers == std::vector<std::string>{env.fake.base});
  CHECK(resource.resource_name == "Acme");
  CHECK(meta.token_endpoint == env.fake.base + "/token");
  CHECK(meta.registration_endpoint == env.fake.base + "/register");

  // No path-aware document for /other: the origin's own (404 here) is tried, then "no OAuth".
  const auto none = test::run(env.ctx, oauth::discover(env.services, env.fake.base + "/other"));
  CHECK((none.has_value() && !none->has_value()));
}

TEST_CASE("discover falls back to the origin document, follows redirects, and reports AS errors") {
  Env env;
  auto handle = [&env](test::tcp::socket& socket, const test::Request& request) -> Task<void> {
    const std::string target{request.target()};
    if (target == "/.well-known/oauth-protected-resource") {
      co_await test::respond(socket, 302, "", "text/plain", "Location: /moved\r\n");
    } else if (target == "/moved") {
      co_await test::respond(socket, 200, R"({"authorization_servers":[")" + env.fake.base + R"(/tenant"]})", "application/json");
    } else {
      co_await test::respond(socket, 500, "boom");
    }
  };
  auto second = test::listen(env.ctx);
  asio::co_spawn(env.ctx, test::serve(second, handle, 100), asio::detached);
  // The AS (the fake, under /tenant) has no metadata there: 404.
  const auto failed = test::run(env.ctx, oauth::discover(env.services, test::url(second, "/mcp")));
  CHECK(failed.error_or("") == "authorization server metadata HTTP 404 Not Found");
}

TEST_CASE("discover rejects metadata without a token endpoint") {
  Env env;
  auto handle = [&env](test::tcp::socket& socket, const test::Request& request) -> Task<void> {
    if (request.target() == "/.well-known/oauth-protected-resource") {
      co_await test::respond(socket, 200, R"({"authorization_servers":[")" + env.fake.base + R"("]})", "application/json");
    } else {
      co_await test::respond(socket, 200, R"({"authorization_endpoint":"https://a/authorize"})", "application/json");
    }
  };
  auto second = test::listen(env.ctx);
  env.fake.base = test::url(second, "");
  asio::co_spawn(env.ctx, test::serve(second, handle, 100), asio::detached);
  const auto failed = test::run(env.ctx, oauth::discover(env.services, env.fake.base + "/"));
  CHECK(failed.error_or("") == "missing field `token_endpoint`");
}

TEST_CASE("register_client sends a public native client and reads its id") {
  Env env;
  const auto client = test::run(env.ctx, oauth::register_client(env.services, env.fake.base + "/register", std::nullopt));
  REQUIRE_MESSAGE(client.has_value(), client.error_or(""));
  CHECK(client->id == "dcr-id");
  CHECK(!client->secret.has_value());
  const auto body = parse_json<Json>(env.fake.registration).value_or(Json{});
  CHECK(test::str(body, "client_name") == "sumeru");
  CHECK(test::str(body, "token_endpoint_auth_method") == "none");
  CHECK(test::str(body, "application_type") == "native");
  CHECK(env.fake.registration.contains(R"("redirect_uris":["http://127.0.0.1:7342/oauth/callback"])"));
  CHECK(env.fake.registration.contains(R"("grant_types":["authorization_code","refresh_token"])"));

  const auto failed = test::run(env.ctx, oauth::register_client(env.services, env.fake.base + "/nope", std::nullopt));
  CHECK(failed.error_or("") == "client registration failed (404 Not Found): ");
}

TEST_CASE("token_request reads tokens and provider errors as Rust did") {
  Env env;
  const auto token = env.fake.base + "/token";
  const auto request = [&] { return oauth::token_request(env.services, token, {{"grant_type", "authorization_code"}, {"code", "a b"}}); };
  const auto ok = test::run(env.ctx, request());
  CHECK(ok.has_value());
  CHECK(ok.value_or(oauth::IssuedTokens{}).access_token == "at");
  CHECK(ok.value_or(oauth::IssuedTokens{}).refresh_token == "rt");
  CHECK(env.fake.token_form["code"] == "a b");

  env.fake.token_reply = R"({"ok":true,"authed_user":{"access_token":"xoxp","refresh_token":"xoxe"}})";  // Slack
  const auto slack = test::run(env.ctx, request()).value_or(oauth::IssuedTokens{});
  CHECK((slack.access_token == "xoxp" && slack.refresh_token == "xoxe"));

  const std::vector<std::pair<std::string, std::string>> errors{
      {R"({"error":"invalid_grant","error_description":"code used"})", "token exchange failed: code used"},
      {R"({"ok":false})", R"(token exchange failed: {"ok":false})"},
      {R"({"error":"bad bearer abc"})", "token exchange failed: bad bearer ***"},
      {R"({"refresh_token":"x"})", "token response missing access_token"}};
  for (const auto& [reply, message] : errors) {
    env.fake.token_reply = reply;
    CHECK(test::run(env.ctx, request()).error_or("") == message);
  }
  env.fake.token_status = 500;
  env.fake.token_reply = "{}";
  CHECK(test::run(env.ctx, request()).error_or("") == "the sign-in server is unavailable: token exchange HTTP 500 Internal Server Error: {}");
  env.fake.token_reply = "oops";
  CHECK(test::run(env.ctx, request()).error_or("").ends_with(": oops"));
}

TEST_CASE("probe without OAuth offers a plain sign-in") {
  Env env;
  const auto probed = test::run(env.ctx, probe(env.services, env.fake.base + "/plain", std::nullopt));
  REQUIRE_MESSAGE(probed.has_value(), probed.error_or(""));
  CHECK(!probed->oauth);
  CHECK(probed->label == "Sign in");
  CHECK(test::run(env.ctx, probe(env.services, "http://example.com/mcp", std::nullopt)).error_or("") ==
        "plain HTTP is only allowed for loopback hosts");
}

// --- the loopback callback ---

TEST_CASE("wait_for_code returns the code, shows the page, then frees the port") {
  Env env;
  SignInChannel channel{env.ctx, 1};
  const auto played = test::run(env.ctx, play(env.services, channel,
                                              oauth::wait_for_code(env.services, "https://as.example/authorize?state=s1", "s1", false, &channel),
                                              "code=the%20code&state=STATE"));
  REQUIRE_MESSAGE(played.has_value(), played.error_or(""));
  CHECK(played->url == "https://as.example/authorize?state=s1");
  CHECK(played->page.contains(kSignedIn));
  CHECK(played->outcome.value_or(fail("none")).value_or("") == "the code");
  CHECK(callback_port_free());
}

TEST_CASE("wait_for_code rejects a state mismatch and reports provider errors") {
  Env env;
  SignInChannel channel{env.ctx, 1};
  const std::vector<std::pair<std::string, std::string>> cases{
      {"code=c&state=wrong", "oauth state mismatch"},
      {"code=c", "oauth state mismatch"},
      {"state=STATE", "missing authorization code"},
      {"error=access_denied&error_description=user+said+no", "provider error: access_denied user said no"}};
  for (const auto& [query, message] : cases) {
    const auto played = test::run(env.ctx, play(env.services, channel,
                                                oauth::wait_for_code(env.services, "https://as/a?state=s", "s", false, &channel), query));
    REQUIRE_MESSAGE(played.has_value(), played.error_or(""));
    CHECK(played->page.contains(kSignedIn));  // as Rust: the page never shows the error
    CHECK(played->outcome.value_or(Result<std::string>{}).error_or("") == message);
  }
  CHECK(callback_port_free());
}

TEST_CASE("wait_for_code stops and closes the port when cancelled") {
  Env env;
  SignInChannel channel{env.ctx, 1};
  const auto played = test::run(env.ctx, play(env.services, channel,
                                              oauth::wait_for_code(env.services, "https://as/a?state=s", "s", false, &channel), ""));
  REQUIRE_MESSAGE(played.has_value(), played.error_or(""));
  CHECK(played->outcome.value_or(Result<std::string>{}).error_or("") == "sign-in cancelled");
  CHECK(callback_port_free());
}

TEST_CASE("wait_for_code ignores other paths and reports a busy port") {
  Env env;
  SignInChannel channel{env.ctx, 1};
  auto other = [&env](SignInChannel& ch) -> Task<Result<std::string>> {
    const auto [ec, url] = co_await ch.async_receive(use);
    const auto miss = co_await env.http.fetch(HttpRequest{.url = "http://127.0.0.1:7342/elsewhere?code=c&state=s"});
    const auto post = co_await env.http.fetch(HttpRequest{.method = test::bhttp::verb::post, .url = std::string{kRedirectUri} + "?code=c&state=s"});
    co_return std::to_string(miss ? miss->status : 0) + " " + std::to_string(post ? post->status : 0) + (ec ? "!" : "");
  };
  asio::cancellation_signal signal;
  asio::co_spawn(env.ctx, oauth::wait_for_code(env.services, "u", "s", false, &channel),
                 asio::bind_cancellation_slot(signal.slot(), asio::detached));
  CHECK(test::run(env.ctx, other(channel)).value_or("") == "404 405");

  // The listener still holds the port (no callback settled it): a second one can't bind.
  const auto busy = test::run(env.ctx, oauth::wait_for_code(env.services, "u", "s", false, &channel));
  CHECK(busy.error_or("").starts_with("oauth callback bind failed: Address already in use (os error "));
  signal.emit(cancel_type::terminal);
  env.ctx.restart();
  env.ctx.poll();
  CHECK(callback_port_free());
}

// --- the full flow (needs the memory Secrets backend) ---

TEST_CASE("authorize signs in through DCR and saves the client and tokens") {
  Env env;
  SignInChannel channel{env.ctx, 1};
  const AuthorizeRequest request{.url = env.fake.base + "/mcp", .mcp_id = "acme", .client_id = " ", .client_secret = {},
                                 .fresh_login = true, .open_browser = false};
  const auto played = test::run(env.ctx, play(env.services, channel, authorize(env.services, request, &channel), "code=c&state=STATE"));
  REQUIRE_MESSAGE(played.has_value(), played.error_or(""));
  CHECK_MESSAGE(played->outcome.value_or(fail("none")).has_value(), played->outcome.value_or(fail("none")).error_or(""));
  auto url = query_of(played->url);
  CHECK(played->url.starts_with(env.fake.base + "/authorize?"));
  CHECK(url["client_id"] == "dcr-id");
  CHECK(url["scope"] == "read write");
  CHECK(url["resource"] == request.url);
  CHECK(url["prompt"] == "login");
  auto& form = env.fake.token_form;
  CHECK(form["grant_type"] == "authorization_code");
  CHECK(form["code"] == "c");
  CHECK(form["redirect_uri"] == kRedirectUri);
  CHECK(form["resource"] == request.url);
  CHECK(oauth::pkce_challenge(form["code_verifier"]) == url["code_challenge"]);
  CHECK(!form.contains("client_secret"));
  CHECK(env.secrets.bearer("acme").value_or(std::nullopt) == "at");
  CHECK(env.secrets.oauth_refresh("acme").value_or(std::nullopt) == "rt");
  CHECK(env.secrets.oauth_client_id("acme").value_or(std::nullopt) == "dcr-id");
  CHECK(env.secrets.oauth_host_client_id("127.0.0.1").value_or(std::nullopt) == "dcr-id");
  CHECK(callback_port_free());

  const auto probed = test::run(env.ctx, probe(env.services, request.url, "acme"));
  REQUIRE_MESSAGE(probed.has_value(), probed.error_or(""));
  CHECK((probed->oauth && probed->connected && probed->has_saved_client && probed->supports_dcr && !probed->needs_client_id));
  CHECK(probed->label == "Sign in with Acme");
  CHECK(probed->authorization_server == env.fake.base);
  CHECK(probed->scopes == std::vector<std::string>{"read", "write"});
}

TEST_CASE("a sign-in from another device ends at the callback address, unless the provider refuses it") {
  Env env;
  const std::string address = "https://mac.example.ts.net:7342/oauth/callback";
  CHECK(env.secrets.store_oauth_client("m", "loopback-only", std::nullopt).has_value());
  const auto sign_in = [&env](const std::optional<std::string>& callback) {  // @return the redirect_uri of the link, checked against the exchange
    SignInChannel channel{env.ctx, 1};
    const AuthorizeRequest request{.url = env.fake.base + "/mcp", .mcp_id = "m", .client_id = {}, .client_secret = {}, .open_browser = false, .callback = callback};
    env.fake.registration.clear();
    const auto played = test::run(env.ctx, play(env.services, channel, authorize(env.services, request, &channel), "code=c&state=STATE"));
    REQUIRE_MESSAGE(played.has_value(), played.error_or(""));
    CHECK(played->outcome.value_or(fail("none")).has_value());
    auto url = query_of(played->url);
    CHECK(env.fake.token_form["redirect_uri"] == url["redirect_uri"]);
    return url["redirect_uri"];
  };
  CHECK(sign_in(address) == address);  // the saved client doesn't cover it: a new one is registered
  CHECK(env.fake.registration.contains(R"("redirect_uris":["http://127.0.0.1:7342/oauth/callback",")" + address + "\"]"));
  CHECK(env.secrets.oauth_client_id("m").value_or(std::nullopt) == "dcr-id");
  CHECK(sign_in(address) == address);
  CHECK(env.fake.registration.empty());  // now it does
  CHECK(sign_in(std::nullopt) == kRedirectUri);  // the same client signs in on this computer
  CHECK(env.fake.registration.empty());

  env.fake.loopback_only = true;
  CHECK(sign_in("https://other.example.ts.net/oauth/callback") == kRedirectUri);
  env.fake.loopback_only = false;
  CHECK(env.secrets.store_oauth_client("m", "public-app", std::nullopt, std::string{kRedirectUri}).has_value());
  CHECK(sign_in(address) == kRedirectUri);  // the user's own app, saved without a secret
  CHECK(env.secrets.oauth_client_callback("m").value_or(std::nullopt) == kRedirectUri);
  CHECK(env.secrets.store_oauth_client("m", "own-app", "secret").has_value());
  CHECK(sign_in(address) == kRedirectUri);  // the user's own app only has the documented address
  CHECK(env.secrets.oauth_client_id("m").value_or(std::nullopt) == "own-app");
}

TEST_CASE("authorize uses the caller's client, requires secrets, and needs DCR otherwise") {
  Env env;
  env.fake.dcr = false;
  env.fake.auth_methods = R"(["client_secret_post"])";
  SignInChannel channel{env.ctx, 1};
  AuthorizeRequest request{.url = env.fake.base + "/mcp", .mcp_id = "own", .client_id = {}, .client_secret = {},
                           .fresh_login = false, .open_browser = false};
  const auto probed = test::run(env.ctx, probe(env.services, request.url, "own"));
  CHECK((probed.has_value() && probed->needs_client_id && !probed->supports_dcr && !probed->connected));
  CHECK(test::run(env.ctx, authorize(env.services, request, &channel)).error_or("").starts_with(
      "this server does not support automatic registration."));
  request.client_id = "mine";
  CHECK(test::run(env.ctx, authorize(env.services, request, &channel)).error_or("") == "this MCP requires an OAuth client secret");
  request.client_secret = "shh";
  const auto played = test::run(env.ctx, play(env.services, channel, authorize(env.services, request, &channel), "code=c&state=STATE"));
  REQUIRE_MESSAGE(played.has_value(), played.error_or(""));
  CHECK(played->outcome.value_or(fail("none")).has_value());
  CHECK(env.fake.token_form["client_id"] == "mine");
  CHECK(env.fake.token_form["client_secret"] == "shh");
  CHECK(env.secrets.oauth_client_secret("own").value_or(std::nullopt) == "shh");
  CHECK(env.secrets.oauth_client_callback("own").value_or(std::nullopt) == kRedirectUri);  // kept as the user's own
  request.mcp_id = " ";
  CHECK(test::run(env.ctx, authorize(env.services, request, &channel)).error_or("") == "mcp id is required");
}

TEST_CASE("authorize rejects a state mismatch and stores nothing") {
  Env env;
  SignInChannel channel{env.ctx, 1};
  const AuthorizeRequest request{.url = env.fake.base + "/mcp", .mcp_id = "mismatch", .client_id = {}, .client_secret = {},
                                 .fresh_login = false, .open_browser = false};
  const auto played = test::run(env.ctx, play(env.services, channel, authorize(env.services, request, &channel), "code=c&state=evil"));
  REQUIRE_MESSAGE(played.has_value(), played.error_or(""));
  CHECK(played->outcome.value_or(Status{}).error_or("") == "oauth state mismatch");
  CHECK(env.secrets.bearer("mismatch").value_or("x") == std::nullopt);
  CHECK(callback_port_free());
}

TEST_CASE("a cancelled authorize frees the port and lets the next sign-in run") {
  Env env;
  SignInChannel channel{env.ctx, 2};
  const AuthorizeRequest request{.url = env.fake.base + "/mcp", .mcp_id = "cancel", .client_id = {}, .client_secret = {},
                                 .fresh_login = false, .open_browser = false};
  std::optional<Status> second;
  asio::co_spawn(env.ctx, [](Services& s, AuthorizeRequest r, SignInChannel& ch) -> Task<Status> {
    co_await test::sleep_for(s.exec, std::chrono::milliseconds{100});  // the first sign-in takes the lock
    co_return co_await authorize(s, std::move(r), &ch);                // then this one waits for it
  }(env.services, request, channel), [&second](const std::exception_ptr&, Status out) { second = std::move(out); });
  auto then_await = [](Services& s, AuthorizeRequest r, SignInChannel& ch) -> Task<Status> {
    auto status = co_await authorize(s, std::move(r), &ch);
    co_await test::sleep_for(s.exec, std::chrono::milliseconds{1});  // a cancelled caller can still co_await
    co_return status;
  };
  const auto first = test::run(env.ctx, play(env.services, channel, then_await(env.services, request, channel), ""));
  REQUIRE_MESSAGE(first.has_value(), first.error_or(""));
  CHECK(first->outcome.value_or(Status{}).error_or("") == "sign-in cancelled");
  const auto next = test::run(env.ctx, [](SignInChannel& ch) -> Task<Result<std::string>> {
    auto [ec, url] = co_await ch.async_receive(use);
    co_return ec ? Result<std::string>{fail(ec.message())} : Result<std::string>{url};
  }(channel));
  CHECK(next.value_or("").contains("/authorize?"));  // the waiting sign-in got the lock and the port
}

TEST_CASE("refresh trades the saved refresh token, or says why it can't") {
  Env env;
  const auto url = env.fake.base + "/mcp";
  CHECK(test::run(env.ctx, refresh(env.services, url, "none")).value_or(true) == false);
  CHECK(env.secrets.store_oauth_client("r", "cid", std::nullopt).has_value());
  CHECK(test::run(env.ctx, refresh(env.services, url, "r")).value_or(true) == false);  // no refresh token yet
  CHECK(env.secrets.store_oauth_refresh("r", "rt").has_value());
  const auto ok = test::run(env.ctx, refresh(env.services, url, "r"));
  CHECK_MESSAGE(ok.value_or(false), ok.error_or(""));
  CHECK(env.fake.token_form["resource"] == url);
  CHECK(env.secrets.bearer("r").value_or(std::nullopt) == "new");
  CHECK(env.secrets.oauth_refresh("r").value_or(std::nullopt) == "rt2");
  const auto rejected = test::run(env.ctx, refresh(env.services, url, "r"));  // rt2 is not accepted
  CHECK(rejected.error_or("") == "session expired; sign in again (token exchange failed: invalid_grant)");
  env.fake.token_status = 503;  // an outage doesn't end the sign-in
  CHECK(test::run(env.ctx, refresh(env.services, url, "r")).error_or("").starts_with("couldn't renew the sign-in (the sign-in server is unavailable"));
  CHECK(test::run(env.ctx, refresh(env.services, env.fake.base + "/plain", "r")).error_or("") ==
        "session expired; sign in again (this MCP no longer advertises OAuth)");
}

}  // namespace
}  // namespace sumeru
