#pragma once
// Shared basics: errors as values, logging of best-effort failures, the config directory.

#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

namespace sumeru {

/// A value or a user-facing error message (Rust's `Result<T, String>`).
template <class T>
using Result = std::expected<T, std::string>;
/// Success or a user-facing error message.
using Status = Result<void>;

/// @param message user-facing error text. @return an error for any `Result`.
inline std::unexpected<std::string> fail(std::string message) {
  return std::unexpected<std::string>{std::move(message)};
}

/// Logs `sumeru: <what>: <error>` to stderr, so best-effort failures are never dropped silently.
/// @param what the step that failed. @param error its message. @return nothing.
void log_error(std::string_view what, std::string_view error);

/// @param what the step. @param result its outcome; an error is logged. @return nothing.
template <class T>
void log_err(std::string_view what, const Result<T>& result) {
  if (!result) {
    log_error(what, result.error());
  }
}

/// Bundle id the Tauri app used: the config dir must stay where existing installs keep it.
inline constexpr std::string_view kAppIdentifier = "com.sumeru.app";

/// @param none (`SUMERU_CONFIG_DIR` overrides). @return `<platform config dir>/com.sumeru.app/sumeru`
/// (macOS: ~/Library/Application Support, Linux: $XDG_CONFIG_HOME or ~/.config), or an error
/// when HOME is unset.
Result<std::filesystem::path> config_dir();

}  // namespace sumeru
