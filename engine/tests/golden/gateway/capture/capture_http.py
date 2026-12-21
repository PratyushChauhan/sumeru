"""Records raw HTTP exchanges with a running gateway as golden cases (see ../README.md).
Usage: capture_http.py <port> <default token> <scoped token> <out http.json>"""
import json, socket, sys, time

PORT, DEF, SCO, OUT = int(sys.argv[1]), sys.argv[2], sys.argv[3], sys.argv[4]
PV = "2025-06-18"
H = "127.0.0.1:7341"
# Cases whose answer comes from upstream MCPs through the pool (replayed once the pool port lands).
NEEDS_POOL = {"list_mcp_tools_ok", "list_mcp_tools_disabled", "list_mcp_tools_unreachable", "execute_array_result",
              "execute_object_result", "execute_disabled"}

def rpc(method, params=None, id=1):
    m = {"jsonrpc": "2.0", "id": id, "method": method}
    if id is None:
        del m["id"]
    if params is not None:
        m["params"] = params
    return json.dumps(m, separators=(",", ":"))

def std(token="${DEFAULT}", host=H, extra=(), accept="application/json, text/event-stream", ctype="application/json", pv=PV):
    h = []
    if host is not None: h.append(["Host", host])
    if token is not None: h.append(["Authorization", f"Bearer {token}"])
    if accept is not None: h.append(["Accept", accept])
    if ctype is not None: h.append(["Content-Type", ctype])
    if pv is not None: h.append(["MCP-Protocol-Version", pv])
    h.extend([list(x) for x in extra])
    return h

def call(name, args, token="${DEFAULT}", id=9):
    p = {"name": name}
    if args is not None: p["arguments"] = args
    return rpc("tools/call", p, id)

INIT = {"protocolVersion": PV, "capabilities": {}, "clientInfo": {"name": "golden", "version": "0"}}
CASES = [
  ("initialize", "POST", "/mcp", std(), rpc("initialize", INIT)),
  ("initialize_no_version_header", "POST", "/mcp", std(pv=None), rpc("initialize", dict(INIT, protocolVersion="2024-11-05"))),
  ("initialize_future_version", "POST", "/mcp", std(pv=None), rpc("initialize", dict(INIT, protocolVersion="2099-01-01"))),
  ("initialize_header_mismatch", "POST", "/mcp", std(), rpc("initialize", dict(INIT, protocolVersion="2025-03-26"))),
  ("initialize_missing_params", "POST", "/mcp", std(), rpc("initialize")),
  ("initialized_notification", "POST", "/mcp", std(), rpc("notifications/initialized", None, None)),
  ("unknown_notification", "POST", "/mcp", std(), rpc("notifications/whatever", {"x": 1}, None)),
  ("client_response", "POST", "/mcp", std(), '{"jsonrpc":"2.0","id":5,"result":{}}'),
  ("client_error", "POST", "/mcp", std(), '{"jsonrpc":"2.0","id":5,"error":{"code":-1,"message":"x"}}'),
  ("ping", "POST", "/mcp", std(), rpc("ping", None, 3)),
  ("ping_string_id", "POST", "/mcp", std(), rpc("ping", None, "abc")),
  ("ping_with_params", "POST", "/mcp", std(), rpc("ping", {}, 3)),
  ("tools_list", "POST", "/mcp", std(), rpc("tools/list", None, 2)),
  ("tools_list_cursor", "POST", "/mcp", std(), rpc("tools/list", {"cursor": "x"}, 2)),
  ("list_mcps", "POST", "/mcp", std(), call("list_mcps", {})),
  ("list_mcps_no_arguments", "POST", "/mcp", std(), call("list_mcps", None)),
  ("list_mcps_scoped", "POST", "/mcp", std("${SCOPED}"), call("list_mcps", {})),
  ("list_mcp_tools_ok", "POST", "/mcp", std(), call("list_mcp_tools", {"mcp_id": "a"})),
  ("list_mcp_tools_disabled", "POST", "/mcp", std(), call("list_mcp_tools", {"mcp_id": "off"})),
  ("list_mcp_tools_unreachable", "POST", "/mcp", std(), call("list_mcp_tools", {"mcp_id": "b"})),
  ("list_mcp_tools_unknown", "POST", "/mcp", std(), call("list_mcp_tools", {"mcp_id": "zzz"})),
  ("list_mcp_tools_scoped_blocked", "POST", "/mcp", std("${SCOPED}"), call("list_mcp_tools", {"mcp_id": "b"})),
  ("list_mcp_tools_missing_arg", "POST", "/mcp", std(), call("list_mcp_tools", {})),
  ("list_mcp_tools_no_arguments", "POST", "/mcp", std(), call("list_mcp_tools", None)),
  ("list_mcp_tools_wrong_type", "POST", "/mcp", std(), call("list_mcp_tools", {"mcp_id": 5})),
  ("list_mcp_tools_extra_arg", "POST", "/mcp", std(), call("list_mcp_tools", {"mcp_id": "zzz", "x": 1})),
  ("execute_array_result", "POST", "/mcp", std(), call("execute_mcp_tool", {"mcp_id": "a", "tool_name": "echo", "arguments": {"text": "hi"}})),
  ("execute_object_result", "POST", "/mcp", std(), call("execute_mcp_tool", {"mcp_id": "a", "tool_name": "obj"})),
  ("execute_null_arguments", "POST", "/mcp", std(), call("execute_mcp_tool", {"mcp_id": "zzz", "tool_name": "x", "arguments": None})),
  ("execute_unknown", "POST", "/mcp", std(), call("execute_mcp_tool", {"mcp_id": "zzz", "tool_name": "x"})),
  ("execute_disabled", "POST", "/mcp", std(), call("execute_mcp_tool", {"mcp_id": "off", "tool_name": "x"})),
  ("execute_scoped_blocked", "POST", "/mcp", std("${SCOPED}"), call("execute_mcp_tool", {"mcp_id": "b", "tool_name": "x"})),
  ("execute_missing_tool_name", "POST", "/mcp", std(), call("execute_mcp_tool", {"mcp_id": "a"})),
  ("execute_arguments_not_object", "POST", "/mcp", std(), call("execute_mcp_tool", {"mcp_id": "a", "tool_name": "x", "arguments": [1]})),
  ("tools_call_unknown_tool", "POST", "/mcp", std(), call("nope", {})),
  ("tools_call_missing_name", "POST", "/mcp", std(), rpc("tools/call", {"arguments": {}}, 9)),
  ("tools_call_arguments_not_object", "POST", "/mcp", std(), call("list_mcps", [1])),
  ("unknown_method", "POST", "/mcp", std(), rpc("foo/bar", {"x": 1}, 7)),
  ("resources_list", "POST", "/mcp", std(), rpc("resources/list", None, 7)),
  ("resources_templates_list", "POST", "/mcp", std(), rpc("resources/templates/list", None, 7)),
  ("resources_read", "POST", "/mcp", std(), rpc("resources/read", {"uri": "x"}, 7)),
  ("prompts_list", "POST", "/mcp", std(), rpc("prompts/list", None, 7)),
  ("prompts_get", "POST", "/mcp", std(), rpc("prompts/get", {"name": "x"}, 7)),
  ("completion_complete", "POST", "/mcp", std(), rpc("completion/complete", {"ref": {"type": "ref/prompt", "name": "x"}, "argument": {"name": "a", "value": "b"}}, 7)),
  ("logging_set_level", "POST", "/mcp", std(), rpc("logging/setLevel", {"level": "info"}, 7)),
  ("malformed_body", "POST", "/mcp", std(), '{not json'),
  ("empty_body", "POST", "/mcp", std(), ''),
  ("not_jsonrpc", "POST", "/mcp", std(), '{"hello":1}'),
  ("missing_jsonrpc_field", "POST", "/mcp", std(), '{"id":1,"method":"ping"}'),
  ("wrong_jsonrpc_version", "POST", "/mcp", std(), '{"jsonrpc":"1.0","id":1,"method":"ping"}'),
  ("batch", "POST", "/mcp", std(), "[" + rpc("ping", None, 1) + "]"),
  ("no_accept", "POST", "/mcp", std(accept=None), rpc("ping")),
  ("accept_json_only", "POST", "/mcp", std(accept="application/json"), rpc("ping")),
  ("wrong_content_type", "POST", "/mcp", std(ctype="text/plain"), rpc("ping")),
  ("content_type_charset", "POST", "/mcp", std(ctype="application/json; charset=utf-8"), rpc("ping")),
  ("bad_protocol_header", "POST", "/mcp", std(pv="1999-01-01"), rpc("ping")),
  ("missing_bearer", "POST", "/mcp", std(token=None), rpc("ping")),
  ("wrong_bearer", "POST", "/mcp", std(token="wrong-token"), rpc("ping")),
  ("lowercase_bearer", "POST", "/mcp", [["Host", H], ["Authorization", "bearer ${DEFAULT}"], ["Accept", "application/json, text/event-stream"], ["Content-Type", "application/json"]], rpc("ping")),
  ("uppercase_bearer", "POST", "/mcp", [["Host", H], ["Authorization", "BEARER ${DEFAULT}"], ["Accept", "application/json, text/event-stream"], ["Content-Type", "application/json"]], rpc("ping")),
  ("basic_auth", "POST", "/mcp", [["Host", H], ["Authorization", "Basic abc"], ["Accept", "application/json, text/event-stream"], ["Content-Type", "application/json"]], rpc("ping")),
  ("origin", "POST", "/mcp", std(extra=[("Origin", "http://evil.example")]), rpc("ping")),
  ("origin_no_bearer", "POST", "/mcp", std(token=None, extra=[("Origin", "null")]), rpc("ping")),
  ("host_evil", "POST", "/mcp", std(host="evil.example"), rpc("ping")),
  ("host_evil_no_bearer", "POST", "/mcp", std(token=None, host="evil.example"), rpc("ping")),
  ("host_localhost_port", "POST", "/mcp", std(host="localhost:7341"), rpc("ping")),
  ("host_localhost", "POST", "/mcp", std(host="localhost"), rpc("ping")),
  ("host_other_port", "POST", "/mcp", std(host="127.0.0.1:9999"), rpc("ping")),
  ("host_uppercase", "POST", "/mcp", std(host="LOCALHOST:7341"), rpc("ping")),
  ("host_ipv6", "POST", "/mcp", std(host="[::1]:7341"), rpc("ping")),
  ("host_invalid", "POST", "/mcp", std(host="a b"), rpc("ping")),
  ("get_sse", "GET", "/mcp", std(accept="text/event-stream", ctype=None), None),
  ("get_sse_no_accept", "GET", "/mcp", std(accept=None, ctype=None), None),
  ("get_sse_evil_host", "GET", "/mcp", std(accept="text/event-stream", ctype=None, host="evil.example"), None),
  ("get_no_bearer", "GET", "/mcp", std(token=None, accept="text/event-stream", ctype=None), None),
  ("delete", "DELETE", "/mcp", std(ctype=None, extra=[("Mcp-Session-Id", "x")]), None),
  ("put", "PUT", "/mcp", std(), rpc("ping")),
  ("options", "OPTIONS", "/mcp", std(ctype=None), None),
  ("other_path", "POST", "/other", std(), rpc("ping")),
  ("other_path_no_bearer", "POST", "/other", std(token=None), rpc("ping")),
  ("subpath", "POST", "/mcp/x", std(), rpc("ping")),
  ("trailing_slash", "POST", "/mcp/", std(), rpc("ping")),
  ("query_string", "POST", "/mcp?x=1", std(), rpc("ping")),
  ("id_null", "POST", "/mcp", std(), '{"jsonrpc":"2.0","id":null,"method":"ping"}'),
  ("id_float", "POST", "/mcp", std(), '{"jsonrpc":"2.0","id":1.5,"method":"ping"}'),
  ("id_negative", "POST", "/mcp", std(), '{"jsonrpc":"2.0","id":-4,"method":"ping"}'),
  ("id_bool", "POST", "/mcp", std(), '{"jsonrpc":"2.0","id":true,"method":"ping"}'),
  ("ping_params_array", "POST", "/mcp", std(), '{"jsonrpc":"2.0","id":1,"method":"ping","params":[1]}'),
  ("method_number", "POST", "/mcp", std(), '{"jsonrpc":"2.0","id":1,"method":5}'),
  ("notification_with_id", "POST", "/mcp", std(), '{"jsonrpc":"2.0","id":1,"method":"notifications/initialized"}'),
  ("tools_call_task", "POST", "/mcp", std(), '{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"list_mcps","arguments":{},"task":{}}}'),
  ("tools_call_name_number", "POST", "/mcp", std(), '{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":5}}'),
  ("tools_list_cursor_number", "POST", "/mcp", std(), '{"jsonrpc":"2.0","id":1,"method":"tools/list","params":{"cursor":5}}'),
  ("tools_list_params_null", "POST", "/mcp", std(), '{"jsonrpc":"2.0","id":1,"method":"tools/list","params":null}'),
  ("tasks_list", "POST", "/mcp", std(), '{"jsonrpc":"2.0","id":1,"method":"tasks/list"}'),
  ("resources_subscribe", "POST", "/mcp", std(), '{"jsonrpc":"2.0","id":1,"method":"resources/subscribe","params":{"uri":"x"}}'),
  ("resources_list_bad_cursor", "POST", "/mcp", std(), '{"jsonrpc":"2.0","id":1,"method":"resources/list","params":{"cursor":1}}'),
  ("completion_bad", "POST", "/mcp", std(), '{"jsonrpc":"2.0","id":1,"method":"completion/complete","params":{}}'),
  ("initialize_bad_client_info", "POST", "/mcp", std(pv=None), '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"x"}}}'),
  ("initialize_no_capabilities", "POST", "/mcp", std(pv=None), '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","clientInfo":{"name":"x","version":"1"}}}'),
  ("initialize_version_number", "POST", "/mcp", std(pv=None), '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":5,"capabilities":{},"clientInfo":{"name":"x","version":"1"}}}'),
  ("execute_tool_name_number", "POST", "/mcp", std(), call("execute_mcp_tool", {"mcp_id": "a", "tool_name": 5})),
  ("list_mcp_tools_null", "POST", "/mcp", std(), call("list_mcp_tools", {"mcp_id": None})),
  ("list_mcp_tools_bool", "POST", "/mcp", std(), call("list_mcp_tools", {"mcp_id": True})),
  ("list_mcp_tools_object", "POST", "/mcp", std(), call("list_mcp_tools", {"mcp_id": {}})),
  ("list_mcp_tools_float", "POST", "/mcp", std(), call("list_mcp_tools", {"mcp_id": 1.5})),
  ("list_mcp_tools_string_escape", "POST", "/mcp", std(), call("list_mcp_tools", {"mcp_id": 5, "z": "\u00e9\n/"})),
  ("trailing_garbage", "POST", "/mcp", std(), rpc("ping") + " x"),
  ("get_other", "GET", "/other", std(accept="text/event-stream", ctype=None), None),
  ("head", "HEAD", "/mcp", std(ctype=None), None),
  ("no_host", "POST", "/mcp", std(host=None), rpc("ping")),
  ("mcpx_path", "POST", "/mcpx", std(), rpc("ping")),
  ("notif_bad_pv", "POST", "/mcp", std(pv="x"), rpc("notifications/initialized", None, None)),
  ("bad_json_bad_pv", "POST", "/mcp", std(pv="x"), "{x"),
  ("bearer_extra_space", "POST", "/mcp", [["Host", H], ["Authorization", "Bearer  ${DEFAULT}"], ["Accept", "application/json, text/event-stream"], ["Content-Type", "application/json"]], rpc("ping")),
  ("accept_wildcard", "POST", "/mcp", std(accept="*/*"), rpc("ping")),
  ("content_type_upper", "POST", "/mcp", std(ctype="Application/JSON"), rpc("ping")),
]

def send(method, path, headers, body):
    subs = lambda s: s.replace("${DEFAULT}", DEF).replace("${SCOPED}", SCO)
    lines = [f"{method} {path} HTTP/1.1"] + [f"{k}: {subs(v)}" for k, v in headers]
    data = (body or "").encode()
    if body is not None:
        lines.append(f"Content-Length: {len(data)}")
    lines.append("Connection: close")
    raw = ("\r\n".join(lines) + "\r\n\r\n").encode() + data
    s = socket.create_connection(("127.0.0.1", PORT))
    s.settimeout(1.5 if method == "GET" else 20)
    s.sendall(raw)
    out = b""
    try:
        while True:
            chunk = s.recv(65536)
            if not chunk: break
            out += chunk
    except socket.timeout:
        pass
    s.close()
    head, _, rest = out.partition(b"\r\n\r\n")
    hl = head.decode().split("\r\n")
    status = int(hl[0].split(" ")[1])
    hdrs = [[k.lower(), v] for k, v in (l.split(": ", 1) for l in hl[1:])]
    return status, hdrs, rest.decode(errors="replace")

results = []
for name, method, path, headers, body in CASES:
    st, hd, bd = send(method, path, headers, body)
    bd = bd.replace(DEF, "${DEFAULT}").replace(SCO, "${SCOPED}")
    hd = [[k, "<volatile>" if k == "date" else v] for k, v in hd]
    results.append({"name": name, "request": {"method": method, "path": path, "headers": headers, "body": body},
                    "response": {"status": st, "headers": hd, "body": bd}, "needs_pool": name in NEEDS_POOL})
    print(name, st, bd[:160].replace("\n", "\\n"))
json.dump(results, open(OUT, "w"), indent=1, ensure_ascii=False)
