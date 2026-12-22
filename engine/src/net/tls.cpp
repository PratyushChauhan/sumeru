#include "net/tls.hpp"

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <memory>
#include <optional>
#include <string>

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>

#include <array>
#include <type_traits>
#else
#include <filesystem>
#include <string_view>
#endif

namespace sumeru {
namespace {

#if defined(__APPLE__)

/// Frees an X509 owned by a unique_ptr.
struct X509Free {
  /// @param cert certificate to free. @return nothing.
  void operator()(X509* cert) const { X509_free(cert); }
};

/// Releases a Core Foundation object owned by a unique_ptr.
struct CfRelease {
  /// @param ref object to release. @return nothing.
  void operator()(CFTypeRef ref) const { CFRelease(ref); }
};
template <class Ref>
using Cf = std::unique_ptr<std::remove_pointer_t<Ref>, CfRelease>;

/// @param array a CFArray of `T` refs. @param index in range. @return the element (not retained).
template <class T>
T element(CFArrayRef array, CFIndex index) {
  return static_cast<T>(const_cast<void*>(CFArrayGetValueAtIndex(array, index)));
}

/// @param cert a certificate from `domain`. @param domain user or admin trust settings.
/// @return true when its trust settings explicitly deny it (such certs must not become anchors).
bool denied(SecCertificateRef cert, SecTrustSettingsDomain domain) {
  CFArrayRef raw = nullptr;
  if (SecTrustSettingsCopyTrustSettings(cert, domain, &raw) != errSecSuccess || raw == nullptr) {
    return false;
  }
  const Cf<CFArrayRef> settings{raw};
  for (CFIndex i = 0; i < CFArrayGetCount(settings.get()); ++i) {
    const auto entry = element<CFDictionaryRef>(settings.get(), i);
    const auto result = static_cast<CFNumberRef>(CFDictionaryGetValue(entry, kSecTrustSettingsResult));
    int value = 0;
    if (result != nullptr && CFNumberGetValue(result, kCFNumberIntType, &value) != 0 &&
        value == kSecTrustSettingsResultDeny) {
      return true;
    }
  }
  return false;
}

/// @param store OpenSSL store. @param certs SecCertificateRefs. @param domain their trust-settings
/// domain, or nullopt for the system anchors. @return how many were added.
std::size_t add_certs(X509_STORE* store, CFArrayRef certs, std::optional<SecTrustSettingsDomain> domain) {
  std::size_t added = 0;
  for (CFIndex i = 0; i < CFArrayGetCount(certs); ++i) {
    const auto cert = element<SecCertificateRef>(certs, i);
    if (domain && denied(cert, *domain)) {
      continue;
    }
    const Cf<CFDataRef> der{SecCertificateCopyData(cert)};
    if (!der) {
      continue;
    }
    const unsigned char* bytes = CFDataGetBytePtr(der.get());
    const std::unique_ptr<X509, X509Free> x509{d2i_X509(nullptr, &bytes, CFDataGetLength(der.get()))};
    if (x509 && X509_STORE_add_cert(store, x509.get()) == 1) {
      ++added;
    }
  }
  return added;
}

}  // namespace

Result<std::size_t> load_os_trust(boost::asio::ssl::context& ctx) {
  SSL_CTX_set_verify(ctx.native_handle(), SSL_VERIFY_PEER, nullptr);
  X509_STORE* store = SSL_CTX_get_cert_store(ctx.native_handle());
  if (store == nullptr) {
    return fail("TLS context has no certificate store");
  }
  std::size_t added = 0;
  CFArrayRef anchors = nullptr;
  if (SecTrustCopyAnchorCertificates(&anchors) == errSecSuccess && anchors != nullptr) {
    const Cf<CFArrayRef> owned{anchors};
    added += add_certs(store, owned.get(), std::nullopt);
  }
  for (const auto domain : std::array{kSecTrustSettingsDomainAdmin, kSecTrustSettingsDomainUser}) {
    CFArrayRef certs = nullptr;
    // errSecNoTrustSettings (none in this domain) is the common, expected failure.
    if (SecTrustSettingsCopyCertificates(domain, &certs) == errSecSuccess && certs != nullptr) {
      const Cf<CFArrayRef> owned{certs};
      added += add_certs(store, owned.get(), domain);
    }
  }
  ERR_clear_error();  // duplicate-certificate notes from X509_STORE_add_cert are expected
  if (added == 0) {
    return fail("no trusted root certificates found in the macOS keychain");
  }
  return added;
}

#else

}  // namespace

Result<std::size_t> load_os_trust(boost::asio::ssl::context& ctx) {
  SSL_CTX_set_verify(ctx.native_handle(), SSL_VERIFY_PEER, nullptr);
  // Honors SSL_CERT_FILE / SSL_CERT_DIR; it succeeds even when its paths don't exist, so it isn't counted.
  if (SSL_CTX_set_default_verify_paths(ctx.native_handle()) != 1) {
    log_error("TLS", "can't set OpenSSL's default CA paths");
  }
  std::size_t loaded = 0;
  constexpr std::string_view kBundles[] = {
      "/etc/ssl/certs/ca-certificates.crt",                 // Debian, Ubuntu, Arch, Alpine
      "/etc/pki/tls/certs/ca-bundle.crt",                   // Fedora, RHEL
      "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",  // newer RHEL
      "/etc/ssl/ca-bundle.pem",                             // openSUSE
      "/etc/ssl/cert.pem",                                  // Alpine, others
  };
  std::error_code ec;
  for (const auto bundle : kBundles) {
    const std::string file{bundle};
    if (std::filesystem::is_regular_file(file, ec) &&
        SSL_CTX_load_verify_locations(ctx.native_handle(), file.c_str(), nullptr) == 1) {
      ++loaded;
    }
  }
  if (std::filesystem::is_directory("/etc/ssl/certs", ec) &&
      SSL_CTX_load_verify_locations(ctx.native_handle(), nullptr, "/etc/ssl/certs") == 1) {
    ++loaded;
  }
  ERR_clear_error();
  if (loaded == 0) {
    return fail("no CA bundle found (install ca-certificates or set SSL_CERT_FILE)");
  }
  return loaded;
}

#endif

}  // namespace sumeru
