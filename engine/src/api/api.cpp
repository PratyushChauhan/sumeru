// UI-agnostic app API (port of src-tauri/src/api.rs): `dispatch` by name and `handle_line`.
// Results and replies are written as serde_json writes a `Value`: keys sorted.
#include "api/api.hpp"

#include "api/internal.hpp"
#include "gateway/gateway.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <format>
#include <optional>
#include <utility>

namespace sumeru {

namespace {

enum class Method {
  get_status, list_servers, upsert_server, set_server_enabled, remove_server, start_funnel, stop_funnel,
  list_keys, upsert_key, remove_key, set_key_access, set_key_manage, rotate_key, test_server, test_draft, probe_mcp_auth,
  start_mcp_oauth, sign_in_mcp, set_callback_url, open_url, mcp_stdio_command,
};

/// @param name command name. @return its Method, if known (the one place a name is matched).
std::optional<Method> parse_method(std::string_view name) {
  using enum Method;
  static constexpr std::array<std::pair<std::string_view, Method>, 21> kNames{{
      {"get_status", get_status}, {"list_servers", list_servers}, {"upsert_server", upsert_server},
      {"set_server_enabled", set_server_enabled}, {"remove_server", remove_server}, {"start_funnel", start_funnel},
      {"stop_funnel", stop_funnel}, {"list_keys", list_keys}, {"upsert_key", upsert_key}, {"remove_key", remove_key},
      {"set_key_access", set_key_access}, {"set_key_manage", set_key_manage}, {"rotate_key", rotate_key}, {"test_server", test_server},
      {"test_draft", test_draft}, {"probe_mcp_auth", probe_mcp_auth}, {"start_mcp_oauth", start_mcp_oauth},
      {"sign_in_mcp", sign_in_mcp}, {"set_callback_url", set_callback_url}, {"open_url", open_url},
      {"mcp_stdio_command", mcp_stdio_command},
  }};
  const auto it = std::ranges::find(kNames, name, &std::pair<std::string_view, Method>::first);
  return it == kNames.end() ? std::nullopt : std::optional<Method>{it->second};
}

/// @param status a gateway start/stop outcome. @return null, or its error.
Result<Value> unit(const Status& status) {
  return status ? Result<Value>{Value(nullptr)} : fail(status.error());
}

/// @param app app state. @param method the command. @param params JSON text. @param sign_in as dispatch.
/// @return the command's result.
Task<Result<Value>> run(App& app, Method method, const std::string& params, SignInChannel* sign_in) {
  switch (method) {
    case Method::get_status: co_return co_await api::get_status(app);
    case Method::list_servers: co_return api::list_servers(app);
    case Method::upsert_server: co_return co_await api::upsert_server(app, params);
    case Method::set_server_enabled: co_return co_await api::set_server_enabled(app, params);
    case Method::remove_server: co_return co_await api::remove_server(app, params);
    case Method::start_funnel: co_return unit(co_await start_gateway(app));
    case Method::stop_funnel: co_return unit(co_await stop_gateway(app));
    case Method::list_keys: co_return api::list_keys(app);
    case Method::upsert_key: co_return co_await api::upsert_key(app, params);
    case Method::remove_key: co_return co_await api::remove_key(app, params);
    case Method::set_key_access: co_return co_await api::set_key_access(app, params);
    case Method::set_key_manage: co_return co_await api::set_key_manage(app, params);
    case Method::rotate_key: co_return co_await api::rotate_key(app, params);
    case Method::test_server: co_return co_await api::test_server(app, params);
    case Method::test_draft: co_return co_await api::test_draft(app, params);
    case Method::probe_mcp_auth: co_return co_await api::probe_mcp_auth(app, params);
    case Method::start_mcp_oauth:
      api::cancel_agent_sign_in(app);
      co_return co_await api::start_mcp_oauth(app, params, sign_in);
    case Method::sign_in_mcp: co_return co_await api::sign_in_mcp(app, params);
    case Method::set_callback_url: co_return co_await api::set_callback_url(app, params);
    case Method::open_url: co_return co_await api::open_url(app, params);
    case Method::mcp_stdio_command: co_return api::mcp_stdio_command();
  }
  co_return fail("unknown method");  // unreachable: the switch covers every Method
}

/// A parsed request line.
struct Request {
  Value id;
  std::string method;
  std::string params;
};

/// @param line `{"id", "method", "params"?}`. @return the request, or why serde would reject it.
Result<Request> parse_request(std::string_view line) {
  auto value = parse_json<Value>(line);
  if (!value) {
    return fail(value.error());
  }
  if (!value->is_object()) {
    return fail("invalid type: " + unexpected(*value) + ", expected struct Req");
  }
  for (const auto key : {"id", "method"}) {
    if (!value->contains(key)) {
      return fail(std::string{"missing field `"} + key + "`");
    }
  }
  const auto& method = field(*value, "method");
  if (!method.is_string()) {
    return fail("invalid type: " + unexpected(method) + ", expected a string");
  }
  return Request{field(*value, "id"), string_of(method), write_value(field(*value, "params"))};
}

}  // namespace

const Value& field(const Value& value, std::string_view key) {
  static const Value kNull(nullptr);
  const auto* object = value.get_if<Value::object_t>();
  if (object == nullptr) {
    return kNull;
  }
  const auto it = object->find(key);
  return it == object->end() ? kNull : it->second;
}

std::string string_of(const Value& value) {
  const auto* string = value.get_if<std::string>();
  return string == nullptr ? std::string{} : *string;
}

std::span<const Value> list(const Value& value) {
  const auto* array = value.get_if<Value::array_t>();
  return array == nullptr ? std::span<const Value>{} : std::span<const Value>{*array};
}

std::string write_value(const Value& value) { return to_json(value).value_or("null"); }

std::string debug_quote(std::string_view raw) {
  std::string out = "\"";
  for (const char c : raw) {
    const auto byte = static_cast<unsigned char>(c);
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      case '\0': out += "\\0"; break;
      default: out += byte < 0x20 || byte == 0x7F ? std::format("\\u{{{:x}}}", byte) : std::string(1, c);
    }
  }
  return out + "\"";
}

std::string unexpected(const Value& value) {
  if (const auto* b = value.get_if<bool>()) {
    return std::format("boolean `{}`", *b);
  }
  if (const auto* u = value.get_if<std::uint64_t>()) {
    return std::format("integer `{}`", *u);
  }
  if (const auto* i = value.get_if<std::int64_t>()) {
    return std::format("integer `{}`", *i);
  }
  if (const auto* d = value.get_if<double>()) {
    return std::format("floating point `{}`", *d);
  }
  if (const auto* s = value.get_if<std::string>()) {
    return "string " + debug_quote(*s);
  }
  return value.is_array() ? "sequence" : value.is_object() ? "map" : "null";
}

Task<Result<std::string>> dispatch(App& app, std::string_view method, std::string_view params, SignInChannel* sign_in) {
  const auto known = parse_method(method);
  if (!known) {
    co_return fail("unknown method " + debug_quote(method));
  }
  const std::string body = params.empty() ? std::string{"null"} : std::string{params};
  auto result = co_await run(app, *known, body, sign_in);
  if (!result) {
    co_return fail(std::move(result.error()));
  }
  co_return to_json(*result);
}

// cppcheck-suppress passedByValue -- a coroutine: its copy must outlive the caller's argument
Task<std::string> handle_line(App& app, std::string line, SignInChannel* sign_in) {
  auto request = parse_request(line);
  if (!request) {
    co_return write_value(Value{{"error", "invalid request: " + request.error()}, {"id", nullptr}});
  }
  auto result = co_await dispatch(app, request->method, request->params, sign_in);
  if (!result) {
    co_return write_value(Value{{"error", std::move(result.error())}, {"id", std::move(request->id)}});
  }
  co_return R"({"id":)" + write_value(request->id) + R"(,"result":)" + *result + "}";
}

}  // namespace sumeru
