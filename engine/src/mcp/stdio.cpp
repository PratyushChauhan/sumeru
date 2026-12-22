// stdio transport: the child gets only PATH, HOME and its secret env vars (pool.rs connect_stdio),
// inherits stderr, and is killed on close.
#include "mcp/transport.hpp"

#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <tuple>

namespace sumeru {
namespace {

/// @param ec a failed OS call. @return Rust's io::Error text, e.g. "No such file or directory (os error 2)".
std::string os_error(const boost::system::error_code& ec) {
  return ec.message() + " (os error " + std::to_string(ec.value()) + ")";
}

/// @param name env var. @return its value, if set.
std::optional<std::string> getenv_value(const char* name) {
  const char* value = std::getenv(name);  // NOLINT(concurrency-mt-unsafe) -- read-only, no setenv
  return value == nullptr ? std::nullopt : std::optional<std::string>{value};
}

/// @param command a path, or a name searched on `path` like execvp. @param path the PATH value.
/// @return the executable to run, or Rust's "not found" error text.
Result<std::filesystem::path> resolve(const std::string& command, std::string_view path) {
  if (command.find('/') != std::string::npos) {
    return std::filesystem::path{command};
  }
  // One iteration per PATH entry: bounded by the length of PATH.
  for (std::size_t start = 0; start <= path.size();) {
    const auto end = std::min(path.find(':', start), path.size());
    const std::filesystem::path dir{std::string{path.substr(start, end - start)}};
    const auto candidate = (dir.empty() ? std::filesystem::path{"."} : dir) / command;
    std::error_code ec;
    if (std::filesystem::is_regular_file(candidate, ec) && ::access(candidate.c_str(), X_OK) == 0) {
      return candidate;
    }
    start = end + 1;
  }
  return fail("No such file or directory (os error 2)");
}

}  // namespace

Result<std::shared_ptr<McpClient::Stdio>> McpClient::Stdio::start(const asio::any_io_executor& exec,
                                                                   const std::string& command,
                                                                   const std::vector<std::string>& args,
                                                                   const Headers& env) {
  const auto path = getenv_value("PATH");
  const auto home = getenv_value("HOME");
  auto exe = resolve(command, path.value_or(""));
  if (!exe) {
    return fail(exe.error());
  }
  std::vector<std::string> vars;
  if (path) {
    vars.push_back("PATH=" + *path);
  }
  if (home) {
    vars.push_back("HOME=" + *home);
  }
  for (const auto& [key, value] : env) {
    vars.push_back(key + "=" + value);
  }
  auto self = std::make_shared<Stdio>(exec);
  boost::system::error_code ec;
  const boost::process::filesystem::path program{exe->native()};
  auto proc = boost::process::default_process_launcher{}(
      exec, ec, program, args, boost::process::process_stdio{.in = self->to_child, .out = self->from_child, .err = {}},
      boost::process::process_environment{vars});
  if (ec) {
    return fail(os_error(ec));
  }
  self->child.emplace(std::move(proc));
  asio::co_spawn(exec, read_loop(self), asio::detached);
  return self;
}

/// Reads stdout lines for the connection's life: it ends at EOF (the child exited or closed
/// stdout), a read error, a line over kMcpMaxMessage, or kill(). Not a bounded loop by design.
/// @param self the transport (kept alive while reading). @return when the transport is closed.
Task<void> McpClient::Stdio::read_loop(std::shared_ptr<Stdio> self) {
  while (!self->closed) {
    const auto [ec, size] = co_await asio::async_read_until(
        self->from_child, asio::dynamic_buffer(self->buffer, kMcpMaxMessage), '\n', use);
    if (ec) {
      if (ec == asio::error::not_found) {
        log_error("stdio upstream", "message over 16 MiB; closing it");
      }
      break;
    }
    const std::string line = self->buffer.substr(0, size);
    self->buffer.erase(0, size);
    self->deliver(line);
  }
  self->kill();
}

/// Routes one line: replies wake their request; server requests get rmcp's default answers;
/// notifications and non-JSON lines are ignored. @param line one line from stdout. @return nothing.
void McpClient::Stdio::deliver(std::string_view line) {
  auto message = parse_json<Json>(line);
  if (!message || !message->holds<Json::object_t>()) {
    return;
  }
  if (mcp::is_reply(*message)) {
    const auto id = mcp::message_id(*message);
    if (!id) {
      return;
    }
    const auto found = pending.find(*id);
    if (found != pending.end()) {
      found->second->reply = std::move(*message);
      found->second->timer.cancel();
    }
    return;
  }
  if (!message->contains("id")) {
    return;
  }
  auto answer = mcp::answer_server_request(*message);
  if (!answer) {
    log_error("can't answer an upstream request", answer.error());
    return;
  }
  auto self = shared_from_this();
  auto reply = [](std::shared_ptr<Stdio> peer, std::string text) -> Task<void> {
    log_err("can't answer an upstream request", co_await peer->send(std::move(text), Clock::now() + kMcpRequestTimeout));
  };
  asio::co_spawn(exec, reply(std::move(self), std::move(*answer)), asio::detached);
}

Task<Status> McpClient::Stdio::send(std::string line, Clock::time_point deadline) {
  const auto guard = co_await writing.lock(deadline - Clock::now());
  if (!guard) {
    co_return fail("request timed out");
  }
  if (!to_child.is_open()) {  // killed, or shutting down
    co_return fail("Transport closed");
  }
  line.push_back('\n');
  const auto [ec, size] =
      co_await asio::async_write(to_child, asio::buffer(line), asio::cancel_after(deadline - Clock::now(), use));
  if (ec) {
    // cppcheck-suppress knownConditionTrueFalse -- kill() may set it while the write is awaited
    auto why = closed ? std::string{"Transport closed"} : "can't write to the upstream: " + ec.message();
    kill();  // part of the line may be written: another message after it would be garbled
    co_return fail(std::move(why));
  }
  co_return Status{};
}

Task<Result<Json>> McpClient::Stdio::request(std::int64_t id, std::string line, Clock::time_point deadline) {
  if (closed) {
    co_return fail("Transport closed");
  }
  if (pending.size() >= kMaxPending) {
    co_return fail("too many requests in flight");
  }
  auto waiter = std::make_shared<Waiter>(exec);
  waiter->timer.expires_at(deadline);
  pending.insert_or_assign(id, waiter);
  const auto sent = co_await send(std::move(line), deadline);
  // The reply may already be here (no suspension between this check and the wait).
  if (sent && !waiter->reply && !closed) {
    std::ignore = co_await waiter->timer.async_wait(use);  // the outcome is read from `waiter`
  }
  pending.erase(id);
  if (waiter->reply) {
    co_return std::move(*waiter->reply);
  }
  if (!sent) {
    co_return fail(sent.error());
  }
  co_return fail(closed ? "Transport closed" : "request timed out");
}

Task<void> McpClient::Stdio::shutdown(Clock::duration limit) {
  if (!closed) {
    boost::system::error_code ec;
    std::ignore = to_child.close(ec);  // the child reads EOF; nothing to do if it is closed already
    ended.expires_after(limit);
    std::ignore = co_await ended.async_wait(use);  // cancelled when stdout closes, else times out
  }
  kill();
}

void McpClient::Stdio::kill() {
  closed = true;
  ended.cancel();
  boost::system::error_code ec;
  if (child && child->running(ec)) {
    child->terminate(ec);
    if (ec) {
      log_error("can't kill an upstream", ec.message());
    }
  }
  std::ignore = to_child.close(ec);  // closing an already-closed pipe is fine
  std::ignore = from_child.close(ec);
  for (const auto& [id, waiter] : pending) {
    waiter->timer.cancel();
  }
}

}  // namespace sumeru
