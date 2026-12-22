#pragma once
// Private to the API and CLI (and their tests): the JSON value both speak, serde-compatible
// messages, the commands behind `dispatch`, and the engine's stdio and socket servers.

#include "api/api.hpp"
#include "config/lock.hpp"
#include "core/json.hpp"

#include <algorithm>
#include <chrono>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace sumeru {

/// Any JSON value as serde_json's `Value` writes it: object keys sorted, integers exact.
using Value = glz::generic_sorted_u64;

/// Longest JSON line the engine and its socket read (longer ones are refused).
inline constexpr std::size_t kMaxLine = std::size_t{16} << 20U;
/// How long a config edit waits for another one (or a CLI holding the store) to finish.
inline constexpr auto kEditWait = std::chrono::seconds{10};
/// "Forever" for lock waits, kept small enough that `now + wait` cannot overflow.
inline constexpr std::chrono::milliseconds kForever = std::chrono::hours{24 * 365 * 10};

/// @param value an object. @param key a key. @return its value, or null when absent.
const Value& field(const Value& value, std::string_view key);
/// @param value any value. @return its string content (empty when not a string).
std::string string_of(const Value& value);
/// @param value any value. @return its array items (empty when not an array).
std::span<const Value> list(const Value& value);
/// @param value any value. @return compact JSON (sorted keys); "null" if writing fails.
std::string write_value(const Value& value);
/// @param text a string. @return it quoted as Rust's `{:?}` prints a str.
std::string debug_quote(std::string_view text);
/// @param value any value. @return how serde names it in "invalid type" errors (`string "x"`, `map`…).
std::string unexpected(const Value& value);

/// @param value any reflectable value. @return it as a Value (null members kept, as serde writes them).
template <class T>
Result<Value> to_value(const T& value) {
  static constexpr JsonWrite kWithNulls{{.skip_null_members = false}};
  std::string out;
  if (const auto err = glz::write<kWithNulls>(value, out)) {
    return fail(glz::format_error(err, out));
  }
  return parse_json<Value>(out);
}

/// serde's from_value for command params. @param params JSON text. @param type the Rust struct
/// name. @param required keys serde requires. @return the params, or "invalid params: …".
template <class T>
Result<T> params_as(const std::string& params, std::string_view type, std::initializer_list<std::string_view> required) {
  const auto value = parse_json<Value>(params);
  if (!value) {
    return fail("invalid params: " + value.error());
  }
  if (!value->is_object()) {
    return fail("invalid params: invalid type: " + unexpected(*value) + ", expected struct " + std::string{type});
  }
  const auto* missing = std::ranges::find_if(required, [&value](std::string_view key) { return !value->contains(key); });
  if (missing != required.end()) {
    return fail("invalid params: missing field `" + std::string{*missing} + "`");
  }
  auto typed = parse_json<T>(params);
  if (!typed) {
    return fail("invalid params: " + typed.error());
  }
  return typed;
}

namespace api_wire {
struct IdParam {
  std::string id;
};
}  // namespace api_wire

namespace api {

/// A config edit in progress: other edits wait until it is committed or dropped.
struct Edit {
  AsyncMutex::Guard guard;
  AppConfig config;  ///< a copy of the live config to change
};

/// @param app app state. @return the edit once no other runs (waits up to kEditWait), or the
/// "config is locked" error.
Task<Result<Edit>> begin_edit(App& app);

/// @param app app state. @param edit the changed config. @return ok once it is saved and live.
Status commit(App& app, Edit edit);

/// Edits run one at a time (GUI, CLI, parallel requests), so none is lost; slow follow-ups (pool,
/// keychain) belong after this returns. @param app app state. @param change `Result<T>(AppConfig&)`.
/// @return the change's result once the config is saved and live.
template <class F>
Task<std::invoke_result_t<F&, AppConfig&>> edit_config(App& app, F change) {
  auto edit = co_await begin_edit(app);
  if (!edit) {
    co_return fail(edit.error());
  }
  auto out = change(edit->config);
  if (!out) {
    co_return out;
  }
  if (auto saved = commit(app, std::move(*edit)); !saved) {
    co_return fail(saved.error());
  }
  co_return out;
}

/// The commands behind `dispatch`; `params` is the request's params as JSON text.
/// Each @return the command's result as a Value, or its user-facing error.
Task<Result<Value>> get_status(App& app);
Result<Value> list_servers(const App& app);
Task<Result<Value>> upsert_server(App& app, const std::string& params);
Task<Result<Value>> set_server_enabled(App& app, const std::string& params);
Task<Result<Value>> remove_server(App& app, const std::string& params);
Value list_keys(const App& app);
Task<Result<Value>> upsert_key(App& app, const std::string& params);
Task<Result<Value>> remove_key(App& app, const std::string& params);
Task<Result<Value>> set_key_access(App& app, const std::string& params);
/// Lets agents with a key manage Sumeru, or not. Never reachable from `manage_sumeru`.
Task<Result<Value>> set_key_manage(App& app, const std::string& params);
Task<Result<Value>> rotate_key(App& app, const std::string& params);
Task<Result<Value>> test_server(App& app, const std::string& params);
Task<Result<Value>> test_draft(App& app, const std::string& params);
Task<Result<Value>> probe_mcp_auth(App& app, const std::string& params);
/// @param sign_in receives the sign-in URL (CLI), or null to open the browser.
Task<Result<Value>> start_mcp_oauth(App& app, const std::string& params, SignInChannel* sign_in);
/// Signs in to an MCP through an agent: `{"status": "pending", "url", "message"}` until the user is
/// done, then `{"status": "signed_in", "tools"}`. Waits up to 45 s for a sign-in already under way.
Task<Result<Value>> sign_in_mcp(App& app, const std::string& params);
/// Sets where a browser on another device ends an OAuth sign-in (`AppConfig::callback_url`): `url` is
/// an https address that forwards to 127.0.0.1:7342; null or empty clears it. Result: what was saved.
Task<Result<Value>> set_callback_url(App& app, const std::string& params);
/// @param app app state. Ends an agent's sign-in, if one waits (the app's own sign-in goes first).
void cancel_agent_sign_in(App& app);
/// Opens an http(s), cursor or vscode URL with the desktop's opener.
Task<Result<Value>> open_url(App& app, const std::string& params);
/// @return `~/.local/bin/sumeru` when it exists, else this executable's path.
Result<Value> mcp_stdio_command();

}  // namespace api

/// @param app app state (caller holds `app.edits`). @param wait longest wait for the store lock.
/// @return true once this process holds engine.lock, has re-read the config and serves engine.sock.
Task<bool> own_store(App& app, std::chrono::milliseconds wait);

/// @param app app state. @param lock the held store lock, kept until the process exits.
/// @return never while serving: sets the config dir to 0700 and answers CLI connections on
/// engine.sock (0600; only peers whose uid owns the config dir).
Task<void> serve_socket(App& app, [[maybe_unused]] FileLock lock);

/// serve_engine on any pipe pair, without the gateway autostart. @param app app state.
/// @param in readable fd. @param out writable fd (both owned). @return after EOF on `in`.
Task<void> serve_engine_fds(App& app, int in, int out);

}  // namespace sumeru
