#!/usr/bin/python3
"""Tiny stdio MCP upstream for golden capture: tools echo (array structuredContent) and obj."""
import json, sys
TOOLS = [
  {"name": "echo", "description": "Echo", "inputSchema": {"type": "object", "properties": {"text": {"type": "string"}}}},
  {"name": "obj", "description": "Object result", "inputSchema": {"type": "object"}},
]
for line in sys.stdin:
    msg = json.loads(line)
    if "id" not in msg:
        continue
    m, i = msg.get("method"), msg["id"]
    if m == "initialize":
        r = {"protocolVersion": msg["params"]["protocolVersion"], "capabilities": {"tools": {}}, "serverInfo": {"name": "up", "version": "1"}}
    elif m == "tools/list":
        r = {"tools": TOOLS}
    elif m == "tools/call":
        p = msg["params"]
        if p["name"] == "echo":
            r = {"content": [{"type": "text", "text": json.dumps(p.get("arguments"))}], "structuredContent": [1, 2]}
        else:
            r = {"content": [{"type": "text", "text": "ok"}], "structuredContent": {"ok": True}, "isError": False}
    else:
        print(json.dumps({"jsonrpc": "2.0", "id": i, "error": {"code": -32601, "message": m}}), flush=True)
        continue
    print(json.dumps({"jsonrpc": "2.0", "id": i, "result": r}), flush=True)
