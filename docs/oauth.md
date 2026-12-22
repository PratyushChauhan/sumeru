# OAuth

For HTTP MCPs that advertise OAuth (RFC 9728 / 8414), Sumeru shows **Sign in** and opens the provider login page in your browser. Tokens are stored in the keychain.

When an access token expires, the upstream answers 401 and Sumeru trades the saved refresh token for a new one, then reconnects once — no browser. If another Sumeru process (e.g. `mcp-stdio`) renewed it first, Sumeru picks up that one. If the provider rejects the refresh (revoked or expired), the call fails with `<name> session expired; sign in again`; click **Sign in** again, or ask your agent to. If the provider just can't be reached, your sign-in is kept and the next call tries again.

## Sign in from your agent

You don't have to open Sumeru. When an MCP needs you to sign in, your agent can call `sign_in_mcp` and show you a link. Open it, sign in, and the agent carries on.

- **On the same computer:** the page says **Signed in** when you're done.
- **On another device** (phone, SSH, remote session): set a [sign-in address](#sign-in-address-tailscale) and it works the same way. Without one, the browser ends on a `127.0.0.1` page that won't load after you sign in. Copy that page's full address and paste it to the agent. The code in it works once and only for the Sumeru that made the link.

A link lasts 5 minutes. An agent can only sign in to MCPs its API key reaches, and only while the saved sign-in doesn't work; use the app to switch accounts. A sign-in started in the app replaces one started by an agent. With `mcp-stdio`, Sumeru must be running (or use `sumeru servers login NAME --no-browser`).

### Sign-in address (Tailscale)

By default a sign-in can only finish on the computer running Sumeru. A sign-in address lets it finish on your other devices too. With [Tailscale](https://tailscale.com) (MagicDNS and HTTPS certificates on):

1. On the computer running Sumeru, run `tailscale serve --bg --https=7342 http://127.0.0.1:7342`. Only your tailnet can open it; don't use `tailscale funnel`.
2. Enter the address it prints (`https://<computer>.<tailnet>.ts.net:7342`) under **General → Sign in from other devices** (macOS) or **Configure → Endpoint** (Linux), or run `sumeru servers callback <address>`. `sumeru servers callback off` turns it off.

Any other https address that forwards to `127.0.0.1:7342` works too. Nothing listens there except during a sign-in.

- It's used for links from an agent and `sumeru servers login --no-browser`. Sign-ins you start in the app still finish on the same computer.
- Providers see the address. The first sign-in to each MCP registers Sumeru with the provider again.
- If a provider refuses the address, or you use your own OAuth app (No DCR), paste the page's address to the agent as above. For `sumeru servers login`, open that address on the computer running Sumeru instead, e.g. `curl '<address>'`, while the command waits.

## Paths

### DCR (Dynamic Client Registration)

When the authorization server supports DCR, **Sign in** registers a client automatically. No Client ID is required.

### No DCR

1. Create an OAuth / developer app with the provider
2. Register redirect URI exactly: `http://127.0.0.1:7342/oauth/callback`
3. Paste Client ID (and secret if required) under **Advanced**
4. Click **Sign in** again

The editor can open a ChatGPT guide with the sanitized MCP URL and required redirect URI filled in.

## Manual credentials

Bearer tokens and custom headers stay under **Advanced** when you are not using browser OAuth.

## URL rules

- Plain HTTP is allowed only for loopback hosts
- Remote URLs must use HTTPS
