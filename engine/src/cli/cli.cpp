// `sumeru servers …` / `sumeru keys …` (port of src-tauri/src/cli.rs). Requests go to the running
// engine over engine.sock, so the app stays the only writer of servers.json. With no engine
// running, the CLI takes the store lock and runs the same `dispatch` commands itself.
#include "cli/cli.hpp"

#include "cli/internal.hpp"
#include "config/lock.hpp"

#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <thread>

namespace sumeru::cli {

namespace {

constexpr std::array<std::string_view, 6> kFlags{"json", "bearer-stdin", "client-secret-stdin", "disabled", "help", "no-browser"};
constexpr std::array<std::string_view, 7> kOptions{"name", "url", "header", "command", "arg", "env", "client-id"};
constexpr std::size_t kMaxStdin = std::size_t{1} << 20U;
constexpr std::size_t kMaxReplies = 64;  ///< sign-in URLs read before a reply

/// @param text any text. @return it with ASCII whitespace trimmed.
std::string trim(std::string_view raw) {
  constexpr std::string_view space = " \t\n\r\v\f";
  const auto first = raw.find_first_not_of(space);
  return first == std::string_view::npos ? std::string{} : std::string{raw.substr(first, raw.find_last_not_of(space) - first + 1)};
}

/// @param text any text. @return it trimmed and lowercased (ASCII).
std::string fold(std::string_view raw) {
  auto out = trim(raw);
  std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

/// @param url OAuth authorize URL. @return nothing; prints it to stderr (stdout stays the output).
void sign_in_hint(std::string_view url) { std::cerr << "To sign in, open (waiting up to 5 minutes):\n  " << url << std::endl; }

/// @return the secret store `SUMERU_SECRETS` names (memory for tests, else the keychain).
SecretBackend backend() {
  const char* name = std::getenv("SUMERU_SECRETS");  // NOLINT(concurrency-mt-unsafe) -- read-only, no setenv
  return name != nullptr && std::string_view{name} == "memory" ? SecretBackend::memory : SecretBackend::keychain;
}

/// @param events sign-in URLs. @return when the channel closes, after printing each URL.
Task<void> print_hints(std::shared_ptr<SignInChannel> events) {
  for (;;) {  // until the command ends and closes the channel
    const auto [error, url] = co_await events->async_receive(use);
    if (error) {
      co_return;
    }
    sign_in_hint(url);
  }
}

/// @param app app state. @param method command. @param params JSON text. @param tokens load key tokens
/// first. @param events sign-in URLs. @return the command's result as JSON text.
// cppcheck-suppress passedByValue -- a coroutine: its copies must outlive the caller's arguments
Task<Result<std::string>> run_direct(App& app, std::string method, std::string params, bool tokens,
                                     std::shared_ptr<SignInChannel> events) {
  if (tokens) {
    if (auto loaded = co_await app.reload_tokens(); !loaded) {
      co_return fail(loaded.error());
    }
  }
  co_return co_await dispatch(app, method, params, events.get());
}

/// Connection to whichever process owns the store.
class Client {
 public:
  /// @param dir config dir. @return a socket client when an engine answers, else a direct client once
  /// the store lock is free (retries ~5 s while an engine starts up), else an error.
  static Result<Client> open(const std::filesystem::path& dir);

  /// @param method `dispatch` method. @param params its params. @return the result or error. A sign-in URL
  /// on the way is printed to stderr. Direct `list_keys` loads tokens only when asked (`{"tokens": true}`).
  Result<Value> call(std::string_view method, const Value& params) {
    return socket_ ? over_socket(*socket_, method, params) : direct(method, params);
  }

 private:
  Result<Value> over_socket(asio::local::stream_protocol::socket& socket, std::string_view method, const Value& params);
  Result<Value> direct(std::string_view method, const Value& params);

  std::unique_ptr<asio::io_context> ctx_ = std::make_unique<asio::io_context>();
  std::optional<asio::local::stream_protocol::socket> socket_;
  std::string buffer_;
  std::optional<FileLock> lock_;
  std::unique_ptr<App> app_;
};

Result<Client> Client::open(const std::filesystem::path& dir) {
  const auto path = (dir / kSocketName).string();
  for (int attempt = 0; attempt < 50; ++attempt) {
    Client client;
    boost::system::error_code ec;
    client.socket_.emplace(*client.ctx_);
    if (path.size() < sizeof(sockaddr_un{}.sun_path) && !client.socket_->connect({path}, ec)) {
      return client;
    }
    client.socket_.reset();
    auto lock = lock_store(dir, std::chrono::milliseconds{0});
    if (lock) {
      auto app = App::create(*client.ctx_, dir, backend());
      if (!app) {
        return fail(app.error());
      }
      client.lock_.emplace(std::move(*lock));
      client.app_ = std::move(*app);
      return client;
    }
    if (lock.error().kind != LockFailure::timed_out) {
      return fail("can't lock the config store: " + lock.error().message);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
  }
  return fail(
      "config is locked by another sumeru process (the app starting, or another CLI command) and its engine.sock is "
      "not answering; retry, or restart Sumeru if it is running (its log says why the socket failed, e.g. a config "
      "dir path over ~100 bytes)");
}

Result<Value> Client::over_socket(asio::local::stream_protocol::socket& socket, std::string_view method, const Value& params) {
  const auto request = write_value(Value{{"id", 1}, {"method", method}, {"params", params}}) + "\n";
  boost::system::error_code ec;
  asio::write(socket, asio::buffer(request), ec);
  for (std::size_t i = 0; i < kMaxReplies && !ec; ++i) {  // sign-in URLs, then the reply
    const auto length = asio::read_until(socket, asio::dynamic_buffer(buffer_, kMaxLine), '\n', ec);
    const std::size_t take = ec == asio::error::eof ? buffer_.size() : length;
    if (ec == asio::error::eof && take == 0) {
      return fail("Sumeru closed the connection");
    }
    if (ec && ec != asio::error::eof) {
      break;
    }
    auto reply = parse_json<Value>(std::string_view{buffer_}.substr(0, take));
    buffer_.erase(0, take);
    if (!reply) {
      return fail(reply.error());
    }
    if (const auto& url = field(*reply, "sign_in_url"); url.is_string()) {
      sign_in_hint(string_of(url));
    } else if (const auto& error = field(*reply, "error"); error.is_string()) {
      return fail(string_of(error));
    } else {
      return field(*reply, "result");
    }
  }
  return fail(ec ? ec.message() : "too many sign-in events from Sumeru");
}

Result<Value> Client::direct(std::string_view method, const Value& params) {
  const auto* tokens = field(params, "tokens").get_if<bool>();
  auto events = std::make_shared<SignInChannel>(*ctx_, kMaxReplies);
  Result<std::string> out = fail("the command did not finish");
  asio::co_spawn(*ctx_, print_hints(events), asio::detached);
  asio::co_spawn(*ctx_,
                 run_direct(*app_, std::string{method}, write_value(params), method == "list_keys" && tokens != nullptr && *tokens, events),
                 [this, &out, events](const std::exception_ptr&, Result<std::string> result) {
                   out = std::move(result);
                   events->close();
                   ctx_->stop();
                 });
  ctx_->restart();
  ctx_->run();
  return out.and_then([](const std::string& json) { return parse_json<Value>(json); });
}

}  // namespace

Result<Args> Args::parse(std::span<const std::string> args) {
  Args a;
  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string& arg = args[i];
    if (!arg.starts_with("--")) {
      a.pos.push_back(arg);
      continue;
    }
    std::string_view name = std::string_view{arg}.substr(2);
    const auto eq = name.find('=');
    const std::optional<std::string_view> inline_value = eq == std::string_view::npos ? std::nullopt : std::optional{name.substr(eq + 1)};
    name = name.substr(0, eq);
    if (std::ranges::contains(kFlags, name) && !inline_value) {
      a.flags.emplace_back(name);
    } else if (std::ranges::contains(kOptions, name)) {
      // A missing value must not swallow the next flag (`--name --json`); --arg is raw.
      auto value = inline_value;
      if (!value && i + 1 < args.size() && (name == "arg" || !args[i + 1].starts_with("--"))) {
        value = args[++i];
      }
      if (!value) {
        return fail("--" + std::string{name} + " needs a value");
      }
      a.opts.emplace_back(name, *value);
    } else {
      return fail("unknown option " + arg + "\n" + std::string{kUsage});
    }
  }
  return a;
}

std::optional<std::string> Args::opt(std::string_view name) const {
  const auto it = std::ranges::find(opts | std::views::reverse, name, &std::pair<std::string, std::string>::first);
  return it == (opts | std::views::reverse).end() ? std::nullopt : std::optional{it->second};
}

std::vector<std::string> Args::all(std::string_view name) const {
  std::vector<std::string> out;
  for (const auto& [option, value] : opts) {
    if (option == name) {
      out.push_back(value);
    }
  }
  return out;
}

bool Args::flag(std::string_view name) const { return std::ranges::contains(flags, name); }

Result<std::string> Args::read_stdin() {
  if (std::exchange(stdin_used, true)) {
    return fail("only one value per command can come from stdin");
  }
  std::string in;
  std::array<char, 4096> chunk{};
  for (ssize_t n = 1; n > 0 && in.size() <= kMaxStdin;) {  // bounded by kMaxStdin
    n = ::read(STDIN_FILENO, chunk.data(), chunk.size());
    if (n < 0) {
      return fail(std::generic_category().message(errno));
    }
    in.append(chunk.data(), static_cast<std::size_t>(n));
  }
  if (in.size() > kMaxStdin) {
    return fail("stdin is over 1 MiB");
  }
  auto value = trim(in);
  return value.empty() ? Result<std::string>{fail("stdin was empty")} : Result<std::string>{std::move(value)};
}

std::optional<Command> parse_command(const std::vector<std::string>& pos) {
  struct Form {
    std::string_view group, verb;
    Command command = Command::servers_list;
    std::size_t min = 0, max = 0;  ///< words, group and verb included
  };
  using enum Command;
  static constexpr std::array<Form, 13> kForms{{
      {"servers", "list", servers_list, 2, 2}, {"servers", "add", servers_add, 2, 2},
      {"servers", "remove", servers_remove, 3, 3}, {"servers", "enable", servers_enable, 3, 3},
      {"servers", "disable", servers_disable, 3, 3}, {"servers", "login", servers_login, 3, 3},
      {"servers", "callback", servers_callback, 2, 3},
      {"keys", "list", keys_list, 2, 3}, {"keys", "add", keys_add, 3, 3}, {"keys", "grant", keys_grant, 4, 4},
      {"keys", "revoke", keys_revoke, 4, 4}, {"keys", "token", keys_token, 3, 3},
      {"keys", "manage", keys_manage, 4, 4},
  }};
  const auto it = std::ranges::find_if(kForms, [&pos](const Form& f) {
    return pos.size() >= f.min && pos.size() <= f.max && pos[0] == f.group && pos[1] == f.verb;
  });
  return it == kForms.end() ? std::nullopt : std::optional{it->command};
}

Result<Value> find(const Value& items, std::string_view query, std::string_view kind) {
  const auto entries = list(items);
  auto it = std::ranges::find_if(entries, [&](const Value& i) { return field(i, "id").is_string() && string_of(field(i, "id")) == query; });
  if (it == entries.end()) {
    it = std::ranges::find_if(entries, [q = fold(query)](const Value& i) { return fold(string_of(field(i, "name"))) == q; });
  }
  if (it == entries.end()) {
    return fail("no " + std::string{kind} + " named " + debug_quote(query));
  }
  return *it;
}

Result<ApiKey> key_of(const Value& key) { return parse_json<ApiKey>(write_value(key)); }

Value key_view(const ApiKey& key, const Value& servers) {
  Value::array_t reach;
  for (const auto& s : list(servers)) {
    if (field(s, "id").is_string() && key.allows(string_of(field(s, "id")))) {
      reach.push_back(Value{{"id", field(s, "id")}, {"name", field(s, "name")}});
    }
  }
  Value view{{"id", key.id}, {"mode", key.mode == KeyMode::include ? "include" : "exclude"}, {"name", key.name}, {"servers", std::move(reach)}};
  if (key.manage.value_or(false)) {
    view["manage"] = true;
  }
  return view;
}

Result<std::map<std::string, std::string>> pairs(Args& a, std::string_view option) {
  std::map<std::string, std::string> out;
  for (const auto& kv : a.all(option)) {
    const auto eq = kv.find('=');
    const auto key = trim(std::string_view{kv}.substr(0, eq));
    const auto value = eq == std::string::npos ? std::string{} : kv.substr(eq + 1);
    if (eq == std::string::npos || key.empty() || value.empty()) {
      return fail("--" + std::string{option} + " expects NAME=VALUE");
    }
    auto read = value == "-" ? a.read_stdin() : Result<std::string>{value};
    if (!read) {
      return fail(read.error());
    }
    out.insert_or_assign(key, std::move(*read));
  }
  return out;
}

std::pair<int, std::string> report(const Result<Output>& result, bool json) {
  if (result) {
    return {0, json ? write_value(result->first) : result->second};
  }
  return {1, json ? write_value(Value{{"error", result.error()}}) : "sumeru: " + result.error()};
}

Result<Output> run_in(const std::filesystem::path& dir, std::span<const std::string> args) {
  auto a = Args::parse(args);
  if (!a) {
    return fail(a.error());
  }
  if (a->flag("help")) {
    return Output{Value{{"usage", kUsage}}, std::string{kUsage}};
  }
  std::optional<Client> client;
  auto call = [&](std::string_view method, const Value& params) -> Result<Value> {
    if (!client) {
      auto opened = Client::open(dir);
      if (!opened) {
        return fail(opened.error());
      }
      client.emplace(std::move(*opened));
    }
    return client->call(method, params);
  };
  return exec(*a, call);
}

}  // namespace sumeru::cli

namespace sumeru {

int run_cli(std::span<const std::string> args) {
  const bool json = std::ranges::contains(args, "--json");
  const auto dir = config_dir();
  const auto [code, line] = cli::report(dir ? cli::run_in(*dir, args) : Result<cli::Output>{fail(dir.error())}, json);
  (code == 0 || json ? std::cout : std::cerr) << line << std::endl;
  return code;
}

}  // namespace sumeru
