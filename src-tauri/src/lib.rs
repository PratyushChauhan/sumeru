mod api;
mod cli;
mod config;
#[cfg(feature = "gui")]
mod desktop;
#[cfg(feature = "gui")]
mod docs_server;
mod gateway;
mod oauth;
mod pool;

use std::path::PathBuf;
use std::sync::Arc;

use config::DEFAULT_KEY_ID;
use gateway::AppInner;

pub use cli::run as run_cli;
pub use config::use_memory_secrets;
#[cfg(feature = "gui")]
pub use desktop::run;

/// Bundle id from `tauri.conf.json` — must match GUI `app_config_dir()`.
const APP_IDENTIFIER: &str = "com.sumeru.app";

/// Inputs: none (`SUMERU_CONFIG_DIR` overrides). Outputs: same path as Tauri
/// `app_config_dir()/sumeru`, or error.
fn sumeru_config_dir() -> Result<PathBuf, String> {
    if let Some(dir) = std::env::var_os("SUMERU_CONFIG_DIR").filter(|d| !d.is_empty()) {
        return Ok(dir.into());
    }
    let base = dirs::config_dir().ok_or_else(|| {
        "could not resolve app config directory (no HOME / platform config path)".to_string()
    })?;
    Ok(base.join(APP_IDENTIFIER).join("sumeru"))
}

/// Inputs: what was being done, its result. Outputs: none; a failure is logged to stderr. For
/// best-effort steps the caller can't act on, so their errors are never dropped silently.
fn log_err<T, E: std::fmt::Display>(what: &str, result: Result<T, E>) {
    if let Err(err) = result {
        eprintln!("sumeru: {what}: {err}");
    }
}

/// Inputs: command name for the error message. Outputs: a multi-threaded tokio runtime; exits
/// the process if it can't be built.
fn runtime_or_exit(who: &str) -> tokio::runtime::Runtime {
    tokio::runtime::Builder::new_multi_thread()
        .enable_all()
        .build()
        .unwrap_or_else(|err| {
            eprintln!("sumeru {who}: can't start the async runtime: {err}");
            std::process::exit(1)
        })
}

/// Inputs: process args (`--key <name|id>` picks the API key scope; default: Default key).
/// Outputs: runs gateway tools over MCP stdio until EOF.
pub fn run_mcp_stdio() {
    let args: Vec<String> = std::env::args().collect();
    let key_arg = args
        .iter()
        .position(|a| a == "--key")
        .and_then(|i| args.get(i + 1))
        .cloned()
        .unwrap_or_else(|| DEFAULT_KEY_ID.into());
    let dir = match sumeru_config_dir() {
        Ok(dir) => dir,
        Err(err) => {
            eprintln!("sumeru mcp-stdio: {err}");
            std::process::exit(1);
        }
    };
    if let Err(err) = std::fs::create_dir_all(&dir) {
        eprintln!("sumeru mcp-stdio: failed to create config directory: {err}");
        std::process::exit(1);
    }
    runtime_or_exit("mcp-stdio").block_on(async move {
        let inner = match AppInner::new(dir) {
            Ok(inner) => Arc::new(inner),
            Err(err) => {
                eprintln!("sumeru mcp-stdio: {err}");
                std::process::exit(1);
            }
        };
        let key = inner.config.read().await.find_key(&key_arg).map(|k| k.id.clone());
        let Some(key) = key else {
            eprintln!("sumeru mcp-stdio: unknown key {key_arg:?}");
            std::process::exit(1);
        };
        if let Err(err) = gateway::serve_stdio(inner, key).await {
            eprintln!("sumeru mcp-stdio: {err}");
            std::process::exit(1);
        }
    });
}

/// Inputs: none. Outputs: runs `sumeru engine` (gateway + JSON API on stdio, used by the
/// native macOS app) until stdin closes.
pub fn run_engine() {
    let dir = sumeru_config_dir().and_then(|d| {
        std::fs::create_dir_all(&d).map_err(|e| e.to_string())?;
        Ok(d)
    });
    let inner = dir.and_then(|d| AppInner::new(d).map_err(|e| e.to_string()));
    let inner = match inner {
        Ok(inner) => Arc::new(inner),
        Err(err) => {
            eprintln!("sumeru engine: {err}");
            std::process::exit(1);
        }
    };
    let rt = runtime_or_exit("engine");
    rt.block_on(api::serve_engine(inner));
    rt.shutdown_background(); // don't wait on a background store-lock wait at exit
}
