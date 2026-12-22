// The local VitePress docs server behind the Docs button (the Tauri app served the same address).

#include "files.hpp"
#include "host.hpp"

#include <string>

namespace sumeru::gui {
namespace {

/// libsoup request handler. @param msg the request. @param path its path (percent-encoded).
/// @param root the docs directory. @return nothing; answers with the file or 404/405.
void on_docs_request(SoupServer* /*server*/, SoupServerMessage* msg, const char* path, GHashTable* /*query*/,
                     gpointer root) {
  const std::string_view method{soup_server_message_get_method(msg)};
  if (method != "GET" && method != "HEAD") {
    soup_server_message_set_status(msg, SOUP_STATUS_METHOD_NOT_ALLOWED, nullptr);
    return;
  }
  const GText decoded{g_uri_unescape_string(path, nullptr)};
  auto asset = read_asset(*static_cast<const std::filesystem::path*>(root), decoded ? decoded.get() : "");
  if (!asset) {
    soup_server_message_set_status(msg, SOUP_STATUS_NOT_FOUND, nullptr);
    return;
  }
  soup_server_message_set_status(msg, SOUP_STATUS_OK, nullptr);
  soup_server_message_set_response(msg, std::string{asset->mime}.c_str(), SOUP_MEMORY_COPY, asset->bytes.data(),
                                   asset->bytes.size());
}

}  // namespace

Result<GObj<SoupServer>> serve_docs(const std::filesystem::path& root) {
  GObj<SoupServer> server{soup_server_new(nullptr, nullptr)};
  if (!server) {
    return fail("can't create the docs server");
  }
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast) -- libsoup's user data is non-const; the handler only reads it
  soup_server_add_handler(server.get(), nullptr, &on_docs_request, const_cast<std::filesystem::path*>(&root), nullptr);
  GError* error = nullptr;
  if (soup_server_listen_local(server.get(), kDocsPort, SOUP_SERVER_LISTEN_IPV4_ONLY, &error) == FALSE) {
    return fail("can't serve the docs on " + std::string{kDocsUrl} + ": " + take_message(error));
  }
  return server;
}

}  // namespace sumeru::gui
