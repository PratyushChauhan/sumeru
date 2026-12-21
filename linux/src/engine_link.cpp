#include "engine_link.hpp"

#include "core/json.hpp"

#include <optional>

namespace sumeru::gui::wire {

/// What `window.__sumeru.api` posts.
struct Call {
  std::string method;
  glz::raw_json params{"null"};
};

/// A request line for `sumeru engine`.
struct Request {
  std::int64_t id = 0;
  std::string method;
  glz::raw_json params{"null"};
};

/// A reply line from `sumeru engine`.
struct Reply {
  std::optional<std::int64_t> id;
  std::optional<glz::raw_json> result;
  std::optional<std::string> error;
};

}  // namespace sumeru::gui::wire

namespace sumeru::gui {

Result<UiCall> parse_ui_call(std::string_view json) {
  auto call = parse_json<wire::Call>(json);
  if (!call) {
    return fail("invalid call: " + call.error());
  }
  if (call->method.empty()) {
    return fail("invalid call: no method");
  }
  return UiCall{std::move(call->method), std::move(call->params.str)};
}

Result<std::string> json_string(std::string_view text) { return to_json(text); }

Result<std::pair<std::int64_t, std::string>> EngineLink::request(const UiCall& call) {
  if (call.method.empty()) {
    return fail("no method");
  }
  const std::int64_t id = next_id_++;
  auto line = to_json(wire::Request{id, call.method, glz::raw_json{call.params}});
  if (!line) {
    return fail(line.error());
  }
  return std::pair{id, *line + '\n'};
}

Fed EngineLink::feed(std::string_view bytes) {
  buffer_ += bytes;
  Fed fed;
  std::size_t start = 0;
  for (auto nl = buffer_.find('\n'); nl != std::string::npos; nl = buffer_.find('\n', start)) {
    const auto line = std::string_view{buffer_}.substr(start, nl - start);
    start = nl + 1;
    auto reply = parse_json<wire::Reply>(line);
    if (!reply || !reply->id) {
      continue;  // not a reply (blank or garbled line): nothing waits on it
    }
    if (reply->error) {
      fed.replies.push_back({*reply->id, fail(std::move(*reply->error))});
    } else {
      fed.replies.push_back({*reply->id, reply->result ? std::move(reply->result->str) : "null"});
    }
  }
  buffer_.erase(0, start);
  if (buffer_.size() > kMaxLineBytes) {
    buffer_.clear();
    fed.status = fail("engine reply line over the size cap");
  }
  return fed;
}

}  // namespace sumeru::gui
