//! Tauri v2 host for `react-native-everything-player`'s web engine (`react-native-everything-player/tauri`).
//!
//! It plays the role `setupEverythingPlayer()` plays in Electron's main process:
//! - `host_*` commands: the engine's download storage (a folder under the app data dir).
//! - `everything-player-file`: serves files from that folder, with byte ranges.
//! - `everything-player-proxy`: loads remote media for the webview with the headers the engine
//!   registered (User-Agent, Cookie, ... which a webview can't set) and CORS added, since the
//!   engine routes every media element through Web Audio (`crossOrigin = 'anonymous'`).
//!
//! ```ignore
//! tauri::Builder::default()
//!     .plugin(tauri_plugin_everything_player::init())
//! ```
//! Grant `everything-player:default` in the app's capability. Local files outside the download
//! folder (absolute paths given as track URLs) are loaded through Tauri's asset protocol, so
//! enable `app.security.assetProtocol` with a scope covering them.

mod host;
mod proxy;

use std::collections::{HashMap, VecDeque};
use std::path::PathBuf;
use std::sync::Mutex;

use tauri::plugin::{Builder as PluginBuilder, TauriPlugin};
use tauri::{Manager, Runtime};

pub const FILE_SCHEME: &str = "everything-player-file";
pub const PROXY_SCHEME: &str = "everything-player-proxy";
const MAX_URLS: usize = 4096;

pub(crate) struct State {
    root: PathBuf,
    client: reqwest::Client,
    headers: Mutex<UrlHeaders>,
}

#[derive(Default)]
pub(crate) struct UrlHeaders {
    by_url: HashMap<String, HashMap<String, String>>,
    order: VecDeque<String>,
}

impl UrlHeaders {
    fn insert(&mut self, url: String, headers: HashMap<String, String>) {
        if self.by_url.insert(url.clone(), headers).is_none() {
            self.order.push_back(url);
            if self.order.len() > MAX_URLS {
                if let Some(old) = self.order.pop_front() {
                    self.by_url.remove(&old);
                }
            }
        }
    }

    pub(crate) fn get(&self, url: &str) -> Option<HashMap<String, String>> {
        self.by_url.get(url).cloned()
    }
}

#[derive(Default)]
pub struct Builder {
    downloads_dir: Option<PathBuf>,
}

impl Builder {
    pub fn new() -> Self {
        Self::default()
    }

    /// Where downloads are stored. Defaults to `<app data dir>/EverythingPlayer/downloads`.
    pub fn downloads_dir(mut self, dir: impl Into<PathBuf>) -> Self {
        self.downloads_dir = Some(dir.into());
        self
    }

    pub fn build<R: Runtime>(self) -> TauriPlugin<R> {
        let downloads_dir = self.downloads_dir;
        PluginBuilder::new("everything-player")
            .invoke_handler(tauri::generate_handler![
                host::host_info,
                host::host_stat,
                host::host_read,
                host::host_write,
                host::host_remove,
                host::host_mkdir,
                host::host_rename,
                host::host_list,
                host::host_headers,
            ])
            .register_asynchronous_uri_scheme_protocol(FILE_SCHEME, |ctx, request, responder| {
                let app = ctx.app_handle().clone();
                tauri::async_runtime::spawn(async move {
                    let state = app.state::<State>();
                    responder.respond(host::serve_file(&state.root, &request).await);
                });
            })
            .register_asynchronous_uri_scheme_protocol(PROXY_SCHEME, |ctx, request, responder| {
                let app = ctx.app_handle().clone();
                tauri::async_runtime::spawn(async move {
                    let state = app.state::<State>();
                    responder.respond(proxy::handle(&state, request).await);
                });
            })
            .setup(move |app, _api| {
                let root = match downloads_dir {
                    Some(dir) => dir,
                    None => app.path().app_data_dir()?.join("EverythingPlayer").join("downloads"),
                };
                std::fs::create_dir_all(&root)?;
                let root = root.canonicalize().unwrap_or(root);
                let client = reqwest::Client::builder().build()?;
                app.manage(State { root, client, headers: Mutex::new(UrlHeaders::default()) });
                Ok(())
            })
            .build()
    }
}

pub fn init<R: Runtime>() -> TauriPlugin<R> {
    Builder::new().build()
}
