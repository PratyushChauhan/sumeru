// macOS keychain items through Security.framework's SecItem API. apple-native-keyring-store 1.0.1
// wrote the same file-keychain generic passwords through the deprecated SecKeychain calls.
#if defined(__APPLE__)
#include "config/keychain.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>

#include <memory>
#include <span>
#include <type_traits>

namespace sumeru::keychain {
namespace {

/// Releases a CoreFoundation object owned under the Create/Copy rule.
struct CfRelease {
  /// @param ref an owned CF object. @return nothing.
  void operator()(CFTypeRef ref) const { CFRelease(ref); }
};
template <class Ref>
using Cf = std::unique_ptr<std::remove_pointer_t<Ref>, CfRelease>;

constexpr std::string_view kNoMemory = "Platform failure: out of memory";

/// @param text UTF-8 text without NULs. @return a CFString, or null if CF can't allocate it.
Cf<CFStringRef> cf_string(std::string_view text) {
  return Cf<CFStringRef>{CFStringCreateWithCString(nullptr, std::string{text}.c_str(), kCFStringEncodingUTF8)};
}

/// @param ref any CF object or null. @return its UTF-8 text; nullopt when it isn't a convertible CFString.
std::optional<std::string> to_string(CFTypeRef ref) {
  if (ref == nullptr || CFGetTypeID(ref) != CFStringGetTypeID()) {
    return std::nullopt;
  }
  const auto* text = static_cast<CFStringRef>(ref);
  const CFIndex size = CFStringGetMaximumSizeForEncoding(CFStringGetLength(text), kCFStringEncodingUTF8) + 1;
  std::string out(static_cast<std::size_t>(size), '\0');
  if (CFStringGetCString(text, out.data(), size, kCFStringEncodingUTF8) == 0) {
    return std::nullopt;
  }
  out.resize(out.find('\0'));
  return out;
}

/// @param status a failed OSStatus. @return keyring-core's text for it (the apple store's decode_error).
std::string message(OSStatus status) {
  const Cf<CFStringRef> text{SecCopyErrorMessageString(status, nullptr)};
  const auto detail = to_string(text.get()).value_or("error code " + std::to_string(status));
  const bool no_access = status == -61 || status == errSecNotAvailable || status == errSecReadOnly ||
                         status == errSecNoSuchKeychain || status == errSecInvalidKeychain;
  return (no_access ? "Couldn't access platform storage: " : "Platform failure: ") + detail;
}

/// @param service item service. @param account item account (empty: every account).
/// @return a generic-password query, or null if CF can't allocate it.
Cf<CFMutableDictionaryRef> query(std::string_view service, std::string_view account) {
  Cf<CFMutableDictionaryRef> dict{
      CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks)};
  const auto svc = cf_string(service);
  const auto acct = cf_string(account);
  if (!dict || !svc || !acct) {
    return nullptr;
  }
  CFDictionarySetValue(dict.get(), kSecClass, kSecClassGenericPassword);
  CFDictionarySetValue(dict.get(), kSecAttrService, svc.get());
  if (!account.empty()) {
    CFDictionarySetValue(dict.get(), kSecAttrAccount, acct.get());
  }
  return dict;
}

/// @param service item service. @param account item account. @return ok, or the "cannot be empty"
/// error keyring-core gave (the keychain rejects empty names).
Status check_names(std::string_view service, std::string_view account) {
  if (service.empty() || account.empty()) {
    return fail("Value of 'service' or 'user' is invalid: cannot be empty");
  }
  return {};
}

}  // namespace

Result<std::optional<std::string>> get(std::string_view service, std::string_view account) {
  const auto q = query(service, account);
  if (const auto ok = check_names(service, account); !ok || !q) {
    return fail(ok ? std::string{kNoMemory} : ok.error());
  }
  CFDictionarySetValue(q.get(), kSecReturnData, kCFBooleanTrue);
  CFDictionarySetValue(q.get(), kSecMatchLimit, kSecMatchLimitOne);
  CFTypeRef raw = nullptr;
  const OSStatus status = SecItemCopyMatching(q.get(), &raw);
  const Cf<CFTypeRef> data{raw};
  if (status == errSecItemNotFound) {
    return std::nullopt;
  }
  if (status != errSecSuccess || !data || CFGetTypeID(data.get()) != CFDataGetTypeID()) {
    return fail(status != errSecSuccess ? message(status) : "Platform failure: keychain returned no data");
  }
  const auto* bytes = static_cast<CFDataRef>(data.get());
  const std::span<const UInt8> view{CFDataGetBytePtr(bytes), static_cast<std::size_t>(CFDataGetLength(bytes))};
  return std::string(view.begin(), view.end());
}

Status set(std::string_view service, std::string_view account, std::string_view value) {
  const auto q = query(service, account);
  const std::vector<UInt8> bytes(value.begin(), value.end());
  const Cf<CFDataRef> data{CFDataCreate(nullptr, bytes.data(), static_cast<CFIndex>(bytes.size()))};
  Cf<CFMutableDictionaryRef> change{
      CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks)};
  const auto label = cf_string(service);
  if (const auto ok = check_names(service, account); !ok || !q || !data || !change || !label) {
    return fail(ok ? std::string{kNoMemory} : ok.error());
  }
  CFDictionarySetValue(change.get(), kSecValueData, data.get());
  OSStatus status = SecItemUpdate(q.get(), change.get());
  if (status == errSecItemNotFound) {  // new item: label = service, as SecKeychainAddGenericPassword set
    CFDictionarySetValue(q.get(), kSecValueData, data.get());
    CFDictionarySetValue(q.get(), kSecAttrLabel, label.get());
    status = SecItemAdd(q.get(), nullptr);
  }
  if (status != errSecSuccess) {
    return fail(message(status));
  }
  return {};
}

Status remove(std::string_view service, std::string_view account) {
  const auto q = query(service, account);
  if (const auto ok = check_names(service, account); !ok || !q) {
    return fail(ok ? std::string{kNoMemory} : ok.error());
  }
  const OSStatus status = SecItemDelete(q.get());
  if (status != errSecSuccess && status != errSecItemNotFound) {
    return fail(message(status));
  }
  return {};
}

Result<std::vector<std::string>> accounts(std::string_view service) {
  const auto q = query(service, "");
  if (service.empty() || !q) {
    return fail(service.empty() ? "Value of 'service' is invalid: cannot be empty" : std::string{kNoMemory});
  }
  CFDictionarySetValue(q.get(), kSecReturnAttributes, kCFBooleanTrue);
  CFDictionarySetValue(q.get(), kSecMatchLimit, kSecMatchLimitAll);
  CFTypeRef raw = nullptr;
  const OSStatus status = SecItemCopyMatching(q.get(), &raw);
  const Cf<CFTypeRef> found{raw};
  std::vector<std::string> out;
  if (status == errSecItemNotFound) {
    return out;
  }
  if (status != errSecSuccess || !found || CFGetTypeID(found.get()) != CFArrayGetTypeID()) {
    return fail(status != errSecSuccess ? message(status) : "Platform failure: keychain returned no items");
  }
  const auto* items = static_cast<CFArrayRef>(found.get());
  const CFIndex count = CFArrayGetCount(items);
  for (CFIndex i = 0; i < count; ++i) {
    const void* item = CFArrayGetValueAtIndex(items, i);
    if (item == nullptr || CFGetTypeID(item) != CFDictionaryGetTypeID()) {
      continue;
    }
    // Like the Rust store, an item without a readable account is skipped.
    if (auto account = to_string(CFDictionaryGetValue(static_cast<CFDictionaryRef>(item), kSecAttrAccount))) {
      out.push_back(std::move(*account));
    }
  }
  return out;
}

}  // namespace sumeru::keychain
#endif
