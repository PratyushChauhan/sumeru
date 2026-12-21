#include "net/sse.hpp"

#include <utility>

namespace sumeru {

Result<std::vector<SseEvent>> SseParser::feed(std::string_view chunk) {
  std::vector<SseEvent> done;
  for (const char c : chunk) {
    const bool lf_after_cr = c == '\n' && after_cr_;
    after_cr_ = c == '\r';
    if (lf_after_cr) {
      continue;
    }
    if (++size_ > max_) {
      return fail("SSE event too large");
    }
    if (c != '\r' && c != '\n') {
      line_.push_back(c);
      continue;
    }
    if (!line_.empty()) {
      field(line_);
      line_.clear();
      continue;
    }
    if (has_data_) {
      if (current_.data.ends_with('\n')) {
        current_.data.pop_back();
      }
      done.push_back(std::move(current_));
    }
    current_ = {};
    has_data_ = false;
    size_ = 0;
  }
  return done;
}

/// Applies one `name: value` line to the event in progress. @param line non-empty line. @return nothing.
void SseParser::field(std::string_view line) {
  if (line.starts_with(':')) {
    return;
  }
  const auto colon = line.find(':');
  const auto name = line.substr(0, colon);
  auto value = colon == std::string_view::npos ? std::string_view{} : line.substr(colon + 1);
  if (value.starts_with(' ')) {
    value.remove_prefix(1);
  }
  if (name == "data") {
    current_.data.append(value).push_back('\n');
    has_data_ = true;
  } else if (name == "event") {
    current_.event = value;
  } else if (name == "id") {
    current_.id = value;
  }
}

}  // namespace sumeru
