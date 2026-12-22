// OAuth and desktop commands of the app API (api.rs): probe, sign-in, open_url, mcp_stdio_command.
#include "api/internal.hpp"

#include <boost/process/v2/environment.hpp>
#include <boost/process/v2/process.hpp>
#include <boost/url/parse.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <utility>
#include <vector>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

namespace sumeru::api_wire {

struct UrlParam {
  std::string url;
};
struct ProbeAuth {
  std::string url;
  std::optional<std::string> id;
};
struct StartOauth {
  std::string url;
  std::string id;
  std::optional<std::string> clientId;
  std::optional<std::string> clientSecret;
  bool noBrowser = false;  ///< only report the sign-in URL to the CLI caller; no browser
};

}  // namespace sumeru::api_wire

namespace sumeru::api {

namespace {

/// @param url what to open. @return ok once the desktop opener (`open` / `xdg-open`) exits 0.
Status open_with_desktop(const std::string& url) {
#if defined(__APPLE__)
  const boost::process::v2::filesystem::path opener{"/usr/bin/open"};
#else
  const auto opener = boost::process::v2::environment::find_executable("xdg-open");
  if (opener.empty()) {
    return fail("no xdg-open found to open the URL");
  }
#endif
  asio::io_context io;
  boost::system::error_code ec;
  auto proc = boost::process::v2::default_process_launcher{}(io.get_executor(), ec, opener, std::vector<std::string>{url});
  const int code = ec ? -1 : proc.wait(ec);
  if (ec) {
    return fail(ec.message());
  }
  return code == 0 ? Status{} : fail("Launcher " + opener.string() + " exited with status " + std::to_string(code));
}

/// @return this executable's path, or an error.
Result<std::string> current_exe() {
#if defined(__APPLE__)
  std::array<char, 4096> raw{};
  auto size = static_cast<std::uint32_t>(raw.size());
  if (_NSGetExecutablePath(raw.data(), &size) != 0) {
    return fail("executable path too long");
  }
  return std::string{raw.data()};
#else
  std::error_code ec;
  auto resolved = std::filesystem::read_symlink("/proc/self/exe", ec);
  return ec ? Result<std::string>{fail(ec.message())} : Result<std::string>{resolved.string()};
#endif
}

}  // namespace

Task<Result<Value>> probe_mcp_auth(App& app, const std::string& params) {
  auto a = params_as<api_wire::ProbeAuth>(params, "ProbeAuth", {"url"});
  if (!a) {
    co_return fail(a.error());
  }
  const auto probed = co_await probe(app.services, std::move(a->url), std::move(a->id));
  co_return probed ? to_value(*probed) : fail(probed.error());
}

Task<Result<Value>> start_mcp_oauth(App& app, const std::string& params, SignInChannel* sign_in) {
  auto a = params_as<api_wire::StartOauth>(params, "StartOauth", {"url", "id"});
  if (!a) {
    co_return fail(a.error());
  }
  // Another MCP on the same URL means another account: force a fresh provider login.
  const bool fresh_login = std::ranges::any_of(app.config.servers, [&a](const McpServer& s) {
    const auto* http = std::get_if<HttpTransport>(&s.transport);
    return s.id != a->id && http != nullptr && http->url == a->url;
  });
  AuthorizeRequest request{a->url, a->id, a->clientId, a->clientSecret, fresh_login, !a->noBrowser,
                           a->noBrowser ? app.config.callback_url : std::nullopt};
  if (auto signed_in = co_await authorize(app.services, std::move(request), sign_in); !signed_in) {
    co_return fail(signed_in.error());
  }
  // The saved server (same URL) now sends the token; an unsaved GUI draft gets it on save.
  const auto marked = co_await edit_config(app, [&a](AppConfig& cfg) -> Status {
    const auto it = std::ranges::find(cfg.servers, a->id, &McpServer::id);
    auto* http = it == cfg.servers.end() ? nullptr : std::get_if<HttpTransport>(&it->transport);
    if (http != nullptr && http->url == a->url) {
      http->has_bearer = true;
    }
    return {};
  });
  if (!marked) {
    co_return fail(marked.error());
  }
  co_await app.pool.invalidate(a->id);
  co_return Value(nullptr);
}

Task<Result<Value>> open_url(App& app, const std::string& params) {
  auto a = params_as<api_wire::UrlParam>(params, "UrlParam", {"url"});
  if (!a) {
    co_return fail(a.error());
  }
  const auto parsed = boost::urls::parse_absolute_uri(a->url);
  if (!parsed) {
    co_return fail(parsed.error().message());
  }
  std::string scheme{parsed->scheme()};
  std::ranges::transform(scheme, scheme.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  if (scheme != "http" && scheme != "https" && scheme != "cursor" && scheme != "vscode") {
    co_return fail("only http(s), cursor, and vscode URLs can be opened");
  }
  const auto opened = co_await off_worker(app.workers, [url = std::move(a->url)] { return open_with_desktop(url); });
  co_return opened ? Result<Value>{Value(nullptr)} : fail(opened.error());
}

Result<Value> mcp_stdio_command() {
  const char* home = std::getenv("HOME");  // NOLINT(concurrency-mt-unsafe) -- read-only, no setenv
  if (home != nullptr && *home != '\0') {
    const auto stable = std::filesystem::path{home} / ".local" / "bin" / "sumeru";
    std::error_code ec;
    if (std::filesystem::is_regular_file(stable, ec)) {
      return Value(stable.string());
    }
  }
  auto exe = current_exe();
  return exe ? Result<Value>{Value(std::move(*exe))} : fail(exe.error());
}

}  // namespace sumeru::api
