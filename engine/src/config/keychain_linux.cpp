// Linux keychain items through libsecret's Secret Service API, matching
// zbus-secret-service-keyring-store 1.0.0 (the store keyring 4.1.5's `v1` feature uses on Linux).
#if !defined(__APPLE__)
#include "config/keychain.hpp"

#include <libsecret/secret.h>

#include <memory>

namespace sumeru::keychain {
namespace {

/// Frees a GError.
struct ErrorFree {
  /// @param e an owned error. @return nothing.
  void operator()(GError* e) const { g_error_free(e); }
};
/// Drops a GObject reference.
struct ObjectUnref {
  /// @param o an owned reference. @return nothing.
  void operator()(gpointer o) const { g_object_unref(o); }
};
/// Unrefs a GHashTable.
struct TableUnref {
  /// @param t an owned table. @return nothing.
  void operator()(GHashTable* t) const { g_hash_table_unref(t); }
};
/// Frees a list of owned SecretItems.
struct ItemsFree {
  /// @param l an owned list of owned items. @return nothing.
  void operator()(GList* l) const { g_list_free_full(l, g_object_unref); }
};
/// Unrefs a SecretValue.
struct ValueUnref {
  /// @param v an owned value. @return nothing.
  void operator()(SecretValue* v) const { secret_value_unref(v); }
};
using Error = std::unique_ptr<GError, ErrorFree>;
using Service = std::unique_ptr<SecretService, ObjectUnref>;
using Table = std::unique_ptr<GHashTable, TableUnref>;
using Items = std::unique_ptr<GList, ItemsFree>;
using Value = std::unique_ptr<SecretValue, ValueUnref>;

/// @param raw a failure (may be null). @param no_access whether it's an access/lock failure.
/// @return keyring-core's text for it.
std::string message(GError* raw, bool no_access = false) {
  const Error err{raw};
  const std::string detail = err ? err->message : "unknown error";
  return (no_access ? "Couldn't access platform storage: " : "Platform failure: ") + detail;
}

/// @return the session-bus Secret Service (shared; DH-encrypted session), or the connect error.
Result<Service> connect() {
  GError* err = nullptr;
  Service service{secret_service_get_sync(SECRET_SERVICE_OPEN_SESSION, nullptr, &err)};
  if (!service) {
    return fail(message(err));
  }
  return service;
}

/// @param service service attribute. @param account username attribute (empty: any).
/// @return a {service, username} table borrowing both strings (they must outlive it).
Table attributes(const std::string& service, const std::string& account) {
  Table table{g_hash_table_new(g_str_hash, g_str_equal)};
  g_hash_table_insert(table.get(), const_cast<char*>("service"), const_cast<char*>(service.c_str()));
  if (!account.empty()) {
    g_hash_table_insert(table.get(), const_cast<char*>("username"), const_cast<char*>(account.c_str()));
  }
  return table;
}

/// @param service connected service. @param attrs search attributes. @return every matching item,
/// unlocked (prompting if needed) with its secret loaded; or the search error.
Result<Items> search(SecretService* service, GHashTable* attrs) {
  constexpr auto kFlags = static_cast<unsigned>(SECRET_SEARCH_ALL) | static_cast<unsigned>(SECRET_SEARCH_UNLOCK) |
                         static_cast<unsigned>(SECRET_SEARCH_LOAD_SECRETS);
  // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange) -- GLib flags enums are bitmasks
  const auto flags = static_cast<SecretSearchFlags>(kFlags);
  GError* err = nullptr;
  Items items{secret_service_search_sync(service, nullptr, attrs, flags, nullptr, &err)};
  if (err != nullptr) {
    return fail(message(err, true));
  }
  return items;
}

/// One item found by service and account: the connection, the matches and the first match.
struct Found {
  Service service;
  Items items;
  SecretItem* item = nullptr;  ///< first match (owned by `items`), or null when none
};

/// @param service item service. @param account item account. @return the unique match (or none);
/// an error when the search fails or several items match (keyring-core's Ambiguous).
Result<Found> find(const std::string& service, const std::string& account) {
  if (service.empty() || account.empty()) {
    return fail("Value of 'service' or 'user' is invalid: cannot be empty");
  }
  auto ss = connect();
  if (!ss) {
    return fail(ss.error());
  }
  const auto attrs = attributes(service, account);
  auto items = search(ss->get(), attrs.get());
  if (!items) {
    return fail(items.error());
  }
  const guint count = g_list_length(items->get());
  if (count > 1) {
    return fail("Entry is matched by " + std::to_string(count) + " credentials");
  }
  auto* first = count == 1 ? static_cast<SecretItem*>(items->get()->data) : nullptr;
  return Found{std::move(*ss), std::move(*items), first};
}

}  // namespace

Result<std::optional<std::string>> get(std::string_view service, std::string_view account) {
  auto found = find(std::string{service}, std::string{account});
  if (!found || found->item == nullptr) {
    return found ? Result<std::optional<std::string>>{std::nullopt} : fail(found.error());
  }
  const Value value{secret_item_get_secret(found->item)};
  if (!value) {
    return fail("Couldn't access platform storage: the item's secret wasn't loaded");
  }
  gsize size = 0;
  const gchar* bytes = secret_value_get(value.get(), &size);
  return std::string(bytes, size);
}

Status set(std::string_view service, std::string_view account, std::string_view value) {
  const std::string svc{service};
  const std::string acct{account};
  auto found = find(svc, acct);
  if (!found) {
    return fail(found.error());
  }
  GError* err = nullptr;
  if (found->item != nullptr) {  // update in place, keeping the label (as the Rust store did)
    const Value secret{secret_value_new(value.data(), static_cast<gssize>(value.size()), "text/plain")};
    if (secret_item_set_secret_sync(found->item, secret.get(), nullptr, &err) == 0) {
      return fail(message(err));
    }
    return {};
  }
  const Value secret{secret_value_new(value.data(), static_cast<gssize>(value.size()), "application/octet-stream")};
  const auto attrs = attributes(svc, acct);
  const std::string label = "keyring:" + acct + "@" + svc;
  if (secret_service_store_sync(found->service.get(), nullptr, attrs.get(), SECRET_COLLECTION_DEFAULT, label.c_str(),
                                secret.get(), nullptr, &err) == 0) {
    return fail(message(err));
  }
  return {};
}

Status remove(std::string_view service, std::string_view account) {
  auto found = find(std::string{service}, std::string{account});
  if (!found || found->item == nullptr) {
    return found ? Status{} : fail(found.error());
  }
  GError* err = nullptr;
  if (secret_item_delete_sync(found->item, nullptr, &err) == 0) {
    return fail(message(err));
  }
  return {};
}

Result<std::vector<std::string>> accounts(std::string_view service) {
  const std::string svc{service};
  auto ss = connect();
  if (service.empty() || !ss) {
    return fail(service.empty() ? "Value of 'service' is invalid: cannot be empty" : ss.error());
  }
  const auto attrs = attributes(svc, "");
  auto items = search(ss->get(), attrs.get());
  if (!items) {
    return fail(items.error());
  }
  std::vector<std::string> out;
  for (GList* node = items->get(); node != nullptr; node = node->next) {  // bounded by the list length
    const Table found{secret_item_get_attributes(static_cast<SecretItem*>(node->data))};
    const auto* user = static_cast<const char*>(g_hash_table_lookup(found.get(), "username"));
    if (user == nullptr) {  // as load_vault: an item without specifiers aborts the migration
      return fail("can't read a legacy keychain item; retry");
    }
    out.emplace_back(user);
  }
  return out;
}

}  // namespace sumeru::keychain
#endif
