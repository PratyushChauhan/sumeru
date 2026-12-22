// HTTP/1.1 client over Beast: one connection per request (no keep-alive pool), TCP for http:,
// TLS (SNI + hostname/IP verification against the OS trust store) for https:.
#include "net/http.hpp"

#include "core/version.hpp"
#include "net/tls.hpp"

#include <boost/asio/ssl.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/url/parse.hpp>

#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <tuple>
#include <variant>
#include <vector>

namespace sumeru {

namespace beast = boost::beast;
namespace bhttp = boost::beast::http;
namespace ssl = asio::ssl;
using Clock = std::chrono::steady_clock;
using ErrorCode = boost::system::error_code;
using PlainStream = beast::tcp_stream;
using TlsStream = beast::ssl_stream<beast::tcp_stream>;
using Connection = std::variant<PlainStream, TlsStream>;
using Parser = bhttp::response_parser<bhttp::buffer_body>;

namespace {

constexpr std::size_t kHeaderLimit = std::size_t{64} << 10U;
constexpr std::size_t kChunk = std::size_t{16} << 10U;
/// Reads that only consume framing (chunk sizes, trailers) before body bytes or the end show up.
constexpr int kMaxFramingReads = 64;

struct Target {
  bool tls = false;
  std::string host{};       ///< for DNS, SNI and certificate checks (IPv6 without brackets)
  std::string port{};
  std::string authority{};  ///< Host header
  std::string path{};       ///< request target: path and query
};

/// @param url absolute http(s) URL. @return its parts, or an error for other schemes or no host.
Result<Target> parse_target(std::string_view url) {
  const auto parsed = boost::urls::parse_uri(url);
  if (!parsed) {
    return fail("invalid URL: " + parsed.error().message());
  }
  const auto scheme = parsed->scheme_id();
  if (scheme != boost::urls::scheme::http && scheme != boost::urls::scheme::https) {
    return fail("unsupported URL scheme: " + std::string{parsed->scheme()});
  }
  Target target{.tls = scheme == boost::urls::scheme::https, .host = parsed->host_address()};
  if (target.host.empty()) {
    return fail("URL has no host");
  }
  target.port = parsed->has_port() ? std::string{parsed->port()} : std::string{target.tls ? "443" : "80"};
  target.authority = parsed->encoded_host_and_port();
  target.path = parsed->encoded_path().empty() ? std::string{"/"} : std::string{parsed->encoded_path()};
  if (parsed->has_query()) {
    target.path += "?" + std::string{parsed->encoded_query()};
  }
  return target;
}

/// @param text header name or value. @return true when it has no CR, LF or NUL (header injection).
bool header_safe(std::string_view text) { return text.find_first_of(std::string_view{"\r\n\0", 3}) == std::string_view::npos; }

/// @param ec a failed operation's error. @param what the step. @return a user-facing message.
std::string describe(const ErrorCode& ec, std::string_view what) {
  if (ec == beast::error::timeout) {
    return std::string{what} + " timed out";
  }
  if (ec == bhttp::error::body_limit) {
    return "body too large";
  }
  return std::string{what} + " failed: " + ec.message();
}

/// @param exec executor. @param target where to. @param deadline connect deadline.
/// @return a connected TCP stream, or a resolve/connect error ("connect timed out").
Task<Result<PlainStream>> dial(asio::any_io_executor exec, const Target& target, Clock::time_point deadline) {
  // The resolver ignores the stream timeout, so a timer cancels it (shared: the timer's handler
  // may run after this frame is gone).
  auto resolver = std::make_shared<asio::ip::tcp::resolver>(exec);
  asio::steady_timer timer{exec, deadline};
  timer.async_wait([resolver](const ErrorCode& ec) {
    if (!ec) {
      resolver->cancel();
    }
  });
  const auto [rec, endpoints] = co_await resolver->async_resolve(target.host, target.port, use);
  timer.cancel();
  if (rec == asio::error::operation_aborted) {
    co_return fail("connect timed out");
  }
  if (rec) {
    co_return fail("can't resolve " + target.host + ": " + rec.message());
  }
  // IPv4 first, and each address gets an equal share of the time left, so a network with broken
  // IPv6 (or one dead address) can't use up the whole deadline.
  std::vector<asio::ip::tcp::endpoint> addresses(endpoints.begin(), endpoints.end());
  std::ranges::stable_partition(addresses, [](const auto& endpoint) { return endpoint.address().is_v4(); });
  ErrorCode failed = asio::error::host_not_found;
  for (std::size_t i = 0; i < addresses.size(); ++i) {
    PlainStream stream{exec};
    const auto now = Clock::now();
    stream.expires_at(now + (deadline - now) / static_cast<Clock::rep>(addresses.size() - i));
    std::tie(failed) = co_await stream.async_connect(addresses[i], use);
    if (!failed) {
      co_return stream;
    }
  }
  co_return fail(failed == beast::error::timeout ? std::string{"connect timed out"}
                                                 : "can't connect to " + target.authority + ": " + failed.message());
}

/// @param stream connected to the proxy. @param proxy it. @param target destination. @param
/// deadline limit. @return ok once the proxy tunnels the stream to the destination.
Task<Status> open_tunnel(PlainStream& stream, const Proxy& proxy, const Target& target, Clock::time_point deadline) {
  const auto to = (target.host.contains(':') ? "[" + target.host + "]" : target.host) + ":" + target.port;
  bhttp::request<bhttp::empty_body> request{bhttp::verb::connect, to, 11};
  request.set(bhttp::field::host, to);
  if (!proxy.authorization.empty()) {
    request.set(bhttp::field::proxy_authorization, proxy.authorization);
  }
  stream.expires_at(deadline);
  const auto written = co_await bhttp::async_write(stream, request, use);
  if (const auto& ec = std::get<0>(written)) {
    co_return fail(describe(ec, "proxy request"));
  }
  beast::flat_buffer buffer;
  bhttp::response_parser<bhttp::empty_body> parser;
  parser.header_limit(static_cast<std::uint32_t>(kHeaderLimit));
  parser.skip(true);  // a CONNECT reply has no body: the tunnel starts right after its head
  const auto read = co_await bhttp::async_read_header(stream, buffer, parser, use);
  if (const auto& ec = std::get<0>(read)) {
    co_return fail(describe(ec, "proxy request"));
  }
  if (const auto status = parser.get().result_int(); status < 200 || status >= 300) {
    co_return fail("the proxy refused to connect to " + to + ": HTTP " + std::to_string(status));
  }
  co_return buffer.size() == 0 ? Status{} : fail("the proxy sent data before the TLS handshake");
}

/// @param exec executor. @param settings proxy settings. @param target destination. @param deadline
/// limit. @return a stream to the target, through the proxy when one applies (https only).
Task<Result<PlainStream>> reach(asio::any_io_executor exec, const ProxySettings& settings, const Target& target,
                                Clock::time_point deadline) {
  const auto proxy = proxy_for(target.tls ? settings : ProxySettings{}, target.host);
  if (!proxy) {
    co_return fail(proxy.error());
  }
  if (!*proxy) {
    co_return co_await dial(exec, target, deadline);
  }
  const Target via{.host = (*proxy)->host, .port = (*proxy)->port, .authority = "the proxy " + (*proxy)->host};
  auto stream = co_await dial(exec, via, deadline);
  if (!stream) {
    co_return fail(stream.error());
  }
  if (const auto open = co_await open_tunnel(*stream, **proxy, target, deadline); !open) {
    co_return fail(open.error());
  }
  co_return stream;
}

/// @param tcp connected stream. @param ctx TLS context. @param target its host. @param deadline
/// handshake deadline. @return a verified TLS connection, or the handshake/verification error.
Task<Result<Connection>> secure(PlainStream tcp, ssl::context& ctx, const Target& target, Clock::time_point deadline) {
  Connection conn{std::in_place_type<TlsStream>, std::move(tcp), ctx};
  auto& stream = std::get<TlsStream>(conn);
  ErrorCode ip_ec;
  std::ignore = asio::ip::make_address(target.host, ip_ec);  // only asks "is it an IP literal?"
  SSL* ssl = stream.native_handle();
  const bool set = ip_ec ? SSL_set1_host(ssl, target.host.c_str()) == 1 &&
                               SSL_set_tlsext_host_name(ssl, target.host.c_str()) == 1
                         : X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl), target.host.c_str()) == 1;
  if (!set) {
    co_return fail("can't set TLS host name " + target.host);
  }
  beast::get_lowest_layer(stream).expires_at(deadline);
  const auto [ec] = co_await stream.async_handshake(ssl::stream_base::client, use);
  if (ec) {
    co_return fail(describe(ec, "TLS handshake with " + target.authority));
  }
  co_return conn;
}

/// @param exec executor. @param ctx TLS context. @param proxy proxy settings. @param target where
/// to. @param deadline connect deadline. @return a plain or verified TLS connection.
Task<Result<Connection>> connect(asio::any_io_executor exec, ssl::context& ctx, const ProxySettings& proxy,
                                 const Target& target, Clock::time_point deadline) {
  auto tcp = co_await reach(std::move(exec), proxy, target, deadline);
  if (!tcp) {
    co_return fail(tcp.error());
  }
  if (!target.tls) {
    co_return Result<Connection>{std::in_place, std::in_place_type<PlainStream>, std::move(*tcp)};
  }
  co_return co_await secure(std::move(*tcp), ctx, target, deadline);
}

/// @param request caller's request. @param target parsed URL. @return the Beast request, or an
/// error for a header with CR/LF/NUL.
Result<bhttp::request<bhttp::string_body>> build(const HttpRequest& request, const Target& target) {
  bhttp::request<bhttp::string_body> out{request.method, target.path, 11};
  out.set(bhttp::field::host, target.authority);
  out.set(bhttp::field::user_agent, "sumeru/" + std::string{kVersion});
  for (const auto& [name, value] : request.headers) {
    if (name.empty() || !header_safe(name) || !header_safe(value)) {
      return fail("invalid header " + name);
    }
    out.insert(name, value);
  }
  out.body() = request.body;
  out.prepare_payload();
  return out;
}

/// @param stream connection. @param buffer read buffer. @param parser response parser.
/// @param expiry read deadline. @return the read's error (need_buffer means the chunk filled).
template <class Stream>
Task<ErrorCode> read_some(Stream& stream, beast::flat_buffer& buffer, Parser& parser, Clock::time_point expiry) {
  beast::get_lowest_layer(stream).expires_at(expiry);
  const auto result = co_await bhttp::async_read_some(stream, buffer, parser, use);
  co_return std::get<0>(result);
}

/// Writes the request and reads the response head. @param stream connection. @param request
/// request. @param buffer read buffer. @param parser parser. @param deadline exchange deadline.
/// @return the write/read error, if any.
template <class Stream>
Task<Status> exchange(Stream& stream, bhttp::request<bhttp::string_body>& request, beast::flat_buffer& buffer,
                      Parser& parser, Clock::time_point deadline) {
  beast::get_lowest_layer(stream).expires_at(deadline);
  const auto written = co_await bhttp::async_write(stream, request, use);
  if (const auto& ec = std::get<0>(written)) {
    co_return fail(describe(ec, "request"));
  }
  const auto read = co_await bhttp::async_read_header(stream, buffer, parser, use);
  if (const auto& ec = std::get<0>(read)) {
    co_return fail(describe(ec, "request"));
  }
  co_return Status{};
}

}  // namespace

struct HttpStream::Impl {
  /// @param connection open connection. @param body_cap max body bytes. @param chunk per-read limit.
  Impl(Connection connection, std::size_t body_cap, std::chrono::milliseconds chunk)
      : conn{std::move(connection)}, max_body{body_cap}, chunk_timeout{chunk} {}

  Connection conn;
  beast::flat_buffer buffer;
  Parser parser;
  HttpResponse head;
  std::size_t max_body;
  std::chrono::milliseconds chunk_timeout;
  std::optional<Clock::time_point> deadline;  ///< fetch: one limit for the whole body
  std::size_t total = 0;
  std::array<char, kChunk> chunk{};
};

struct HttpClient::Impl {
  Impl(asio::any_io_executor executor, ProxySettings settings) : exec{std::move(executor)}, proxy{std::move(settings)} {}

  /// @param request what to send. @param deadline for the head, and the body too when `whole`.
  /// @param whole whether `deadline` also bounds the body. @return the opened stream.
  Task<Result<HttpStream>> start(const HttpRequest& request, Clock::time_point deadline, bool whole);

  asio::any_io_executor exec;
  ProxySettings proxy;
  ssl::context tls{ssl::context::tls_client};
};

std::optional<std::string> HttpResponse::header(std::string_view name) const {
  const auto same = [name](const auto& field) {
    return std::ranges::equal(field.first, name, [](char a, char b) {
      return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
    });
  };
  const auto found = std::ranges::find_if(headers, same);
  return found == headers.end() ? std::nullopt : std::optional<std::string>{found->second};
}

HttpStream::HttpStream(std::unique_ptr<Impl> impl) : impl_{std::move(impl)} {}
HttpStream::HttpStream(HttpStream&&) noexcept = default;
HttpStream& HttpStream::operator=(HttpStream&&) noexcept = default;
HttpStream::~HttpStream() = default;
const HttpResponse& HttpStream::head() const { return impl_->head; }

Task<Result<std::optional<std::string>>> HttpStream::read() {
  if (!impl_) {
    co_return fail("stream is closed");
  }
  auto& s = *impl_;
  for (int framing = 0; framing < kMaxFramingReads; ++framing) {
    if (s.parser.is_done()) {
      co_return std::nullopt;
    }
    s.parser.get().body().data = s.chunk.data();
    s.parser.get().body().size = s.chunk.size();
    const auto expiry = s.deadline.value_or(Clock::now() + s.chunk_timeout);
    auto ec = co_await std::visit([&](auto& c) { return read_some(c, s.buffer, s.parser, expiry); }, s.conn);
    if (ec == bhttp::error::need_buffer) {
      ec = {};
    }
    if (ec) {
      co_return fail(describe(ec, "reading the response"));
    }
    const std::size_t got = s.chunk.size() - s.parser.get().body().size;
    if (got > 0) {
      s.total += got;
      if (s.total > s.max_body) {
        co_return fail("body too large");
      }
      co_return std::string{s.chunk.data(), got};
    }
  }
  co_return fail("response body made no progress");
}

HttpClient::HttpClient(asio::any_io_executor exec, ProxySettings proxy)
    : impl_{std::make_unique<Impl>(std::move(exec), std::move(proxy))} {
  log_err("can't load the OS trust store", load_os_trust(impl_->tls));
}
HttpClient::~HttpClient() = default;

Task<Result<HttpStream>> HttpClient::Impl::start(const HttpRequest& request, Clock::time_point deadline, bool whole) {
  const auto target = parse_target(request.url);
  if (!target) {
    co_return fail(target.error());
  }
  auto outgoing = build(request, *target);
  if (!outgoing) {
    co_return fail(outgoing.error());
  }
  auto conn = co_await connect(exec, tls, proxy, *target, std::min(deadline, Clock::now() + request.connect_timeout));
  if (!conn) {
    co_return fail(conn.error());
  }
  auto impl = std::make_unique<HttpStream::Impl>(std::move(*conn), request.max_body, request.timeout);
  impl->parser.header_limit(static_cast<std::uint32_t>(kHeaderLimit));
  impl->parser.body_limit(request.max_body);
  impl->parser.skip(request.method == bhttp::verb::head);
  auto& s = *impl;
  const auto sent = co_await std::visit(
      [&](auto& c) { return exchange(c, *outgoing, s.buffer, s.parser, deadline); }, s.conn);
  if (!sent) {
    co_return fail(sent.error());
  }
  s.head.status = s.parser.get().result_int();
  for (const auto& field : s.parser.get()) {
    s.head.headers.emplace_back(std::string{field.name_string()}, std::string{field.value()});
  }
  if (whole) {
    s.deadline = deadline;
  }
  co_return HttpStream{std::move(impl)};
}

// cppcheck-suppress passedByValue -- a coroutine must own its arguments across suspensions
Task<Result<HttpResponse>> HttpClient::fetch(HttpRequest request) {
  auto stream = co_await impl_->start(request, Clock::now() + request.timeout, true);
  if (!stream) {
    co_return fail(stream.error());
  }
  HttpResponse out = stream->head();
  // Each read before the end returns at least one byte, and reads past max_body fail.
  for (std::size_t reads = 0; reads <= request.max_body; ++reads) {
    auto piece = co_await stream->read();
    if (!piece) {
      co_return fail(piece.error());
    }
    if (!piece->has_value()) {
      co_return out;
    }
    out.body += piece->value();
  }
  co_return fail("body too large");
}

// cppcheck-suppress passedByValue -- a coroutine must own its arguments across suspensions
Task<Result<HttpStream>> HttpClient::open(HttpRequest request) {
  co_return co_await impl_->start(request, Clock::now() + request.timeout, false);
}

std::string form_encode(const std::vector<std::pair<std::string, std::string>>& form) {
  constexpr std::string_view kHex = "0123456789ABCDEF";
  const auto encode = [&kHex](std::string& out, std::string_view text) {
    for (const char c : text) {
      const auto byte = static_cast<unsigned char>(c);
      if (std::isalnum(byte) != 0 || c == '*' || c == '-' || c == '.' || c == '_') {
        out.push_back(c);
      } else if (c == ' ') {
        out.push_back('+');
      } else {
        out.push_back('%');
        out.push_back(kHex[byte >> 4U]);
        out.push_back(kHex[byte & 0x0FU]);
      }
    }
  };
  std::string out;
  for (const auto& [name, value] : form) {
    if (!out.empty()) {
      out.push_back('&');
    }
    encode(out, name);
    out.push_back('=');
    encode(out, value);
  }
  return out;
}

}  // namespace sumeru
