// HTTP side of the gateway: rmcp's stateless Streamable HTTP server in JSON-response mode behind
// the Rust gateway's axum layers (Origin/bearer auth, soft GET SSE), with the same status codes,
// headers and bodies (tests/golden/gateway/http.json). One coroutine per keep-alive connection.
#include "gateway/gateway.hpp"

#include "app/app.hpp"
#include "gateway/mcp.hpp"
#include "gateway/server.hpp"

#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <expected>
#include <format>
#include <optional>
#include <tuple>
#include <utility>

namespace sumeru::gateway_wire {

struct ServerInfo {
  std::string name;
};
struct InitializeResult {
  ServerInfo serverInfo;  // NOLINT(readability-identifier-naming) -- JSON key
};
/// The health probe's initialize response.
struct InitializeReply {
  std::optional<InitializeResult> result;
  std::optional<Json> error;
};

}  // namespace sumeru::gateway_wire

namespace sumeru {

namespace {

namespace beast = boost::beast;
namespace http = beast::http;
using tcp = asio::ip::tcp;
using Request = http::request<http::string_body>;
using Response = http::response<http::string_body>;

constexpr std::size_t kMaxConnections = 64;
constexpr std::uint32_t kMaxHeader = 32 * 1024;
constexpr std::uint64_t kMaxBody = std::uint64_t{8} << 20U;
constexpr auto kIdleTimeout = std::chrono::seconds{120};  ///< for a request to arrive and be read
constexpr auto kWriteTimeout = std::chrono::seconds{30};
constexpr auto kKeepAlive = std::chrono::seconds{15};  ///< SSE ping interval
constexpr auto kStopLimit = std::chrono::seconds{3};
constexpr std::string_view kText = "text/plain; charset=utf-8";
constexpr std::string_view kJsonType = "application/json";

/// @return the current time as an HTTP Date header value.
std::string http_date() {
  return std::format("{:%a, %d %b %Y %H:%M:%S} GMT",
                     std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()));
}

/// @param req the request. @param status status. @param body body. @param type Content-Type, if any.
/// @return a response; more headers may follow before `finish`.
Response make(const Request& req, http::status status, std::string body = {}, std::string_view type = {}) {
  Response res{status, req.version()};
  if (!type.empty()) {
    res.set(http::field::content_type, type);
  }
  res.body() = std::move(body);
  return res;
}

/// @param res a response. @param req its request. @return nothing; adds Connection, Content-Length, Date.
void finish(Response& res, const Request& req) {
  res.keep_alive(req.keep_alive());
  res.prepare_payload();
  res.set(http::field::date, http_date());
  if (req.method() == http::verb::head) {
    res.body().clear();  // Content-Length stays: HEAD has no body
  }
}

/// @param value a Host header. @return its lowercase host without brackets, or nullopt when it is
/// not a valid URI authority (http::uri::Authority).
std::optional<std::string> authority_host(std::string_view value) {
  constexpr std::string_view kAllowed = "-._~!$&'()*+,;=:[]%@";
  if (value.empty() || std::ranges::any_of(value, [&](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) == 0 && kAllowed.find(c) == std::string_view::npos;
      })) {
    return std::nullopt;
  }
  auto host = value.substr(value.rfind('@') + 1);  // npos + 1 == 0
  const auto colon = host.rfind(':');
  if (colon != std::string_view::npos && (host.front() != '[' || host.find(']') < colon)) {
    unsigned port = 0;
    for (const char digit : host.substr(colon + 1)) {
      port = port * 10 + static_cast<unsigned>(digit - '0');
      if (std::isdigit(static_cast<unsigned char>(digit)) == 0 || port > 65535) {
        return std::nullopt;
      }
    }
    host = host.substr(0, colon);
  }
  std::string out;
  for (const char c : host) {
    if (c != '[' && c != ']') {
      out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
  }
  return out;
}

/// Origin and bearer checks (the axum auth middleware). @param app app state. @param req the request.
/// @return the matched API key id, or the 403/401 response.
std::expected<std::string, Response> authorize(const App& app, const Request& req) {
  if (req.find(http::field::origin) != req.end()) {
    return std::unexpected{make(req, http::status::forbidden, "browser Origin requests are not allowed", kText)};
  }
  auto key = mcp::key_for_bearer(req[http::field::authorization], app.tokens);
  if (!key) {
    auto res = make(req, http::status::unauthorized, "unauthorized", kText);
    res.set(http::field::www_authenticate, "Bearer");
    return std::unexpected{std::move(res)};
  }
  return std::move(*key);
}

/// rmcp's routing, DNS-rebinding and header checks before the body is read.
/// @param req the request. @return a rejection, or nullopt to go on.
std::optional<Response> precheck(const Request& req) {
  const auto path = req.target().substr(0, req.target().find('?'));
  if (path != "/mcp" && !path.starts_with("/mcp/")) {
    return make(req, http::status::not_found);
  }
  const auto host = req.find(http::field::host);
  if (host == req.end()) {
    return make(req, http::status::bad_request, "Bad Request: missing Host header", kText);
  }
  const auto name = authority_host(host->value());
  if (!name) {
    return make(req, http::status::bad_request, "Bad Request: Invalid Host header", kText);
  }
  if (*name != "127.0.0.1" && *name != "localhost") {
    return make(req, http::status::forbidden, "Forbidden: Host header is not allowed");
  }
  if (req.method() != http::verb::post) {
    auto res = make(req, http::status::method_not_allowed, "Method Not Allowed");
    res.set(http::field::allow, "POST");
    return res;
  }
  const auto accept = req[http::field::accept];
  if (!accept.contains("application/json") || !accept.contains("text/event-stream")) {
    return make(req, http::status::not_acceptable,
                "Not Acceptable: Client must accept both application/json and text/event-stream");
  }
  if (!req[http::field::content_type].starts_with("application/json")) {
    return make(req, http::status::unsupported_media_type,
                "Unsupported Media Type: Content-Type must be application/json");
  }
  return std::nullopt;
}

/// @param app app state. @param req an authorized non-GET request. @param key_id its API key.
/// @return the response (stateless JSON mode: one JSON-RPC response per POST).
Task<Response> respond(App& app, const Request& req, std::string key_id) {
  if (auto rejected = precheck(req)) {
    co_return std::move(*rejected);
  }
  auto message = mcp::parse_message(req.body());
  if (message.kind == mcp::Kind::invalid_json || message.kind == mcp::Kind::invalid_message) {
    const std::string why = message.kind == mcp::Kind::invalid_json
                                ? message.error
                                : "data did not match any variant of untagged enum JsonRpcMessage";
    co_return make(req, http::status::unsupported_media_type, "fail to deserialize request body " + why);
  }
  const auto header = req.find("MCP-Protocol-Version");
  const std::string_view version = header == req.end() ? std::string_view{} : std::string_view{header->value()};
  if (message.known == mcp::Method::initialize && header != req.end() && version != message.version) {
    co_return make(req, http::status::bad_request,
                   mcp::error_response(message.id, -32600,
                                       "Invalid Request: MCP-Protocol-Version header (" + std::string{version} +
                                           ") does not match initialize params.protocolVersion (" + message.version + ")"),
                   kJsonType);
  }
  if (message.known != mcp::Method::initialize && header != req.end() && !mcp::known_version(version)) {
    co_return make(req, http::status::bad_request, "Bad Request: Unsupported MCP-Protocol-Version: " + std::string{version});
  }
  if (message.kind != mcp::Kind::request) {
    co_return make(req, http::status::accepted);
  }
  co_return make(req, http::status::ok, co_await mcp::handle_request(app, std::move(key_id), std::move(message)), kJsonType);
}

/// Soft GET SSE for Cursor (rmcp stateless would answer 405): `: connected`, then `: ping` every 15 s.
/// @param server listener state. @param conn the connection. @param req the GET. @return when the stream ends.
Task<void> stream_events(std::shared_ptr<GatewayServer> server, std::shared_ptr<GatewayConnection> conn, Request req) {
  http::response<http::empty_body> res{http::status::ok, req.version()};
  res.set(http::field::content_type, "text/event-stream");
  res.set(http::field::cache_control, "no-cache");
  res.keep_alive(req.keep_alive());
  res.chunked(true);
  res.set(http::field::date, http_date());
  http::response_serializer<http::empty_body> head{res};
  conn->stream.expires_after(kWriteTimeout);
  if (std::get<0>(co_await http::async_write_header(conn->stream, head, use))) {
    co_return;
  }
  std::string_view event = ": connected\n\n";
  for (;;) {  // intentionally endless: until the client leaves or stop_gateway closes the socket
    conn->stream.expires_after(kWriteTimeout);
    if (std::get<0>(co_await asio::async_write(conn->stream, http::make_chunk(asio::buffer(event)), use)) || server->stopping) {
      co_return;
    }
    conn->stream.expires_never();
    conn->timer.expires_after(kKeepAlive);
    if (std::get<0>(co_await conn->timer.async_wait(use)) || server->stopping) {
      co_return;
    }
    event = ": ping\n\n";
  }
}

/// @param conn a connection. @param error why reading a request failed.
/// @return after answering a too-large (413/431) or malformed (400) request; nothing for a closed socket.
Task<void> reject_unreadable(std::shared_ptr<GatewayConnection> conn, beast::error_code error) {
  if (error.category() != http::make_error_code(http::error::body_limit).category() ||
      error == http::error::end_of_stream || error == http::error::partial_message) {
    co_return;
  }
  const auto status = error == http::error::body_limit     ? http::status::payload_too_large
                      : error == http::error::header_limit ? http::status::request_header_fields_too_large
                                                           : http::status::bad_request;
  Response res{status, 11};
  res.keep_alive(false);
  res.prepare_payload();
  res.set(http::field::date, http_date());
  conn->stream.expires_after(kWriteTimeout);
  // The connection closes next either way; a failed write leaves nothing to report.
  std::ignore = co_await http::async_write(conn->stream, res, use);
}

/// @param app app state. @param server listener state. @param conn the connection.
/// @return when the peer closes, idles out, sends something unreadable, or stop_gateway closes it.
Task<void> serve_connection(App& app, std::shared_ptr<GatewayServer> server, std::shared_ptr<GatewayConnection> conn) {
  beast::flat_buffer buffer{kMaxHeader + kMaxBody};
  for (;;) {  // one request per turn on a keep-alive connection
    http::request_parser<http::string_body> parser;
    parser.header_limit(kMaxHeader);
    parser.body_limit(kMaxBody);
    conn->stream.expires_after(kIdleTimeout);
    if (const auto error = std::get<0>(co_await http::async_read(conn->stream, buffer, parser, use))) {
      co_await reject_unreadable(conn, error);
      co_return;
    }
    conn->stream.expires_never();
    Request req = parser.release();
    auto key = authorize(app, req);
    if (key && req.method() == http::verb::get) {
      co_await stream_events(server, conn, std::move(req));
      co_return;
    }
    Response res;
    if (key) {
      res = co_await respond(app, req, std::move(*key));
    } else {
      res = std::move(key.error());
    }
    finish(res, req);
    conn->stream.expires_after(kWriteTimeout);
    if (std::get<0>(co_await http::async_write(conn->stream, res, use)) || !res.keep_alive() || server->stopping) {
      co_return;
    }
  }
}

/// @param server listener state. @return nothing; completes `done` once stopping and nothing runs.
void maybe_done(GatewayServer& server) {
  if (server.stopping && !server.accepting && server.connections.empty()) {
    server.done.cancel();
  }
}

/// @param app app state. @param server listener state (open acceptor). @return after the acceptor closes.
Task<void> accept_loop(App& app, std::shared_ptr<GatewayServer> server) {
  while (!server->stopping) {  // until stop_gateway closes the acceptor
    auto [error, socket] = co_await server->acceptor.async_accept(use);
    // cppcheck-suppress knownConditionTrueFalse -- stop_gateway sets it while the accept is awaited
    if (server->stopping) {
      break;
    }
    if (error) {  // e.g. out of file descriptors: back off instead of spinning
      log_error("gateway accept", error.message());
      asio::steady_timer pause{app.ctx, std::chrono::milliseconds{100}};
      std::ignore = co_await pause.async_wait(use);  // only a delay; its outcome doesn't matter
      continue;
    }
    if (server->connections.size() >= kMaxConnections) {
      continue;  // over the cap: the socket closes as it goes out of scope
    }
    const auto id = server->next_id++;
    auto conn = std::make_shared<GatewayConnection>(std::move(socket));
    server->connections.emplace(id, conn);
    asio::co_spawn(app.ctx, serve_connection(app, server, conn), [server, id](const std::exception_ptr&) {
      server->connections.erase(id);
      maybe_done(*server);
    });
  }
  server->accepting = false;
  maybe_done(*server);
}

/// @param acceptor a closed acceptor. @param endpoint where to listen. @return the first failure, if any.
beast::error_code listen(tcp::acceptor& acceptor, const tcp::endpoint& endpoint) {
  beast::error_code error;
  const bool failed = acceptor.open(endpoint.protocol(), error) ||
                      acceptor.set_option(tcp::acceptor::reuse_address(true), error) || acceptor.bind(endpoint, error) ||
                      acceptor.listen(asio::socket_base::max_listen_connections, error);
  return failed ? error : beast::error_code{};
}

/// @param server a running listener. @return nothing; closes the acceptor and every connection.
void shut(GatewayServer& server) {
  server.stopping = true;
  beast::error_code error;
  if (server.acceptor.close(error)) {
    log_error("gateway close", error.message());
  }
  for (const auto& [id, conn] : server.connections) {
    conn->stream.close();
    conn->timer.cancel();
  }
}

}  // namespace

Task<Result<unsigned short>> start_gateway_at(App& app, tcp::endpoint endpoint) {
  const auto guard = co_await app.lifecycle.lock(AsyncMutex::Clock::duration::max());
  if (!guard) {
    co_return fail("too many gateway start/stop requests are waiting");
  }
  beast::error_code error;
  if (app.gateway.running && app.gateway.server) {
    co_return app.gateway.server->acceptor.local_endpoint(error).port();  // 0 if it can't say
  }
  auto server = std::make_shared<GatewayServer>(app.ctx.get_executor());
  if (const auto refused = listen(server->acceptor, endpoint)) {
    if (refused != asio::error::address_in_use) {
      co_return fail(refused.message());
    }
    // Another process owns the port: a healthy Sumeru serves it, so don't mark ours running.
    if (co_await existing_endpoint_healthy(app.services, app.default_token())) {
      co_return endpoint.port();
    }
    co_return fail(std::format("{}:{} already in use (quit the other sumeru, then Resume)",
                               endpoint.address().to_string(), endpoint.port()));
  }
  const auto port = server->acceptor.local_endpoint(error).port();
  if (error) {
    co_return fail(error.message());
  }
  server->accepting = true;
  app.gateway.server = server;
  app.gateway.running = true;
  asio::co_spawn(app.ctx, accept_loop(app, server), asio::detached);
  co_return port;
}

Task<Status> start_gateway(App& app) {
  const auto started = co_await start_gateway_at(app, {asio::ip::address_v4::loopback(), kBindPort});
  co_return started ? Status{} : Status{fail(started.error())};
}

Task<Status> stop_gateway(App& app) {
  const auto guard = co_await app.lifecycle.lock(AsyncMutex::Clock::duration::max());
  if (!guard) {
    co_return fail("too many gateway start/stop requests are waiting");
  }
  if (const auto server = std::exchange(app.gateway.server, nullptr)) {
    server->done.expires_after(kStopLimit);
    shut(*server);
    if (server->accepting || !server->connections.empty()) {
      // Cancelled once everything has ended, else times out after kStopLimit: both mean go on.
      std::ignore = co_await server->done.async_wait(use);
    }
  }
  co_await app.pool.clear();
  app.gateway.running = false;
  co_return Status{};
}

// cppcheck-suppress passedByValue -- a coroutine: its copy must outlive the caller's argument
Task<bool> existing_endpoint_healthy(Services& services, std::string token) {
  HttpRequest request{
      .method = http::verb::post,
      .url = std::string{kEndpointUrl},
      .headers = {{"Authorization", "Bearer " + token},
                  {"Accept", "application/json, text/event-stream"},
                  {"Content-Type", "application/json"}},
      .body = R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-03-26",)"
              R"("capabilities":{},"clientInfo":{"name":"sumeru-health","version":"0"}}})",
      .connect_timeout = std::chrono::seconds{2},
      .timeout = std::chrono::seconds{2},
      .max_body = std::size_t{1} << 20U,
  };
  const auto response = co_await services.http.fetch(std::move(request));
  if (!response || response->status < 200 || response->status >= 300) {
    co_return false;
  }
  const auto reply = parse_json<gateway_wire::InitializeReply>(response->body);
  co_return reply && !reply->error && reply->result && reply->result->serverInfo.name == "sumeru";
}

}  // namespace sumeru
