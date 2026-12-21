#!/usr/bin/env python3
"""Stand-in for `sumeru engine` in the Linux host tests: answers JSON lines on stdin/stdout.

Inputs: argv[1] must be "engine"; one {"id","method","params"} request per stdin line.
Outputs: one {"id","result"} or {"id","error"} line per request. "slow" is answered after the
next request (out of order), "fail" errors, "echo" returns its params, "crash" exits at once,
and a few app methods return sample data so the Svelte UI renders. Exits 0 when stdin closes.
"""
import json
import sys

SAMPLE = {
    "get_status": {"running": True, "endpoint": "http://127.0.0.1:7341/mcp"},
    "list_servers": [
        {"id": "gh", "name": "GitHub", "enabled": True,
         "transport": {"kind": "http", "url": "https://api.githubcopilot.com/mcp/", "header_keys": [], "has_bearer": True}},
        {"id": "fs", "name": "Filesystem", "enabled": True,
         "transport": {"kind": "stdio", "command": "/usr/bin/mcp-filesystem", "args": ["/home"], "env_keys": []}},
    ],
    "list_keys": [{"id": "default", "name": "Default", "mode": "exclude", "mcp_ids": [], "token": "sk-sumeru-fake"}],
    "mcp_stdio_command": "/usr/lib/sumeru/sumeru",
}


def reply(out, rid, result=None, error=None):
    """Inputs: request id, result or error. Outputs: one reply line on stdout."""
    line = {"id": rid, "error": error} if error is not None else {"id": rid, "result": result}
    out.write(json.dumps(line, separators=(",", ":")) + "\n")
    out.flush()


def main():
    """Inputs: stdin requests. Outputs: replies; exit code 0 at EOF, 3 on "crash"."""
    if sys.argv[1:2] != ["engine"]:
        sys.exit(2)
    held = []
    for line in sys.stdin:
        req = json.loads(line)
        rid, method, params = req["id"], req["method"], req.get("params")
        if method == "crash":
            sys.exit(3)
        if method == "slow":
            held.append(rid)
            continue
        if method == "fail":
            reply(sys.stdout, rid, error="boom")
        else:
            reply(sys.stdout, rid, params if method == "echo" else SAMPLE.get(method))
        for slow in held:
            reply(sys.stdout, slow, "late")
        held.clear()
    for slow in held:
        reply(sys.stdout, slow, "late")


main()
