# Gateway golden files

Exchanges recorded from the Rust gateway (`src-tauri/src/gateway.rs`, rmcp 2.2.0) that
`engine/tests/gateway_test.cpp` replays against the C++ gateway.

- `http.json`: raw HTTP requests to `/mcp` with the recorded status, headers and body.
- `stdio.json`: `sumeru mcp-stdio` sessions: each line sent, the lines received, and the exit code.
- `servers.json`: the config both were recorded with: MCPs `a` (stdio), `b` (http, unreachable),
  `off` (disabled), the Default key, and a `scoped` key that may only reach `a`.

## Re-recording

The Rust engine was removed after commit `949738f`; check it out to re-record, e.g.
`git worktree add ../sumeru-rust 949738f` and run these steps there.

1. `cd src-tauri && cargo build --no-default-features`. If another Sumeru owns 127.0.0.1:7341,
   change `BIND_ADDR` in `config.rs` to another port for the build (and revert it). Requests send
   `Host: 127.0.0.1:7341` either way.
2. Copy `servers.json` to a short temp dir and point MCP `a` at `capture/upstream.py`.
3. Run `SUMERU_CONFIG_DIR=<dir> SUMERU_SECRETS=memory target/debug/sumeru engine`. Send
   `{"id":1,"method":"list_keys"}` on stdin to read the Default and `scoped` tokens.
4. Run `python3 -I capture/capture_http.py <port> <default token> <scoped token> http.json`.
5. With the same environment, run `python3 -I capture/capture_stdio.py <sumeru> stdio.json`.
6. Stop the engine and restore `/bin/true` as `a`'s command in `servers.json`.

Tokens are stored as `${DEFAULT}` and `${SCOPED}`. The test substitutes its own tokens.

## What the replay ignores

- The `Date` header value (stored as `<volatile>`). The header itself must be present.
- `tools/list`: the test adds `sign_in_mcp`, which the Rust gateway never had.
- `serverInfo.version`: the test substitutes the C++ `kVersion` for the recorded `0.4.6`.
- The case of the hex chunk size in the SSE stream (`D` from hyper, `d` from Beast).
- Cases marked `needs_pool` get their answers from upstream MCPs: the test points `a` at
  `capture/upstream.py` as the capture did. `list_mcp_tools_unreachable` carries reqwest/rmcp error
  text that the C++ pool doesn't reproduce word for word, so only its prefix is checked.
- In `stdio.json`, `stderr` (Rust prints `Debug` dumps of the rejected message) and the
  `unknown_key` session (`--key` is resolved in `main.cpp` before `serve_stdio`). Only the exit
  code is compared.
