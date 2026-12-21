// The loopback OAuth callback (127.0.0.1:7342/oauth/callback) and the browser launch.
#include "oauth/detail.hpp"

#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/process.hpp>
#include <boost/url.hpp>

#include <map>
#include <memory>
#include <tuple>

namespace sumeru::oauth {
namespace {

namespace beast = boost::beast;
namespace bhttp = boost::beast::http;
using tcp = asio::ip::tcp;
using Response = bhttp::response<bhttp::string_body>;

constexpr unsigned short kCallbackPort = 7342;
constexpr auto kCallbackTimeout = std::chrono::seconds{300};
constexpr auto kRequestTimeout = std::chrono::seconds{10};
constexpr std::size_t kHeaderLimit = std::size_t{16} << 10U;
constexpr std::size_t kBodyLimit = std::size_t{16} << 10U;
constexpr std::string_view kSignedInPage =
    "<!doctype html><title>sumeru</title><body style='font-family:sans-serif;padding:2rem'>Signed in. You can close "
    "this window and return to sumeru.</body>";

/// The callback server's state, shared by its accept loop and connections.
struct Listener {
  /// @param exec engine executor. @param expected the state the callback must return.
  Listener(const asio::any_io_executor& exec, std::string expected)
      : acceptor{exec}, done{exec}, state{std::move(expected)} {}
  tcp::acceptor acceptor;
  asio::steady_timer done;  ///< cancelled by the first callback
  std::string state;
  std::optional<Result<std::string>> code{};  ///< the first callback's outcome
};

/// Closes the listener when wait_for_code returns, whatever the path.
struct CloseOnExit {
  /// @param held the listener to close.
  explicit CloseOnExit(std::shared_ptr<Listener> held) : listener{std::move(held)} {}
  std::shared_ptr<Listener> listener;
  CloseOnExit(const CloseOnExit&) = delete;
  CloseOnExit& operator=(const CloseOnExit&) = delete;
  ~CloseOnExit() {
    boost::system::error_code ec;
    std::ignore = listener->acceptor.close(ec);  // nothing to do if closing fails: it's going away
    listener->done.cancel();
  }
};

/// @param ec a failed OS call. @return Rust's io::Error text, e.g. "Address already in use (os error 48)".
std::string os_error(const boost::system::error_code& ec) {
  return ec.message() + " (os error " + std::to_string(ec.value()) + ")";
}

/// @param acceptor closed acceptor. @return ok once it listens on 127.0.0.1:7342.
Status bind(tcp::acceptor& acceptor) {
  const tcp::endpoint endpoint{asio::ip::address_v4::loopback(), kCallbackPort};
  boost::system::error_code ec;
  // Each call reports through `ec`; later calls are skipped once one fails.
  std::ignore = acceptor.open(endpoint.protocol(), ec);
  if (!ec) {
    std::ignore = acceptor.set_option(tcp::acceptor::reuse_address(true), ec);
  }
  if (!ec) {
    std::ignore = acceptor.bind(endpoint, ec);
  }
  if (!ec) {
    std::ignore = acceptor.listen(asio::socket_base::max_listen_connections, ec);
  }
  return ec ? Status{fail("oauth callback bind failed: " + os_error(ec))} : Status{};
}

/// @param params callback query. @param expected state sent to the provider.
/// @return the authorization code, or the provider's error, a state mismatch or a missing code.
Result<std::string> callback_result(const std::map<std::string, std::string, std::less<>>& params,
                                    std::string_view expected) {
  const auto get = [&params](std::string_view key) {
    const auto it = params.find(key);
    return it == params.end() ? std::nullopt : std::optional<std::string>{it->second};
  };
  if (const auto error = get("error")) {
    return fail("provider error: " + *error + " " + get("error_description").value_or(""));
  }
  const auto code = get("code");
  const auto state = get("state");
  if (code && state == expected) {
    return *code;
  }
  return fail(code ? "oauth state mismatch" : "missing authorization code");
}

/// @param listener callback state. @param request one request. @return the reply: the signed-in
/// page for GET /oauth/callback (the first one also settles the sign-in), else 400/404/405.
Response route(Listener& listener, const bhttp::request<bhttp::string_body>& request) {
  Response res{bhttp::status::ok, request.version()};
  res.keep_alive(false);
  const auto target = boost::urls::parse_origin_form(request.target());
  if (!target || target->encoded_path() != "/oauth/callback") {
    res.result(target ? bhttp::status::not_found : bhttp::status::bad_request);
    return res;
  }
  if (request.method() != bhttp::verb::get && request.method() != bhttp::verb::head) {
    res.result(bhttp::status::method_not_allowed);
    return res;
  }
  std::map<std::string, std::string, std::less<>> params;
  for (const auto& param : target->params()) {  // bounded by the header limit
    params[param.key] = param.value;
  }
  if (!listener.code) {
    listener.code = callback_result(params, listener.state);
    listener.done.cancel();
  }
  res.set(bhttp::field::content_type, "text/html; charset=utf-8");
  res.body() = kSignedInPage;
  res.prepare_payload();
  return res;
}

/// @param listener callback state. @param socket accepted connection. @return after one request
/// is answered (or fails to arrive within 10 s and the header/body limits).
Task<void> answer(std::shared_ptr<Listener> listener, tcp::socket socket) {
  beast::tcp_stream stream{std::move(socket)};
  stream.expires_after(kRequestTimeout);
  beast::flat_buffer buffer{kHeaderLimit + kBodyLimit};
  bhttp::request_parser<bhttp::string_body> parser;
  parser.header_limit(static_cast<std::uint32_t>(kHeaderLimit));
  parser.body_limit(kBodyLimit);
  const auto [read_ec, read] = co_await bhttp::async_read(stream, buffer, parser, use);
  if (read_ec) {
    co_return;  // timed out, over a limit, or not HTTP: drop the connection
  }
  auto res = route(*listener, parser.get());
  // The browser may already be gone; the sign-in outcome is settled either way.
  std::ignore = co_await bhttp::async_write(stream, res, use);
  boost::system::error_code ec;
  std::ignore = stream.socket().shutdown(tcp::socket::shutdown_send, ec);  // closing anyway
}

/// Accepts callback connections until wait_for_code closes the acceptor (at most 300 s): a
/// server loop, endless by design. @param listener callback state. @return once it closes.
Task<void> serve(std::shared_ptr<Listener> listener) {
  for (;;) {
    auto [ec, socket] = co_await listener->acceptor.async_accept(use);
    if (ec) {
      co_return;
    }
    asio::co_spawn(listener->acceptor.get_executor(), answer(listener, std::move(socket)), asio::detached);
  }
}

/// @param exec executor. @param url page to open. @return ok once `open` (macOS) or `xdg-open`
/// (Linux) exits 0, as Rust's open::that.
// cppcheck-suppress passedByValue -- a coroutine must own its arguments across suspensions
Task<Status> launch_browser(asio::any_io_executor exec, std::string url) {
#if defined(__APPLE__)
  const boost::process::filesystem::path program{"/usr/bin/open"};
  const std::vector<std::string> args{"--", url};
#else
  const auto program = boost::process::environment::find_executable("xdg-open");
  const std::vector<std::string> args{url};
  if (program.empty()) {
    co_return fail("failed to open browser: No such file or directory (os error 2)");
  }
#endif
  boost::system::error_code ec;
  auto child = boost::process::default_process_launcher{}(exec, ec, program, args,
                                                           boost::process::process_stdio{nullptr, nullptr, nullptr});
  if (ec) {
    co_return fail("failed to open browser: " + os_error(ec));
  }
  const auto [wait_ec, status] = co_await child.async_wait(use);
  if (wait_ec || status != 0) {
    co_return fail("failed to open browser: launcher " + program.string() + " failed with exit status " +
                   std::to_string(status));
  }
  co_return Status{};
}

}  // namespace

// cppcheck-suppress passedByValue -- a coroutine must own its arguments across suspensions
Task<Result<std::string>> wait_for_code(Services& services, std::string auth_url, std::string state,
                                        bool open_browser, SignInChannel* sign_in) {
  auto listener = std::make_shared<Listener>(services.exec, std::move(state));
  if (const auto bound = bind(listener->acceptor); !bound) {
    co_return fail(bound.error());
  }
  const CloseOnExit close{listener};
  asio::co_spawn(services.exec, serve(listener), asio::detached);
  const bool shown = sign_in != nullptr && sign_in->try_send(boost::system::error_code{}, auth_url);
  if (open_browser || !shown) {
    const auto opened = co_await launch_browser(services.exec, auth_url);
    if (!opened && !shown) {
      co_return fail(opened.error());
    }
  }
  // The caller turned throw-on-cancel off: a cancellation that came while discovering, registering
  // or opening the browser shows up here.
  const auto cancel = co_await asio::this_coro::cancellation_state;
  if (cancel.cancelled() != asio::cancellation_type::none) {
    co_return fail("sign-in cancelled");
  }
  boost::system::error_code waited;
  if (!listener->code) {
    listener->done.expires_after(kCallbackTimeout);
    std::tie(waited) = co_await listener->done.async_wait(use);
  }
  if (listener->code) {
    co_return *listener->code;
  }
  co_return fail(waited ? "sign-in cancelled" : "sign-in timed out");
}

}  // namespace sumeru::oauth
