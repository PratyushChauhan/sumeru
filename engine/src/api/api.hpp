#pragma once
// UI-agnostic app API: one function per command, `dispatch` by name, the `sumeru engine` stdio
// loop (macOS app, Linux host) and the `engine.sock` server (CLI). Commands and their JSON params
// and results are those of the Rust `api.rs`, unchanged: src/lib/api.js and
// macos/Sources/SumeruKit/Engine.swift depend on them.

#include "app/app.hpp"
#include "core/async.hpp"
#include "core/core.hpp"
#include "oauth/oauth.hpp"

#include <string>
#include <string_view>

namespace sumeru {

/// Socket file in the config dir where the engine answers CLI requests.
inline constexpr std::string_view kSocketName = "engine.sock";

/// @param app app state. @param method command name. @param params JSON params text (camelCase;
/// "" or "null" when absent). @param sign_in receives an OAuth sign-in URL (CLI only), or null.
/// @return the result as JSON text; "invalid params: …" / "unknown method \"…\"" / command errors.
Task<Result<std::string>> dispatch(App& app, std::string_view method, std::string_view params, SignInChannel* sign_in);

/// @param app app state. @param line request `{"id", "method", "params"?}`. @param sign_in as dispatch.
/// @return one reply line (no newline): `{"id", "result"}` or `{"id", "error"}`; a bad line gets id null.
Task<std::string> handle_line(App& app, std::string line, SignInChannel* sign_in);

/// For processes that aren't the engine (mcp-stdio): has the running one do it.
/// @param app app state. @param method command name. @param params JSON params text.
/// @return the result as JSON text, or its error; asks to open Sumeru when no engine runs.
Task<Result<std::string>> ask_engine(App& app, std::string_view method, std::string_view params);

/// @param app app state. @return after taking the store lock (5 s, else keeps waiting in the
/// background), loading key tokens and starting the gateway; failures are logged.
Task<void> autostart_gateway(App& app);

/// @param app app state. @return once stdin closes: answers JSON lines on stdin (replies on stdout,
/// concurrently), then stops the gateway.
Task<void> serve_engine(App& app);

}  // namespace sumeru
