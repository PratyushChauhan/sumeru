#pragma once
// Lazy, reusable upstream MCP clients (stdio child processes or Streamable HTTP), one per MCP id,
// reconnected when the server's transport changes. Runs on the engine thread.

#include "app/services.hpp"
#include "config/config.hpp"
#include "core/async.hpp"
#include "core/core.hpp"
#include "core/json.hpp"

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sumeru {

/// @param error a pool error. @return true when signing in to the MCP should fix it (a 401, or a
/// refresh that was rejected).
bool needs_sign_in(std::string_view error);

class Pool {
 public:
  /// @param services engine executor, workers, secrets and HTTP client (must outlive the pool).
  explicit Pool(Services services);
  Pool(const Pool&) = delete;
  Pool& operator=(const Pool&) = delete;
  ~Pool();

  /// Connects on first use (spawn/dial + initialize within 30 s; on a 401 with a stored OAuth
  /// refresh token, refreshes once and reconnects). Reconnects once if a cached connection failed.
  /// @param server enabled server. @return upstream `Tool` objects from every tools/list page,
  /// or a redacted error ("mcp is disabled", connect/auth failures).
  Task<Result<std::vector<Json>>> list_tools(const McpServer& server);

  /// @param server enabled server. @param tool_name upstream tool. @param arguments JSON object, if any.
  /// @return upstream `CallToolResult` object; retried once after a reconnect only on HTTP 401.
  Task<Result<Json>> call_tool(const McpServer& server, std::string tool_name, std::optional<Json> arguments);

  /// @param id MCP id. @return after closing (2 s limit) and dropping its cached client.
  Task<void> invalidate(std::string id);

  /// @return after closing every cached client.
  Task<void> clear();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace sumeru
