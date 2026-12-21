// STUB: replaced by the OAuth port (src-tauri/src/oauth.rs).
#include "oauth/oauth.hpp"

namespace sumeru {

Task<Result<AuthProbe>> probe(Services& /*services*/, std::string /*url*/, std::optional<std::string> /*mcp_id*/) {
  co_return fail("not implemented");
}
Task<Status> authorize(Services& /*services*/, AuthorizeRequest /*request*/, SignInChannel* /*sign_in*/) {
  co_return fail("not implemented");
}
Task<Result<bool>> refresh(Services& /*services*/, std::string /*url*/, std::string /*mcp_id*/) { co_return fail("not implemented"); }

}  // namespace sumeru
