// Persisted MCP definitions, validation and redaction (port of src-tauri/src/config.rs).
#include "config/config.hpp"

#include <boost/url/parse.hpp>
#include <openssl/rand.h>

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <span>
#include <sstream>
#include <system_error>

namespace sumeru {

namespace {

/// Largest servers.json we read (it holds names and URLs, never secrets).
constexpr std::uintmax_t kMaxConfigBytes = std::uintmax_t{16} << 20U;

/// @param text any text. @return it with ASCII whitespace trimmed and ASCII letters lowercased.
std::string fold(std::string_view text) {
  constexpr std::string_view space = " \t\n\r\v\f";
  const auto first = text.find_first_not_of(space);
  if (first == std::string_view::npos) {
    return {};
  }
  std::string out{text.substr(first, text.find_last_not_of(space) - first + 1)};
  std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

/// @param bytes how many. @return that many random bytes, or an error if OpenSSL's RNG fails.
template <std::size_t N>
Result<std::array<unsigned char, N>> random_bytes() {
  std::array<unsigned char, N> bytes{};
  if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1) {
    return fail("the system random number generator failed");
  }
  return bytes;
}

/// @param bytes data. @return lowercase hex.
std::string hex(std::span<const unsigned char> bytes) {
  constexpr std::string_view digits = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2);
  for (const unsigned char b : bytes) {
    out += digits[b >> 4U];
    out += digits[b & 0x0FU];
  }
  return out;
}

/// @param path temp file. @param data contents. @return ok after writing and fsyncing it (mode 0600).
Status write_synced(const std::filesystem::path& path, std::string_view data) {
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);  // NOLINT(cppcoreguidelines-pro-type-vararg) -- POSIX open
  if (fd < 0) {
    return fail("can't write " + path.string() + ": " + std::generic_category().message(errno));
  }
  std::size_t written = 0;
  Status status{};
  while (written < data.size() && status) {  // bounded: each pass writes ≥1 byte or fails
    const ssize_t n = ::write(fd, data.substr(written).data(), data.size() - written);
    if (n <= 0) {
      status = fail("can't write " + path.string() + ": " + std::generic_category().message(errno));
    } else {
      written += static_cast<std::size_t>(n);
    }
  }
  if (status && ::fsync(fd) != 0) {
    status = fail("can't sync " + path.string() + ": " + std::generic_category().message(errno));
  }
  if (::close(fd) != 0 && status) {
    status = fail("can't close " + path.string() + ": " + std::generic_category().message(errno));
  }
  return status;
}

}  // namespace

bool ApiKey::allows(std::string_view mcp_id) const {
  return (std::ranges::find(mcp_ids, mcp_id) != mcp_ids.end()) == (mode == KeyMode::include);
}

void ApiKey::set_access(std::string_view mcp_id, bool allow) {
  std::erase(mcp_ids, mcp_id);
  if (allow == (mode == KeyMode::include)) {
    mcp_ids.emplace_back(mcp_id);
  }
}

const ApiKey* AppConfig::find_key(std::string_view id_or_name) const {
  const auto query = fold(id_or_name);
  const auto it = std::ranges::find_if(keys, [&](const ApiKey& k) { return k.id == id_or_name || fold(k.name) == query; });
  return it == keys.end() ? nullptr : &*it;
}

Result<AppConfig> load_config(const std::filesystem::path& dir) {
  const auto path = dir / "servers.json";
  std::error_code ec;
  AppConfig cfg{};
  if (std::filesystem::exists(path, ec)) {
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size > kMaxConfigBytes) {
      return fail("can't read " + path.string() + (ec ? ": " + ec.message() : ": file too large"));
    }
    std::ifstream file{path, std::ios::binary};
    const std::string text{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
    if (!file.good() && !file.eof()) {
      return fail("can't read " + path.string());
    }
    auto parsed = parse_json<AppConfig>(text);
    if (!parsed) {
      return fail(parsed.error());
    }
    cfg = std::move(*parsed);
  }
  if (std::ranges::none_of(cfg.keys, [](const ApiKey& k) { return k.id == kDefaultKeyId; })) {
    cfg.keys.insert(cfg.keys.begin(), ApiKey{std::string{kDefaultKeyId}, "Default", KeyMode::exclude, {}});
  }
  return cfg;
}

Status save_config(const std::filesystem::path& dir, const AppConfig& config) {
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  if (ec) {
    return fail("can't create " + dir.string() + ": " + ec.message());
  }
  const auto data = to_pretty_json(config);
  if (!data) {
    return fail(data.error());
  }
  const auto path = dir / "servers.json";
  const auto tmp = dir / ("servers.json.tmp." + std::to_string(::getpid()));
  if (auto written = write_synced(tmp, *data); !written) {
    std::filesystem::remove(tmp, ec);  // cleanup; the write error is returned
    return written;
  }
  std::filesystem::rename(tmp, path, ec);
  if (ec) {
    std::error_code cleanup;
    std::filesystem::remove(tmp, cleanup);  // cleanup; the rename error is returned
    return fail("can't replace " + path.string() + ": " + ec.message());
  }
  std::filesystem::permissions(path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write, ec);
  if (ec) {
    log_error("can't restrict servers.json", ec.message());
  }
  return {};
}

Status validate_server(const McpServer& server) {
  if (fold(server.name).empty()) {
    return fail("name is required");
  }
  if (fold(server.id).empty()) {
    return fail("id is required");
  }
  if (const auto* stdio = std::get_if<StdioTransport>(&server.transport)) {
    if (fold(stdio->command).empty()) {
      return fail("command is required");
    }
    if (stdio->command.find_first_of(" \t\n;|&`$") != std::string::npos) {
      return fail("command must be an executable path, not a shell string");
    }
    return {};
  }
  return validate_http_url(std::get<HttpTransport>(server.transport).url);
}

Status validate_key(const AppConfig& config, const ApiKey& key) {
  const auto name = fold(key.name);
  if (name.empty()) {
    return fail("key name is required");
  }
  if (std::ranges::any_of(config.keys, [&](const ApiKey& k) { return k.id != key.id && fold(k.name) == name; })) {
    return fail("another key already uses this name");
  }
  return {};
}

Status validate_unique(const AppConfig& config, const McpServer& server, bool replacing) {
  const auto count = std::ranges::count_if(config.servers, [&](const McpServer& s) { return s.id == server.id; });
  if (count > (replacing ? 1 : 0)) {
    return fail("duplicate mcp id");
  }
  const auto name = fold(server.name);
  if (std::ranges::any_of(config.servers, [&](const McpServer& s) { return s.id != server.id && fold(s.name) == name; })) {
    return fail("another MCP already uses this name");
  }
  return {};
}

Status validate_http_url(std::string_view raw) {
  const auto parsed = boost::urls::parse_absolute_uri(raw);
  if (!parsed) {
    return fail("invalid url: " + parsed.error().message());
  }
  const auto& url = *parsed;
  if (!url.encoded_user().empty() || url.has_password()) {
    return fail("url must not contain credentials");
  }
  const auto scheme = fold(url.scheme());
  if (scheme != "http" && scheme != "https") {
    return fail("url must be http or https");
  }
  if (url.encoded_host().empty()) {
    return fail("invalid url: empty host");
  }
  if (scheme == "https") {
    return {};
  }
  const auto host = fold(url.encoded_host());
  const bool loopback = host == "127.0.0.1" || host == "localhost" ||
                        (url.host_type() == boost::urls::host_type::ipv6 && url.host_ipv6_address().is_loopback());
  return loopback ? Status{} : fail("plain HTTP is only allowed for loopback hosts");
}

std::string transport_fingerprint(const McpServer& server) {
  return to_json(server.transport).value_or(std::string{});
}

std::string redact(std::string_view text) {
  std::string lower{text};  // ASCII-only change keeps byte offsets
  std::ranges::transform(lower, lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  std::vector<std::size_t> starts;
  for (const std::string_view needle : {"bearer ", "authorization=", "api_key="}) {
    for (auto at = lower.find(needle); at != std::string::npos; at = lower.find(needle, at + 1)) {
      starts.push_back(at + needle.size());
    }
  }
  std::ranges::sort(starts);
  std::string out;
  out.reserve(text.size());
  std::size_t pos = 0;
  for (const std::size_t start : starts) {
    // A value starting inside the last one ends at the same stop, so skipping it keeps the scan
    // linear: each byte is searched at most once.
    if (start < pos) {
      continue;
    }
    out.append(text.substr(pos, start - pos));
    out += "***";
    const auto stop = text.find_first_of(" \t\n\r\v\f\"',;&", start);
    pos = stop == std::string_view::npos ? text.size() : stop;
  }
  out.append(text.substr(pos));
  return out;
}

Result<std::string> generate_token() {
  const auto bytes = random_bytes<32>();
  if (!bytes) {
    return fail(bytes.error());
  }
  return hex(*bytes);
}

Result<std::string> new_uuid() {
  auto bytes = random_bytes<16>();
  if (!bytes) {
    return fail(bytes.error());
  }
  auto& b = *bytes;
  b[6] = static_cast<unsigned char>((b[6] & 0x0FU) | 0x40U);  // version 4
  b[8] = static_cast<unsigned char>((b[8] & 0x3FU) | 0x80U);  // RFC 4122 variant
  const auto h = hex(b);
  return h.substr(0, 8) + "-" + h.substr(8, 4) + "-" + h.substr(12, 4) + "-" + h.substr(16, 4) + "-" + h.substr(20);
}

std::string_view transport_kind(const McpServer& server) {
  return std::holds_alternative<StdioTransport>(server.transport) ? "stdio" : "http";
}

}  // namespace sumeru
