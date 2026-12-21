#pragma once
// Incremental text/event-stream parser (WHATWG server-sent events): CR, LF or CRLF line ends,
// `data` lines joined with LF, `:` comments skipped, one optional space after the colon stripped.

#include "core/core.hpp"

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace sumeru {

struct SseEvent {
  std::string event;  ///< empty means "message"
  std::string data;
  std::string id;
};

class SseParser {
 public:
  /// @param max_event largest event (all of its lines) accepted, in bytes.
  explicit SseParser(std::size_t max_event) : max_{max_event} {}

  /// @param chunk the next body bytes. @return the events it completed (events without data are
  /// dropped), or an error once an event grows past max_event.
  Result<std::vector<SseEvent>> feed(std::string_view chunk);

 private:
  void field(std::string_view line);

  std::size_t max_;
  std::size_t size_ = 0;  ///< bytes of the event in progress
  std::string line_;
  SseEvent current_;
  bool has_data_ = false;
  bool after_cr_ = false;
};

}  // namespace sumeru
