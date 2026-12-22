// `sign_in_mcp`: OAuth sign-in through an agent. The agent shows the user a link, then calls again
// to wait. A browser on another device can't reach the loopback callback unless `callback_url` is set, so
// the user may hand back the address it ended on instead; PKCE keeps that code useless outside this process.
#include "api/internal.hpp"

#include <boost/url.hpp>

#include <algorithm>
#include <memory>
#include <optional>
#include <tuple>
#include <utility>

namespace sumeru::api_wire {

struct SignInMcp {
  std::string id;
  std::optional<std::string> callbackUrl;
};
struct CallbackUrl {
  std::optional<std::string> url;
};

}  // namespace sumeru::api_wire

namespace sumeru {

/// One agent-started sign-in, kept until its outcome is reported or another one replaces it.
struct AgentSignIn {
  std::string id{};                  ///< MCP id
  std::string url{};                 ///< the link, once known
  std::optional<Status> outcome{};   ///< set when it ends
  asio::cancellation_signal cancel{};
};

}  // namespace sumeru

namespace sumeru::api {

namespace {

constexpr auto kTick = std::chrono::milliseconds{250};
constexpr int kMaxTicks = 180;  ///< 45 s: under the 60 s many MCP clients allow a tool call
constexpr std::string_view kHowTo =
    "Show the user this link and ask them to sign in; it expires in 5 minutes. Then call sign_in_mcp again: it waits for "
    "them. If their browser ends on a page that won't load (they are on another device), ask for that page's full "
    "address and pass it as callback_url.";

/// @param app app state. @param id MCP id. @return the agent sign-in for it, or null.
std::shared_ptr<AgentSignIn> current(const App& app, std::string_view id) {
  return app.agent_sign_in && app.agent_sign_in->id == id ? app.agent_sign_in : nullptr;
}

/// @param url an absolute URL. @param key a query parameter. @return its value, if any.
std::optional<std::string> param_of(std::string_view url, std::string_view key) {
  const auto parsed = boost::urls::parse_uri(url);
  if (!parsed) {
    return std::nullopt;
  }
  const auto params = parsed->params();
  const auto it = params.find(key);
  return it == params.end() ? std::nullopt : std::optional<std::string>{(*it).value};
}

/// @param app app state. @param flow a waiting sign-in. @param address where the user's browser ended.
/// @return ok once the callback listener has it; an error when it belongs to another link.
Task<Status> deliver(App& app, std::shared_ptr<AgentSignIn> flow, std::string address) {
  const auto state = param_of(address, "state");
  const auto query = std::min(address.find('?'), address.size());
  const auto page = std::string_view{address}.substr(0, query);
  const auto expected = param_of(flow->url, "redirect_uri").value_or("");
  if (page != expected || !state || state != param_of(flow->url, "state")) {
    co_return fail("callback_url must be the full address the browser ended on after the latest link (" + expected + "?...)");
  }
  const auto sent = co_await app.http.fetch(HttpRequest{.url = std::string{kRedirectUri} + address.substr(query)});
  co_return sent ? Status{} : fail(sent.error());
}

/// @param app app state. @param flow a sign-in. @param want_url stop at the link too.
/// @return once it has ended (or has its link), at the latest after 45 s.
Task<void> settle(App& app, std::shared_ptr<AgentSignIn> flow, bool want_url) {
  asio::steady_timer tick{app.ctx};
  for (int i = 0; i < kMaxTicks && !flow->outcome && (!want_url || flow->url.empty()); ++i) {
    tick.expires_after(kTick);
    std::ignore = co_await tick.async_wait(use);  // never cancelled
  }
}

/// @param flow the sign-in. @param events its channel. @return after keeping the link.
Task<void> keep_url(std::shared_ptr<AgentSignIn> flow, std::shared_ptr<SignInChannel> events) {
  auto [error, url] = co_await events->async_receive(use);
  if (!error) {  // else it ended before there was a link: the outcome says why
    flow->url = std::move(url);
  }
}

/// @param app app state. @param flow the sign-in. @param params start_mcp_oauth's. @param events its channel.
/// @return after storing the outcome.
// cppcheck-suppress passedByValue -- a coroutine must own its arguments across suspensions
Task<void> run_flow(App& app, std::shared_ptr<AgentSignIn> flow, std::string params, std::shared_ptr<SignInChannel> events) {
  co_await asio::this_coro::throw_if_cancelled(false);  // cancellation ends the sign-in, not the process
  const auto done = co_await start_mcp_oauth(app, params, events.get());
  flow->outcome = done ? Status{} : fail(done.error());
  events->close();
}

/// Replaces any other agent sign-in: there is one callback port. @param app app state.
/// @param id MCP id. @param url its URL. @return the new sign-in, running.
std::shared_ptr<AgentSignIn> start(App& app, const std::string& id, const std::string& url) {
  cancel_agent_sign_in(app);
  auto flow = std::make_shared<AgentSignIn>();
  flow->id = id;
  app.agent_sign_in = flow;
  auto events = std::make_shared<SignInChannel>(app.ctx.get_executor(), 1);
  asio::co_spawn(app.ctx, keep_url(flow, events), asio::detached);
  // The completion handler owns the signal, as in socket.cpp.
  asio::co_spawn(app.ctx, run_flow(app, flow, write_value(Value{{"id", id}, {"noBrowser", true}, {"url", url}}), events),
                 asio::bind_cancellation_slot(flow->cancel.slot(), [flow](const std::exception_ptr&) {}));
  return flow;
}

/// @param app app state. @param flow a sign-in just started or joined. @return its link, or why there is none.
Task<Result<Value>> link_of(App& app, std::shared_ptr<AgentSignIn> flow) {
  co_await settle(app, flow, true);
  if (const auto ended = flow->outcome; ended && !*ended) {
    co_return fail(redact(ended->error()));
  }
  if (flow->url.empty()) {
    if (app.agent_sign_in == flow) {
      cancel_agent_sign_in(app);
    }
    co_return fail("another sign-in is open in Sumeru; finish it, then try again");
  }
  co_return Value{{"message", kHowTo}, {"status", "pending"}, {"url", flow->url}};
}

/// @param raw what the user entered. @return it as a callback address, or why it can't be one.
Result<std::string> callback_address(const std::string& raw) {
  const auto url = boost::urls::parse_uri(raw);
  if (!url || url->scheme_id() != boost::urls::scheme::https || !validate_http_url(raw)) {
    return fail("the sign-in address must be an https:// address without a password");
  }
  const auto path = url->encoded_path();
  if (url->has_query() || url->has_fragment() || (!path.empty() && path != "/" && path != "/oauth/callback")) {
    return fail("the sign-in address must have no path, e.g. https://my-mac.example.ts.net:7342");
  }
  return std::string{url->encoded_origin()} + "/oauth/callback";
}

}  // namespace

Task<Result<Value>> set_callback_url(App& app, const std::string& params) {
  const auto a = params_as<api_wire::CallbackUrl>(params, "CallbackUrl", {"url"});
  if (!a) {
    co_return fail(a.error());
  }
  std::optional<std::string> address;
  if (!a->url.value_or("").empty()) {
    auto valid = callback_address(*a->url);
    if (!valid) {
      co_return fail(valid.error());
    }
    address = std::move(*valid);
  }
  const auto saved = co_await edit_config(app, [&address](AppConfig& cfg) -> Status {
    cfg.callback_url = address;
    return {};
  });
  co_return !saved ? fail(saved.error()) : Result<Value>{address ? Value(*address) : Value(nullptr)};
}

void cancel_agent_sign_in(App& app) {
  if (const auto flow = std::exchange(app.agent_sign_in, nullptr); flow && !flow->outcome) {
    flow->cancel.emit(asio::cancellation_type::terminal);
  }
}

Task<Result<Value>> sign_in_mcp(App& app, const std::string& params) {
  const auto a = params_as<api_wire::SignInMcp>(params, "SignInMcp", {"id"});
  if (!a) {
    co_return fail(a.error());
  }
  const auto flow = current(app, a->id);
  if (flow) {
    if (a->callbackUrl && !flow->outcome) {
      if (auto sent = co_await deliver(app, flow, *a->callbackUrl); !sent) {
        co_return fail(sent.error());
      }
    }
    co_await settle(app, flow, false);
    if (!flow->outcome) {
      co_return co_await link_of(app, flow);
    }
    if (app.agent_sign_in == flow) {
      app.agent_sign_in.reset();
    }
  }
  const auto server = app.find(a->id);  // after the wait: the sign-in marks the server
  if (!server) {
    co_return fail("unknown mcp");
  }
  const auto* http = std::get_if<HttpTransport>(&server->transport);
  if (http == nullptr) {
    co_return fail("only URL MCPs sign in");
  }
  // A working sign-in is never replaced from here; the app can do that.
  const auto tools = co_await app.pool.list_tools(*server);
  if (tools && http->has_bearer) {
    co_return Value{{"status", "signed_in"}, {"tools", tools->size()}};
  }
  if (const auto ended = flow ? flow->outcome : std::nullopt; ended && !*ended) {
    co_return fail(redact(ended->error()));
  }
  if (!tools && (flow || !needs_sign_in(tools.error()))) {
    co_return fail(redact(tools.error()));
  }
  const auto running = current(app, a->id);  // a parallel call may have started it
  co_return co_await link_of(app, running ? running : start(app, a->id, http->url));
}

}  // namespace sumeru::api
