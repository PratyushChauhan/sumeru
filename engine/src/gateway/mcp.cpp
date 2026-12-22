#include "gateway/mcp.hpp"

#include "api/api.hpp"
#include "app/app.hpp"
#include "core/version.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <cstdint>
#include <span>
#include <utility>

namespace sumeru::mcp {

/// Read options that reject trailing non-whitespace, as serde_json does.
struct StrictRead : glz::opts {
  bool validate_trailing_whitespace = true;
};

/// Write options that escape control characters, as serde_json does (glaze writes them raw).
struct EscapedWrite : glz::opts {
  bool escape_control_characters = true;
};

namespace {

constexpr int kInvalidParams = -32602;
constexpr int kMethodNotFound = -32601;
constexpr std::string_view kLatestVersion = "2025-11-25";  ///< rmcp's ProtocolVersion::LATEST
constexpr std::array<std::string_view, 5> kVersions{"2024-11-05", "2025-03-26", "2025-06-18", "2025-11-25", "2026-07-28"};
constexpr std::array<std::pair<std::string_view, Method>, 8> kMethods{{
    {"initialize", Method::initialize},
    {"ping", Method::ping},
    {"tools/list", Method::tools_list},
    {"tools/call", Method::tools_call},
    {"resources/list", Method::resources_list},
    {"resources/templates/list", Method::resources_templates_list},
    {"prompts/list", Method::prompts_list},
    {"completion/complete", Method::completion_complete},
}};
/// rmcp's stdio codec answers malformed messages except notifications outside these lists.
constexpr std::array<std::string_view, 15> kStandardMethods{
    "initialize", "ping", "prompts/get", "prompts/list", "resources/list", "resources/read", "resources/subscribe",
    "resources/unsubscribe", "resources/templates/list", "tools/call", "tools/list", "completion/complete",
    "logging/setLevel", "roots/list", "sampling/createMessage"};
constexpr std::array<std::string_view, 9> kStandardNotifications{
    "notifications/cancelled", "notifications/initialized", "notifications/message", "notifications/progress",
    "notifications/prompts/list_changed", "notifications/resources/list_changed", "notifications/resources/updated",
    "notifications/roots/list_changed", "notifications/tools/list_changed"};

/// The first three are exact rmcp output (schemars schemas); tools are sorted by name.
constexpr std::string_view kTools =
    R"([{"name":"execute_mcp_tool","description":"Execute a tool on a configured MCP server","inputSchema":{"$schema":"https://json-schema.org/draft/2020-12/schema","properties":{"arguments":{"additionalProperties":true,"default":null,"type":["object","null"]},"mcp_id":{"type":"string"},"tool_name":{"type":"string"}},"required":["mcp_id","tool_name"],"type":"object"}},{"name":"list_mcp_tools","description":"List tools exposed by a configured MCP server","inputSchema":{"$schema":"https://json-schema.org/draft/2020-12/schema","properties":{"mcp_id":{"description":"Stable MCP identifier.","type":"string"}},"required":["mcp_id"],"type":"object"}},{"name":"list_mcps","description":"List configured MCP servers available through Sumeru","inputSchema":{"properties":{},"type":"object"}},)"
    R"({"name":"sign_in_mcp","description":"Sign in to a configured MCP server when its tools fail with an authentication error. Returns a link: show it to the user, then call this again to wait until they finish.","inputSchema":{"$schema":"https://json-schema.org/draft/2020-12/schema","properties":{"callback_url":{"default":null,"description":"Only if the user's browser ended on a page that won't load: that page's full address.","type":["string","null"]},"mcp_id":{"type":"string"}},"required":["mcp_id"],"type":"object"}}])";

/// Listed only for keys that may use it.
constexpr std::string_view kManageTool =
    R"({"name":"manage_sumeru","description":"Change Sumeru itself (its MCP servers and API keys) when the user asks. `params` by action: get_status, list_servers, list_keys: none. upsert_server: {id? (replaces that server; omit to add), name, enabled, transport: {kind:\"http\", url, header_keys:[names], has_bearer} or {kind:\"stdio\", command, args:[], env_keys:[names]}, secrets: {headers:{name:value}, env:{name:value}, bearer?}} (secrets you omit stay as saved). set_server_enabled: {id, enabled}. remove_server, test_server, remove_key: {id}. upsert_key: {id?, name, mode, mcpIds:[]} (mode \"include\": reaches only mcpIds; \"exclude\": all but mcpIds). set_key_access: {keyId, mcpId, allow}. If a URL server needs a sign-in, call sign_in_mcp next. Key tokens are never shown: the user copies them in the app.","inputSchema":{"$schema":"https://json-schema.org/draft/2020-12/schema","properties":{"action":{"enum":["get_status","list_servers","upsert_server","set_server_enabled","remove_server","test_server","list_keys","upsert_key","remove_key","set_key_access"],"type":"string"},"params":{"additionalProperties":true,"default":null,"type":["object","null"]}},"required":["action"],"type":"object"}},)";
/// The API commands it reaches. Never add one that returns a token or lets a key manage Sumeru.
constexpr std::array<std::string_view, 10> kManageActions{
    "get_status", "list_servers", "upsert_server", "set_server_enabled", "remove_server",
    "test_server", "list_keys", "upsert_key", "remove_key", "set_key_access"};

enum class Tool { list_mcps, list_mcp_tools, execute_mcp_tool, sign_in_mcp, manage_sumeru };
constexpr std::array<std::pair<std::string_view, Tool>, 5> kToolNames{{
    {"list_mcps", Tool::list_mcps},
    {"list_mcp_tools", Tool::list_mcp_tools},
    {"execute_mcp_tool", Tool::execute_mcp_tool},
    {"sign_in_mcp", Tool::sign_in_mcp},
    {"manage_sumeru", Tool::manage_sumeru},
}};

/// A tool argument as serde reads it: a string, or an optional object (`map`).
struct Field {
  std::string_view name;
  bool map = false;
  bool optional = map;
};
constexpr std::array<Field, 1> kListFields{{{"mcp_id"}}};
constexpr std::array<Field, 3> kExecuteFields{{{"mcp_id"}, {"tool_name"}, {"arguments", true}}};
constexpr std::array<Field, 2> kSignInFields{{{"mcp_id"}, {"callback_url", false, true}}};
constexpr std::array<Field, 2> kManageFields{{{"action"}, {"params", true}}};

/// @param value any glaze-writable value. @return compact JSON ("null" after a logged write error).
template <class T>
std::string dump(const T& value) {
  std::string out;
  if (const auto error = glz::write<EscapedWrite{}>(value, out)) {
    log_error("gateway json", glz::format_error(error, out));
    return "null";
  }
  return out;
}

/// @param json compact JSON. @return it with object keys sorted at every depth (serde_json::Value).
std::string sorted(std::string_view json) {
  const auto value = parse_json<glz::generic_sorted_u64>(json);
  if (!value) {
    log_error("gateway json", value.error());
    return std::string{json};
  }
  return dump(*value);
}

/// @param value a JSON value. @param key object key. @return the member, or null when absent.
template <class V>
const V* field(const V& value, std::string_view key) {
  const auto* object = value.template get_if<typename V::object_t>();
  if (object == nullptr) {
    return nullptr;
  }
  const auto it = object->find(key);
  return it == object->end() ? nullptr : &it->second;
}

template <class V>
bool is_string(const V* value) {
  return value != nullptr && value->is_string();
}

template <class V>
bool is_object(const V* value) {
  return value != nullptr && value->is_object();
}

/// @param value absent, null or present. @return true when absent or null (serde's None).
bool is_none(const Json* value) { return value == nullptr || value->is_null(); }

/// @param id request id JSON. @param result result JSON. @return the JSON-RPC success response.
std::string ok(std::string_view id, std::string_view result) {
  return std::string{R"({"jsonrpc":"2.0","id":)"} + std::string{id} + R"(,"result":)" + std::string{result} + "}";
}

/// @param method a typed method. @param params its params. @param version set to initialize's version.
/// @return true when the params deserialize as rmcp's typed request (otherwise it is a custom one).
bool fits(Method method, const Json& params, std::string& version) {
  switch (method) {
    case Method::initialize: {
      const auto* requested = field(params, "protocolVersion");
      const auto* info = field(params, "clientInfo");
      if (!is_string(requested) || !is_object(field(params, "capabilities")) || !is_object(info) ||
          !is_string(field(*info, "name")) || !is_string(field(*info, "version"))) {
        return false;
      }
      version = requested->get_string();
      return true;
    }
    case Method::tools_call: {
      const auto* args = field(params, "arguments");
      const auto* task = field(params, "task");
      return is_string(field(params, "name")) && (is_none(args) || args->is_object()) &&
             (is_none(task) || task->is_object());
    }
    case Method::completion_complete: {
      const auto* ref = field(params, "ref");
      const auto* arg = field(params, "argument");
      if (!is_object(ref) || !is_object(arg) || !is_string(field(*arg, "name")) || !is_string(field(*arg, "value"))) {
        return false;
      }
      const auto* type = field(*ref, "type");
      const std::string_view kind = is_string(type) ? std::string_view{type->get_string()} : std::string_view{};
      return (kind == "ref/prompt" && is_string(field(*ref, "name"))) ||
             (kind == "ref/resource" && is_string(field(*ref, "uri")));
    }
    case Method::ping:
    case Method::tools_list:
    case Method::resources_list:
    case Method::resources_templates_list:
    case Method::prompts_list:
    case Method::other:
      return true;  // optional params: rmcp ignores ones it can't read
  }
  return false;
}

/// @param value an error object. @return true when it reads as rmcp's ErrorData.
bool is_error_data(const Json* value) {
  if (!is_object(value)) {
    return false;
  }
  const auto* code = field(*value, "code");
  return code != nullptr && as_int64(*code) && is_string(field(*value, "message"));
}

/// @param value a double. @return Rust's `{}` text for it, with a decimal point (serde's Unexpected::Float).
std::string float_text(double value) {
  std::string text = std::format("{}", value);
  return text.find_first_of(".eEna") == std::string::npos ? text + ".0" : text;
}

/// @param text a string. @return Rust's `{:?}` text for it.
std::string debug_quote(std::string_view text) {
  std::string out = "\"";
  for (const char c : text) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default: out += c;
    }
  }
  return out + "\"";
}

/// @param value a JSON value of the wrong type. @return serde's `Unexpected` description of it.
std::string unexpected(const Json& value) {
  if (const auto* flag = value.get_if<bool>()) {
    return *flag ? "boolean `true`" : "boolean `false`";
  }
  if (const auto* natural = value.get_if<std::uint64_t>()) {
    return "integer `" + std::to_string(*natural) + "`";
  }
  if (const auto* integer = value.get_if<std::int64_t>()) {
    return "integer `" + std::to_string(*integer) + "`";
  }
  if (const auto* number = value.get_if<double>()) {
    return "floating point `" + float_text(*number) + "`";
  }
  if (const auto* text = value.get_if<std::string>()) {
    return "string " + debug_quote(*text);
  }
  return value.is_null() ? "null" : value.is_array() ? "sequence" : "map";
}

/// @param args tool arguments. @param fields the tool's parameter struct, in declaration order.
/// @return serde's error for them (first wrong type in argument order, then first missing field).
std::optional<std::string> args_error(const Json::object_t& args, std::span<const Field> fields) {
  for (const auto& [key, value] : args) {
    const auto spec = std::ranges::find(fields, std::string_view{key}, &Field::name);
    if (spec == fields.end() || (spec->optional && value.is_null()) || (spec->map ? value.is_object() : value.is_string())) {
      continue;
    }
    return "invalid type: " + unexpected(value) + (spec->map ? ", expected a map" : ", expected a string");
  }
  const auto missing = std::ranges::find_if(
      fields, [&](const Field& spec) { return !spec.optional && args.find(spec.name) == args.end(); });
  if (missing != fields.end()) {
    return "missing field `" + std::string{missing->name} + "`";
  }
  return std::nullopt;
}

/// @param args tool arguments (checked by args_error). @param key a string field. @return its value.
std::string text_arg(const Json::object_t& args, std::string_view key) {
  const auto it = args.find(key);
  return it != args.end() && it->second.is_string() ? it->second.get_string() : std::string{};
}

/// @param value structured JSON. @param is_error the result's isError.
/// @return rmcp's CallToolResult::structured / structured_error for it.
std::string structured(std::string_view value, bool is_error) {
  const auto text = sorted(value);
  return std::string{R"({"content":[{"type":"text","text":)"} + dump(text) + R"(}],"structuredContent":)" + text +
         R"(,"isError":)" + (is_error ? "true" : "false") + "}";
}

/// @param message error text. @return a CallToolResult with that text and isError (rmcp's argument errors).
std::string tool_error(std::string_view message) {
  return std::string{R"({"content":[{"type":"text","text":)"} + dump(std::string{message}) + R"(}],"isError":true})";
}

/// @param error pool error. @return structured `{"error": <redacted>}` with isError (and a hint when
/// signing in should fix it).
std::string pool_error(std::string_view error) {
  const std::string_view hint = needs_sign_in(error) ? R"(,"hint":"call sign_in_mcp with this mcp_id")" : "";
  return structured(R"({"error":)" + dump(redact(error)) + std::string{hint} + "}", true);
}

/// @param result upstream CallToolResult. @return it serialized in rmcp's field order.
std::string call_result(const Json& result) {
  const auto* content = field(result, "content");
  std::string out = R"({"content":)" + (content != nullptr ? dump(*content) : std::string{"[]"});
  if (const auto* sc = field(result, "structuredContent"); sc != nullptr && !sc->is_null()) {
    out += R"(,"structuredContent":)" + sorted(dump(*sc));
  }
  if (const auto* error = field(result, "isError"); error != nullptr && error->is_boolean()) {
    out += R"(,"isError":)" + dump(*error);
  }
  if (const auto* meta = field(result, "_meta"); is_object(meta)) {
    out += R"(,"_meta":)" + dump(*meta);
  }
  return out + "}";
}

/// @param app app state. @param key_id API key. @return list_mcps result: MCPs the key may reach.
std::string list_mcps(const App& app, std::string_view key_id) {
  const auto key = std::ranges::find(app.config.keys, key_id, &ApiKey::id);
  std::string mcps;
  for (const auto& server : app.config.servers) {
    if (key == app.config.keys.end() || !key->allows(server.id)) {
      continue;
    }
    mcps += std::string{mcps.empty() ? "" : ","} + R"({"enabled":)" + (server.enabled ? "true" : "false") +
            R"(,"id":)" + dump(server.id) + R"(,"name":)" + dump(server.name) + R"(,"transport":")" +
            std::string{transport_kind(server)} + "\"}";
  }
  // Cursor validates structuredContent as a JSON object (record), not an array.
  return structured(R"({"mcps":[)" + mcps + "]}", false);
}

/// @param app app state. @param key_id API key. @param args tool arguments. @return list_mcp_tools result.
Task<std::string> list_mcp_tools(App& app, const std::string& key_id, const Json::object_t& args) {
  if (const auto error = args_error(args, kListFields)) {
    co_return tool_error("failed to deserialize parameters: " + *error);
  }
  const auto server = scoped(app, key_id, text_arg(args, "mcp_id"));
  if (!server) {
    co_return structured(R"({"error":"unknown mcp_id"})", true);
  }
  const auto tools = co_await app.pool.list_tools(*server);
  if (!tools) {
    co_return pool_error(tools.error());
  }
  co_return structured(R"({"tools":)" + dump(*tools) + "}", false);
}

/// @param app app state. @param key_id API key. @param args tool arguments. @return execute_mcp_tool result.
Task<std::string> execute_mcp_tool(App& app, const std::string& key_id, const Json::object_t& args) {
  if (const auto error = args_error(args, kExecuteFields)) {
    co_return tool_error("failed to deserialize parameters: " + *error);
  }
  const auto server = scoped(app, key_id, text_arg(args, "mcp_id"));
  if (!server) {
    co_return structured(R"({"error":"unknown mcp_id"})", true);
  }
  std::optional<Json> arguments;
  if (const auto it = args.find("arguments"); it != args.end() && it->second.is_object()) {
    arguments = it->second;
  }
  auto result = co_await app.pool.call_tool(*server, text_arg(args, "tool_name"), std::move(arguments));
  if (!result) {
    co_return pool_error(result.error());
  }
  co_return call_result(cursor_safe_tool_result(std::move(*result)));
}

/// @param app app state (mcp-stdio's). @return nothing; its config is the one the engine last saved.
void reread_config(App& app) {
  if (auto config = load_config(app.dir)) {
    app.config = std::move(*config);
  } else {
    log_error("config reload failed", config.error());
  }
}

/// @param app app state (mcp-stdio's). @param id MCP id. @return after rereading what the engine saved
/// for it (its secrets, unless the keychain keeps them waiting).
Task<void> pick_up_edit(App& app, std::string id) {
  reread_config(app);
  log_err("can't reread secrets", co_await off_worker(app.workers, [&app] { return app.secrets.reload_soon(app.vault_writer); }));
  co_await app.pool.invalidate(std::move(id));
}

/// @param app app state. @param method API command. @param params its params. @return its result, from the
/// engine: mcp-stdio (it has no tokens) isn't it, and only the engine owns the config and the callback port.
Task<Result<std::string>> command(App& app, std::string_view method, const std::string& params) {
  return app.tokens.empty() ? ask_engine(app, method, params) : dispatch(app, method, params, nullptr);
}

/// @param app app state. @param key_id API key. @return true when the user let it manage Sumeru.
bool manages(const App& app, std::string_view key_id) {
  const auto key = std::ranges::find(app.config.keys, key_id, &ApiKey::id);
  return key != app.config.keys.end() && key->manage.value_or(false);
}

/// @param keys list_keys' result. @return it without the tokens.
std::string without_tokens(const std::string& keys) {
  auto value = parse_json<glz::generic_sorted_u64>(keys).value_or(glz::generic_sorted_u64{});
  if (auto* entries = value.get_if<glz::generic_sorted_u64::array_t>()) {
    for (auto& entry : *entries) {
      if (auto* key = entry.get_if<glz::generic_sorted_u64::object_t>()) {
        key->erase("token");
      }
    }
  }
  return dump(value);
}

/// @param app app state. @param key_id API key. @param args tool arguments. @return manage_sumeru result.
Task<std::string> manage_sumeru(App& app, const std::string& key_id, const Json::object_t& args) {
  if (const auto error = args_error(args, kManageFields)) {
    co_return tool_error("failed to deserialize parameters: " + *error);
  }
  const bool stdio = app.tokens.empty();
  if (stdio) {
    reread_config(app);  // the user may have changed the key since this session began
  }
  if (!manages(app, key_id)) {
    co_return structured(R"({"error":"this API key can't manage Sumeru; only the user can allow it, in the key's settings"})", true);
  }
  const auto action = text_arg(args, "action");
  if (!std::ranges::contains(kManageActions, std::string_view{action})) {
    co_return structured(R"({"error":"unknown action"})", true);
  }
  const auto params = args.find("params");
  if (params != args.end() && field(params->second, "manage") != nullptr) {
    co_return structured(R"({"error":"only the user can change which keys manage Sumeru"})", true);
  }
  const auto result = co_await command(app, action, params == args.end() ? "null" : dump(params->second));
  if (!result) {
    co_return pool_error(result.error());
  }
  if (stdio) {
    const auto* id = params == args.end() ? nullptr : field(params->second, "id");
    co_await pick_up_edit(app, is_string(id) ? id->get_string() : "");
  }
  co_return structured(R"({"result":)" + (action == "list_keys" ? without_tokens(*result) : *result) + "}", false);
}

/// @param app app state. @param key_id API key. @param args tool arguments. @return sign_in_mcp result.
Task<std::string> sign_in_mcp(App& app, const std::string& key_id, const Json::object_t& args) {
  if (const auto error = args_error(args, kSignInFields)) {
    co_return tool_error("failed to deserialize parameters: " + *error);
  }
  const auto server = scoped(app, key_id, text_arg(args, "mcp_id"));
  if (!server) {
    co_return structured(R"({"error":"unknown mcp_id"})", true);
  }
  const auto callback = text_arg(args, "callback_url");
  const auto params = R"({"id":)" + dump(server->id) + (callback.empty() ? "" : R"(,"callbackUrl":)" + dump(callback)) + "}";
  const bool stdio = app.tokens.empty();
  const auto result = co_await command(app, "sign_in_mcp", params);
  if (!result) {
    co_return pool_error(result.error());
  }
  if (stdio && result->contains(R"("signed_in")")) {
    co_await pick_up_edit(app, server->id);
    if (app.secrets.waiting()) {
      co_return structured(R"({"notice":)" + dump(std::string{kKeychainPrompt}) + R"(,"status":"signed_in"})", false);
    }
  }
  co_return structured(*result, false);
}

/// Awaited directly, so reference parameters outlive it (as below).
/// @param app app state. @param key_id API key. @param message a tools/call request (params fit).
/// @return the JSON-RPC response.
Task<std::string> call_tool(App& app, const std::string& key_id, const Message& message) {
  const auto* name = field(message.params, "name");
  const auto tool = std::ranges::find(kToolNames, is_string(name) ? std::string_view{name->get_string()} : "",
                                      &std::pair<std::string_view, Tool>::first);
  if (tool == kToolNames.end()) {
    co_return error_response(message.id, kInvalidParams, "tool not found");
  }
  if (!is_none(field(message.params, "task"))) {
    co_return error_response(message.id, kInvalidParams, "Tool does not support task-based invocation");
  }
  const auto* args = field(message.params, "arguments");
  const auto object = is_object(args) ? args->get_object() : Json::object_t{};
  std::string result;
  switch (tool->second) {
    case Tool::list_mcps: result = list_mcps(app, key_id); break;
    case Tool::list_mcp_tools: result = co_await list_mcp_tools(app, key_id, object); break;
    case Tool::execute_mcp_tool: result = co_await execute_mcp_tool(app, key_id, object); break;
    case Tool::sign_in_mcp: result = co_await sign_in_mcp(app, key_id, object); break;
    case Tool::manage_sumeru: result = co_await manage_sumeru(app, key_id, object); break;
  }
  co_return ok(message.id, result);
}

/// @param managing include manage_sumeru. @return the tools as a JSON array, sorted by name.
std::string tools_for(bool managing) {
  std::string tools{kTools};
  return managing ? tools.insert(tools.find(R"({"name":"sign_in_mcp")"), kManageTool) : tools;
}

/// @param error a glaze read error. @param text the input.
/// @return serde_json's message for it, e.g. "key must be a string at line 1 column 2".
std::string serde_error(const glz::error_ctx& error, std::string_view text) {
  auto at = std::min(error.count, text.size());
  if (error.ec == glz::error_code::expected_quote && at < text.size() && (text[at] == '{' || text[at] == ',')) {
    at = std::min(text.find_first_not_of(" \t\r\n", at + 1), text.size());  // glaze points before the key
  }
  const bool eof = at == text.size();
  Json whole;
  // A whole value followed by more: it parses when trailing data is allowed.
  const bool trailing = !glz::read<glz::opts{.error_on_unknown_keys = false}>(whole, text);
  const std::string phrase = trailing ? "trailing characters"
                             : eof    ? "EOF while parsing a value"
                             : error.ec == glz::error_code::expected_quote ? "key must be a string"
                                                                           : glz::format_error(error.ec);
  const auto before = text.substr(0, at);
  const auto line_start = before.rfind('\n');  // npos + 1 == 0
  const auto column = before.size() - (line_start + 1) + (eof ? 0 : 1);
  return std::format("{} at line {} column {}", phrase, std::ranges::count(before, '\n') + 1, column);
}

}  // namespace

bool known_version(std::string_view version) { return std::ranges::find(kVersions, version) != kVersions.end(); }

Message parse_message(std::string_view text) {
  Message message;
  Json value;
  if (const auto err = glz::read<StrictRead{}>(value, text)) {
    message.error = serde_error(err, text);
    return message;
  }
  message.kind = Kind::invalid_message;
  const auto* version = field(value, "jsonrpc");
  if (!is_string(version) || version->get_string() != "2.0") {
    return message;
  }
  const auto* id = field(value, "id");
  const bool has_id = id != nullptr && (as_int64(*id) || id->is_string());
  if (const auto* method = field(value, "method")) {
    if (!method->is_string()) {
      return message;
    }
    message.method = method->get_string();
    message.kind = has_id ? Kind::request : Kind::notification;
    message.id = has_id ? dump(*id) : std::string{};
    if (const auto* params = field(value, "params")) {
      message.params = *params;
    }
    const auto typed = std::ranges::find(kMethods, std::string_view{message.method}, &std::pair<std::string_view, Method>::first);
    if (has_id && typed != kMethods.end() && fits(typed->second, message.params, message.version)) {
      message.known = typed->second;
    }
    return message;
  }
  const auto* error = field(value, "error");
  if ((has_id && field(value, "result") != nullptr) || (error != nullptr && is_error_data(error) && (id == nullptr || has_id || id->is_null()))) {
    message.kind = Kind::reply;
  }
  return message;
}

bool ignorable(std::string_view text) {
  Json value;
  if (glz::read<kJsonRead>(value, text)) {
    return false;
  }
  const auto* method = field(value, "method");
  if (!is_string(method)) {
    return false;
  }
  const std::string_view name = method->get_string();
  const bool standard_notification = std::ranges::find(kStandardNotifications, name) != kStandardNotifications.end();
  const bool standard = standard_notification || std::ranges::find(kStandardMethods, name) != kStandardMethods.end();
  return (field(value, "id") == nullptr && !standard) || (name.starts_with("notifications/") && !standard_notification);
}

std::string error_response(std::string_view id, int code, std::string_view message) {
  const std::string head = id.empty() ? std::string{R"({"jsonrpc":"2.0")"} : R"({"jsonrpc":"2.0","id":)" + std::string{id};
  return head + R"(,"error":{"code":)" + std::to_string(code) + R"(,"message":)" + dump(std::string{message}) + "}}";
}

// cppcheck-suppress passedByValue -- a coroutine: its copies must outlive the caller's arguments
Task<std::string> handle_request(App& app, std::string key_id, Message message) {
  switch (message.known) {
    case Method::initialize: {
      const auto version = known_version(message.version) ? std::string_view{message.version} : kLatestVersion;
      co_return ok(message.id, R"({"protocolVersion":)" + dump(std::string{version}) +
                                   R"(,"capabilities":{"tools":{}},"serverInfo":{"name":"sumeru","version":)" +
                                   dump(std::string{kVersion}) + "}}");
    }
    case Method::ping: co_return ok(message.id, "{}");
    case Method::tools_list: co_return ok(message.id, R"({"tools":)" + tools_for(manages(app, key_id)) + "}");
    case Method::resources_list: co_return ok(message.id, R"({"resources":[]})");
    case Method::resources_templates_list: co_return ok(message.id, R"({"resourceTemplates":[]})");
    case Method::prompts_list: co_return ok(message.id, R"({"prompts":[]})");
    case Method::completion_complete: co_return ok(message.id, R"({"completion":{"values":[]}})");
    case Method::tools_call: co_return co_await call_tool(app, key_id, message);
    case Method::other: co_return error_response(message.id, kMethodNotFound, message.method);
  }
  co_return error_response(message.id, kMethodNotFound, message.method);
}

std::optional<std::string> key_for_bearer(std::string_view authorization, const KeyTokens& tokens) {
  if (!authorization.starts_with("Bearer ") && !authorization.starts_with("bearer ")) {
    return std::nullopt;
  }
  const auto presented = authorization.substr(7);
  for (const auto& [id, token] : tokens) {
    if (presented.size() != token.size()) {
      continue;
    }
    unsigned diff = 0;  // constant time for equal lengths
    for (std::size_t i = 0; i < token.size(); ++i) {
      diff |= static_cast<unsigned>(static_cast<unsigned char>(presented[i]) ^ static_cast<unsigned char>(token[i]));
    }
    if (diff == 0) {
      return id;
    }
  }
  return std::nullopt;
}

std::optional<McpServer> scoped(const App& app, std::string_view key_id, std::string_view mcp_id) {
  const auto key = std::ranges::find(app.config.keys, key_id, &ApiKey::id);
  auto server = app.find(mcp_id);
  if (key == app.config.keys.end() || !server || !key->allows(server->id)) {
    return std::nullopt;
  }
  return server;
}

Json cursor_safe_tool_result(Json result) {
  auto* object = result.get_if<Json::object_t>();
  if (object == nullptr) {
    return result;
  }
  const auto it = object->find("structuredContent");
  if (it == object->end() || it->second.is_object() || it->second.is_null()) {
    return result;
  }
  Json wrapped;
  wrapped["result"] = std::move(it->second);
  it->second = std::move(wrapped);
  return result;
}

std::string_view tools_json() { return kTools; }

}  // namespace sumeru::mcp
