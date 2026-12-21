// STUB: replaced by the gateway port (src-tauri/src/gateway.rs).
#include "gateway/gateway.hpp"

#include "app/app.hpp"

namespace sumeru {

Task<Status> start_gateway(App& /*app*/) { co_return fail("not implemented"); }
Task<Status> stop_gateway(App& /*app*/) { co_return fail("not implemented"); }
Task<bool> existing_endpoint_healthy(Services& /*services*/, std::string /*token*/) { co_return false; }
Task<Status> serve_stdio(App& /*app*/, std::string /*key_id*/) { co_return fail("not implemented"); }

}  // namespace sumeru
