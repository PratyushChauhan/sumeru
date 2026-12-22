// Config edits of the app API (api.rs `edit_config`): one at a time, saved before they go live.
#include "api/internal.hpp"

#include <utility>

namespace sumeru::api {

Task<Result<Edit>> begin_edit(App& app) {
  auto guard = co_await app.edits.lock(kEditWait);
  if (!guard) {
    co_return fail("config is locked by another Sumeru process; quit it or let its command finish");
  }
  co_return Edit{std::move(*guard), app.config};
}

Status commit(App& app, Edit edit) {
  if (auto saved = save_config(app.dir, edit.config); !saved) {
    return saved;
  }
  app.config = std::move(edit.config);
  return {};
}

}  // namespace sumeru::api
