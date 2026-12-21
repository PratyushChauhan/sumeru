// STUB: replaced by the pool port (src-tauri/src/pool.rs).
#include "pool/pool.hpp"

namespace sumeru {

struct Pool::Impl {};

Pool::Pool(Services /*services*/) : impl_{std::make_unique<Impl>()} {}
Pool::~Pool() = default;
// cppcheck-suppress functionStatic -- stub
Task<Result<std::vector<Json>>> Pool::list_tools(const McpServer& /*server*/) { co_return fail("not implemented"); }
// cppcheck-suppress functionStatic -- stub
Task<Result<Json>> Pool::call_tool(const McpServer& /*server*/, std::string /*tool_name*/, std::optional<Json> /*arguments*/) {
  co_return fail("not implemented");
}
// cppcheck-suppress functionStatic -- stub
Task<void> Pool::invalidate(std::string /*id*/) { co_return; }
// cppcheck-suppress functionStatic -- stub
Task<void> Pool::clear() { co_return; }

}  // namespace sumeru
