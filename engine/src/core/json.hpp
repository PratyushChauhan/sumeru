#pragma once
// JSON through glaze. Reflected structs map field names 1:1 to JSON keys and must live in a named
// namespace (glaze can't reflect types in an anonymous one). Unknown keys are ignored on read and
// missing ones keep their default member value, like serde with #[serde(default)].

#include "core/core.hpp"

#include <glaze/glaze.hpp>

#include <string>
#include <string_view>

namespace sumeru {

/// Any JSON value (Rust's serde_json::Value).
using Json = glz::generic;

/// Read options: unknown keys are ignored (serde's default).
inline constexpr glz::opts kJsonRead{.error_on_unknown_keys = false};

/// @param text JSON document. @return the parsed value, or a message naming the error position.
template <class T>
Result<T> parse_json(std::string_view text) {
  T out{};
  if (const auto err = glz::read<kJsonRead>(out, text)) {
    return fail(glz::format_error(err, text));
  }
  return out;
}

/// @param value any reflectable value. @return compact JSON, or the write error.
template <class T>
Result<std::string> to_json(const T& value) {
  std::string out;
  if (const auto err = glz::write_json(value, out)) {
    return fail(glz::format_error(err, out));
  }
  return out;
}

/// @param value any reflectable value. @return indented JSON (as servers.json is written).
template <class T>
Result<std::string> to_pretty_json(const T& value) {
  std::string out;
  if (const auto err = glz::write<glz::opts{.prettify = true}>(value, out)) {
    return fail(glz::format_error(err, out));
  }
  return out;
}

}  // namespace sumeru
