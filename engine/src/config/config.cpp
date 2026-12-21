// STUB: replaced by the config module port (src-tauri/src/config.rs).
#include "config/config.hpp"

namespace sumeru {

// cppcheck-suppress functionStatic -- stub
bool ApiKey::allows(std::string_view /*mcp_id*/) const { return false; }
// cppcheck-suppress functionStatic -- stub
void ApiKey::set_access(std::string_view /*mcp_id*/, bool /*allow*/) {}
// cppcheck-suppress functionStatic -- stub
const ApiKey* AppConfig::find_key(std::string_view /*id_or_name*/) const { return nullptr; }
Result<AppConfig> load_config(const std::filesystem::path& /*dir*/) { return AppConfig{}; }
Status save_config(const std::filesystem::path& /*dir*/, const AppConfig& /*config*/) { return fail("not implemented"); }
Status validate_server(const McpServer& /*server*/) { return fail("not implemented"); }
Status validate_key(const AppConfig& /*config*/, const ApiKey& /*key*/) { return fail("not implemented"); }
Status validate_unique(const AppConfig& /*config*/, const McpServer& /*server*/, bool /*replacing*/) { return fail("not implemented"); }
Status validate_http_url(std::string_view /*raw*/) { return fail("not implemented"); }
std::string transport_fingerprint(const McpServer& /*server*/) { return {}; }
std::string redact(std::string_view text) { return std::string{text}; }
Result<std::string> generate_token() { return fail("not implemented"); }
Result<std::string> new_uuid() { return fail("not implemented"); }
std::string_view transport_kind(const McpServer& server) { return std::holds_alternative<StdioTransport>(server.transport) ? "stdio" : "http"; }

}  // namespace sumeru
