//! Persisted MCP definitions and OS-keychain secrets (one `vault` item, see `read_vault`).

use std::{
    collections::{BTreeMap, HashSet},
    fs::{self, File},
    io::Write,
    path::{Path, PathBuf},
};

use rand::Rng;
use serde::{Deserialize, Serialize};
use url::Url;

const SERVICE: &str = "sumeru";
const TOKEN_USER: &str = "endpoint-token";
/// Keychain user of the one item holding every secret as a JSON map (user id -> value).
const VAULT_USER: &str = "vault";
/// Id of the built-in key that reaches every MCP; its token is the legacy `endpoint-token`.
pub const DEFAULT_KEY_ID: &str = "default";
pub const ENDPOINT_URL: &str = "http://127.0.0.1:7341/mcp";
pub const BIND_ADDR: &str = "127.0.0.1:7341";

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(tag = "kind", rename_all = "snake_case")]
pub enum McpTransport {
    Stdio {
        command: String,
        #[serde(default)]
        args: Vec<String>,
        /// Environment variable names; values live in the keychain.
        #[serde(default)]
        env_keys: Vec<String>,
    },
    Http {
        url: String,
        /// Header names; values live in the keychain.
        #[serde(default)]
        header_keys: Vec<String>,
        /// Optional bearer token stored in the keychain when true.
        #[serde(default)]
        has_bearer: bool,
    },
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct McpServer {
    pub id: String,
    pub name: String,
    #[serde(default = "default_true")]
    pub enabled: bool,
    pub transport: McpTransport,
}

fn default_true() -> bool {
    true
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct AppConfig {
    #[serde(default)]
    pub servers: Vec<McpServer>,
    #[serde(default)]
    pub keys: Vec<ApiKey>,
}

impl AppConfig {
    /// Inputs: key id or name (case-insensitive). Outputs: matching API key, if any.
    pub fn find_key(&self, id_or_name: &str) -> Option<&ApiKey> {
        let q = id_or_name.trim().to_lowercase();
        self.keys
            .iter()
            .find(|k| k.id == id_or_name || k.name.trim().to_lowercase() == q)
    }
}

/// How an API key's `mcp_ids` list is read.
#[derive(Debug, Clone, Copy, Serialize, Deserialize, Default, PartialEq, Eq)]
#[serde(rename_all = "snake_case")]
pub enum KeyMode {
    /// Every MCP except those listed (new MCPs are reachable).
    #[default]
    Exclude,
    /// Only the MCPs listed (new MCPs are not reachable).
    Include,
}

/// Endpoint API key scope; its token lives in the keychain (see `ensure_key_token`).
#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct ApiKey {
    pub id: String,
    pub name: String,
    #[serde(default)]
    pub mode: KeyMode,
    #[serde(default)]
    pub mcp_ids: Vec<String>,
}

impl ApiKey {
    /// Inputs: mcp id. Outputs: true when this key may reach the MCP.
    pub fn allows(&self, mcp_id: &str) -> bool {
        self.mcp_ids.iter().any(|m| m == mcp_id) == (self.mode == KeyMode::Include)
    }

    /// Inputs: mcp id, whether this key should reach it. Outputs: scope updated for either mode.
    pub fn set_access(&mut self, mcp_id: &str, allow: bool) {
        self.mcp_ids.retain(|m| m != mcp_id);
        if allow == (self.mode == KeyMode::Include) {
            self.mcp_ids.push(mcp_id.into());
        }
    }
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct SecretMap {
    #[serde(default)]
    pub env: BTreeMap<String, String>,
    #[serde(default)]
    pub headers: BTreeMap<String, String>,
    #[serde(default)]
    pub bearer: Option<String>,
}

#[derive(Debug, thiserror::Error)]
pub enum ConfigError {
    #[error("{0}")]
    Message(String),
    #[error(transparent)]
    Io(#[from] std::io::Error),
    #[error(transparent)]
    Json(#[from] serde_json::Error),
    #[error(transparent)]
    Keyring(#[from] keyring::Error),
}

impl ConfigError {
    /// Inputs: message. Outputs: typed config error.
    pub fn msg(msg: impl Into<String>) -> Self {
        Self::Message(msg.into())
    }
}

impl From<ConfigError> for String {
    /// Inputs: config error. Outputs: its message, so `?` works in `Result<_, String>` callers.
    fn from(err: ConfigError) -> Self {
        err.to_string()
    }
}

/// Inputs: config directory path. Outputs: path to servers.json.
pub fn config_file(dir: &Path) -> PathBuf {
    dir.join("servers.json")
}

/// Inputs: config directory. Outputs: loaded config (empty if missing) with a Default key
/// that reaches every MCP, so configs from before API keys keep working.
pub fn load_config(dir: &Path) -> Result<AppConfig, ConfigError> {
    let path = config_file(dir);
    let mut cfg: AppConfig = if path.exists() {
        serde_json::from_str(&fs::read_to_string(path)?)?
    } else {
        AppConfig::default()
    };
    if !cfg.keys.iter().any(|k| k.id == DEFAULT_KEY_ID) {
        cfg.keys.insert(
            0,
            ApiKey {
                id: DEFAULT_KEY_ID.into(),
                name: "Default".into(),
                mode: KeyMode::Exclude,
                mcp_ids: vec![],
            },
        );
    }
    Ok(cfg)
}

/// Inputs: config directory and config. Outputs: unit after atomic write.
pub fn save_config(dir: &Path, config: &AppConfig) -> Result<(), ConfigError> {
    fs::create_dir_all(dir)?;
    let path = config_file(dir);
    let tmp = dir.join(format!("servers.json.tmp.{}", std::process::id()));
    let data = serde_json::to_string_pretty(config)?;
    {
        let mut file = File::create(&tmp)?;
        file.write_all(data.as_bytes())?;
        file.sync_all()?;
    }
    replace_file(&tmp, &path).inspect_err(|_| {
        #[expect(
            clippy::let_underscore_must_use,
            reason = "cleanup; the replace error is returned"
        )]
        let _ = fs::remove_file(&tmp);
    })?;
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        crate::log_err(
            "can't restrict servers.json",
            fs::set_permissions(&path, fs::Permissions::from_mode(0o600)),
        );
    }
    Ok(())
}

/// Inputs: config directory, longest wait. Outputs: the store lock (`engine.lock`, held until
/// the file is dropped or the process exits); Err `TimedOut` if another process holds it past
/// `wait`, other Errs if the lock file can't be opened or locked.
/// Engines take it at startup and the CLI takes it to edit the store with no engine running.
pub fn lock_store(dir: &Path, wait: std::time::Duration) -> std::io::Result<File> {
    lock_file(dir, "engine.lock", wait)
}

/// Inputs: directory, lock file name, longest wait (blocks the thread, polling every 50 ms).
/// Outputs: the held lock; Err `TimedOut` past `wait`, or the open/lock error.
fn lock_file(dir: &Path, name: &str, wait: std::time::Duration) -> std::io::Result<File> {
    fs::create_dir_all(dir)?;
    let file = File::options()
        .create(true)
        .truncate(false)
        .write(true)
        .open(dir.join(name))?;
    let start = std::time::Instant::now();
    while let Err(err) = file.try_lock() {
        if let fs::TryLockError::Error(err) = err {
            return Err(err);
        }
        if start.elapsed() >= wait {
            return Err(std::io::ErrorKind::TimedOut.into());
        }
        std::thread::sleep(std::time::Duration::from_millis(50));
    }
    Ok(file)
}

/// Inputs: none. Outputs: secrets kept in process memory instead of the OS keychain from now on
/// (`SUMERU_SECRETS=memory`, for tests and demos that must not touch the real keychain).
pub fn use_memory_secrets() {
    static ONCE: std::sync::Once = std::sync::Once::new();
    ONCE.call_once(|| {
        #[expect(
            clippy::let_underscore_must_use,
            reason = "run only to install the OS store first"
        )]
        let _ = keyring::Entry::new(SERVICE, "init");
        #[expect(
            clippy::expect_used,
            reason = "the mock store's constructor never fails"
        )]
        keyring_core::set_default_store(keyring_core::mock::Store::new().expect("memory store"));
        MEMORY_SECRETS.store(true, std::sync::atomic::Ordering::SeqCst);
        *VAULT.lock().unwrap_or_else(|e| e.into_inner()) = None; // drop real-keychain secrets
    });
}

/// Inputs: temp path and destination. Outputs: unit after replacing destination.
fn replace_file(tmp: &Path, path: &Path) -> Result<(), std::io::Error> {
    #[cfg(windows)]
    {
        if path.exists() {
            fs::remove_file(path)?;
        }
    }
    fs::rename(tmp, path)
}

/// Inputs: none. Outputs: new high-entropy bearer token.
pub fn generate_token() -> String {
    let mut bytes = [0u8; 32];
    rand::rng().fill_bytes(&mut bytes);
    bytes.iter().map(|b| format!("{b:02x}")).collect()
}

/// Inputs: key id. Outputs: keychain user for its token (Default keeps the legacy entry).
fn token_user(key_id: &str) -> String {
    if key_id == DEFAULT_KEY_ID {
        TOKEN_USER.into()
    } else {
        format!("key:{}", encode_part(key_id))
    }
}

/// Every secret, cached after the first keychain read (see `load_vault`). Lock order: `vault.lock`
/// (`lock_vault`) before this, so threads waiting on another process never hold it.
static VAULT: std::sync::Mutex<Option<BTreeMap<String, String>>> = std::sync::Mutex::new(None);
/// True once secrets live in process memory (`use_memory_secrets`): no cross-process lock needed.
static MEMORY_SECRETS: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(false);

/// Inputs: none. Outputs: unit once the vault is (re)read from the keychain, picking up writes
/// made by other processes (the engine, `mcp-stdio`, the CLI). Err if the keychain or lock fails
/// (the old cache stays). Blocks: called via `spawn_blocking` before upstream connects that read
/// secrets. Cached readers don't wait for the keychain read (`vault.lock` keeps writers out);
/// memory mode has no file lock, so there `VAULT` is held throughout.
pub fn reload_secrets() -> Result<(), ConfigError> {
    let lock = lock_vault()?;
    let held = lock
        .is_none()
        .then(|| VAULT.lock().unwrap_or_else(|e| e.into_inner()));
    let map = load_vault(SERVICE)?;
    *held.unwrap_or_else(|| VAULT.lock().unwrap_or_else(|e| e.into_inner())) = Some(map);
    Ok(())
}

/// Inputs: none. Outputs: a cross-process lock (`vault.lock` in the config dir) held while a
/// process migrates or rewrites the vault, so one process can't overwrite another's write.
/// Ok(None) in memory mode; Err if the lock can't be taken (10 min covers a slow migration
/// prompt), so no process touches the vault unlocked.
fn lock_vault() -> Result<Option<File>, ConfigError> {
    if MEMORY_SECRETS.load(std::sync::atomic::Ordering::SeqCst) {
        return Ok(None);
    }
    let dir = crate::sumeru_config_dir().map_err(ConfigError::msg)?;
    lock_file(&dir, "vault.lock", std::time::Duration::from_secs(600))
        .map(Some)
        .map_err(|e| ConfigError::msg(format!("couldn't lock the secret vault ({e}); retry")))
}

/// Inputs: keychain service. Outputs: all secrets from its single `vault` item. The first run
/// moves legacy one-item-per-secret entries into it, so macOS asks once per app update, not per
/// secret. Callers hold `lock_vault`. Any unreadable legacy item aborts (retried next launch).
fn load_vault(service: &str) -> Result<BTreeMap<String, String>, ConfigError> {
    let vault = keyring::Entry::new(service, VAULT_USER)?;
    match vault.get_password() {
        Ok(json) => return Ok(serde_json::from_str(&json)?),
        Err(keyring::Error::NoEntry) => {}
        Err(err) => return Err(err.into()),
    }
    let mut legacy = vec![];
    for entry in keyring_core::Entry::search(&[("service", service)].into())? {
        let (svc, user) = entry
            .get_specifiers()
            .ok_or_else(|| ConfigError::msg("can't read a legacy keychain item; retry"))?;
        if svc == service && user != VAULT_USER {
            legacy.push((user, entry));
        }
    }
    let mut map = BTreeMap::new();
    for (user, entry) in &legacy {
        match entry.get_password() {
            Ok(value) => drop(map.insert(user.clone(), value)),
            Err(keyring::Error::NoEntry) => {}
            Err(err) => return Err(err.into()),
        }
    }
    vault.set_password(&serde_json::to_string(&map)?)?;
    legacy.iter().for_each(|(_, e)| drop(e.delete_credential()));
    Ok(map)
}

/// Inputs: keyring user id. Outputs: its non-empty secret, or None; Err only if the keychain fails
/// (never read as "absent": callers would then delete or overwrite the real secret). A loaded
/// cache answers at once; a cold one first waits for `vault.lock` without holding `VAULT`.
fn vault_get(user: &str) -> Result<Option<String>, ConfigError> {
    let mut cache = VAULT.lock().unwrap_or_else(|e| e.into_inner());
    let _lock = if cache.is_none() {
        drop(cache);
        let lock = lock_vault()?;
        cache = VAULT.lock().unwrap_or_else(|e| e.into_inner());
        lock
    } else {
        None
    };
    cached_get(&mut cache, user)
}

/// Inputs: the locked `VAULT` cache (loaded from the keychain when empty; the caller then holds
/// `lock_vault`), keyring user id. Outputs: as `vault_get`.
fn cached_get(
    cache: &mut Option<BTreeMap<String, String>>,
    user: &str,
) -> Result<Option<String>, ConfigError> {
    if cache.is_none() {
        *cache = Some(load_vault(SERVICE)?);
    }
    Ok(cache
        .as_ref()
        .and_then(|m| m.get(user))
        .filter(|s| !s.is_empty())
        .cloned())
}

/// Inputs: edit applied to a fresh copy of every secret. Outputs: unit after one keychain write.
fn edit_vault(edit: impl FnOnce(&mut BTreeMap<String, String>)) -> Result<(), ConfigError> {
    let _lock = lock_vault()?;
    let mut cache = VAULT.lock().unwrap_or_else(|e| e.into_inner());
    let mut map = load_vault(SERVICE)?;
    let before = map.clone();
    edit(&mut map);
    if map != before {
        keyring::Entry::new(SERVICE, VAULT_USER)?.set_password(&serde_json::to_string(&map)?)?;
    }
    *cache = Some(map);
    Ok(())
}

/// Inputs: key id. Outputs: existing or newly generated token for the key.
pub fn ensure_key_token(key_id: &str) -> Result<String, ConfigError> {
    if let Some(token) = vault_get(&token_user(key_id))? {
        return Ok(token);
    }
    rotate_key_token(key_id)
}

/// Inputs: key id. Outputs: regenerated token for the key (the old one stops working).
pub fn rotate_key_token(key_id: &str) -> Result<String, ConfigError> {
    let token = generate_token();
    set_secret(&token_user(key_id), &token)?;
    Ok(token)
}

/// Inputs: key id. Outputs: unit after deleting the key's token.
pub fn delete_key_token(key_id: &str) -> Result<(), ConfigError> {
    delete_secret_entry(&token_user(key_id))
}

/// Inputs: config. Outputs: (key id, token) for every key, creating missing tokens.
pub fn key_tokens(config: &AppConfig) -> Result<Vec<(String, String)>, ConfigError> {
    config
        .keys
        .iter()
        .map(|k| Ok((k.id.clone(), ensure_key_token(&k.id)?)))
        .collect()
}

/// Inputs: keyring user fragment. Outputs: percent-escaped fragment safe for `:`.
fn encode_part(value: &str) -> String {
    value.replace('%', "%25").replace(':', "%3A")
}

/// Inputs: secret kind, mcp id, key name. Outputs: keyring user id string.
fn secret_user(kind: &str, mcp_id: &str, key: &str) -> String {
    format!("{kind}:{}:{}", encode_part(mcp_id), encode_part(key))
}

/// Inputs: mcp id, env/header/bearer secrets. Outputs: unit on success.
pub fn store_secrets(mcp_id: &str, secrets: &SecretMap) -> Result<(), ConfigError> {
    let env = secrets
        .env
        .iter()
        .map(|(k, v)| (secret_user("env", mcp_id, k), v));
    let hdr = secrets
        .headers
        .iter()
        .map(|(k, v)| (secret_user("hdr", mcp_id, k), v));
    let bearer = secrets
        .bearer
        .iter()
        .map(|v| (secret_user("hdr", mcp_id, "authorization_bearer"), v));
    let all: Vec<_> = env
        .chain(hdr)
        .chain(bearer)
        .filter(|(_, v)| !v.is_empty())
        .collect();
    edit_vault(|m| m.extend(all.into_iter().map(|(k, v)| (k, v.clone()))))
}

/// Inputs: keyring user id. Outputs: Ok when deleted or already absent.
fn delete_secret_entry(user: &str) -> Result<(), ConfigError> {
    edit_vault(|m| drop(m.remove(user)))
}

/// Inputs: mcp id and key names. Outputs: Ok(()) or the keychain error.
pub fn delete_secrets(
    mcp_id: &str,
    env_keys: &[String],
    header_keys: &[String],
    has_bearer: bool,
) -> Result<(), ConfigError> {
    let env = env_keys.iter().map(|k| secret_user("env", mcp_id, k));
    let hdr = header_keys.iter().map(|k| secret_user("hdr", mcp_id, k));
    let bearer = has_bearer.then(|| secret_user("hdr", mcp_id, "authorization_bearer"));
    let users: Vec<_> = env.chain(hdr).chain(bearer).collect();
    edit_vault(|m| users.iter().for_each(|u| drop(m.remove(u))))
}

/// Inputs: previous and next server records. Outputs: Ok after deleting removed secret keys.
pub fn prune_secrets(previous: &McpServer, next: &McpServer) -> Result<(), ConfigError> {
    let (old_env, old_hdr, old_bearer) = secret_keysets(previous);
    let (new_env, new_hdr, new_bearer) = secret_keysets(next);
    let drop_env: Vec<_> = old_env.difference(&new_env).cloned().collect();
    let drop_hdr: Vec<_> = old_hdr.difference(&new_hdr).cloned().collect();
    delete_secrets(
        &previous.id,
        &drop_env,
        &drop_hdr,
        old_bearer && !new_bearer,
    )
}

/// Inputs: server record. Outputs: env keys, header keys, and whether bearer is set.
fn secret_keysets(server: &McpServer) -> (HashSet<String>, HashSet<String>, bool) {
    match &server.transport {
        McpTransport::Stdio { env_keys, .. } => {
            (env_keys.iter().cloned().collect(), HashSet::new(), false)
        }
        McpTransport::Http {
            header_keys,
            has_bearer,
            ..
        } => (
            HashSet::new(),
            header_keys.iter().cloned().collect(),
            *has_bearer,
        ),
    }
}

/// Inputs: mcp id and env key. Outputs: secret value if present; Err if the keychain fails.
pub fn get_env_secret(mcp_id: &str, key: &str) -> Result<Option<String>, ConfigError> {
    vault_get(&secret_user("env", mcp_id, key))
}

/// Inputs: mcp id and header key. Outputs: secret value if present; Err if the keychain fails.
pub fn get_header_secret(mcp_id: &str, key: &str) -> Result<Option<String>, ConfigError> {
    vault_get(&secret_user("hdr", mcp_id, key))
}

/// Inputs: mcp id. Outputs: optional bearer token for upstream HTTP; Err if the keychain fails.
pub fn get_bearer_secret(mcp_id: &str) -> Result<Option<String>, ConfigError> {
    get_header_secret(mcp_id, "authorization_bearer")
}

/// Inputs: keyring user id and value. Outputs: unit after keychain write.
fn set_secret(user: &str, value: &str) -> Result<(), ConfigError> {
    edit_vault(|m| drop(m.insert(user.into(), value.into())))
}

/// Inputs: kind (`oauth`/`oauthhost`), owner, client id, optional secret. Outputs: unit after
/// one keychain write (an empty or missing secret removes the stored one).
fn store_client(
    kind: &str,
    owner: &str,
    id: &str,
    secret: Option<&str>,
) -> Result<(), ConfigError> {
    let (id_user, secret_user) = (
        secret_user(kind, owner, "client_id"),
        secret_user(kind, owner, "client_secret"),
    );
    edit_vault(|m| {
        m.insert(id_user, id.into());
        match secret.filter(|s| !s.is_empty()) {
            Some(s) => drop(m.insert(secret_user, s.into())),
            None => drop(m.remove(&secret_user)),
        }
    })
}

/// Inputs: mcp id, client id, optional secret. Outputs: unit after keychain write.
pub fn store_oauth_client(
    mcp_id: &str,
    client_id: &str,
    client_secret: Option<&str>,
) -> Result<(), ConfigError> {
    store_client("oauth", mcp_id, client_id, client_secret)
}

/// Inputs: mcp id. Outputs: saved OAuth client id if present; Err if the keychain fails.
pub fn get_oauth_client_id(mcp_id: &str) -> Result<Option<String>, ConfigError> {
    vault_get(&secret_user("oauth", mcp_id, "client_id"))
}

/// Inputs: mcp id. Outputs: saved OAuth client secret if present; Err if the keychain fails.
pub fn get_oauth_client_secret(mcp_id: &str) -> Result<Option<String>, ConfigError> {
    vault_get(&secret_user("oauth", mcp_id, "client_secret"))
}

/// Inputs: host, client id, optional secret. Outputs: unit after keychain write.
pub fn store_oauth_host_client(
    host: &str,
    client_id: &str,
    client_secret: Option<&str>,
) -> Result<(), ConfigError> {
    store_client("oauthhost", host, client_id, client_secret)
}

/// Inputs: host. Outputs: host-scoped OAuth client id if present; Err if the keychain fails.
pub fn get_oauth_host_client_id(host: &str) -> Result<Option<String>, ConfigError> {
    vault_get(&secret_user("oauthhost", host, "client_id"))
}

/// Inputs: host. Outputs: host-scoped OAuth client secret if present; Err if the keychain fails.
pub fn get_oauth_host_client_secret(host: &str) -> Result<Option<String>, ConfigError> {
    vault_get(&secret_user("oauthhost", host, "client_secret"))
}

/// Inputs: mcp id and refresh token. Outputs: unit after keychain write.
pub fn store_oauth_refresh(mcp_id: &str, refresh_token: &str) -> Result<(), ConfigError> {
    set_secret(
        &secret_user("oauth", mcp_id, "refresh_token"),
        refresh_token,
    )
}

/// Inputs: mcp id. Outputs: refresh token if present; Err if the keychain fails.
pub fn get_oauth_refresh(mcp_id: &str) -> Result<Option<String>, ConfigError> {
    vault_get(&secret_user("oauth", mcp_id, "refresh_token"))
}

/// Inputs: mcp id. Outputs: true when access or refresh credentials exist; Err if the keychain fails.
pub fn oauth_session_present(mcp_id: &str) -> Result<bool, ConfigError> {
    Ok(get_bearer_secret(mcp_id)?.is_some() || get_oauth_refresh(mcp_id)?.is_some())
}

/// Inputs: mcp id. Outputs: unit after deleting OAuth secrets for that MCP.
pub fn delete_oauth_secrets(mcp_id: &str) -> Result<(), ConfigError> {
    let users =
        ["client_id", "client_secret", "refresh_token"].map(|k| secret_user("oauth", mcp_id, k));
    edit_vault(|m| users.iter().for_each(|u| drop(m.remove(u))))
}

/// Inputs: candidate MCP record. Outputs: Ok(()) or validation error.
pub fn validate_server(server: &McpServer) -> Result<(), ConfigError> {
    if server.name.trim().is_empty() {
        return Err(ConfigError::msg("name is required"));
    }
    if server.id.trim().is_empty() {
        return Err(ConfigError::msg("id is required"));
    }
    match &server.transport {
        McpTransport::Stdio { command, .. } => {
            if command.trim().is_empty() {
                return Err(ConfigError::msg("command is required"));
            }
            if command.contains([' ', '\t', '\n', ';', '|', '&', '`', '$']) {
                return Err(ConfigError::msg(
                    "command must be an executable path, not a shell string",
                ));
            }
        }
        McpTransport::Http { url, .. } => validate_http_url(url)?,
    }
    Ok(())
}

/// Inputs: config, candidate key. Outputs: Ok, or an error on an empty or duplicate name.
pub fn validate_key(config: &AppConfig, key: &ApiKey) -> Result<(), ConfigError> {
    let name = key.name.trim().to_lowercase();
    if name.is_empty() {
        return Err(ConfigError::msg("key name is required"));
    }
    if config
        .keys
        .iter()
        .any(|k| k.id != key.id && k.name.trim().to_lowercase() == name)
    {
        return Err(ConfigError::msg("another key already uses this name"));
    }
    Ok(())
}

/// Inputs: config, candidate server, whether it replaces an existing entry.
/// Outputs: Ok, or an error on a duplicate id or a name (case-insensitive) used by another server.
/// Unique names let agents tell accounts of the same connector apart in `list_mcps`.
pub fn validate_unique(
    config: &AppConfig,
    server: &McpServer,
    replacing: bool,
) -> Result<(), ConfigError> {
    let count = config.servers.iter().filter(|s| s.id == server.id).count();
    if count > usize::from(replacing) {
        return Err(ConfigError::msg("duplicate mcp id"));
    }
    let name = server.name.trim().to_lowercase();
    if config
        .servers
        .iter()
        .any(|s| s.id != server.id && s.name.trim().to_lowercase() == name)
    {
        return Err(ConfigError::msg("another MCP already uses this name"));
    }
    Ok(())
}

/// Inputs: URL string. Outputs: Ok(()) when the URL is an allowed MCP endpoint.
pub fn validate_http_url(raw: &str) -> Result<(), ConfigError> {
    let parsed = Url::parse(raw).map_err(|e| ConfigError::msg(format!("invalid url: {e}")))?;
    if !parsed.username().is_empty() || parsed.password().is_some() {
        return Err(ConfigError::msg("url must not contain credentials"));
    }
    match parsed.scheme() {
        "https" => Ok(()),
        "http" => {
            let host = parsed.host_str().unwrap_or_default();
            if matches!(host, "127.0.0.1" | "localhost" | "::1") {
                Ok(())
            } else {
                Err(ConfigError::msg(
                    "plain HTTP is only allowed for loopback hosts",
                ))
            }
        }
        _ => Err(ConfigError::msg("url must be http or https")),
    }
}

/// Inputs: server transport. Outputs: fingerprint used to invalidate caches.
pub fn transport_fingerprint(server: &McpServer) -> String {
    serde_json::to_string(&server.transport).unwrap_or_default()
}

/// Inputs: error text. Outputs: text with each value after "bearer ", "authorization=" or
/// "api_key=" (any case, up to whitespace or `"',;&`) masked as `***`.
pub fn redact(text: &str) -> String {
    let lower = text.to_ascii_lowercase(); // ASCII-only change keeps byte offsets
    let stop = |c: char| c.is_whitespace() || matches!(c, '"' | '\'' | ',' | ';' | '&');
    let mut starts: Vec<usize> = ["bearer ", "authorization=", "api_key="]
        .iter()
        .flat_map(|n| lower.match_indices(n).map(move |(i, _)| i + n.len()))
        .collect();
    starts.sort_unstable();
    let (mut out, mut pos) = (String::with_capacity(text.len()), 0);
    for start in starts {
        // A value starting inside the last one ends at the same stop, so skipping it keeps the
        // scan linear: each byte is searched at most once.
        if start < pos {
            continue;
        }
        out += &text[pos..start];
        out += "***";
        pos = text[start..].find(stop).map_or(text.len(), |i| start + i);
    }
    out + &text[pos..]
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn rejects_shell_stdio_and_remote_http() {
        let bad_stdio = McpServer {
            id: "a".into(),
            name: "a".into(),
            enabled: true,
            transport: McpTransport::Stdio {
                command: "npx -y x".into(),
                args: vec![],
                env_keys: vec![],
            },
        };
        assert!(validate_server(&bad_stdio).is_err());
        assert!(validate_http_url("http://example.com/mcp").is_err());
        assert!(validate_http_url("http://127.0.0.1:9/mcp").is_ok());
        assert!(validate_http_url("https://example.com/mcp").is_ok());
        assert!(validate_http_url("https://user:pass@example.com/mcp").is_err());
    }

    #[test]
    fn redacts_full_bearer_tokens() {
        let token = "abcdefghijklmnopqr";
        let redacted = redact(&format!("Authorization: Bearer {token} and BEARER {token}"));
        assert!(!redacted.contains(token));
        assert!(redacted.to_ascii_lowercase().contains("bearer ***"));
    }

    #[test]
    fn redacts_any_needle_order_overlap_and_unicode() {
        let cases = [
            (
                "Authorization=ab Bearer XXXXXXXXXX",
                "Authorization=*** Bearer ***",
            ),
            (
                "api_key=k1&x=1 api_key=k2, bearer t1;bearer t2",
                "api_key=***&x=1 api_key=***, bearer ***;bearer ***",
            ),
            (
                "authorization=api_key=secret tail",
                "authorization=*** tail",
            ),
            ("API_KEY=bearer zz", "API_KEY=*** ***"),
            ("ends with bearer tok", "ends with bearer ***"),
            (
                "é→ Bearer sëcrét 日本 api_key=ключ",
                "é→ Bearer *** 日本 api_key=***",
            ),
            ("nothing here", "nothing here"),
        ];
        for (input, want) in cases {
            assert_eq!(redact(input), want, "input: {input}");
        }
    }

    #[test]
    fn save_config_overwrites_existing_file() {
        let dir = tempfile::tempdir().unwrap();
        let mut cfg = AppConfig::default();
        save_config(dir.path(), &cfg).unwrap();
        cfg.servers.push(McpServer {
            id: "x".into(),
            name: "x".into(),
            enabled: true,
            transport: McpTransport::Stdio {
                command: "/bin/true".into(),
                args: vec![],
                env_keys: vec![],
            },
        });
        save_config(dir.path(), &cfg).unwrap();
        let loaded = load_config(dir.path()).unwrap();
        assert_eq!(loaded.servers.len(), 1);
        assert_eq!(loaded.servers[0].id, "x");
    }

    #[test]
    fn secret_user_encodes_colons() {
        assert_eq!(secret_user("env", "a:b", "c:d"), "env:a%3Ab:c%3Ad");
    }

    #[test]
    fn oauth_secret_users_are_namespaced() {
        assert_eq!(
            secret_user("oauth", "mcp-1", "client_secret"),
            "oauth:mcp-1:client_secret"
        );
        assert_eq!(
            secret_user("oauthhost", "mcp.slack.com", "client_id"),
            "oauthhost:mcp.slack.com:client_id"
        );
        assert_eq!(
            secret_user("oauth", "mcp-1", "refresh_token"),
            "oauth:mcp-1:refresh_token"
        );
    }

    #[test]
    fn rejects_duplicate_ids_and_names() {
        let server = |id: &str, name: &str| McpServer {
            id: id.into(),
            name: name.into(),
            enabled: true,
            transport: McpTransport::Stdio {
                command: "/bin/true".into(),
                args: vec![],
                env_keys: vec![],
            },
        };
        let cfg = AppConfig {
            servers: vec![server("x", "Plane")],
            ..Default::default()
        };
        assert!(validate_unique(&cfg, &server("x", "Plane"), false).is_err());
        assert!(validate_unique(&cfg, &server("x", "Plane"), true).is_ok());
        assert!(validate_unique(&cfg, &server("y", " plane "), false).is_err());
        assert!(validate_unique(&cfg, &server("y", "Plane 2"), false).is_ok());
    }

    #[test]
    fn api_key_scope_modes() {
        let key = |mode, ids: &[&str]| ApiKey {
            id: "k".into(),
            name: "k".into(),
            mode,
            mcp_ids: ids.iter().map(|s| s.to_string()).collect(),
        };
        assert!(key(KeyMode::Exclude, &[]).allows("a"));
        assert!(!key(KeyMode::Exclude, &["a"]).allows("a"));
        assert!(key(KeyMode::Exclude, &["a"]).allows("b"));
        assert!(key(KeyMode::Include, &["a"]).allows("a"));
        assert!(!key(KeyMode::Include, &["a"]).allows("b"));
        assert!(!key(KeyMode::Include, &[]).allows("a"));
        for mode in [KeyMode::Exclude, KeyMode::Include] {
            let mut k = key(mode, &[]);
            k.set_access("a", true);
            k.set_access("a", true);
            assert!(k.allows("a") && k.mcp_ids.len() <= 1);
            k.set_access("a", false);
            assert!(!k.allows("a") && k.allows("b") == (mode == KeyMode::Exclude));
        }
    }

    #[test]
    fn store_lock_is_exclusive() {
        let dir = tempfile::tempdir().unwrap();
        let held = lock_store(dir.path(), std::time::Duration::ZERO).unwrap();
        let busy = lock_store(dir.path(), std::time::Duration::from_millis(100)).err();
        assert_eq!(busy.map(|e| e.kind()), Some(std::io::ErrorKind::TimedOut));
        drop(held);
        assert!(lock_store(dir.path(), std::time::Duration::ZERO).is_ok());
    }

    #[test]
    fn memory_secrets_round_trip() {
        use_memory_secrets();
        // Own service, so other tests' writes to the shared store can't pre-create its vault.
        let svc = "sumeru-migrate-test";
        let legacy = || keyring::Entry::new(svc, "hdr:old:authorization_bearer").unwrap();
        legacy().set_password("legacy").unwrap();
        let moved = load_vault(svc).unwrap();
        assert_eq!(moved.get("hdr:old:authorization_bearer").unwrap(), "legacy");
        assert!(legacy().get_password().is_err()); // the per-secret item is gone
        assert_eq!(load_vault(svc).unwrap(), moved); // later loads read the single vault item
        rotate_key_token("k").unwrap();
        reload_secrets().unwrap(); // another process's view: re-read from the store
        assert!(ensure_key_token("k").unwrap() == ensure_key_token("k").unwrap());
        let secrets = SecretMap {
            bearer: Some("b".into()),
            ..Default::default()
        };
        store_secrets("mem-test", &secrets).unwrap();
        assert_eq!(get_bearer_secret("mem-test").unwrap().as_deref(), Some("b"));
        delete_secrets("mem-test", &[], &[], true).unwrap();
        assert!(get_bearer_secret("mem-test").unwrap().is_none());
    }

    #[test]
    fn failed_vault_read_is_an_error_not_a_missing_secret() {
        use_memory_secrets();
        let bearer = SecretMap {
            bearer: Some("keep".into()),
            ..Default::default()
        };
        store_secrets("read-err", &bearer).unwrap();
        {
            // Hold the cache lock so no parallel test consumes the injected error.
            let mut cache = VAULT.lock().unwrap_or_else(|e| e.into_inner());
            *cache = None;
            let vault = keyring_core::Entry::new(SERVICE, VAULT_USER).unwrap();
            let mock: &keyring_core::mock::Cred = vault.as_any().downcast_ref().unwrap();
            mock.set_error(keyring_core::Error::Invalid(
                "locked".into(),
                "denied".into(),
            ));
            let user = secret_user("hdr", "read-err", "authorization_bearer");
            assert!(cached_get(&mut cache, &user).is_err());
        }
        assert_eq!(
            get_bearer_secret("read-err").unwrap().as_deref(),
            Some("keep")
        );
    }

    #[test]
    fn legacy_config_gets_default_key() {
        let dir = tempfile::tempdir().unwrap();
        std::fs::write(dir.path().join("servers.json"), r#"{"servers":[]}"#).unwrap();
        let cfg = load_config(dir.path()).unwrap();
        assert_eq!(cfg.keys.len(), 1);
        assert_eq!(cfg.keys[0].id, DEFAULT_KEY_ID);
        assert!(cfg.keys[0].allows("anything"));
        assert_eq!(cfg.find_key("default").unwrap().name, "Default");
        assert_eq!(cfg.find_key(" DEFAULT ").unwrap().id, DEFAULT_KEY_ID);
        assert!(cfg.find_key("work").is_none());
    }

    #[test]
    fn key_tokens_are_namespaced_and_names_unique() {
        assert_eq!(token_user(DEFAULT_KEY_ID), TOKEN_USER);
        assert_eq!(token_user("a:b"), "key:a%3Ab");
        let cfg = load_config(tempfile::tempdir().unwrap().path()).unwrap();
        let key = |id: &str, name: &str| ApiKey {
            id: id.into(),
            name: name.into(),
            mode: KeyMode::Exclude,
            mcp_ids: vec![],
        };
        assert!(validate_key(&cfg, &key("x", " default ")).is_err());
        assert!(validate_key(&cfg, &key("x", "  ")).is_err());
        assert!(validate_key(&cfg, &key("x", "Work")).is_ok());
        assert!(validate_key(&cfg, &key(DEFAULT_KEY_ID, "Default")).is_ok());
    }
}
