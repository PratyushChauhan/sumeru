// Streamable HTTP transport, following rmcp 2.2.0's reqwest client (post_message) and worker.
#include "mcp/transport.hpp"
#include "net/sse.hpp"

#include <boost/beast/http/status.hpp>

#include <algorithm>

namespace sumeru {
namespace {

using std::chrono::milliseconds;
constexpr milliseconds kConnectTimeout{std::chrono::seconds{10}};  // pool.rs connect_http
constexpr milliseconds kReadTimeout{std::chrono::seconds{60}};     // between reads, as reqwest's read_timeout

/// @param deadline overall deadline. @param cap per-step limit. @return the smaller one, at least 1 ms.
milliseconds remaining(McpClient::Clock::time_point deadline, milliseconds cap) {
  const auto left = std::chrono::duration_cast<milliseconds>(deadline - McpClient::Clock::now());
  return std::clamp(left, milliseconds{1}, cap);
}

/// @param value header value, maybe with parameters. @param mime type. @return true when it starts with `mime`.
bool is_type(const std::optional<std::string>& value, std::string_view mime) {
  return value && value->starts_with(mime);
}

/// @param stream open response. @param deadline reply deadline. @return the whole body.
Task<Result<std::string>> read_body(HttpStream& stream, McpClient::Clock::time_point deadline) {
  std::string body;
  for (std::size_t reads = 0; reads <= kMcpMaxMessage; ++reads) {  // each read is >= 1 byte, capped in total
    if (McpClient::Clock::now() > deadline) {
      co_return fail("request timed out");
    }
    auto piece = co_await stream.read();
    if (!piece) {
      co_return fail(piece.error());
    }
    if (!piece->has_value()) {
      co_return body;
    }
    body += piece->value();
  }
  co_return fail("body too large");
}

/// Reads SSE events until the reply to `id` arrives, answering server requests (e.g. ping) on the
/// way and skipping notifications. @param client the transport. @param stream open text/event-stream response. @param id request id. @param deadline reply
/// deadline. @return the reply, or "unexpected end of stream".
Task<Result<std::optional<Json>>> read_sse(McpClient::Http& client, HttpStream& stream, std::int64_t id,
                                          McpClient::Clock::time_point deadline) {
  SseParser parser{kMcpMaxMessage};
  for (std::size_t reads = 0; reads <= kMcpMaxMessage; ++reads) {
    if (McpClient::Clock::now() > deadline) {
      co_return fail("request timed out");
    }
    auto piece = co_await stream.read();
    if (!piece) {
      co_return fail("SSE error: " + piece.error());
    }
    if (!piece->has_value()) {
      break;
    }
    auto events = parser.feed(piece->value());
    if (!events) {
      co_return fail("SSE error: " + events.error());
    }
    for (const auto& event : *events) {
      auto message = (event.event.empty() || event.event == "message") ? parse_json<Json>(event.data)
                                                                          : Result<Json>{fail("not a message")};
      if (message && mcp::is_reply(*message) && mcp::message_id(*message) == id) {
        co_return std::optional<Json>{std::move(*message)};
      }
      if (message && message->contains("method") && message->contains("id")) {
        co_await client.answer(std::move(*message), deadline);
      }
    }
  }
  co_return fail("unexpected end of stream");
}

/// @param status non-success status. @param type Content-Type. @param body body.
/// @return a JSON-RPC error carried in the body, else rmcp's "unexpected server response" error.
Result<std::optional<Json>> failure(unsigned status, const std::optional<std::string>& type, const std::string& body) {
  if (is_type(type, "application/json")) {
    auto message = parse_json<Json>(body);
    if (message && message->holds<Json::object_t>() && message->contains("error")) {
      return std::optional<Json>{std::move(*message)};
    }
  }
  const auto reason = boost::beast::http::obsolete_reason(boost::beast::http::int_to_status(status));
  return fail("unexpected server response: HTTP " + std::to_string(status) + " " + std::string{reason} + ": " + body);
}

}  // namespace

Headers McpClient::Http::request_headers() const {
  Headers out{{"Accept", "text/event-stream, application/json"}, {"Content-Type", "application/json"}};
  if (bearer) {
    out.emplace_back("Authorization", "Bearer " + *bearer);
  }
  out.insert(out.end(), headers.begin(), headers.end());
  if (protocol) {
    out.emplace_back("mcp-protocol-version", *protocol);
  }
  if (session) {
    out.emplace_back("Mcp-Session-Id", *session);
  }
  return out;
}

HttpRequest McpClient::Http::post_request(std::string line, Clock::time_point deadline) const {
  return {.method = boost::beast::http::verb::post, .url = url, .headers = request_headers(), .body = std::move(line),
          .connect_timeout = remaining(deadline, kConnectTimeout), .timeout = remaining(deadline, kReadTimeout),
          .max_body = kMcpMaxMessage};
}

// cppcheck-suppress passedByValue -- a coroutine must own its arguments across suspensions
Task<void> McpClient::Http::answer(Json asked, Clock::time_point deadline) {
  auto line = mcp::answer_server_request(asked);
  if (!line) {
    log_error("can't answer an upstream request", line.error());
    co_return;
  }
  log_err("can't answer an upstream request", co_await http.fetch(post_request(std::move(*line), deadline)));
}

Task<Result<std::optional<Json>>> McpClient::Http::post_once(const std::string& line, std::optional<std::int64_t> id,
                                                             Clock::time_point deadline, bool& expired) {
  const bool had_session = session.has_value();
  auto stream = co_await http.open(post_request(line, deadline));
  if (!stream) {
    co_return fail(stream.error());
  }
  const auto& head = stream->head();
  if ((head.status == 401 || head.status == 403) && head.header("www-authenticate")) {
    co_return fail(head.status == 401 ? "Auth required" : "Insufficient scope");
  }
  if (head.status == 202 || head.status == 204) {
    co_return std::nullopt;
  }
  if (head.status == 404 && had_session) {
    expired = true;
    co_return fail("Session expired (HTTP 404)");
  }
  if (line == init_line && head.header("mcp-session-id")) {
    session = head.header("mcp-session-id");
  }
  const auto type = head.header("content-type");
  const bool ok = head.status >= 200 && head.status < 300;
  if (ok && id && is_type(type, "text/event-stream")) {
    co_return co_await read_sse(*this, *stream, *id, deadline);
  }
  if (ok && !id) {
    co_return std::nullopt;  // a notification: whatever the server sent back is not needed
  }
  const auto body = co_await read_body(*stream, deadline);
  if (!body) {
    co_return fail(body.error());
  }
  if (!ok) {
    co_return failure(head.status, type, *body);
  }
  if (!is_type(type, "application/json")) {
    co_return fail("Unexpected content type: " + (type ? "Some(\"" + *type + "\")" : std::string{"None"}));
  }
  auto message = parse_json<Json>(*body);
  co_return message ? std::optional<Json>{std::move(*message)} : std::nullopt;  // unparseable: accepted, as rmcp
}

// cppcheck-suppress-begin passedByValue -- a coroutine must own its arguments across suspensions
Task<Result<std::optional<Json>>> McpClient::Http::post(std::string line, std::optional<std::int64_t> id,
                                                        Clock::time_point deadline) {
  bool expired = false;
  auto first = co_await post_once(line, id, deadline, expired);
  if (!expired) {
    co_return first;
  }
  // The server dropped the session: initialize again once (no session), then replay the message.
  session.reset();
  protocol.reset();
  bool ignored = false;
  auto init = co_await post_once(init_line, 0, deadline, ignored);
  if (!init) {
    co_return fail(init.error());
  }
  protocol = init->has_value() ? mcp::negotiated_version(**init) : std::nullopt;
  const auto initialized = mcp::encode(std::nullopt, "notifications/initialized", Json{});
  if (!initialized) {
    co_return fail(initialized.error());
  }
  auto notified = co_await post_once(*initialized, std::nullopt, deadline, ignored);
  if (!notified) {
    co_return fail(notified.error());
  }
  co_return co_await post_once(line, id, deadline, expired);
}
// cppcheck-suppress-end passedByValue

Task<Status> McpClient::Http::remove_session(Clock::duration limit) {
  closed = true;
  if (!session) {
    co_return Status{};
  }
  const auto wait = std::chrono::duration_cast<milliseconds>(limit);
  const auto res = co_await http.fetch({.method = boost::beast::http::verb::delete_, .url = url,
                                        .headers = request_headers(), .connect_timeout = wait, .timeout = wait,
                                        .max_body = std::size_t{64} << 10U});
  if (!res) {
    co_return fail(res.error());
  }
  if (res->status == 405 || (res->status >= 200 && res->status < 300)) {
    co_return Status{};  // 405: the server doesn't support deleting sessions
  }
  co_return fail("deleting the session failed: HTTP " + std::to_string(res->status));
}

}  // namespace sumeru
