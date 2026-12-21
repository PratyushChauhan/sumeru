// STUB: replaced by the API port (src-tauri/src/api.rs).
#include "api/api.hpp"

namespace sumeru {

Task<Result<std::string>> dispatch(App& /*app*/, std::string_view /*method*/, std::string_view /*params*/,
                                   SignInChannel* /*sign_in*/) {
  co_return fail("not implemented");
}
Task<std::string> handle_line(App& /*app*/, std::string /*line*/, SignInChannel* /*sign_in*/) { co_return std::string{}; }
Task<void> autostart_gateway(App& /*app*/) { co_return; }
Task<void> serve_engine(App& /*app*/) { co_return; }

}  // namespace sumeru
