#pragma once
// OS keychain items, read and written exactly as the Rust `keyring` 4.1.5 crate (v1 stores) did,
// so a Rust-written item stays readable and writable:
// - macOS: a generic password (class genp) in the login keychain with svce = service,
//   acct = account, label = service; the secret is the UTF-8 bytes of the value.
// - Linux: a Secret Service item in the `default` collection alias, attributes
//   {service, username} (no xdg:schema), label `keyring:<account>@<service>`, created with content
//   type application/octet-stream and updated in place as text/plain.
// Calls block (unlock prompts) and are safe from any thread. Error texts follow keyring-core's.

#include "core/core.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sumeru::keychain {

/// @param service item service. @param account item account. @return the secret; nullopt when no
/// item exists; an error when the keychain fails or several items match.
Result<std::optional<std::string>> get(std::string_view service, std::string_view account);

/// @param service item service. @param account item account. @param value secret.
/// @return ok once the item holds `value` (updated in place, or created).
Status set(std::string_view service, std::string_view account, std::string_view value);

/// @param service item service. @param account item account. @return ok once no item exists.
Status remove(std::string_view service, std::string_view account);

/// @param service item service. @return the account of every item for `service`; an error when the
/// search fails or an item's account can't be read.
Result<std::vector<std::string>> accounts(std::string_view service);

}  // namespace sumeru::keychain
