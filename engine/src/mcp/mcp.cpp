#include "mcp/mcp.hpp"

#include "mcp/transport.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>

namespace sumeru {

namespace mcp {

/// @param message parsed message. @param key member. @return the member, if `message` is an object holding it.
static const Json* member(const Json& message, std::string_view key) {
  const auto* object = message.get_if<Json::object_t>();
  if (object == nullptr) {
    return nullptr;
  }
  const auto found = object->find(key);
  return found == object->end() ? nullptr : &found->second;
}

Result<std::string> encode(std::optional<std::int64_t> id, std::string_view method, const Json& params) {
  Json message = Json::object_t{};
  message["jsonrpc"] = "2.0";
  if (id) {
    message["id"] = static_cast<double>(*id);
  }
  message["method"] = method;
  if (!params.holds<std::nullptr_t>()) {
    message["params"] = params;
  }
  return to_json(message);
}

std::optional<std::int64_t> message_id(const Json& message) {
  const Json* id = member(message, "id");
  const double* number = id == nullptr ? nullptr : id->get_if<double>();
  if (number == nullptr || std::trunc(*number) != *number || std::fabs(*number) > 9.0e15) {
    return std::nullopt;
  }
  return static_cast<std::int64_t>(*number);
}

bool is_reply(const Json& message) {
  return member(message, "method") == nullptr && (member(message, "result") != nullptr || member(message, "error") != nullptr);
}

Result<Json> unwrap(const Json& reply) {
  if (const Json* error = member(reply, "error")) {
    const Json* code = member(*error, "code");
    const Json* text = member(*error, "message");
    const Json* data = member(*error, "data");
    std::string out = "Mcp error: ";
    out += code != nullptr && code->holds<double>() ? std::to_string(static_cast<std::int64_t>(code->get<double>())) : "?";
    out += ": ";
    out += text != nullptr && text->holds<std::string>() ? text->get<std::string>() : std::string{};
    if (data != nullptr) {
      out += "(" + to_json(*data).value_or("") + ")";
    }
    return fail(std::move(out));
  }
  if (const Json* result = member(reply, "result")) {
    return *result;
  }
  return fail("Unexpected response type");
}

Result<std::string> answer_server_request(const Json& request) {
  const Json* method = member(request, "method");
  const std::string name = method != nullptr && method->holds<std::string>() ? method->get<std::string>() : "";
  Json reply = Json::object_t{};
  reply["jsonrpc"] = "2.0";
  reply["id"] = member(request, "id") == nullptr ? Json{} : *member(request, "id");
  if (name == "ping") {
    reply["result"] = Json::object_t{};
  } else if (name == "roots/list") {
    reply["result"] = Json{{"roots", Json::array_t{}}};
  } else {
    reply["error"] = Json{{"code", -32601.0}, {"message", name}};
  }
  return to_json(reply);
}

std::string format_duration(std::chrono::milliseconds limit) {
  const auto ms = limit.count();
  if (ms < 1000) {
    return std::to_string(ms) + "ms";
  }
  std::string fraction = std::to_string(1000 + ms % 1000).substr(1);  // 3 digits, zero-padded
  while (fraction.ends_with('0')) {  // at most 3 iterations
    fraction.pop_back();
  }
  return std::to_string(ms / 1000) + (fraction.empty() ? "" : "." + fraction) + "s";
}

std::optional<std::string> negotiated_version(const Json& reply) {
  const Json* result = member(reply, "result");
  const Json* version = result == nullptr ? nullptr : member(*result, "protocolVersion");
  return version != nullptr && version->holds<std::string>() ? std::optional<std::string>{version->get<std::string>()}
                                                              : std::nullopt;
}

}  // namespace mcp

McpClient::McpClient(Key /*only members can make one*/, Transport transport) : transport_{std::move(transport)} {}

McpClient::~McpClient() {
  if (auto* stdio = std::get_if<std::shared_ptr<Stdio>>(&transport_); stdio != nullptr && *stdio) {
    (*stdio)->kill();
  }
}

bool McpClient::closed() const {
  if (const auto* stdio = std::get_if<std::shared_ptr<Stdio>>(&transport_)) {
    return *stdio == nullptr || (*stdio)->closed;
  }
  const auto& http = std::get<std::unique_ptr<Http>>(transport_);
  return http == nullptr || http->closed;
}

Task<Status> McpClient::close(Clock::duration limit) {
  if (auto* stdio = std::get_if<std::shared_ptr<Stdio>>(&transport_)) {
    (*stdio)->kill();
    co_return Status{};
  }
  co_return co_await std::get<std::unique_ptr<Http>>(transport_)->remove_session(limit);
}

/// Sends one encoded message and waits for its reply. @param id request id (nullopt: a
/// notification). @param line encoded message. @param deadline reply deadline. @param transport
/// the client's transport. @return the reply (nullopt when accepted without one), or the raw
/// transport error.
static Task<Result<std::optional<Json>>> exchange(const McpClient::Transport& transport, std::optional<std::int64_t> id,
                                                  std::string line, McpClient::Clock::time_point deadline) {
  if (const auto* held = std::get_if<std::shared_ptr<McpClient::Stdio>>(&transport)) {
    const auto stdio = *held;  // keeps the transport alive across the wait
    if (!id) {
      const auto sent = co_await stdio->send(std::move(line), deadline);
      co_return sent ? Result<std::optional<Json>>{std::nullopt} : fail(sent.error());
    }
    auto reply = co_await stdio->request(*id, std::move(line), deadline);
    co_return reply ? Result<std::optional<Json>>{std::move(*reply)} : fail(reply.error());
  }
  co_return co_await std::get<std::unique_ptr<McpClient::Http>>(transport)->post(std::move(line), id, deadline);
}

// cppcheck-suppress passedByValue -- a coroutine must own its arguments across suspensions
Task<Result<Json>> McpClient::request(std::string method, Json params, Clock::time_point deadline) {
  const auto id = next_id_++;
  auto line = mcp::encode(id, method, params);
  if (!line) {
    co_return fail(line.error());
  }
  const bool http = std::holds_alternative<std::unique_ptr<Http>>(transport_);
  auto reply = co_await exchange(transport_, id, std::move(*line), deadline);
  if (!reply) {
    co_return fail(http ? "Transport send error: " + reply.error() : reply.error());
  }
  if (!reply->has_value()) {
    co_return fail("Transport send error: the server accepted the request but never replied on its stream");
  }
  co_return mcp::unwrap(**reply);
}

// cppcheck-suppress passedByValue -- a coroutine must own its arguments across suspensions
Task<Status> McpClient::notify(std::string method, Clock::time_point deadline) {
  auto line = mcp::encode(std::nullopt, method, Json{});
  if (!line) {
    co_return fail(line.error());
  }
  const auto sent = co_await exchange(transport_, std::nullopt, std::move(*line), deadline);
  co_return sent ? Status{} : fail("Send message error " + sent.error() + ", when send initialized notification");
}

Task<Status> McpClient::handshake(Clock::time_point deadline) {
  const Json params{{"protocolVersion", std::string{kMcpProtocolVersion}},
                    {"capabilities", Json::object_t{}},
                    {"clientInfo", Json{{"name", std::string{kMcpClientName}}, {"version", std::string{kMcpClientVersion}}}}};
  const auto id = next_id_++;
  auto line = mcp::encode(id, "initialize", params);
  if (!line) {
    co_return fail(line.error());
  }
  auto* http = std::get_if<std::unique_ptr<Http>>(&transport_);
  if (http != nullptr) {
    (*http)->init_line = *line;
  }
  const auto reply = co_await exchange(transport_, id, std::move(*line), deadline);
  if (!reply) {
    co_return fail(http != nullptr ? "Send message error " + reply.error() + ", when send initialize request"
                                   : (reply.error() == "Transport closed" ? "connection closed: initialize response"
                                                                          : reply.error()));
  }
  if (!reply->has_value()) {
    co_return fail("expect initialized response, but received: None");
  }
  if (const auto result = mcp::unwrap(**reply); !result) {
    co_return fail("JSON-RPC error: " + result.error().substr(std::string_view{"Mcp error: "}.size()));
  }
  const auto version = mcp::negotiated_version(**reply);
  if (!version) {
    co_return fail("expect initialized result, but received: " + to_json(**reply).value_or(""));
  }
  if (http != nullptr) {
    (*http)->protocol = version;
  }
  co_return co_await notify("notifications/initialized", deadline);
}

// cppcheck-suppress-begin passedByValue -- a coroutine must own its arguments across suspensions
Task<Result<std::shared_ptr<McpClient>>> McpClient::spawn(asio::any_io_executor exec, std::string command,
                                                           std::vector<std::string> args, Headers env,
                                                           Clock::time_point deadline) {
  auto stdio = Stdio::start(exec, command, args, env);
  if (!stdio) {
    co_return fail(stdio.error());
  }
  auto client = std::make_shared<McpClient>(Key{}, Transport{std::move(*stdio)});
  const auto ready = co_await client->handshake(deadline);
  if (!ready) {
    co_return fail(ready.error());
  }
  co_return client;
}
// cppcheck-suppress-end passedByValue

// cppcheck-suppress-begin passedByValue -- a coroutine must own its arguments across suspensions
Task<Result<std::shared_ptr<McpClient>>> McpClient::dial(HttpClient& http, std::string url, Headers headers,
                                                          std::optional<std::string> bearer, Clock::time_point deadline) {
  for (const auto& [name, value] : headers) {
    for (const std::string_view reserved : {"accept", "mcp-session-id", "last-event-id"}) {
      if (std::ranges::equal(name, reserved, [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == b; })) {
        co_return fail("Header name '" + name + "' is reserved and conflicts with default headers");
      }
    }
  }
  auto client = std::make_shared<McpClient>(
      Key{}, Transport{std::make_unique<Http>(http, std::move(url), std::move(headers), std::move(bearer))});
  const auto ready = co_await client->handshake(deadline);
  if (!ready) {
    co_return fail(ready.error());
  }
  co_return client;
}
// cppcheck-suppress-end passedByValue

Task<Result<std::vector<Json>>> McpClient::list_tools() {
  std::vector<Json> tools;
  std::optional<std::string> cursor;
  for (int page = 0; page < kMcpMaxPages; ++page) {
    Json params = Json::object_t{};
    if (cursor) {
      params["cursor"] = *cursor;
    }
    auto result = co_await request("tools/list", std::move(params), Clock::now() + kMcpRequestTimeout);
    if (!result) {
      co_return fail(result.error());
    }
    const Json* listed = mcp::member(*result, "tools");
    const auto* items = listed == nullptr ? nullptr : listed->get_if<Json::array_t>();
    if (items == nullptr) {
      co_return fail("Unexpected response type");
    }
    tools.insert(tools.end(), items->begin(), items->end());
    const Json* next = mcp::member(*result, "nextCursor");
    cursor = next != nullptr && next->holds<std::string>() ? std::optional<std::string>{next->get<std::string>()}
                                                           : std::nullopt;
    if (!cursor) {
      co_return tools;
    }
  }
  co_return fail("tools/list returned more than " + std::to_string(kMcpMaxPages) + " pages");
}

// cppcheck-suppress passedByValue -- a coroutine must own its arguments across suspensions
Task<Result<Json>> McpClient::call_tool(std::string name, std::optional<Json> arguments) {
  Json params = Json::object_t{};
  params["name"] = name;
  if (arguments) {
    params["arguments"] = std::move(*arguments);
  }
  auto result = co_await request("tools/call", std::move(params), Clock::now() + kMcpRequestTimeout);
  if (result && !result->holds<Json::object_t>()) {
    co_return fail("Unexpected response type");
  }
  co_return result;
}

}  // namespace sumeru
