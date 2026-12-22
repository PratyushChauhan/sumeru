#include "files.hpp"

#include <array>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <system_error>
#include <utility>

namespace sumeru::gui {

std::string_view mime_for(const std::filesystem::path& path) {
  static constexpr std::array<std::pair<std::string_view, std::string_view>, 16> kTypes{{
      {".html", "text/html"},          {".js", "text/javascript"},     {".mjs", "text/javascript"},
      {".css", "text/css"},            {".json", "application/json"},  {".svg", "image/svg+xml"},
      {".png", "image/png"},           {".jpg", "image/jpeg"},         {".webp", "image/webp"},
      {".ico", "image/x-icon"},        {".woff2", "font/woff2"},       {".woff", "font/woff"},
      {".ttf", "font/ttf"},            {".txt", "text/plain"},         {".map", "application/json"},
      {".wasm", "application/wasm"},
  }};
  const auto ext = path.extension().string();
  for (const auto& [suffix, mime] : kTypes) {
    if (ext == suffix) {
      return mime;
    }
  }
  return "application/octet-stream";
}

Result<Asset> read_asset(const std::filesystem::path& root, std::string_view url_path) {
  const auto rel = std::filesystem::path{url_path}.relative_path().lexically_normal();
  if (url_path.find('\0') != std::string_view::npos || (!rel.empty() && *rel.begin() == "..")) {
    return fail("path escapes the served directory");
  }
  std::error_code ec;
  auto file = root / rel;
  if (rel.empty() || std::filesystem::is_directory(file, ec)) {
    file /= "index.html";
  } else if (!std::filesystem::is_regular_file(file, ec)) {
    file += ".html";
  }
  const auto size = std::filesystem::file_size(file, ec);
  if (ec) {
    return fail("not found: " + std::string{url_path});
  }
  if (size > kMaxAssetBytes) {
    return fail("file too large: " + std::string{url_path});
  }
  std::ifstream in{file, std::ios::binary};
  std::string bytes{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
  if (!in.good() && !in.eof()) {
    return fail("can't read " + file.string());
  }
  return Asset{std::move(bytes), mime_for(file)};
}

std::filesystem::path autostart_file(const std::filesystem::path& config_home) {
  return config_home / "autostart" / "sumeru.desktop";
}

std::string autostart_entry(std::string_view exec) {
  std::string quoted = "\"";
  for (const char c : exec) {
    if (c == '"' || c == '`' || c == '$' || c == '\\') {
      quoted += '\\';
    }
    quoted += c;
  }
  quoted += '"';
  return "[Desktop Entry]\nType=Application\nVersion=1.0\nName=sumeru\nComment=sumerustartup script\nExec=" +
         quoted + " --hidden\nStartupNotify=false\nTerminal=false\n";
}

Status set_autostart(const std::filesystem::path& file, bool enabled, std::string_view exec) {
  std::error_code ec;
  if (!enabled) {
    std::filesystem::remove(file, ec);
    return ec ? fail("can't remove " + file.string() + ": " + ec.message()) : Status{};
  }
  if (exec.empty()) {
    return fail("no program to launch at login");
  }
  std::filesystem::create_directories(file.parent_path(), ec);
  if (ec) {
    return fail("can't create " + file.parent_path().string() + ": " + ec.message());
  }
  std::ofstream out{file, std::ios::trunc};
  out << autostart_entry(exec);
  out.close();
  return out.good() ? Status{} : fail("can't write " + file.string());
}

Result<std::filesystem::path> xdg_config_home() {
  // NOLINTNEXTLINE(concurrency-mt-unsafe) -- read-only environment, nothing calls setenv
  if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg != nullptr && *xdg == '/') {
    return std::filesystem::path{xdg};
  }
  // NOLINTNEXTLINE(concurrency-mt-unsafe) -- read-only environment, nothing calls setenv
  if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') {
    return std::filesystem::path{home} / ".config";
  }
  return fail("neither XDG_CONFIG_HOME nor HOME is set");
}

}  // namespace sumeru::gui
