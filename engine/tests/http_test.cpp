#include "net/http.hpp"
#include "net/sse.hpp"
#include "net_fixture.hpp"

#include <doctest/doctest.h>

#include <cstdlib>
#include <string>
#include <vector>

namespace sumeru {
namespace {

using namespace std::chrono_literals;
using test::Request;
using test::tcp;

TEST_CASE("fetch sends method, headers and body, and returns status, headers and body") {
  asio::io_context ctx;
  auto acceptor = test::listen(ctx);
  Request seen;
  auto handle = [&seen](tcp::socket& socket, const Request& request) -> Task<void> {
    seen = request;
    co_await test::respond(socket, 201, "hello", "text/plain", "X-Reply: Yes\r\n");
  };
  asio::co_spawn(ctx, test::serve(acceptor, handle, 1), asio::detached);
  HttpClient client{ctx.get_executor()};
  HttpRequest request{.method = boost::beast::http::verb::post, .url = test::url(acceptor, "/p?q=1"),
                      .headers = {{"X-Custom", "v"}}, .body = "payload"};
  const auto res = test::run(ctx, client.fetch(request));
  REQUIRE(res.has_value());
  CHECK(res->status == 201);
  CHECK(res->body == "hello");
  CHECK(res->header("x-reply").value_or("") == "Yes");
  CHECK_FALSE(res->header("missing").has_value());
  CHECK(seen.method() == boost::beast::http::verb::post);
  CHECK(seen.target() == "/p?q=1");
  CHECK(seen.body() == "payload");
  CHECK(seen["X-Custom"] == "v");
  CHECK(seen["Content-Length"] == "7");
  CHECK(seen["Host"].starts_with("127.0.0.1:"));
  CHECK(seen["User-Agent"].starts_with("sumeru/"));
}

TEST_CASE("fetch never follows redirects") {
  asio::io_context ctx;
  auto acceptor = test::listen(ctx);
  int hits = 0;
  auto handle = [&hits](tcp::socket& socket, const Request&) -> Task<void> {
    ++hits;
    co_await test::respond(socket, 302, "", "text/plain", "Location: /elsewhere\r\n");
  };
  asio::co_spawn(ctx, test::serve(acceptor, handle, 1), asio::detached);
  HttpClient client{ctx.get_executor()};
  const auto res = test::run(ctx, client.fetch({.url = test::url(acceptor)}));
  REQUIRE(res.has_value());
  CHECK(res->status == 302);
  CHECK(res->header("location").value_or("") == "/elsewhere");
  CHECK(hits == 1);
}

TEST_CASE("fetch caps the body, with or without Content-Length") {
  for (const bool chunked : {false, true}) {
    asio::io_context ctx;
    auto acceptor = test::listen(ctx);
    auto handle = [chunked](tcp::socket& socket, const Request&) -> Task<void> {
      if (!chunked) {
        co_await test::respond(socket, 200, std::string(100, 'x'));
        co_return;
      }
      co_await test::write_raw(socket, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n8\r\nxxxxxxxx\r\n8\r\nxxxxxxxx\r\n0\r\n\r\n");
    };
    asio::co_spawn(ctx, test::serve(acceptor, handle, 1), asio::detached);
    HttpClient client{ctx.get_executor()};
    const auto res = test::run(ctx, client.fetch({.url = test::url(acceptor), .max_body = 10}));
    REQUIRE_FALSE(res.has_value());
    CHECK(res.error() == "body too large");
  }
}

TEST_CASE("fetch times out on a silent server, and reports refused connections") {
  asio::io_context ctx;
  auto acceptor = test::listen(ctx);
  auto handle = [&ctx](tcp::socket&, const Request&) -> Task<void> { co_await test::sleep_for(ctx.get_executor(), 600ms); };
  asio::co_spawn(ctx, test::serve(acceptor, handle, 1), asio::detached);
  HttpClient client{ctx.get_executor()};
  const auto started = std::chrono::steady_clock::now();
  const auto res = test::run(ctx, client.fetch({.url = test::url(acceptor), .timeout = 150ms}));
  REQUIRE_FALSE(res.has_value());
  CHECK(res.error() == "request timed out");
  CHECK(std::chrono::steady_clock::now() - started < 2s);

  asio::io_context ctx2;
  std::string closed_url;
  {
    auto gone = test::listen(ctx2);
    closed_url = test::url(gone);
  }
  HttpClient client2{ctx2.get_executor()};
  const auto refused = test::run(ctx2, client2.fetch({.url = closed_url}));
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().starts_with("can't connect to 127.0.0.1:"));
}

TEST_CASE("fetch tries every address of a host") {
  for (const char* address : {"127.0.0.1", "::1"}) {  // localhost resolves to both; only one listens
    CAPTURE(address);
    asio::io_context ctx;
    tcp::acceptor acceptor{ctx};
    boost::system::error_code ec;
    const tcp::endpoint endpoint{asio::ip::make_address(address, ec), 0};
    if (acceptor.open(endpoint.protocol(), ec) || acceptor.bind(endpoint, ec) || acceptor.listen(1, ec)) {
      continue;  // no IPv6 loopback here (some containers)
    }
    auto handle = [](tcp::socket& socket, const Request&) -> Task<void> { co_await test::respond(socket, 200, "ok"); };
    asio::co_spawn(ctx, test::serve(acceptor, handle, 1), asio::detached);
    HttpClient client{ctx.get_executor()};
    const auto url = "http://localhost:" + std::to_string(acceptor.local_endpoint(ec).port()) + "/";
    const auto res = test::run(ctx, client.fetch({.url = url, .timeout = 5s}));
    CHECK(res.value_or(HttpResponse{}).body == "ok");
  }
}

TEST_CASE("proxy_for picks the environment's proxy unless the host is loopback or bypassed") {
  const auto via = [](const char* url, const char* bypass, const char* host) {
    const auto proxy = proxy_for({.url = url, .bypass = bypass}, host);
    return !proxy ? "error: " + proxy.error() : !*proxy ? "direct" : (*proxy)->host + ":" + (*proxy)->port + " " + (*proxy)->authorization;
  };
  CHECK(via("", "", "x.com") == "direct");
  CHECK(via("http://p:3128", "", "x.com") == "p:3128 ");
  CHECK(via("p:3128", "", "x.com") == "p:3128 ");
  CHECK(via("http://us%40er:pw@p", "", "x.com") == "p:80 Basic dXNAZXI6cHc=");
  CHECK(via("http://p:3128", "", "localhost") == "direct");
  CHECK(via("http://p:3128", "", "127.0.0.1") == "direct");
  CHECK(via("http://p:3128", "", "::1") == "direct");
  CHECK(via("http://p:3128", "a.com, .X.com", "API.x.com") == "direct");
  CHECK(via("http://p:3128", "x.com", "x.com") == "direct");
  CHECK(via("http://p:3128", "x.com", "notx.com") == "p:3128 ");
  CHECK(via("http://p:3128", "*", "x.com") == "direct");
  CHECK(via("socks5://u:secret@p:1080", "", "x.com") == "error: only http:// proxies are supported (HTTPS_PROXY or ALL_PROXY)");
  CHECK(via("http://u:secret@", "", "x.com") == "error: the proxy in HTTPS_PROXY or ALL_PROXY is not a valid URL");
}

TEST_CASE("https goes through the proxy with CONNECT; http does not") {
  asio::io_context ctx;
  auto acceptor = test::listen(ctx);
  std::vector<std::string> seen;
  unsigned status = 407;
  auto handle = [&](tcp::socket& socket, const Request& request) -> Task<void> {
    seen.push_back(std::string{request.method_string()} + " " + std::string{request.target()} + " " +
                   std::string{request["Proxy-Authorization"]});
    if (status == 407) {
      co_await test::respond(socket, status, "");
    } else {
      co_await test::write_raw(socket, "HTTP/1.1 200 OK\r\n\r\n");  // then closes: the handshake fails
    }
  };
  asio::co_spawn(ctx, test::serve(acceptor, handle, 3), asio::detached);
  boost::system::error_code ec;
  const auto port = std::to_string(acceptor.local_endpoint(ec).port());
  HttpClient client{ctx.get_executor(), {.url = "http://u:p@127.0.0.1:" + port, .bypass = ""}};
  const auto refused = test::run(ctx, client.fetch({.url = "https://mcp.invalid/x"}));
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error() == "the proxy refused to connect to mcp.invalid:443: HTTP 407");
  status = 200;
  const auto tunnelled = test::run(ctx, client.fetch({.url = "https://mcp.invalid:8443/x"}));
  REQUIRE_FALSE(tunnelled.has_value());
  CHECK(tunnelled.error().starts_with("TLS handshake with mcp.invalid:8443"));
  CHECK(test::run(ctx, client.fetch({.url = test::url(acceptor, "/plain")})).has_value());
  CHECK(seen == std::vector<std::string>{"CONNECT mcp.invalid:443 Basic dTpw", "CONNECT mcp.invalid:8443 Basic dTpw", "GET /plain "});
}

TEST_CASE("fetch rejects bad URLs and header injection") {
  asio::io_context ctx;
  HttpClient client{ctx.get_executor()};
  CHECK(test::run(ctx, client.fetch({.url = "ftp://x/"})).error_or("") == "unsupported URL scheme: ftp");
  CHECK(test::run(ctx, client.fetch({.url = "not a url"})).error_or("").starts_with("invalid URL"));
  const auto injected = test::run(ctx, client.fetch({.url = "http://127.0.0.1:1/", .headers = {{"X", "a\r\nEvil: 1"}}}));
  CHECK(injected.error_or("") == "invalid header X");
}

TEST_CASE("open streams a chunked body piece by piece and times out between chunks") {
  asio::io_context ctx;
  auto acceptor = test::listen(ctx);
  auto handle = [&ctx](tcp::socket& socket, const Request& request) -> Task<void> {
    co_await test::write_raw(socket, "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n\r\n");
    co_await test::write_raw(socket, "6\r\ndata: \r\n");
    co_await test::sleep_for(ctx.get_executor(), 50ms);
    co_await test::write_raw(socket, "2\r\nhi\r\n");
    if (request.target() == "/stall") {
      co_await test::sleep_for(ctx.get_executor(), 600ms);
    }
    co_await test::write_raw(socket, "0\r\n\r\n");
  };
  asio::co_spawn(ctx, test::serve(acceptor, handle, 2), asio::detached);
  HttpClient client{ctx.get_executor()};
  auto read_all = [&client](std::string target, std::vector<std::string>& pieces) -> Task<Result<bool>> {
    auto stream = co_await client.open({.url = std::move(target), .timeout = 300ms});
    if (!stream) {
      co_return fail(stream.error());
    }
    for (int i = 0; i < 10; ++i) {
      auto piece = co_await stream->read();
      if (!piece) {
        co_return fail(piece.error());
      }
      if (!piece->has_value()) {
        co_return stream->head().header("content-type") == "text/event-stream";
      }
      pieces.push_back(piece->value());
    }
    co_return fail("too many pieces");
  };
  std::vector<std::string> pieces;
  std::vector<std::string> stalled;
  const auto whole = test::run(ctx, read_all(test::url(acceptor, "/ok"), pieces));
  CHECK(whole.value_or(false));
  CHECK(pieces == std::vector<std::string>{"data: ", "hi"});
  const auto stall = test::run(ctx, read_all(test::url(acceptor, "/stall"), stalled));
  CHECK(stall.error_or("") == "reading the response timed out");
  CHECK(stalled.size() == 2);
}

TEST_CASE("form_encode matches application/x-www-form-urlencoded") {
  CHECK(form_encode({{"grant_type", "refresh_token"}, {"a b", "x&y=z/\xC3\xA9*-._~"}}) ==
        "grant_type=refresh_token&a+b=x%26y%3Dz%2F%C3%A9*-._%7E");
  CHECK(form_encode({}).empty());
}

TEST_CASE("SSE parser joins data lines, handles CRLF and split chunks, and caps events") {
  SseParser parser{64};
  auto first = parser.feed("event: message\r\ndata: {\"a\":\r\ndata:1}\r\n\r");
  REQUIRE(first.has_value());
  CHECK(first->size() == 1);
  CHECK(first->at(0).data == "{\"a\":\n1}");
  auto rest = parser.feed("\n: comment\nid: 7\nevent: ping\n\ndata: x\n\n");
  REQUIRE(rest.has_value());
  REQUIRE(rest->size() == 1);  // the ping event had no data
  CHECK(rest->at(0).data == "x");
  CHECK(rest->at(0).event.empty());
  CHECK_FALSE(parser.feed(std::string(65, 'x')).has_value());
}

// Real TLS against the internet: SUMERU_NET_TESTS=1 runs it (CI and offline runs skip it).
TEST_CASE("https fetch verifies certificates against the OS trust store") {
  const char* enabled = std::getenv("SUMERU_NET_TESTS");  // NOLINT(concurrency-mt-unsafe) -- read-only
  if (enabled == nullptr || std::string_view{enabled} != "1") {
    MESSAGE("skipped: set SUMERU_NET_TESTS=1");
    return;
  }
  asio::io_context ctx;
  HttpClient client{ctx.get_executor()};
  const auto ok = test::run(ctx, client.fetch({.url = "https://example.com/"}));
  CHECK_MESSAGE(ok.has_value(), ok.error_or(""));
  CHECK(ok.transform([](const HttpResponse& r) { return r.status; }).value_or(0) == 200);
  for (const auto* bad : {"https://self-signed.badssl.com/", "https://wrong.host.badssl.com/", "https://expired.badssl.com/"}) {
    const auto res = test::run(ctx, client.fetch({.url = bad}));
    CHECK_MESSAGE(!res.has_value(), bad);
    MESSAGE((std::string{bad} + ": " + res.error_or("(no error)")));
  }
}

}  // namespace
}  // namespace sumeru
