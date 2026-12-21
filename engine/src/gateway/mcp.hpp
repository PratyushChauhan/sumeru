#pragma once
// The gateway's MCP server, shared by HTTP and stdio: JSON-RPC message parsing and the three
// meta-tools. Byte-compatible with the Rust gateway (rmcp 2.2): same key order, error codes and
// texts (tests/golden/gateway). Runs on the engine thread.

#include "config/secrets.hpp"
#include "core/async.hpp"
#include "core/json.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace sumeru {

class App;

namespace mcp {

/// Incoming JSON with exact integers (request ids, tool arguments).
using Wire = glz::generic_i64;

/// What a line or POST body holds (rmcp's untagged `JsonRpcMessage`).
enum class Kind {
  invalid_json,     ///< not JSON at all
  invalid_message,  ///< JSON, but no JSON-RPC 2.0 message
  request,          ///< has a method and an integer or string id
  notification,     ///< has a method and no usable id
  reply,            ///< a response or error from the client
};

/// Request methods the gateway answers itself; `other` gets -32601 with the method name.
enum class Method {
  initialize,
  ping,
  tools_list,
  tools_call,
  resources_list,
  resources_templates_list,
  prompts_list,
  completion_complete,
  other,
};

struct Message {
  Kind kind = Kind::invalid_json;
  std::string error;   ///< parser message for invalid_json
  std::string id;      ///< request id as JSON text
  std::string method;  ///< method name (requests and notifications)
  Method known = Method::other;  ///< typed method; `other` also when its params don't fit
  Wire params;                   ///< null when absent
  std::string version;           ///< initialize's params.protocolVersion
};

/// @param text one JSON-RPC message. @return its kind, id, method and validated params.
Message parse_message(std::string_view text);

/// @param text a line that parse_message rejected as invalid_message.
/// @return true when rmcp skips it silently (a non-MCP notification), false to answer -32600.
bool ignorable(std::string_view text);

/// @param version a protocol version. @return true for the versions rmcp knows.
bool known_version(std::string_view version);

/// @param id request id JSON text, or empty for none. @param code JSON-RPC code. @param message text.
/// @return the JSON-RPC error response.
std::string error_response(std::string_view id, int code, std::string_view message);

/// @param app app state. @param key_id API key scoping the request. @param message a request.
/// @return the JSON-RPC response text.
Task<std::string> handle_request(App& app, std::string key_id, Message message);

/// @param authorization Authorization header value. @param tokens (key id, token) pairs.
/// @return the id of the key whose token matches (`Bearer ` or `bearer `, constant time).
std::optional<std::string> key_for_bearer(std::string_view authorization, const KeyTokens& tokens);

/// @param app app state. @param key_id API key. @param mcp_id MCP id.
/// @return the server when it exists and the key may reach it.
std::optional<McpServer> scoped(const App& app, std::string_view key_id, std::string_view mcp_id);

/// @param result upstream CallToolResult. @return it with non-object structuredContent wrapped as
/// `{"result": ...}` (Cursor validates structuredContent as an object).
Json cursor_safe_tool_result(Json result);

/// @return the tools/list `tools` array (exact rmcp/schemars output).
std::string_view tools_json();

}  // namespace mcp
}  // namespace sumeru
