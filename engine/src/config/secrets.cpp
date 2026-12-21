// STUB: replaced by the config module port (vault functions in src-tauri/src/config.rs).
#include "config/secrets.hpp"

#include <utility>

namespace sumeru {

Secrets::Secrets(SecretBackend backend, std::filesystem::path dir, std::string service)
    : backend_{backend}, dir_{std::move(dir)}, service_{std::move(service)} {}

Status Secrets::reload() { return backend_ == SecretBackend::memory ? Status{} : fail("not implemented"); }
// cppcheck-suppress functionStatic -- stub
Result<std::string> Secrets::ensure_key_token(std::string_view) { return fail("not implemented"); }
// cppcheck-suppress functionStatic -- stub
Result<std::string> Secrets::rotate_key_token(std::string_view) { return fail("not implemented"); }
// cppcheck-suppress functionStatic -- stub
Status Secrets::delete_key_token(std::string_view) { return fail("not implemented"); }
// cppcheck-suppress functionStatic -- stub
Result<KeyTokens> Secrets::key_tokens(const AppConfig&) { return fail("not implemented"); }
// cppcheck-suppress functionStatic -- stub
Status Secrets::store(std::string_view, const SecretMap&) { return fail("not implemented"); }
// cppcheck-suppress functionStatic -- stub
Status Secrets::remove(std::string_view, const std::vector<std::string>&, const std::vector<std::string>&, bool) { return fail("not implemented"); }
// cppcheck-suppress functionStatic -- stub
Status Secrets::prune(const McpServer&, const McpServer&) { return fail("not implemented"); }
// cppcheck-suppress functionStatic -- stub
MaybeSecret Secrets::env(std::string_view, std::string_view) { return fail("not implemented"); }
// cppcheck-suppress functionStatic -- stub
MaybeSecret Secrets::header(std::string_view, std::string_view) { return fail("not implemented"); }
// cppcheck-suppress functionStatic -- stub
MaybeSecret Secrets::bearer(std::string_view) { return fail("not implemented"); }
// cppcheck-suppress functionStatic -- stub
Status Secrets::store_bearer(std::string_view, std::string_view) { return fail("not implemented"); }
// cppcheck-suppress functionStatic -- stub
Status Secrets::store_oauth_client(std::string_view, std::string_view, std::optional<std::string_view>) { return fail("not implemented"); }
// cppcheck-suppress functionStatic -- stub
MaybeSecret Secrets::oauth_client_id(std::string_view) { return fail("not implemented"); }
// cppcheck-suppress functionStatic -- stub
MaybeSecret Secrets::oauth_client_secret(std::string_view) { return fail("not implemented"); }
// cppcheck-suppress functionStatic -- stub
Status Secrets::store_oauth_host_client(std::string_view, std::string_view, std::optional<std::string_view>) { return fail("not implemented"); }
// cppcheck-suppress functionStatic -- stub
MaybeSecret Secrets::oauth_host_client_id(std::string_view) { return fail("not implemented"); }
// cppcheck-suppress functionStatic -- stub
MaybeSecret Secrets::oauth_host_client_secret(std::string_view) { return fail("not implemented"); }
// cppcheck-suppress functionStatic -- stub
Status Secrets::store_oauth_refresh(std::string_view, std::string_view) { return fail("not implemented"); }
// cppcheck-suppress functionStatic -- stub
MaybeSecret Secrets::oauth_refresh(std::string_view) { return fail("not implemented"); }
// cppcheck-suppress functionStatic -- stub
Result<bool> Secrets::oauth_session_present(std::string_view) { return fail("not implemented"); }
// cppcheck-suppress functionStatic -- stub
Status Secrets::delete_oauth(std::string_view) { return fail("not implemented"); }

}  // namespace sumeru
