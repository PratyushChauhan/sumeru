# API and CLI golden files

Recorded from the Rust engine (`src-tauri/src/api.rs`, `cli.rs`) and replayed against the C++
port: `engine.json` by `engine/tests/api_test.cpp`, `cli.json` by `engine/tests/cli_test.cpp`.

- `engine.json`: `sumeru engine` request lines (`send`) and the reply line to each (`recv`), sent
  one at a time on stdin, covering every command that needs no network (success and error cases),
  serde's `invalid params` messages, request ids of every JSON type and malformed lines.
- `cli.json`: `sumeru servers|keys` runs (`args`, `stdin`, `exit`, `stdout`, `stderr`), text and
  `--json`. `socket` ran against that engine (requests over `engine.sock`); `direct` ran in a fresh
  config dir with no engine (the CLI takes the store lock and edits the store itself).

## Re-recording

The Rust engine was removed after commit `949738f`; check it out to re-record, e.g.
`git worktree add ../sumeru-rust 949738f` and run these steps there.

1. `cd src-tauri && cargo build --no-default-features`. The engine tries to start the gateway on
   127.0.0.1:7341; if another Sumeru holds it, that start just fails and is logged (no change
   needed: `get_status` reports `running: false` either way, which is what is recorded).
2. `python3 -I engine/tests/golden/api/capture/capture.py <target>/debug/sumeru engine/tests/golden/api`.
   It uses fresh temp config dirs and `SUMERU_SECRETS=memory`: never the real keychain or config.
   Keep `TMPDIR` short: `engine.sock` must fit in a Unix socket path (~100 bytes).

## Placeholders and what the replay ignores

- Fresh UUIDs become `${uuid1}`, `${uuid2}`… in order of first appearance, and 64-hex key tokens
  `${token}`. The replay binds each `${uuidN}` to the C++ value the first time it matches and fills
  it into later requests and arguments.
- Steps marked `lenient` carry serde text the port doesn't reproduce (JSON syntax errors with
  positions, a struct read from an array): only the reply's `id` and the error's prefix
  (`invalid request: `, `invalid params: `) are compared.
- Memory secrets live per process, so in `direct` runs each command starts with an empty store (as
  with the Rust CLI): `keys token` prints a fresh token each time.
