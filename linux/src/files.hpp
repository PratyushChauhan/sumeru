#pragma once
// GTK-free pieces of the Linux host: static files for the UI and docs, and XDG autostart.

#include "core/core.hpp"

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>

namespace sumeru::gui {

/// Largest file served from dist/ or docs/ (rule 3: reads are capped).
inline constexpr std::size_t kMaxAssetBytes = std::size_t{64} << 20U;

/// A static file ready to serve.
struct Asset {
  std::string bytes;
  std::string_view mime;
};

/// @param path file name. @return its MIME type by extension (`application/octet-stream` if unknown).
std::string_view mime_for(const std::filesystem::path& path);

/// @param root served directory. @param url_path decoded request path ("/", "/assets/a.js").
/// @return the file; a directory serves its index.html and "/guide" serves guide.html (VitePress
/// clean URLs). Errors: a path escaping root, a missing file, or one over kMaxAssetBytes.
Result<Asset> read_asset(const std::filesystem::path& root, std::string_view url_path);

/// @param config_home $XDG_CONFIG_HOME (or ~/.config). @return the launch-at-login entry, named
/// as the Tauri autostart plugin named it: `<config_home>/autostart/sumeru.desktop`.
std::filesystem::path autostart_file(const std::filesystem::path& config_home);

/// @param exec program to launch at login. @return the desktop entry the Tauri autostart plugin
/// wrote, with exec quoted per the Desktop Entry spec and `--hidden` so it starts in the tray.
std::string autostart_entry(std::string_view exec);

/// @param file autostart entry. @param enabled write it (true) or remove it (false).
/// @param exec program to launch at login. @return success, or the filesystem error.
Status set_autostart(const std::filesystem::path& file, bool enabled, std::string_view exec);

/// @param none (reads $XDG_CONFIG_HOME, then $HOME). @return the XDG config dir, or an error when
/// neither is set.
Result<std::filesystem::path> xdg_config_home();

}  // namespace sumeru::gui
