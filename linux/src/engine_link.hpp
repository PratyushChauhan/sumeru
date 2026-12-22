#pragma once
// The `sumeru engine` pipe protocol, without I/O: one `{"id","method","params"}` request per line
// on stdin, one `{"id","result"}` or `{"id","error"}` reply per line on stdout, in any order.

#include "core/core.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sumeru::gui {

/// Longest reply line accepted from the engine (rule 3).
inline constexpr std::size_t kMaxLineBytes = std::size_t{16} << 20U;

/// One engine reply: the `result` as JSON text, or the engine's error message.
struct EngineReply {
  std::int64_t id = 0;
  Result<std::string> result;
};

/// What a chunk of engine stdout completed.
struct Fed {
  std::vector<EngineReply> replies;
  Status status;
};

/// A UI call: method name and params as JSON text, as `window.__sumeru.api` posts them.
struct UiCall {
  std::string method;
  std::string params = "null";
};

/// @param json the `{method, params}` object the page posted. @return the call, or a parse error.
Result<UiCall> parse_ui_call(std::string_view json);

/// @param text any string. @return it as a JSON string literal.
Result<std::string> json_string(std::string_view text);

/// Numbers requests and matches reply lines to them.
class EngineLink {
 public:
  /// @param call method and params. @return the new request id and its line (ending in '\n').
  [[nodiscard]] Result<std::pair<std::int64_t, std::string>> request(const UiCall& call);

  /// @param bytes a chunk of engine stdout. @return the replies these bytes complete (lines that
  /// aren't valid replies are skipped) and an error when a line exceeds kMaxLineBytes (the
  /// partial line is dropped).
  [[nodiscard]] Fed feed(std::string_view bytes);

  /// Drops a partial line left by an engine that exited. @return nothing.
  void reset() { buffer_.clear(); }

 private:
  std::int64_t next_id_ = 1;
  std::string buffer_;
};

}  // namespace sumeru::gui
