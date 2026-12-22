#pragma once
// Authenticated Streamable HTTP MCP gateway on 127.0.0.1:7341 exposing three meta-tools
// (list_mcps, list_mcp_tools, execute_mcp_tool), and the same server over stdio (`mcp-stdio`).

#include "app/services.hpp"
#include "core/async.hpp"
#include "core/core.hpp"

#include <string>

namespace sumeru {

class App;

/// @param app app state. @return ok once listening, or when a healthy Sumeru already owns the
/// port; an error such as "127.0.0.1:7341 already in use (quit the other sumeru, then Resume)".
Task<Status> start_gateway(App& app);

/// @param app app state. @return ok after the listener stops (3 s limit) and the pool is cleared.
Task<Status> stop_gateway(App& app);

/// @param services app services. @param token Default key token.
/// @return true when the Sumeru on 127.0.0.1:7341 answers initialize as "sumeru" within 2 s.
Task<bool> existing_endpoint_healthy(Services& services, std::string token);

/// @param app app state. @param key_id API key scoping the session.
/// @return ok after the MCP session on stdin/stdout ends (EOF).
Task<Status> serve_stdio(App& app, std::string key_id);

}  // namespace sumeru
