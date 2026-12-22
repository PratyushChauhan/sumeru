#pragma once
// JSON through glaze. Reflected structs map field names 1:1 to JSON keys and must live in a named
// namespace (glaze can't reflect types in an anonymous one). Unknown keys are ignored on read and
// missing ones keep their default member value, like serde with #[serde(default)].

#include "core/core.hpp"

#include <glaze/glaze.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace sumeru {

/// Any JSON value (Rust's serde_json::Value). Integers stay exact up to 64 bits, signed or not:
/// a double-only value would corrupt large ids passing through the gateway.
using Json = glz::generic_u64;

/// @param value a JSON value. @return it when it is an integer an int64 can hold.
inline std::optional<std::int64_t> as_int64(const Json& value) {
  if (const auto* positive = value.get_if<std::uint64_t>(); positive != nullptr && std::in_range<std::int64_t>(*positive)) {
    return static_cast<std::int64_t>(*positive);
  }
  const auto* integer = value.get_if<std::int64_t>();
  return integer == nullptr ? std::nullopt : std::optional{*integer};
}

/// Read options: unknown keys are ignored and trailing non-whitespace is an error (as serde_json).
struct JsonRead : glz::opts {
  bool validate_trailing_whitespace = true;
};
inline constexpr JsonRead kJsonRead{{.error_on_unknown_keys = false}};

/// Write options: control characters are escaped, as serde_json does (glaze writes them raw,
/// which is invalid JSON).
struct JsonWrite : glz::opts {
  bool escape_control_characters = true;
};
inline constexpr JsonWrite kJsonWrite{};
inline constexpr JsonWrite kJsonPretty{{.prettify = true}};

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
  if (const auto err = glz::write<kJsonWrite>(value, out)) {
    return fail(glz::format_error(err, out));
  }
  return out;
}

/// @param value any reflectable value. @return indented JSON (as servers.json is written).
template <class T>
Result<std::string> to_pretty_json(const T& value) {
  std::string out;
  if (const auto err = glz::write<kJsonPretty>(value, out)) {
    return fail(glz::format_error(err, out));
  }
  return out;
}

}  // namespace sumeru
