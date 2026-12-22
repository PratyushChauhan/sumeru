#pragma once
// Which HTTP proxy, if any, reaches a host (HTTPS_PROXY / ALL_PROXY / NO_PROXY, either case).

#include "core/core.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace sumeru {

struct ProxySettings {
  std::string url{};     ///< `http://[user:password@]host[:port]` or `host[:port]`; empty: no proxy
  std::string bypass{};  ///< NO_PROXY: comma-separated hosts (each covers its subdomains) or `*`
};

struct Proxy {
  std::string host{};
  std::string port{};
  std::string authorization{};  ///< Proxy-Authorization value; empty without credentials
};

/// @return the environment's proxy for https URLs.
ProxySettings proxy_from_env();

/// @param settings proxy settings. @param host destination host. @return the proxy to tunnel
/// through; nullopt to connect directly (none set, loopback, or bypassed); an error for a proxy
/// URL that can't be used.
Result<std::optional<Proxy>> proxy_for(const ProxySettings& settings, std::string_view host);

}  // namespace sumeru
