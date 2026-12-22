# Endpoint

- **URL:** `http://127.0.0.1:7341/mcp`
- **Auth:** `Authorization: Bearer <token>` — one token per API key (**Configure → Keys**); each key reaches only its MCPs ([Scoped API keys](./cookbook/scoped-keys.md))
- Browser `Origin` requests are rejected
- Transport: stateless Streamable HTTP with JSON POSTs; GET `/mcp` returns a keep-alive SSE stream

## Example client config

**Configure → Connect an agent** generates this for Claude Code, Codex, Cursor, VS Code, Gemini CLI, and Windsurf (one-click for Cursor and VS Code). See [Connect your agent](./cookbook/connect-agent.md).

```json
{
  "mcpServers": {
    "sumeru": {
      "url": "http://127.0.0.1:7341/mcp",
      "headers": {
        "Authorization": "Bearer <token>"
      }
    }
  }
}
```

## Gateway tools

Sumeru exposes four MCP tools, plus `manage_sumeru` for keys you allow:

| Tool | Inputs | Outputs |
| --- | --- | --- |
| `list_mcps` | none | configured MCP ids, names, transports, enabled flags |
| `list_mcp_tools` | `mcp_id` | upstream tool names, descriptions, schemas |
| `execute_mcp_tool` | `mcp_id`, `tool_name`, `arguments?` | upstream `CallToolResult` |
| `sign_in_mcp` | `mcp_id`, `callback_url?` | a sign-in link, then `signed_in` once the user is done ([OAuth](./oauth.md#sign-in-from-your-agent)) |
| `manage_sumeru` | `action`, `params?` | adds, changes and removes MCPs and keys; only listed for keys you allow ([Let agents manage Sumeru](./cookbook/scoped-keys.md#let-agents-manage-sumeru)) |

The first four are scoped by the request's API key: MCPs outside it are not listed and return `unknown mcp_id`.

## Lifecycle

- Upstream clients connect lazily on first `list_mcp_tools` / `execute_mcp_tool`; an upstream that doesn't finish `initialize` within 30s fails with `<name> did not finish connecting within 30s`
- Connections are reused until Sumeru quits, the MCP is edited/deleted, or the transport closes
- Tool execution is never auto-retried after an ambiguous failure
- A tool call may run for up to 60 minutes; an HTTP MCP that sends nothing for 60 seconds fails sooner
- HTTPS MCPs and OAuth go through the proxy in `HTTPS_PROXY` or `ALL_PROXY` (`http://[user:password@]host:port`), except hosts in `NO_PROXY`. Sumeru reads its own environment, so an app opened from the Dock or a launcher doesn't see variables set in your shell profile

## Storage and security

- Config: app config dir `/sumeru/servers.json`
- Secrets: one OS keychain item, `sumeru` / `vault`, a JSON map (Default key token: `endpoint-token`; other keys: `key:<id>`)
- A failed keychain read (denied prompt, lock timeout) fails the action; it is never treated as a missing secret, so saving an MCP can't delete its stored token
- An unanswered keychain prompt doesn't stop MCPs whose secrets are already loaded; a renewed sign-in is used at once and saved when you answer. Meanwhile the app, `get_status` (`notice`) and connection timeouts say Sumeru is waiting for the keychain
- Funnel binds only to `127.0.0.1`
- Stdio commands are argv-based (no shell strings)
- Upstream tool metadata/output is untrusted data
