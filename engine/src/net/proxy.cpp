#include "net/proxy.hpp"

#include <boost/asio/ip/address.hpp>
#include <boost/url/parse.hpp>

#include <openssl/evp.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <initializer_list>
#include <vector>

namespace sumeru {
namespace {

/// @param names env vars in order of preference. @return the first non-empty value, or "".
std::string first_env(std::initializer_list<const char*> names) {
  for (const char* name : names) {
    const char* value = std::getenv(name);  // NOLINT(concurrency-mt-unsafe) -- read-only, no setenv
    if (value != nullptr && *value != '\0') {
      return value;
    }
  }
  return {};
}

/// @param text ASCII text. @return it lowercased, without spaces.
std::string normal(std::string_view text) {
  std::string out;
  for (const char c : text) {
    if (c != ' ' && c != '\t') {
      out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
  }
  return out;
}

/// @param list NO_PROXY. @param host lowercase host. @return true when an entry covers it.
bool bypassed(std::string_view list, std::string_view host) {
  const auto entries = normal(list);
  for (std::size_t start = 0; start <= entries.size();) {  // one pass per entry
    const auto end = std::min(entries.find(',', start), entries.size());
    auto entry = std::string_view{entries}.substr(start, end - start);
    start = end + 1;
    if (entry.starts_with('.')) {
      entry.remove_prefix(1);
    }
    if (entry == "*" || (!entry.empty() && (host == entry || host.ends_with("." + std::string{entry})))) {
      return true;
    }
  }
  return false;
}

/// @param text bytes. @return their base64.
std::string base64(const std::string& text) {
  const std::vector<unsigned char> in(text.begin(), text.end());
  std::vector<unsigned char> out((in.size() + 2) / 3 * 4 + 1);  // EVP_EncodeBlock ends it with a NUL
  const int size = EVP_EncodeBlock(out.data(), in.data(), static_cast<int>(in.size()));
  return {out.begin(), out.begin() + size};
}

}  // namespace

ProxySettings proxy_from_env() {
  return {.url = first_env({"HTTPS_PROXY", "https_proxy", "ALL_PROXY", "all_proxy"}),
          .bypass = first_env({"NO_PROXY", "no_proxy"})};
}

Result<std::optional<Proxy>> proxy_for(const ProxySettings& settings, std::string_view host) {
  const auto name = normal(host);
  boost::system::error_code not_ip;
  const auto address = boost::asio::ip::make_address(name, not_ip);
  const bool loopback = not_ip ? name == "localhost" : address.is_loopback();
  if (settings.url.empty() || loopback || bypassed(settings.bypass, name)) {
    return std::nullopt;
  }
  const auto full = settings.url.contains("://") ? settings.url : "http://" + settings.url;
  const auto url = boost::urls::parse_uri(full);  // errors never quote it: it may hold a password
  if (!url || url->host_address().empty()) {
    return fail("the proxy in HTTPS_PROXY or ALL_PROXY is not a valid URL");
  }
  if (url->scheme_id() != boost::urls::scheme::http) {
    return fail("only http:// proxies are supported (HTTPS_PROXY or ALL_PROXY)");
  }
  Proxy out{.host = url->host_address(), .port = url->has_port() ? std::string{url->port()} : "80"};
  if (url->has_userinfo()) {
    out.authorization = "Basic " + base64(url->user() + ":" + url->password());
  }
  return out;
}

}  // namespace sumeru
