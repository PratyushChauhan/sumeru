#pragma once
// Private to the CLI (and its tests): parsed args and the commands, generic over how a command
// reaches the store (`call(method, params) -> Result<Value>`: the engine socket, the store
// directly, or a test double).

#include "api/internal.hpp"
#include "config/config.hpp"

#include <array>
#include <cstddef>
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sumeru::cli {

inline constexpr std::string_view kUsage = R"(usage:
  sumeru servers list
  sumeru servers add --name NAME --url URL [--header K=V]... [--bearer-stdin] [--disabled]
  sumeru servers add --name NAME --command PATH [--arg A]... [--env K=V]... [--disabled]
  sumeru servers remove|enable|disable SERVER
  sumeru servers login SERVER [--client-id ID] [--client-secret-stdin] [--no-browser]
  sumeru servers callback [URL|off]
  sumeru keys list [KEY]
  sumeru keys add NAME
  sumeru keys grant|revoke KEY SERVER
  sumeru keys token KEY
  sumeru keys manage KEY on|off
SERVER and KEY are a name (any case) or id. A --header/--env value of - is read from stdin.
Every command takes --json.)";

/// A command's JSON result and its human text.
using Output = std::pair<Value, std::string>;

/// Parsed command line: positional words, `--option value` pairs, and bare `--flag`s.
struct Args {
  std::vector<std::string> pos;
  std::vector<std::pair<std::string, std::string>> opts;
  std::vector<std::string> flags;
  bool stdin_used = false;

  /// @param args args after `sumeru`. @return parsed args, or an error on an unknown option or a
  /// missing value (`--name x` and `--name=x` both work).
  static Result<Args> parse(std::span<const std::string> args);
  /// @param name option. @return its last value, if given.
  [[nodiscard]] std::optional<std::string> opt(std::string_view name) const;
  /// @param name option. @return every value given for it, in order.
  [[nodiscard]] std::vector<std::string> all(std::string_view name) const;
  /// @param name flag. @return true when it was passed.
  [[nodiscard]] bool flag(std::string_view name) const;
  /// @return stdin trimmed (secrets stay off argv); an error on a second call, since stdin holds
  /// one value per command, or when it is empty.
  Result<std::string> read_stdin();
};

enum class Command {
  servers_list, servers_add, servers_remove, servers_enable, servers_disable, servers_login, servers_callback,
  keys_list, keys_add, keys_grant, keys_revoke, keys_token, keys_manage,
};

/// @param pos positional words. @return the command they name, if their shape matches one.
std::optional<Command> parse_command(const std::vector<std::string>& pos);
/// @param items `[{id, name}]`. @param query id, or name in any case. @param kind for the error.
/// @return the entry whose id matches exactly, else whose name matches; or `no <kind> named "…"`.
Result<Value> find(const Value& items, std::string_view query, std::string_view kind);
/// @param key a key from `list_keys`. @return it as an ApiKey, or why it doesn't parse.
Result<ApiKey> key_of(const Value& key);
/// @param key a key. @param servers `list_servers`. @return `{id, name, mode, servers}` with the
/// servers it can reach; never the token.
Value key_view(const ApiKey& key, const Value& servers);
/// @param a args (a `K=-` value is read from stdin). @param option `header` or `env`.
/// @return names to values, or "--<option> expects NAME=VALUE".
Result<std::map<std::string, std::string>> pairs(Args& a, std::string_view option);
/// @param result a command's outcome. @param json `--json` given. @return exit code and the line to
/// print (stdout on success or with `--json`, else stderr).
std::pair<int, std::string> report(const Result<Output>& result, bool json);
/// @param dir config dir. @param args args after `sumeru`. @return the command's output; the store
/// is opened on the first call, so usage errors never touch it.
Result<Output> run_in(const std::filesystem::path& dir, std::span<const std::string> args);

/// @param items a JSON array. @param row formats one item. @return one line per item, or "(none)".
template <class Row>
std::string rows(const Value& items, Row row) {
  std::string out;
  for (const auto& item : list(items)) {
    out += (out.empty() ? "" : "\n") + row(item);
  }
  return out.empty() ? "(none)" : out;
}

/// @param result a call's outcome. @param done what to report. @return `done`, or the call's error.
inline Result<std::string> said(const Result<Value>& result, std::string_view done) {
  return result ? Result<std::string>{std::string{done}} : fail(result.error());
}

template <class Call>
Result<Output> list_servers(Call& call) {
  auto servers = call("list_servers", Value(nullptr));
  if (!servers) {
    return fail(servers.error());
  }
  auto lines = rows(*servers, [](const Value& s) {
    const auto& t = field(s, "transport");
    const auto target = field(t, "url").is_string() ? string_of(field(t, "url")) : string_of(field(t, "command"));
    const auto* enabled_flag = field(s, "enabled").get_if<bool>();
    const bool enabled = enabled_flag != nullptr && *enabled_flag;
    return string_of(field(s, "name")) + "\t" + (enabled ? "enabled" : "disabled") + "\t" + target + "\t" + string_of(field(s, "id"));
  });
  return Output{std::move(*servers), std::move(lines)};
}

/// @param a args (login flags). @param call command caller. @param server a server from list_servers.
/// @return the sign-in outcome.
template <class Call>
Result<std::string> login(Args& a, Call& call, const Value& server) {
  const auto& url = field(field(server, "transport"), "url");
  if (!url.is_string()) {
    return fail("only URL servers sign in");
  }
  Value secret(nullptr);
  if (a.flag("client-secret-stdin")) {
    auto read = a.read_stdin();
    if (!read) {
      return fail(read.error());
    }
    secret = std::move(*read);
  }
  const auto client_id = a.opt("client-id");
  Value params{{"clientId", client_id ? Value(*client_id) : Value(nullptr)}, {"clientSecret", std::move(secret)},
               {"id", field(server, "id")}, {"noBrowser", a.flag("no-browser")}, {"url", url}};
  return said(call("start_mcp_oauth", std::move(params)), "signed in to");
}

/// @param a args. @param call command caller. @param verb a servers_* verb. @param server a server.
/// @return what was done ("removed", …).
template <class Call>
Result<std::string> run_verb(Args& a, Call& call, Command verb, const Value& server) {
  const auto& id = field(server, "id");
  switch (verb) {
    case Command::servers_remove: return said(call("remove_server", Value{{"id", id}}), "removed");
    case Command::servers_login: return login(a, call, server);
    case Command::servers_enable: return said(call("set_server_enabled", Value{{"enabled", true}, {"id", id}}), "enabled");
    case Command::servers_disable: return said(call("set_server_enabled", Value{{"enabled", false}, {"id", id}}), "disabled");
    case Command::servers_list:
    case Command::servers_add:
    case Command::servers_callback:
    case Command::keys_list:
    case Command::keys_add:
    case Command::keys_grant:
    case Command::keys_revoke:
    case Command::keys_token:
    case Command::keys_manage: return fail(std::string{kUsage});
  }
  return fail(std::string{kUsage});
}

/// @return the server's id and name plus what was done; one call after list_servers (no stale re-save).
template <class Call>
Result<Output> server_verb(Args& a, Call& call, Command verb, std::string_view query) {
  const auto servers = call("list_servers", Value(nullptr));
  if (!servers) {
    return fail(servers.error());
  }
  const auto server = find(*servers, query, "server");
  if (!server) {
    return fail(server.error());
  }
  const auto name = string_of(field(*server, "name"));
  const auto done = run_verb(a, call, verb, *server);
  if (!done) {
    return fail(done.error());
  }
  return Output{Value{{"id", field(*server, "id")}, {"name", name}}, *done + " " + name};
}

/// @param call command caller. @param only a key name or id to show alone. @return key views and lines.
template <class Call>
Result<Output> list_keys(Call& call, std::optional<std::string_view> only) {
  const auto keys = call("list_keys", Value(nullptr));
  const auto servers = keys ? call("list_servers", Value(nullptr)) : keys;
  if (!servers) {
    return fail(servers.error());
  }
  const auto wanted = only ? find(*keys, *only, "key") : Result<Value>{Value(nullptr)};
  if (!wanted) {
    return fail(wanted.error());
  }
  Value::array_t views;
  for (const auto& k : list(*keys)) {
    auto key = key_of(k);
    if (!key) {
      return fail(key.error());
    }
    if (!only || key->id == string_of(field(*wanted, "id"))) {
      views.push_back(key_view(*key, *servers));
    }
  }
  Value out(std::move(views));
  auto lines = rows(out, [](const Value& k) {
    std::string names;
    for (const auto& s : list(field(k, "servers"))) {
      names += (names.empty() ? "" : ", ") + string_of(field(s, "name"));
    }
    return string_of(field(k, "name")) + "\t" + string_of(field(k, "mode")) + "\t" + names + "\t" + string_of(field(k, "id"));
  });
  return Output{std::move(out), std::move(lines)};
}

/// @param grant grant (true) or revoke. @return the updated key view plus what was done.
template <class Call>
Result<Output> key_access(Call& call, bool grant, std::string_view key_query, std::string_view server_query) {
  const auto keys = call("list_keys", Value(nullptr));
  const auto servers = keys ? call("list_servers", Value(nullptr)) : keys;
  if (!servers) {
    return fail(servers.error());
  }
  auto key = find(*keys, key_query, "key").and_then(key_of);
  if (!key) {
    return fail(key.error());
  }
  const auto server = find(*servers, server_query, "server");
  if (!server) {
    return fail(server.error());
  }
  key->set_access(string_of(field(*server, "id")), grant);
  const auto done = call("set_key_access", Value{{"allow", grant}, {"keyId", key->id}, {"mcpId", field(*server, "id")}});
  if (!done) {
    return fail(done.error());
  }
  const std::string verb = grant ? "granted " : "revoked ";
  return Output{key_view(*key, *servers), verb + string_of(field(*server, "name")) + " for " + key->name};
}

/// @return the key's id, name and token (text is the bare token), or an error if it isn't loaded yet.
template <class Call>
Result<Output> key_token(Call& call, std::string_view query) {
  const auto keys = call("list_keys", Value{{"tokens", true}});
  const auto key = keys ? find(*keys, query, "key") : keys;
  if (!key) {
    return fail(key.error());
  }
  auto token = string_of(field(*key, "token"));
  if (token.empty()) {
    return fail("key token not loaded yet (is Sumeru waiting on a keychain prompt?)");
  }
  return Output{Value{{"id", field(*key, "id")}, {"name", field(*key, "name")}, {"token", token}}, token};
}

/// @param query key name or id. @param on whether agents with the key may change Sumeru. @return the key's id and name.
template <class Call>
Result<Output> key_manage(Call& call, std::string_view query, std::string_view on) {
  if (on != "on" && on != "off") {
    return fail(std::string{kUsage});
  }
  const auto keys = call("list_keys", Value(nullptr));
  const auto key = keys ? find(*keys, query, "key") : keys;
  if (!key) {
    return fail(key.error());
  }
  const auto done = call("upsert_key", Value{{"id", field(*key, "id")}, {"manage", on == "on"}, {"mcpIds", field(*key, "mcp_ids")},
                                             {"mode", field(*key, "mode")}, {"name", field(*key, "name")}});
  if (!done) {
    return fail(done.error());
  }
  const auto name = string_of(field(*key, "name"));
  return Output{Value{{"id", field(*key, "id")}, {"manage", on == "on"}, {"name", name}},
                "agents with " + name + (on == "on" ? " can" : " can't") + " manage Sumeru"};
}

/// @param values names to values. @return them as a JSON object.
inline Value object_of(const std::map<std::string, std::string>& values) {
  Value::object_t out;
  for (const auto& [k, v] : values) {
    out.emplace(k, v);
  }
  return Value(std::move(out));
}

/// @param values names to values. @return the names as a JSON array.
inline Value keys_of(const std::map<std::string, std::string>& values) {
  Value::array_t out;
  for (const auto& entry : values) {
    out.emplace_back(entry.first);
  }
  return Value(std::move(out));
}

/// @param a args (`--url` with `--header`/`--bearer-stdin`, or `--command` with `--arg`/`--env`).
/// @return the transport and secrets for upsert_server, or a usage error.
inline Result<std::pair<Value, Value>> transport_of(Args& a) {
  const bool http_only = !a.all("header").empty() || a.flag("bearer-stdin");
  const bool stdio_only = !a.all("env").empty() || !a.all("arg").empty();
  const auto url = a.opt("url");
  const auto command = a.opt("command");
  if (url && !command && !stdio_only) {
    const auto headers = pairs(a, "header");
    const auto bearer = !headers || !a.flag("bearer-stdin") ? Result<std::string>{} : a.read_stdin();
    if (!headers || !bearer) {
      return fail(headers ? bearer.error() : headers.error());
    }
    const bool has_bearer = a.flag("bearer-stdin");
    return std::pair{Value{{"has_bearer", has_bearer}, {"header_keys", keys_of(*headers)}, {"kind", "http"}, {"url", *url}},
                     Value{{"bearer", has_bearer ? Value(*bearer) : Value(nullptr)}, {"headers", object_of(*headers)}}};
  }
  if (!url && command && !http_only) {
    const auto env = pairs(a, "env");
    if (!env) {
      return fail(env.error());
    }
    const auto args = a.all("arg");
    return std::pair{Value{{"args", Value::array_t{args.begin(), args.end()}}, {"command", *command}, {"env_keys", keys_of(*env)}, {"kind", "stdio"}},
                     Value{{"env", object_of(*env)}}};
  }
  return fail("pass --url (with --header/--bearer-stdin) or --command (with --arg/--env)");
}

/// @return the new server's id and name; secrets go to the keychain, not the file.
template <class Call>
Result<Output> add_server(Args& a, Call& call) {
  const auto name = a.opt("name");
  if (!name) {
    return fail("--name is required");
  }
  auto transport = transport_of(a);
  if (!transport) {
    return fail(transport.error());
  }
  const auto id = call("upsert_server", Value{{"enabled", !a.flag("disabled")}, {"name", *name},
                                              {"secrets", std::move(transport->second)}, {"transport", std::move(transport->first)}});
  if (!id) {
    return fail(id.error());
  }
  return Output{Value{{"id", *id}, {"name", *name}}, "added " + *name + " (" + string_of(*id) + ")"};
}

/// @return the new key's id and name.
template <class Call>
Result<Output> add_key(Call& call, const std::string& name) {
  const auto id = call("upsert_key", Value{{"mcpIds", Value::array_t{}}, {"mode", "include"}, {"name", name}});
  if (!id) {
    return fail(id.error());
  }
  return Output{Value{{"id", *id}, {"name", name}}, "added key " + name + " (" + string_of(*id) + ")"};
}

/// @param call command caller. @param url new address for sign-ins from other devices ("off" clears it),
/// or nullopt to read it. @return the address.
template <class Call>
Result<Output> callback_url(Call& call, std::optional<std::string_view> url) {
  const auto result = url ? call("set_callback_url", Value{{"url", *url == "off" ? "" : *url}}) : call("get_status", Value(nullptr));
  if (!result) {
    return fail(result.error());
  }
  const auto address = string_of(url ? *result : field(*result, "callback_url"));
  return Output{Value{{"callback_url", address.empty() ? Value(nullptr) : Value(address)}}, address.empty() ? "off" : address};
}

/// @param a parsed args. @param call command caller. @return the command's output.
template <class Call>
Result<Output> exec(Args& a, Call& call) {
  const auto command = parse_command(a.pos);
  if (!command) {
    return fail(std::string{kUsage});
  }
  const auto& p = a.pos;  // parse_command checked how many words each command has
  switch (*command) {
    case Command::servers_list: return list_servers(call);
    case Command::servers_add: return add_server(a, call);
    case Command::servers_remove:
    case Command::servers_enable:
    case Command::servers_disable:
    case Command::servers_login: return server_verb(a, call, *command, p[2]);
    case Command::servers_callback: return callback_url(call, p.size() > 2 ? std::optional<std::string_view>{p[2]} : std::nullopt);
    case Command::keys_list: return list_keys(call, p.size() > 2 ? std::optional<std::string_view>{p[2]} : std::nullopt);
    case Command::keys_add: return add_key(call, p[2]);
    case Command::keys_grant: return key_access(call, true, p[2], p[3]);
    case Command::keys_revoke: return key_access(call, false, p[2], p[3]);
    case Command::keys_token: return key_token(call, p[2]);
    case Command::keys_manage: return key_manage(call, p[2], p[3]);
  }
  return fail(std::string{kUsage});
}

}  // namespace sumeru::cli
