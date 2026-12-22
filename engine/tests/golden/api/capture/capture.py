"""Records `sumeru engine` request/reply lines and `sumeru servers|keys` CLI runs as golden cases
(see ../README.md). Usage: capture.py <sumeru> <out dir>. Secrets stay in memory; config dirs are
fresh temp dirs."""
import json, os, re, select, subprocess, sys, tempfile, time

BIN, OUT = sys.argv[1], sys.argv[2]
UUID = re.compile(r"[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}")
TOKEN = re.compile(r"\b[0-9a-f]{64}\b")
seen = {}  # uuid -> placeholder, in order of first appearance


def norm(text):
    """Volatile values become ${uuidN} / ${token}; the replay binds them."""
    text = UUID.sub(lambda m: seen.setdefault(m.group(0), "${uuid%d}" % (len(seen) + 1)), text)
    return TOKEN.sub("${token}", text)


def fill(text):
    for value, name in seen.items():
        text = text.replace(name, value)
    return text


def env_for(cfg):
    return dict(os.environ, SUMERU_CONFIG_DIR=cfg, SUMERU_SECRETS="memory")


ENGINE = [  # sent one at a time; ${uuidN} refers to an id an earlier reply returned
    '{"id":1,"method":"list_servers"}',
    '{"id":2,"method":"list_keys"}',
    '{"id":3,"method":"get_status","params":null}',
    '{"id":4,"method":"upsert_server","params":{"name":"Granola","enabled":true,"transport":{"kind":"http","url":"https://mcp.granola.ai/mcp","header_keys":["X-Team"]},"secrets":{"headers":{"X-Team":"t1"}}}}',
    '{"id":5,"method":"upsert_server","params":{"id":"files","name":"Files","enabled":true,"transport":{"kind":"stdio","command":"/bin/echo","args":["hi"],"env_keys":["K"]},"secrets":{"env":{"K":"v"}}}}',
    '{"id":6,"method":"upsert_server","params":{"name":" granola ","enabled":true,"transport":{"kind":"http","url":"https://x.example/mcp"},"secrets":{}}}',
    '{"id":7,"method":"upsert_server","params":{"enabled":true,"transport":{"kind":"http","url":"https://x.example/mcp"},"secrets":{}}}',
    '{"id":8,"method":"upsert_server","params":{"name":"Plain","enabled":true,"transport":{"kind":"http","url":"http://example.com/mcp"},"secrets":{}}}',
    '{"id":9,"method":"upsert_server","params":{"name":"Shell","enabled":true,"transport":{"kind":"stdio","command":"npx foo"},"secrets":{}}}',
    '{"id":10,"method":"upsert_server","params":{"id":"","name":"","enabled":true,"transport":{"kind":"stdio","command":"/bin/x"},"secrets":{}}}',
    '{"id":11,"method":"list_servers","params":{}}',
    '{"id":12,"method":"set_server_enabled","params":{"id":"files","enabled":false}}',
    '{"id":13,"method":"set_server_enabled","params":{"id":"nope","enabled":false}}',
    '{"id":14,"method":"test_server","params":{"id":"files"}}',
    '{"id":15,"method":"test_server","params":{"id":"nope"}}',
    '{"id":16,"method":"upsert_key","params":{"name":" Work ","mode":"include","mcpIds":["files"]}}',
    '{"id":17,"method":"upsert_key","params":{"name":"work","mode":"exclude","mcpIds":[]}}',
    '{"id":18,"method":"upsert_key","params":{"name":"","mode":"exclude","mcpIds":[]}}',
    '{"id":19,"method":"set_key_access","params":{"keyId":"${uuid2}","mcpId":"${uuid1}","allow":true}}',
    '{"id":20,"method":"set_key_access","params":{"keyId":"${uuid2}","mcpId":"nope","allow":true}}',
    '{"id":21,"method":"set_key_access","params":{"keyId":"nope","mcpId":"files","allow":true}}',
    '{"id":22,"method":"set_key_access","params":{"keyId":"default","mcpId":"files","allow":false}}',
    '{"id":23,"method":"list_keys"}',
    '{"id":24,"method":"rotate_key","params":{"id":"${uuid2}"}}',
    '{"id":25,"method":"remove_key","params":{"id":"default"}}',
    '{"id":26,"method":"remove_server","params":{"id":"files"}}',
    '{"id":27,"method":"remove_server","params":{"id":"files"}}',
    '{"id":28,"method":"list_keys"}',
    '{"id":29,"method":"remove_key","params":{"id":"${uuid2}"}}',
    '{"id":30,"method":"remove_server","params":{"id":"${uuid1}"}}',
    '{"id":31,"method":"list_servers"}',
    '{"id":32,"method":"test_draft","params":{"name":"","transport":{"kind":"stdio","command":"/bin/x"},"secrets":{}}}',
    '{"id":33,"method":"open_url","params":{"url":"ftp://example.com/x"}}',
    '{"id":34,"method":"stop_funnel"}',
    '{"id":35,"method":"nope"}',
    '{"id":"x","method":"bad\\"name"}',
    '{"id":36,"method":"remove_server","params":{}}',
    '{"id":37,"method":"remove_server"}',
    '{"id":38,"method":"remove_server","params":"files"}',
    '{"id":39,"method":"remove_server","params":[1]}',
    '{"id":40,"method":"probe_mcp_auth","params":{}}',
    '{"id":41,"method":"start_mcp_oauth","params":{"url":"https://x.example/mcp"}}',
    '{"id":42,"method":"upsert_key","params":{"name":"k","mode":"include"}}',
    '{"id":43,"method":"set_key_access","params":{"keyId":"default","mcpId":"x"}}',
    '{"id":null,"method":"list_servers"}',
    '{"id":{"b":1,"a":[2]},"method":"list_servers"}',
    '{"id":18446744073709551615,"method":"list_servers"}',
    '{"id":-3,"method":"list_servers"}',
    '{"id":44,"method":"list_servers","extra":true}',
    'not json',
    '[1]',
    '{"method":"list_keys"}',
    '{"id":45}',
    '{"id":46,"method":7}',
]

# serde's text for these errors (JSON syntax, positions, structs read from arrays) isn't
# reproduced: the replay compares the id and the error's prefix ("invalid request: " …) only.
LENIENT = {'{"id":39,"method":"remove_server","params":[1]}', 'not json', '[1]', '{"method":"list_keys"}', '{"id":45}',
           '{"id":46,"method":7}'}

CLI = [  # (args, stdin)
    (["servers", "list"], None),
    (["servers", "list", "--json"], None),
    (["keys", "list"], None),
    (["servers", "add", "--name", "Granola", "--url", "https://mcp.granola.ai/mcp", "--header", "X-Team=t1"], None),
    (["servers", "add", "--name=Files", "--command", "/bin/echo", "--arg", "--root", "--env", "K=-", "--json"], "  v1\n"),
    (["servers", "add", "--name", "granola", "--url", "https://x.example/mcp"], None),
    (["servers", "add", "--name", "granola", "--url", "https://x.example/mcp", "--json"], None),
    (["servers", "add", "--name", "A", "--url", "u", "--header", "K="], None),
    (["servers", "add", "--name", "A", "--url", "https://a.example", "--env", "K=1"], None),
    (["servers", "add", "--name", "A"], None),
    (["servers", "add", "--name"], None),
    (["servers", "add", "--name", "--json"], None),
    (["servers", "add", "--name", "B", "--url", "https://b.example/mcp", "--bearer-stdin"], ""),
    (["servers", "add", "--name", "B", "--url", "https://b.example/mcp", "--header", "X=-", "--bearer-stdin"], "s"),
    (["servers", "list"], None),
    (["servers", "list", "--json"], None),
    (["keys", "add", "doppl"], None),
    (["keys", "add", "doppl", "--json"], None),
    (["keys", "list"], None),
    (["keys", "list", "DOPPL", "--json"], None),
    (["keys", "grant", "DOPPL", "granola"], None),
    (["--json", "keys", "grant", "doppl", "files"], None),
    (["keys", "list"], None),
    (["keys", "revoke", "doppl", "Granola", "--json"], None),
    (["keys", "token", "doppl"], None),
    (["keys", "token", "doppl", "--json"], None),
    (["keys", "token", "nobody"], None),
    (["keys", "token", "nobody", "--json"], None),
    (["keys", "grant", "doppl", "nothing"], None),
    (["servers", "disable", "Granola"], None),
    (["servers", "enable", "granola", "--json"], None),
    (["servers", "list"], None),
    (["servers", "login", "files"], None),
    (["servers", "login", "nothing", "--json"], None),
    (["servers", "remove", "granola"], None),
    (["servers", "remove", "files", "--json"], None),
    (["keys", "list", "doppl"], None),
    (["keys", "frob"], None),
    (["keys", "frob", "--json"], None),
    (["keys", "list", "--nope"], None),
    (["keys", "list", "--json=1"], None),
    (["servers", "--help"], None),
    (["keys", "--help", "--json"], None),
]


def engine_session(cfg):
    p = subprocess.Popen([BIN, "engine"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, env=env_for(cfg))
    for _ in range(100):  # the engine owns the store once its socket is up
        if os.path.exists(os.path.join(cfg, "engine.sock")):
            break
        time.sleep(0.05)
    steps = []
    for line in ENGINE:
        p.stdin.write((fill(line) + "\n").encode()); p.stdin.flush()
        r, _, _ = select.select([p.stdout], [], [], 10)
        reply = p.stdout.readline().decode().rstrip("\n") if r else None
        steps.append({"send": line, "recv": norm(reply) if reply is not None else None, "lenient": line in LENIENT})
        print(">", line[:90], "\n<", steps[-1]["recv"][:160] if reply else reply)
    return p, steps


def cli_session(cfg):
    runs = []
    for args, stdin in CLI:
        r = subprocess.run([BIN, *[fill(a) for a in args]], input=(stdin or "").encode(), capture_output=True, env=env_for(cfg), timeout=30)
        runs.append({"args": args, "stdin": stdin, "exit": r.returncode, "stdout": norm(r.stdout.decode()), "stderr": norm(r.stderr.decode())})
        print("$", " ".join(args), r.returncode, "\n ", runs[-1]["stdout"][:200].replace("\n", "\n  "), runs[-1]["stderr"][:200])
    return runs


with tempfile.TemporaryDirectory() as engine_dir, tempfile.TemporaryDirectory() as direct_dir:
    p, steps = engine_session(engine_dir)
    json.dump(steps, open(os.path.join(OUT, "engine.json"), "w"), indent=1, ensure_ascii=False)
    seen.clear()
    via_socket = cli_session(engine_dir)
    p.stdin.close(); p.wait(timeout=10)
    seen.clear()
    direct = cli_session(direct_dir)
    json.dump({"socket": via_socket, "direct": direct}, open(os.path.join(OUT, "cli.json"), "w"), indent=1, ensure_ascii=False)
