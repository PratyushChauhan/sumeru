#pragma once
// HTTP/1.1 client over Beast: plain HTTP for loopback, TLS (OpenSSL, SNI, hostname checks, the
// OS trust store) for everything else, tunnelled through the environment's proxy if it names one.
// Never follows redirects. Every read is size-capped.

#include "core/async.hpp"
#include "core/core.hpp"
#include "net/proxy.hpp"

#include <boost/beast/http/verb.hpp>

#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sumeru {

using Headers = std::vector<std::pair<std::string, std::string>>;

struct HttpRequest {
  boost::beast::http::verb method = boost::beast::http::verb::get;
  std::string url{};
  Headers headers{};  ///< sent as given (Host, Content-Length and User-Agent are added)
  std::string body{};
  std::chrono::milliseconds connect_timeout{std::chrono::seconds{10}};
  std::chrono::milliseconds timeout{std::chrono::seconds{60}};  ///< whole exchange, or between stream chunks
  std::size_t max_body = std::size_t{16} << 20U;               ///< larger bodies fail
};

struct HttpResponse {
  unsigned status = 0;
  Headers headers{};
  std::string body{};

  /// @param name header name, any case. @return its first value, if present.
  [[nodiscard]] std::optional<std::string> header(std::string_view name) const;
};

/// An open response whose body is read incrementally (SSE). Move-only; closes when destroyed.
class HttpStream {
 public:
  struct Impl;
  explicit HttpStream(std::unique_ptr<Impl> impl);
  HttpStream(HttpStream&&) noexcept;
  HttpStream& operator=(HttpStream&&) noexcept;
  HttpStream(const HttpStream&) = delete;
  HttpStream& operator=(const HttpStream&) = delete;
  ~HttpStream();

  /// @return status code and headers (the body is read with `read`).
  [[nodiscard]] const HttpResponse& head() const;
  /// @return the next body bytes; nullopt at the end of the body; an error on timeout, a
  /// broken connection, or past the request's max_body in total.
  Task<Result<std::optional<std::string>>> read();

 private:
  std::unique_ptr<Impl> impl_;
};

class HttpClient {
 public:
  /// @param exec executor its sockets run on (the engine thread). @param proxy for https URLs.
  /// Loads the OS trust store.
  explicit HttpClient(asio::any_io_executor exec, ProxySettings proxy = proxy_from_env());
  HttpClient(const HttpClient&) = delete;
  HttpClient& operator=(const HttpClient&) = delete;
  ~HttpClient();

  /// @param request what to send. @return the full response (any status), or a transport error
  /// such as "connect timed out", "body too large", or a TLS verification failure.
  Task<Result<HttpResponse>> fetch(HttpRequest request);

  /// @param request what to send. @return the response head with its body still to be read.
  Task<Result<HttpStream>> open(HttpRequest request);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

/// @param form fields. @return `application/x-www-form-urlencoded` body.
std::string form_encode(const std::vector<std::pair<std::string, std::string>>& form);

}  // namespace sumeru
