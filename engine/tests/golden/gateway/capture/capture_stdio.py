"""Records `sumeru mcp-stdio` sessions as golden cases (see ../README.md).
Usage: capture_stdio.py <sumeru> <out stdio.json>"""
import json, os, select, subprocess, sys, time
BIN, OUT = sys.argv[1], sys.argv[2]
env = dict(os.environ, SUMERU_CONFIG_DIR="/tmp/sg1", SUMERU_SECRETS="memory")
INIT = '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"golden","version":"0"}}}'
def c(i, name, args): return json.dumps({"jsonrpc": "2.0", "id": i, "method": "tools/call", "params": {"name": name, "arguments": args}}, separators=(",", ":"))
SESSIONS = [
 ("scoped_session", ["--key", "Scoped"], [
   '{"jsonrpc":"2.0","id":0,"method":"ping"}', INIT, '{"jsonrpc":"2.0","method":"notifications/initialized"}',
   '{"jsonrpc":"2.0","id":2,"method":"tools/list"}', c(3, "list_mcps", {}), c(4, "list_mcp_tools", {"mcp_id": "b"}),
   c(5, "execute_mcp_tool", {"mcp_id": "b", "tool_name": "x"}), c(6, "list_mcp_tools", {"mcp_id": "off"}),
   c(7, "list_mcp_tools", {}), '{"jsonrpc":"2.0","id":8,"method":"foo/bar"}', '{"jsonrpc":"2.0","id":9,"method":"ping"}',
   '', '   ', '{not json', '{"jsonrpc":"2.0","id":10,"method":"ping"}', '{"hello":1}', '{"jsonrpc":"2.0","id":11,"method":"ping"}',
   INIT.replace('"id":1', '"id":12')]),
 ("default_session", [], [INIT, c(2, "list_mcps", {}), c(3, "list_mcp_tools", {"mcp_id": "zzz"})]),
 ("request_before_initialize", [], ['{"jsonrpc":"2.0","id":2,"method":"tools/list"}', INIT]),
 ("notification_before_initialize", [], ['{"jsonrpc":"2.0","method":"notifications/initialized"}', INIT]),
 ("malformed_before_initialize", [], ['{not json', INIT]),
 ("initialize_missing_params", [], ['{"jsonrpc":"2.0","id":1,"method":"initialize"}', INIT]),
 ("unknown_key", ["--key", "nope"], [INIT]),
]
results = []
for name, args, lines in SESSIONS:
    p = subprocess.Popen([BIN, "mcp-stdio", *args], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
    steps = []
    for line in lines:
        recv = []
        try:
            p.stdin.write((line + "\n").encode()); p.stdin.flush()
        except BrokenPipeError:
            steps.append({"send": line, "recv": None}); continue
        end = time.time() + 1.0
        buf = b""
        while time.time() < end:
            r, _, _ = select.select([p.stdout], [], [], max(0, end - time.time()))
            if not r: break
            ch = os.read(p.stdout.fileno(), 65536)
            if not ch: break
            buf += ch
            if buf.endswith(b"\n"): end = min(end, time.time() + 0.2)
        steps.append({"send": line, "recv": buf.decode().splitlines()})
    try: p.stdin.close()
    except BrokenPipeError: pass
    code = p.wait(timeout=10)
    err = p.stderr.read().decode()
    results.append({"name": name, "args": args, "steps": steps, "exit": code, "stderr": err.strip()})
    print(name, code, repr(err[:300]))
    for s in steps: print("  >", s["send"][:70], "\n  <", s["recv"])
json.dump(results, open(OUT, "w"), indent=1, ensure_ascii=False)
