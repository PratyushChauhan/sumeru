#include "core/core.hpp"

#include <boost/throw_exception.hpp>

#include <cstdio>
#include <cstdlib>
#include <exception>

namespace boost {
/// Exceptions are off (AGENTS.md rule 1): a Boost API that would throw aborts instead. Every
/// fallible Boost call in Sumeru uses its error_code overload, so this is a bug if reached.
/// @param err the error it would have thrown. @return never.
BOOST_NORETURN void throw_exception(const std::exception& err) {
  // NOLINTNEXTLINE(cert-err33-c) -- the process aborts next; a failed write changes nothing
  std::fprintf(stderr, "sumeru: fatal: %s\n", err.what());
  std::abort();
}

/// As above, with the throw site. @param err the error. @return never.
BOOST_NORETURN void throw_exception(const std::exception& err, const boost::source_location& /*where*/) {
  throw_exception(err);
}
}  // namespace boost

namespace sumeru {

void log_error(std::string_view what, std::string_view error) {
  const std::string line = "sumeru: " + std::string{what} + ": " + std::string{error} + "\n";
  // NOLINTNEXTLINE(cert-err33-c) -- stderr is the last resort; nothing to report a failure to
  std::fputs(line.c_str(), stderr);
}

/// @param name environment variable. @return its value, or empty when unset.
static std::string env(const char* name) {
  const char* value = std::getenv(name);  // NOLINT(concurrency-mt-unsafe) -- read-only, no setenv
  return value == nullptr ? std::string{} : std::string{value};
}

Result<std::filesystem::path> config_dir() {
  if (auto dir = env("SUMERU_CONFIG_DIR"); !dir.empty()) {
    return std::filesystem::path{dir};
  }
  const auto home = env("HOME");
  if (home.empty()) {
    return fail("could not resolve app config directory (no HOME / platform config path)");
  }
#if defined(__APPLE__)
  const std::filesystem::path base = std::filesystem::path{home} / "Library" / "Application Support";
#else
  const auto xdg = env("XDG_CONFIG_HOME");
  const std::filesystem::path base = xdg.empty() ? std::filesystem::path{home} / ".config" : std::filesystem::path{xdg};
#endif
  return base / kAppIdentifier / "sumeru";
}

}  // namespace sumeru
