#pragma once
// Private to net/: the OS trust store for the HTTP client's TLS context.

#include "core/core.hpp"

#include <boost/asio/ssl/context.hpp>

#include <cstddef>

namespace sumeru {

/// Adds the OS trust anchors to `ctx` and turns on peer verification. macOS: the system anchors
/// plus admin/user trust-settings certificates (minus explicitly denied ones) from Security.framework,
/// so a shipped app needs no Homebrew CA bundle. Linux: OpenSSL's default paths plus the common
/// distro bundle locations.
/// @param ctx a TLS client context. @return how many anchors (macOS) or bundles (Linux) loaded, or
/// an error when none could be.
Result<std::size_t> load_os_trust(boost::asio::ssl::context& ctx);

}  // namespace sumeru
