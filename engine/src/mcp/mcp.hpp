#pragma once
// MCP client (JSON-RPC 2.0), mirroring rmcp 2.2.0's client: initialize, then
// notifications/initialized, then requests. Two transports, picked once at connect:
//  - stdio: a child process speaking newline-delimited JSON on stdin/stdout (stderr inherited).
//  - Streamable HTTP: one POST per message; the reply is JSON or an SSE stream; Mcp-Session-Id
//    and MCP-Protocol-Version are sent once the server sets them; an expired session (404) is
//    re-initialized once.
// Requests may overlap; replies are matched by id. Runs on the engine thread.

#include "app/services.hpp"
#include "config/config.hpp"
#include "core/async.hpp"
#include "core/core.hpp"
#include "core/json.hpp"
#include "net/http.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace sumeru {

/// rmcp 2.2.0's ProtocolVersion::LATEST, sent in initialize.
inline constexpr std::string_view kMcpProtocolVersion = "2025-11-25";
/// rmcp's default client info (Implementation::from_build_env() inside the rmcp crate).
inline constexpr std::string_view kMcpClientName = "rmcp";
inline constexpr std::string_view kMcpClientVersion = "2.2.0";
/// Upper bounds on one request (rmcp has none), so a hung upstream can't hold a gateway call
/// forever (AGENTS.md rule 2). Tool calls get longer: some tools run whole agents or builds.
inline constexpr std::chrono::minutes kMcpRequestTimeout{10};
inline constexpr std::chrono::minutes kMcpCallTimeout{60};
/// Largest JSON-RPC message (stdio line, HTTP body or SSE event) accepted from an upstream.
inline constexpr std::size_t kMcpMaxMessage = std::size_t{16} << 20U;
/// Most tools/list pages followed before giving up on a server that never ends its cursor chain.
inline constexpr int kMcpMaxPages = 100;

class McpClient {
  struct Key {
    explicit Key() = default;
  };

 public:
  using Clock = std::chrono::steady_clock;
  struct Stdio;  ///< child process state (mcp/stdio.cpp)
  struct Http;   ///< Streamable HTTP state (mcp/streamable.cpp)
  using Transport = std::variant<std::shared_ptr<Stdio>, std::unique_ptr<Http>>;

  /// For spawn/dial only (Key is private). @param transport a started transport.
  McpClient(Key /*only members can make one*/, Transport transport);

  /// @param exec engine executor. @param command executable path or name looked up on PATH.
  /// @param args arguments. @param env the child's only env vars besides PATH and HOME.
  /// @param deadline spawn + initialize deadline. @return a connected client, or the spawn or
  /// handshake error.
  static Task<Result<std::shared_ptr<McpClient>>> spawn(asio::any_io_executor exec, std::string command,
                                                         std::vector<std::string> args, Headers env,
                                                         Clock::time_point deadline);

  /// @param http HTTP client (outlives the result). @param url MCP endpoint. @param headers sent
  /// with every request. @param bearer sent as `Authorization: Bearer`. @param deadline dial +
  /// initialize deadline. @return a connected client; an HTTP 401 error says "Auth required"
  /// (with WWW-Authenticate) or "HTTP 401".
  static Task<Result<std::shared_ptr<McpClient>>> dial(HttpClient& http, std::string url, Headers headers,
                                                        std::optional<std::string> bearer, Clock::time_point deadline);

  McpClient(const McpClient&) = delete;
  McpClient& operator=(const McpClient&) = delete;
  ~McpClient();  ///< kills a child that is still running

  /// @return every page of tools/list (following nextCursor, at most kMcpMaxPages pages).
  Task<Result<std::vector<Json>>> list_tools();
  /// @param name tool. @param arguments JSON object, if any. @return the CallToolResult object.
  Task<Result<Json>> call_tool(std::string name, std::optional<Json> arguments);
  /// @return true once the transport is gone (child exited, or close() ran).
  [[nodiscard]] bool closed() const;
  /// Kills the child, or deletes the HTTP session (bounded by `limit`).
  /// @param limit longest wait. @return ok, or why the session delete failed.
  Task<Status> close(Clock::duration limit);

  /// @param method JSON-RPC method. @param params its params. @param deadline reply deadline.
  /// @return the reply's `result`, or "Mcp error: <code>: <message>" / a transport error.
  Task<Result<Json>> request(std::string method, Json params, Clock::time_point deadline);

 private:
  Task<Status> handshake(Clock::time_point deadline);
  Task<Status> notify(std::string method, Clock::time_point deadline);

  Transport transport_;
  std::int64_t next_id_ = 0;  ///< rmcp counts from 0; initialize is id 0
};

namespace mcp {

/// @param id request id. @param method method. @param params params (omitted when null).
/// @return the JSON-RPC request (or a notification when `id` is nullopt) as one line of JSON.
Result<std::string> encode(std::optional<std::int64_t> id, std::string_view method, const Json& params);

/// @param message parsed JSON-RPC message. @return its numeric id, if it has one.
std::optional<std::int64_t> message_id(const Json& message);

/// @param reply a JSON-RPC response or error. @return its `result`, or "Mcp error: <code>: <message>".
Result<Json> unwrap(const Json& reply);

/// @param message a parsed message. @return true for a response or error (no `method`).
bool is_reply(const Json& message);

/// @param request a server-to-client request. @return the reply rmcp's default client handler
/// gives: ping -> {}, roots/list -> {"roots": []}, anything else -> -32601 Method not found.
Result<std::string> answer_server_request(const Json& request);

/// @param limit a duration. @return it as Rust's Debug prints a Duration ("30s", "300ms", "1.5s").
std::string format_duration(std::chrono::milliseconds limit);

/// Loads secrets (off the engine thread, only when the server has some), spawns or dials, and
/// initializes, all within `limit` (pool.rs `connect`).
/// @param services app services. @param server enabled server. @param limit time limit.
/// @return a connected client, "<name> did not finish connecting within <limit>", or a
/// redacted connect error.
Task<Result<std::shared_ptr<McpClient>>> connect(Services services, McpServer server, std::chrono::milliseconds limit);

}  // namespace mcp

}  // namespace sumeru
