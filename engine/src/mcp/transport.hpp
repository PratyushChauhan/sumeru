#pragma once
// Private to mcp/: the two transports behind McpClient. Each one carries JSON-RPC lines and hands
// back the reply message; McpClient builds requests and reads results.

#include "mcp/mcp.hpp"

#include <boost/process.hpp>

#include <map>

namespace sumeru {

/// A child process speaking newline-delimited JSON. Shared with its reader coroutine.
struct McpClient::Stdio : std::enable_shared_from_this<McpClient::Stdio> {
  /// One request waiting for its reply.
  struct Waiter {
    explicit Waiter(const asio::any_io_executor& exec) : timer{exec} {}
    asio::steady_timer timer;  ///< cancelled when the reply arrives or the transport closes
    std::optional<Json> reply;
  };
  static constexpr std::size_t kMaxPending = 1024;

  explicit Stdio(const asio::any_io_executor& executor)
      : exec{executor}, to_child{executor}, from_child{executor}, writing{executor}, ended{executor} {}

  /// @param exec engine executor. @param command path or name on PATH. @param args arguments.
  /// @param env extra env vars. @return a running child with its reader started, or the spawn error.
  static Result<std::shared_ptr<Stdio>> start(const asio::any_io_executor& exec, const std::string& command,
                                              const std::vector<std::string>& args, const Headers& env);
  /// @param id request id. @param line encoded request. @param deadline reply deadline.
  /// @return the reply message, "Transport closed", or "request timed out".
  Task<Result<Json>> request(std::int64_t id, std::string line, Clock::time_point deadline);
  /// @param line encoded message. @param deadline write deadline. @return ok once written.
  Task<Status> send(std::string line, Clock::time_point deadline);
  /// Closes the child's stdin so it can exit by itself, then kills it. @param limit longest wait
  /// for it to close stdout. @return after the transport is closed.
  Task<void> shutdown(Clock::duration limit);
  /// Kills the child and fails every waiting request. @return nothing.
  void kill();

  asio::any_io_executor exec;
  asio::writable_pipe to_child;
  asio::readable_pipe from_child;
  std::optional<boost::process::process> child;
  AsyncMutex writing;  ///< one line at a time on stdin
  std::map<std::int64_t, std::shared_ptr<Waiter>> pending;
  std::string buffer;
  asio::steady_timer ended;  ///< cancelled by kill(), for shutdown()
  bool closed = false;

 private:
  static Task<void> read_loop(std::shared_ptr<Stdio> self);
  void deliver(std::string_view line);
};

/// Streamable HTTP: one POST per message.
struct McpClient::Http {
  /// @param client HTTP client. @param endpoint MCP URL. @param custom custom headers. @param token bearer.
  Http(HttpClient& client, std::string endpoint, Headers custom, std::optional<std::string> token)
      : http{client}, url{std::move(endpoint)}, headers{std::move(custom)}, bearer{std::move(token)} {}

  /// POSTs a message, re-initializing once when the server says the session expired (404).
  /// @param line encoded message. @param id its id (nullopt for notifications). @param deadline
  /// reply deadline. @return the reply message; nullopt when the server only accepted it (202).
  Task<Result<std::optional<Json>>> post(std::string line, std::optional<std::int64_t> id, Clock::time_point deadline);
  /// @param limit longest wait. @return ok after DELETEing the session (or when there is none).
  Task<Status> remove_session(Clock::duration limit);
  /// Answers a request the server sent on a reply stream. @param asked it. @param deadline limit.
  /// @return after the answer is sent (failures are logged).
  Task<void> answer(Json asked, Clock::time_point deadline);

  HttpClient& http;
  std::string url;
  Headers headers;
  std::optional<std::string> bearer;
  std::optional<std::string> session;   ///< Mcp-Session-Id from the initialize response
  std::optional<std::string> protocol;  ///< negotiated protocolVersion, sent after initialize
  std::string init_line;                ///< saved initialize request, replayed on 404
  bool closed = false;

 private:
  Task<Result<std::optional<Json>>> post_once(const std::string& line, std::optional<std::int64_t> id,
                                              Clock::time_point deadline, bool& expired);
  [[nodiscard]] Headers request_headers() const;
  /// @param line encoded message. @param deadline limit. @return the POST carrying it.
  [[nodiscard]] HttpRequest post_request(std::string line, Clock::time_point deadline) const;
};

namespace mcp {

/// @param reply an initialize reply. @return its result's protocolVersion, if it is a string.
std::optional<std::string> negotiated_version(const Json& reply);

}  // namespace mcp

}  // namespace sumeru
