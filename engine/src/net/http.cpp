// STUB: replaced by the HTTP client port (reqwest usage in src-tauri/src/{pool,oauth,gateway}.rs).
#include "net/http.hpp"

namespace sumeru {

struct HttpStream::Impl {
  HttpResponse head;
};
struct HttpClient::Impl {};

// cppcheck-suppress functionStatic -- stub
std::optional<std::string> HttpResponse::header(std::string_view /*name*/) const { return std::nullopt; }

HttpStream::HttpStream(std::unique_ptr<Impl> impl) : impl_{std::move(impl)} {}
HttpStream::HttpStream(HttpStream&&) noexcept = default;
HttpStream& HttpStream::operator=(HttpStream&&) noexcept = default;
HttpStream::~HttpStream() = default;
const HttpResponse& HttpStream::head() const { return impl_->head; }
// cppcheck-suppress functionStatic -- stub
Task<Result<std::optional<std::string>>> HttpStream::read() { co_return fail("not implemented"); }

HttpClient::HttpClient(asio::any_io_executor /*exec*/) : impl_{std::make_unique<Impl>()} {}
HttpClient::~HttpClient() = default;
// cppcheck-suppress functionStatic -- stub
Task<Result<HttpResponse>> HttpClient::fetch(HttpRequest /*request*/) { co_return fail("not implemented"); }
// cppcheck-suppress functionStatic -- stub
Task<Result<HttpStream>> HttpClient::open(HttpRequest /*request*/) { co_return fail("not implemented"); }

std::string form_encode(const std::vector<std::pair<std::string, std::string>>& /*form*/) { return {}; }

}  // namespace sumeru
