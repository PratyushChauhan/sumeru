#pragma once
// Fake upstream MCP servers for the mcp and pool tests: a Python 3 (stdlib only) stdio server,
// and a Beast Streamable HTTP server answering in JSON or SSE.

#include "core/json.hpp"
#include "net_fixture.hpp"

#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

namespace sumeru::test {

/// stdio server. argv[1]: a file it appends "spawn" to on start (counts spawns). argv[2] (optional)
/// "fail-first-list": tools/list fails in the first process. Tools: echo (returns its arguments),
/// delay (replies after arguments.ms, on a thread), env (its env var names), pinged (whether it
/// got the answer to the ping it sent after initialize), exit (exits at once).
inline constexpr std::string_view kStdioServer = R"PY(
import json, os, sys, threading, time
log = sys.argv[1]
with open(log, "a") as f:
    f.write("spawn\n")
spawns = open(log).read().count("spawn")
fail_list = len(sys.argv) > 2 and sys.argv[2] == "fail-first-list" and spawns == 1
lock = threading.Lock()
state = {"pinged": False}
def send(msg):
    with lock:
        sys.stdout.write(json.dumps(msg) + "\n")
        sys.stdout.flush()
def reply(id, result):
    send({"jsonrpc": "2.0", "id": id, "result": result})
def text(value):
    return {"content": [{"type": "text", "text": json.dumps(value)}], "isError": False}
print("not json: some log line", flush=True)
for line in sys.stdin:
    msg = json.loads(line)
    method, id = msg.get("method"), msg.get("id")
    if method is None:
        if id == "srv-1" and msg.get("result") == {}:
            state["pinged"] = True
        continue
    if method == "initialize":
        send({"jsonrpc": "2.0", "method": "notifications/message", "params": {"level": "info", "data": "hi"}})
        reply(id, {"protocolVersion": "2025-06-18", "capabilities": {"tools": {}},
                   "serverInfo": {"name": "fake", "version": "0"}, "echo": msg["params"]})
    elif method == "notifications/initialized":
        send({"jsonrpc": "2.0", "id": "srv-1", "method": "ping"})
    elif method == "tools/list":
        if fail_list:
            send({"jsonrpc": "2.0", "id": id, "error": {"code": -32000, "message": "not ready"}})
        elif (msg.get("params") or {}).get("cursor") == "p2":
            reply(id, {"tools": [{"name": "b", "inputSchema": {"type": "object"}}]})
        else:
            reply(id, {"tools": [{"name": "a", "inputSchema": {"type": "object"}}], "nextCursor": "p2"})
    elif method == "tools/call":
        name, args = msg["params"]["name"], msg["params"].get("arguments", {})
        if name == "delay":
            threading.Timer(args["ms"] / 1000, reply, (id, text(args))).start()
        elif name == "env":
            # minus what the child's own runtime adds (Python's locale coercion, macOS CoreFoundation)
            reply(id, text(sorted(k for k in os.environ if k not in ("LC_CTYPE", "__CF_USER_TEXT_ENCODING"))))
        elif name == "pinged":
            reply(id, text(state["pinged"]))
        elif name == "big":
            reply(id, {"content": [], "structuredContent": {"i": -9007199254740993, "u": 18446744073709551615}})
        elif name == "exit":
            os._exit(0)
        else:
            reply(id, text(args))
    else:
        send({"jsonrpc": "2.0", "id": id, "error": {"code": -32601, "message": "Method not found"}})
time.sleep(0.05)
with open(log + ".eof", "w") as f:
    f.write("clean exit")
)PY";

/// stdio server (python3 -c): answers initialize (and with an argument one tools/list), then never reads or exits.
inline constexpr std::string_view kStubbornServer = R"PY(
import json, sys, time
m = json.loads(sys.stdin.readline())
print(json.dumps({"jsonrpc": "2.0", "id": m["id"], "result": {"protocolVersion": "2025-06-18", "capabilities": {}, "serverInfo": {"name": "s", "version": "0"}}}), flush=True)
if len(sys.argv) > 1:
    sys.stdin.readline()
    m = json.loads(sys.stdin.readline())
    print(json.dumps({"jsonrpc": "2.0", "id": m["id"], "result": {"tools": []}}), flush=True)
time.sleep(60)
)PY";

/// A scratch directory holding the stdio server script and its spawn log; removed on destruction.
struct StdioScript {
  StdioScript() : dir{std::filesystem::temp_directory_path() / ("sumeru-mcp-" + std::to_string(std::random_device{}()))} {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    std::ofstream{dir / "server.py"} << kStdioServer;
  }
  StdioScript(const StdioScript&) = delete;
  StdioScript& operator=(const StdioScript&) = delete;
  ~StdioScript() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }

  /// @param extra more args. @return argv for python3 running the server.
  [[nodiscard]] std::vector<std::string> args(const std::string& extra = {}) const {
    std::vector<std::string> out{(dir / "server.py").string(), (dir / "spawns.log").string()};
    if (!extra.empty()) {
      out.push_back(extra);
    }
    return out;
  }
  /// @return how many times the server started.
  [[nodiscard]] int spawns() const {
    std::ifstream in{dir / "spawns.log"};
    int count = 0;
    for (std::string line; std::getline(in, line) && count < 1000;) {
      ++count;
    }
    return count;
  }

  std::filesystem::path dir;
};

/// @param message parsed JSON. @param key member. @return the member as a string, or "".
inline std::string str(const Json& message, std::string_view key) {
  const auto* object = message.get_if<Json::object_t>();
  const auto found = object == nullptr ? Json::object_t::const_iterator{} : object->find(key);
  return object == nullptr || found == object->end() || !found->second.holds<std::string>()
             ? std::string{}
             : found->second.get<std::string>();
}

/// Streamable HTTP MCP server. Sessions are "s1", "s2", ...; requests with another session get
/// 404, and requests without the negotiated protocol header get 400.
struct FakeHttpMcp {
  bool sse = false;              ///< answer requests as text/event-stream
  int unauthorized_calls = 0;    ///< tools/call answers 401 this many times
  int reject_all = 0;            ///< every POST answers 401 this many times
  bool www_authenticate = true;  ///< send WWW-Authenticate with 401s
  std::string current{};         ///< the live session id
  int sessions = 0;
  int deletes = 0;
  int pongs = 0;  ///< answers to the ping each SSE reply starts with
  std::vector<std::string> methods{};

  /// @param id request id. @param result result. @return the JSON-RPC response text.
  static std::string reply(const Json& id, const Json& result) {
    return to_json(Json{{"jsonrpc", "2.0"}, {"id", id}, {"result", result}}).value_or("");
  }

  /// @param method method. @param params params. @return the result for it.
  static Json result_for(const std::string& method, const Json& params) {
    if (method == "initialize") {
      return Json{{"protocolVersion", "2025-06-18"}, {"capabilities", Json{{"tools", Json::object_t{}}}},
                  {"serverInfo", Json{{"name", "fake"}, {"version", "0"}}}};
    }
    if (method == "tools/list") {
      if (str(params, "cursor") == "p2") {
        return Json{{"tools", Json::array_t{Json{{"name", "b"}}}}};
      }
      return Json{{"tools", Json::array_t{Json{{"name", "a"}}}}, {"nextCursor", "p2"}};
    }
    return Json{{"content", Json::array_t{Json{{"type", "text"}, {"text", str(params, "name")}}}}};
  }

  /// @param socket connection. @param body JSON-RPC reply. @param extra header lines. @return after writing.
  Task<void> send(tcp::socket& socket, const std::string& body, const std::string& extra) const {
    if (!sse) {
      co_await respond(socket, 200, body, "application/json", extra);
      co_return;
    }
    co_await write_raw(socket, "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n" + extra + "\r\n");
    co_await write_raw(socket, ": keep-alive\n\nevent: message\ndata: {\"jsonrpc\":\"2.0\",\"method\":\"notifications/progress\"}\n\n"
                               "data: {\"jsonrpc\":\"2.0\",\"id\":\"srv-1\",\"method\":\"ping\"}\n\n");
    const auto half = body.size() / 2;
    co_await write_raw(socket, "id: 1\ndata: " + body.substr(0, half));
    co_await write_raw(socket, body.substr(half) + "\n\n");
  }

  /// @param socket connection. @param request one POST or DELETE. @return after answering it.
  Task<void> answer(tcp::socket& socket, const Request& request) {
    if (request.method() == bhttp::verb::delete_) {
      ++deletes;
      co_await respond(socket, 200, "");
      co_return;
    }
    const auto message = parse_json<Json>(request.body()).value_or(Json{});
    const auto method = str(message, "method");
    if (method.empty()) {
      pongs += str(message, "id") == "srv-1" ? 1 : 0;
      co_await respond(socket, 202, "");
      co_return;
    }
    methods.push_back(method);
    const auto* object = message.get_if<Json::object_t>();
    const auto id_at = object == nullptr ? Json::object_t::const_iterator{} : object->find("id");
    const bool has_id = object != nullptr && id_at != object->end();
    const std::string challenge = www_authenticate ? "WWW-Authenticate: Bearer realm=\"x\"\r\n" : "";
    if (reject_all > 0 || (method == "tools/call" && unauthorized_calls > 0)) {
      --(reject_all > 0 ? reject_all : unauthorized_calls);
      co_await respond(socket, 401, "nope", "text/plain", challenge);
      co_return;
    }
    if (method == "initialize") {
      current = "s" + std::to_string(++sessions);
    } else if (std::string{request["Mcp-Session-Id"]} != current) {
      co_await respond(socket, 404, "no session");
      co_return;
    } else if (request["mcp-protocol-version"] != "2025-06-18") {
      co_await respond(socket, 400, "missing protocol version");
      co_return;
    }
    if (!has_id) {
      co_await respond(socket, 202, "");
      co_return;
    }
    const auto params_at = object->find("params");
    const Json params = params_at == object->end() ? Json{} : params_at->second;
    co_await send(socket, reply(id_at->second, result_for(method, params)),
                  method == "initialize" ? "Mcp-Session-Id: " + current + "\r\n" : "");
  }
};

}  // namespace sumeru::test
