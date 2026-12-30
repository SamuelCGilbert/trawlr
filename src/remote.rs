//! Remote file indexing over WebDAV (Nextcloud and generic WebDAV).
//!
//! Remote sources live in the same in-memory [`Index`] as local disks under a
//! synthetic root named `<name>:` (for example `Nextcloud:/Videos/clip.mp4`),
//! with every entry flagged [`F_REMOTE`].
//!
//! For Nextcloud, every directory carries an `oc:etag` that bubbles up to the
//! root whenever any descendant changes. Each poll starts with a single
//! `PROPFIND Depth: 0` on the root: if the root etag matches the last saved
//! value, nothing changed and the poll finishes in one request. Otherwise only
//! folders whose etag changed are listed, leaving unchanged subtrees untouched.

use std::collections::{HashMap, HashSet, VecDeque};
use std::io::Read;
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Condvar, Mutex, OnceLock};
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

use parking_lot::RwLock;
use quick_xml::events::Event;
use quick_xml::Reader;
use serde::{Deserialize, Serialize};
use serde_json::json;

use crate::config::{RemoteKind, ResolvedRemote, Settings};
use crate::index::{Index, Touched, F_REMOTE, REMOTE_FS_BASE};
use crate::util::{clamp_mtime, lower_into};
use crate::{debug, info, warn};

const PROPFIND_BODY: &str = r#"<?xml version="1.0" encoding="utf-8"?>
<d:propfind xmlns:d="DAV:" xmlns:oc="http://owncloud.org/ns">
  <d:prop>
    <d:resourcetype/>
    <d:getcontentlength/>
    <d:getlastmodified/>
    <d:getetag/>
    <oc:size/>
  </d:prop>
</d:propfind>"#;

const PROPFIND_ETAG_ONLY: &str = r#"<?xml version="1.0" encoding="utf-8"?>
<d:propfind xmlns:d="DAV:">
  <d:prop>
    <d:getetag/>
  </d:prop>
</d:propfind>"#;

/// Persisted per-remote state stored in `index.db`'s header so startups do not
/// have to re-walk unchanged Nextcloud folders.
#[derive(Serialize, Deserialize, Clone, Default, Debug)]
pub struct SavedRemote {
    pub name: String,
    #[serde(default)]
    pub fingerprint: String,
    #[serde(default)]
    pub etags: HashMap<String, String>,
}

pub fn remote_fingerprint(r: &ResolvedRemote) -> String {
    format!("{}:{}:{}:{}:{:?}", r.name, r.kind.as_str(), r.dav_url, r.username, r.exclude)
}

/// One entry returned by a WebDAV directory listing.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct RemoteEntry {
    pub name: String,
    pub is_dir: bool,
    pub size: u64,
    pub mtime: u32,
    pub etag: String,
}

/// Listing of one remote directory (relative path `""` is the remote root).
#[derive(Clone, Debug)]
pub struct RemoteDirListing {
    pub relpath: String,
    pub entries: Vec<RemoteEntry>,
}

/// Incremental or full update ready to be applied to [`Index`] on the
/// single-writer indexer thread.
pub struct SyncBatch {
    pub remote_idx: usize,
    pub root_name: String,
    pub full: bool,
    pub dirs: Vec<RemoteDirListing>,
}

/// Streaming file download returned by [`RemoteManager::open_download`].
pub struct DownloadStream {
    pub size: Option<u64>,
    pub mtime: Option<u32>,
    pub reader: Box<dyn Read + Send>,
}

/// Server-generated or raw image thumbnail bytes returned by
/// [`RemoteManager::fetch_thumbnail`].
pub struct ThumbnailData {
    pub mime: String,
    pub bytes: Vec<u8>,
}

/// Maximum bytes accepted for a server-generated thumbnail response (4 MiB).
const MAX_THUMBNAIL_BYTES: usize = 4 * 1024 * 1024;
/// Maximum raw image file size fetched directly as a thumbnail fallback (8 MiB).
const MAX_RAW_IMAGE_THUMB_BYTES: u64 = 8 * 1024 * 1024;

#[derive(Clone, Debug)]
struct RemoteRuntime {
    state: &'static str,
    files: u64,
    folders: u64,
    last_sync: Option<u64>,
    error: Option<String>,
    etags: HashMap<String, String>,
    next_poll: Instant,
    /// Discovered DAV path when Nextcloud login username (e.g. email) differs
    /// from the Nextcloud user ID used in `/remote.php/dav/files/<id>/`.
    resolved_dav_path: Option<String>,
}

impl RemoteRuntime {
    fn new() -> Self {
        RemoteRuntime {
            state: "idle",
            files: 0,
            folders: 0,
            last_sync: None,
            error: None,
            etags: HashMap::new(),
            next_poll: Instant::now(),
            resolved_dav_path: None,
        }
    }
}

struct WakeState {
    stop: bool,
    poll_now: bool,
    force_full: bool,
}

/// Coordinates background polling, saved etag state, status reporting, and
/// streaming downloads for all configured `[[remote]]` sources.
pub struct RemoteManager {
    settings: Arc<Settings>,
    remotes: Vec<ResolvedRemote>,
    by_root: HashMap<Vec<u8>, usize>,
    by_name: HashMap<String, usize>,
    runtime: RwLock<Vec<RemoteRuntime>>,
    cancel: Arc<AtomicBool>,
    wake_lock: Mutex<WakeState>,
    wake_cv: Condvar,
    worker: Mutex<Option<std::thread::JoinHandle<()>>>,
    download_agent: ureq::Agent,
    thumb_agent: ureq::Agent,
    stream_server: Mutex<Option<Arc<crate::stream::StreamServer>>>,
}

pub(crate) fn ensure_crypto_provider() {
    static INIT: OnceLock<()> = OnceLock::new();
    INIT.get_or_init(|| {
        #[allow(deprecated)]
        let _ = rustls::crypto::ring::default_provider().install_default();
    });
}

fn build_agent(for_download: bool) -> ureq::Agent {
    ensure_crypto_provider();
    let tls = ureq::tls::TlsConfig::builder()
        .provider(ureq::tls::TlsProvider::Rustls)
        .root_certs(ureq::tls::RootCerts::WebPki)
        .build();
    let cfg = ureq::Agent::config_builder()
        .tls_config(tls)
        .allow_non_standard_methods(true)
        .no_delay(true)
        .input_buffer_size(if for_download { 256 * 1024 } else { 64 * 1024 })
        .max_idle_connections(16)
        .max_idle_connections_per_host(8)
        .timeout_connect(Some(Duration::from_secs(15)))
        .timeout_recv_response(Some(Duration::from_secs(60)))
        .timeout_recv_body(if for_download { None } else { Some(Duration::from_secs(120)) })
        .http_status_as_error(false)
        .build();
    cfg.into()
}

fn build_thumb_agent() -> ureq::Agent {
    ensure_crypto_provider();
    let tls = ureq::tls::TlsConfig::builder()
        .provider(ureq::tls::TlsProvider::Rustls)
        .root_certs(ureq::tls::RootCerts::WebPki)
        .build();
    ureq::Agent::config_builder()
        .tls_config(tls)
        .no_delay(true)
        .input_buffer_size(64 * 1024)
        .max_idle_connections(16)
        .max_idle_connections_per_host(12)
        .timeout_connect(Some(Duration::from_secs(10)))
        .timeout_recv_response(Some(Duration::from_secs(25)))
        .timeout_recv_body(Some(Duration::from_secs(25)))
        .http_status_as_error(false)
        .build()
        .into()
}

impl RemoteManager {
    pub fn new(settings: Arc<Settings>) -> Arc<RemoteManager> {
        let remotes = settings.remotes.clone();
        let mut by_root = HashMap::with_capacity(remotes.len());
        let mut by_name = HashMap::with_capacity(remotes.len());
        let mut runtime = Vec::with_capacity(remotes.len());
        for (i, r) in remotes.iter().enumerate() {
            by_root.insert(r.root_name.as_bytes().to_vec(), i);
            by_name.insert(r.name.clone(), i);
            runtime.push(RemoteRuntime::new());
        }
        Arc::new(RemoteManager {
            settings,
            remotes,
            by_root,
            by_name,
            runtime: RwLock::new(runtime),
            cancel: Arc::new(AtomicBool::new(false)),
            wake_lock: Mutex::new(WakeState { stop: false, poll_now: false, force_full: false }),
            wake_cv: Condvar::new(),
            worker: Mutex::new(None),
            download_agent: build_agent(true),
            thumb_agent: build_thumb_agent(),
            stream_server: Mutex::new(None),
        })
    }

    pub fn is_empty(&self) -> bool {
        self.remotes.is_empty()
    }

    pub fn len(&self) -> usize {
        self.remotes.len()
    }

    /// Look up a remote by its root name in [`Index`] (e.g. `b"Nextcloud:"`).
    pub fn by_root_name(&self, root_name: &[u8]) -> Option<&ResolvedRemote> {
        self.by_root.get(root_name).map(|&i| &self.remotes[i])
    }

    pub fn by_name(&self, name: &str) -> Option<&ResolvedRemote> {
        self.by_name.get(name).map(|&i| &self.remotes[i])
    }

    /// Restore saved folder etags from `index.db` and recount entries already
    /// present in the loaded index.
    pub fn restore_saved(&self, saved: Vec<SavedRemote>, idx: &Index) {
        if self.remotes.is_empty() {
            return;
        }
        let mut map: HashMap<String, SavedRemote> = saved.into_iter().map(|s| (s.name.clone(), s)).collect();
        let mut rt = self.runtime.write();
        for (i, r) in self.remotes.iter().enumerate() {
            if let Some(s) = map.remove(&r.name) {
                let want_fp = remote_fingerprint(r);
                if s.fingerprint.is_empty() || s.fingerprint == want_fp {
                    rt[i].etags = s.etags;
                }
            }
            if let Some(root_id) = find_remote_root(idx, r.root_name.as_bytes()) {
                let (files, folders) = count_subtree(idx, root_id);
                rt[i].files = files;
                rt[i].folders = folders;
                if files > 0 || folders > 0 {
                    rt[i].state = "ready";
                }
            }
        }
    }

    /// Copy any still-matching remote subtrees from a previously loaded index
    /// into `dst` (e.g. after a local-only config change rebuilt local disks),
    /// restoring their saved etags so Nextcloud does not have to be re-walked.
    pub fn carry_over(&self, prev_idx: &Index, prev_saved: &[SavedRemote], dst: &mut Index) -> bool {
        if self.remotes.is_empty() {
            return false;
        }
        let saved_map: HashMap<&str, &SavedRemote> = prev_saved.iter().map(|s| (s.name.as_str(), s)).collect();
        let mut rt = self.runtime.write();
        let mut any = false;
        for (i, r) in self.remotes.iter().enumerate() {
            let Some(s) = saved_map.get(r.name.as_str()) else { continue };
            let want_fp = remote_fingerprint(r);
            if !s.fingerprint.is_empty() && s.fingerprint != want_fp {
                continue;
            }
            let Some(src_root) = find_remote_root(prev_idx, r.root_name.as_bytes()) else { continue };
            let fs = REMOTE_FS_BASE.saturating_add(i as u16);
            let new_root = dst.copy_remote_root_from(prev_idx, src_root, fs);
            let (files, folders) = count_subtree(dst, new_root);
            rt[i].etags = s.etags.clone();
            rt[i].files = files;
            rt[i].folders = folders;
            if files > 0 || folders > 0 {
                rt[i].state = "ready";
            }
            any = true;
        }
        any
    }

    /// Snapshot persisted folder etags for writing to `index.db`.
    pub fn saved(&self) -> Vec<SavedRemote> {
        let rt = self.runtime.read();
        self.remotes
            .iter()
            .enumerate()
            .map(|(i, r)| SavedRemote { name: r.name.clone(), fingerprint: remote_fingerprint(r), etags: rt[i].etags.clone() })
            .collect()
    }

    /// Update the live entry counts for `remote_idx` after `apply_sync`.
    pub fn update_counts(&self, remote_idx: usize, files: u64, folders: u64) {
        let mut rt = self.runtime.write();
        if let Some(st) = rt.get_mut(remote_idx) {
            st.files = files;
            st.folders = folders;
        }
    }

    /// Status summary included in the daemon's `status` JSON reply.
    pub fn status_json(&self) -> Vec<serde_json::Value> {
        let rt = self.runtime.read();
        self.remotes
            .iter()
            .enumerate()
            .map(|(i, r)| {
                let st = &rt[i];
                json!({
                    "name": r.name,
                    "kind": r.kind.as_str(),
                    "url": r.base_url,
                    "local_path": r.local_path.as_ref().map(|p| p.to_string_lossy().into_owned()),
                    "state": st.state,
                    "files": st.files,
                    "folders": st.folders,
                    "last_sync": st.last_sync,
                    "poll_secs": r.poll_interval_secs,
                    "read_only": r.read_only,
                    "error": st.error,
                })
            })
            .collect()
    }

    /// Start the background poller thread. `deliver` sends a [`SyncBatch`] to
    /// the platform indexer's channel and returns `false` once it closes.
    pub fn start(self: &Arc<Self>, deliver: impl Fn(SyncBatch) -> bool + Send + 'static) {
        if self.remotes.is_empty() {
            return;
        }
        let mut guard = self.worker.lock().unwrap();
        if guard.is_some() {
            return;
        }
        let mgr = self.clone();
        let handle = std::thread::Builder::new()
            .name("remote-sync".into())
            .spawn(move || mgr.poll_loop(deliver))
            .expect("spawn remote-sync");
        *guard = Some(handle);
    }

    /// Wake the background poller to check all remotes immediately.
    /// When `full` is true, cached folder etags are ignored and every folder
    /// is re-walked.
    pub fn trigger_poll(&self, full: bool) {
        if self.remotes.is_empty() {
            return;
        }
        let mut st = self.wake_lock.lock().unwrap();
        st.poll_now = true;
        if full {
            st.force_full = true;
        }
        self.wake_cv.notify_all();
    }

    /// Stop the background poller and wait for it to finish.
    pub fn stop(&self) {
        self.cancel.store(true, Ordering::Relaxed);
        {
            let mut st = self.wake_lock.lock().unwrap();
            st.stop = true;
            self.wake_cv.notify_all();
        }
        if let Some(h) = self.worker.lock().unwrap().take() {
            let _ = h.join();
        }
        if let Some(srv) = self.stream_server.lock().unwrap().take() {
            srv.stop();
        }
    }

    fn poll_loop(&self, deliver: impl Fn(SyncBatch) -> bool) {
        let agent = build_agent(false);
        // Run an initial check immediately on start.
        let mut initial = true;
        loop {
            let (stop, force_full, poll_now) = {
                let mut st = self.wake_lock.lock().unwrap();
                if st.stop || self.cancel.load(Ordering::Relaxed) {
                    break;
                }
                if !initial && !st.poll_now {
                    let wait = self.next_wait_duration();
                    let (guard, _) = self.wake_cv.wait_timeout(st, wait).unwrap();
                    st = guard;
                }
                if st.stop || self.cancel.load(Ordering::Relaxed) {
                    break;
                }
                let ff = st.force_full;
                let pn = st.poll_now;
                st.poll_now = false;
                st.force_full = false;
                (st.stop, ff, pn)
            };
            if stop {
                break;
            }
            let now = Instant::now();
            for i in 0..self.remotes.len() {
                if self.cancel.load(Ordering::Relaxed) {
                    return;
                }
                let due = {
                    let rt = self.runtime.read();
                    initial || poll_now || (self.remotes[i].poll_interval_secs > 0 && now >= rt[i].next_poll)
                };
                if !due {
                    continue;
                }
                if !self.sync_one(&agent, i, force_full, &deliver) {
                    return;
                }
            }
            initial = false;
        }
    }

    fn next_wait_duration(&self) -> Duration {
        let now = Instant::now();
        let rt = self.runtime.read();
        let mut min_wait = Duration::from_secs(3600);
        for (i, r) in self.remotes.iter().enumerate() {
            if r.poll_interval_secs == 0 {
                continue;
            }
            let due = rt[i].next_poll;
            if due <= now {
                return Duration::from_millis(50);
            }
            min_wait = min_wait.min(due.saturating_duration_since(now));
        }
        min_wait
    }

    fn sync_one(&self, agent: &ureq::Agent, i: usize, force_full: bool, deliver: &impl Fn(SyncBatch) -> bool) -> bool {
        let mut remote = self.remotes[i].clone();
        let prev_etags = {
            let mut rt = self.runtime.write();
            rt[i].state = "syncing";
            if let Some(p) = &rt[i].resolved_dav_path {
                apply_dav_path(&mut remote, p);
            }
            if force_full { HashMap::new() } else { rt[i].etags.clone() }
        };
        let t0 = Instant::now();
        let mut res = sync_remote(agent, &remote, &self.settings, &prev_etags, force_full, &self.cancel);
        // When a Nextcloud user authenticates with their email address, their
        // DAV path uses their Nextcloud user ID instead of their login email.
        // Auto-discover it via OCS if the initial DAV path returns HTTP 404.
        if let Err(ref e) = res {
            if remote.kind == RemoteKind::Nextcloud && e.contains("HTTP 404") {
                if let Ok(password) = remote.read_password() {
                    let auth = basic_auth_header(&remote.username, password.as_deref());
                    if let Some(discovered) = discover_nextcloud_dav_path(agent, &remote.base_url, auth.as_deref()) {
                        if discovered != remote.dav_path {
                            info!("remote {}: discovered Nextcloud DAV path {discovered}", remote.name);
                            apply_dav_path(&mut remote, &discovered);
                            self.runtime.write()[i].resolved_dav_path = Some(discovered);
                            res = sync_remote(agent, &remote, &self.settings, &prev_etags, force_full, &self.cancel);
                        }
                    }
                }
            }
        }
        let interval = Duration::from_secs(remote.poll_interval_secs.max(5));
        match res {
            Ok(Some((batch, new_etags))) => {
                let n_dirs = batch.dirs.len();
                let n_entries: usize = batch.dirs.iter().map(|d| d.entries.len()).sum();
                if !deliver(batch) {
                    return false;
                }
                let mut rt = self.runtime.write();
                rt[i].etags = new_etags;
                rt[i].state = "ready";
                rt[i].error = None;
                rt[i].last_sync = Some(unix_now());
                rt[i].next_poll = Instant::now() + interval;
                info!("remote {}: synced {} folders ({} entries) in {:.1}s", remote.name, n_dirs, n_entries, t0.elapsed().as_secs_f64());
            }
            Ok(None) => {
                let mut rt = self.runtime.write();
                rt[i].state = "ready";
                rt[i].error = None;
                rt[i].last_sync = Some(unix_now());
                rt[i].next_poll = Instant::now() + interval;
                debug!("remote {}: unchanged (etag match in {:.0}ms)", remote.name, t0.elapsed().as_secs_f64() * 1000.0);
            }
            Err(e) => {
                let mut rt = self.runtime.write();
                rt[i].state = "error";
                rt[i].error = Some(e.clone());
                rt[i].next_poll = Instant::now() + interval.min(Duration::from_secs(60));
                warn!("remote {}: {e}", remote.name);
            }
        }
        true
    }

    /// The remote called `remote_name`, with any discovered DAV path applied.
    fn resolved(&self, remote_name: &str) -> Result<ResolvedRemote, String> {
        let idx = *self.by_name.get(remote_name).ok_or_else(|| format!("unknown remote {remote_name:?}"))?;
        let mut remote = self.remotes[idx].clone();
        if let Some(p) = &self.runtime.read()[idx].resolved_dav_path {
            apply_dav_path(&mut remote, p);
        }
        Ok(remote)
    }

    /// Delete the file or folder at `rel_path` on the server (WebDAV DELETE;
    /// Nextcloud moves it to its trash bin), then check the remote for
    /// changes so the index drops it. Something already gone counts as done.
    pub fn delete(&self, remote_name: &str, rel_path: &str) -> Result<(), String> {
        let remote = self.resolved(remote_name)?;
        if remote.read_only {
            return Err(format!("deleting is turned off for {remote_name} (read_only = true in the [[remote]] settings)"));
        }
        let clean = validate_rel_path(rel_path)?;
        if clean.is_empty() {
            return Err(format!("refusing to delete the top folder of {remote_name}"));
        }
        let password = remote.read_password()?;
        let auth = basic_auth_header(&remote.username, password.as_deref());
        let url = format!("{}{}", remote.dav_url, percent_encode_path(&clean));
        let mut req = self.download_agent.delete(&url);
        if let Some(a) = &auth {
            req = req.header("Authorization", a);
        }
        let resp = req.call().map_err(|e| format_transport_error(e, self.settings.system))?;
        let status = resp.status().as_u16();
        let result = match status {
            200..=299 | 404 => Ok(()),
            401 => Err("the server did not accept the user name and password".to_string()),
            403 => Err(format!("the server does not allow deleting {remote_name}:/{clean}")),
            423 => Err(format!("{remote_name}:/{clean} is locked on the server (open or being synced elsewhere)")),
            _ => Err(format!("HTTP {status} deleting {remote_name}:/{clean}")),
        };
        if result.is_ok() {
            info!("remote {remote_name}: deleted /{clean}");
            self.trigger_poll(false);
        }
        result
    }

    /// Open a streaming HTTP GET for `rel_path` inside `remote_name`.
    pub fn open_download(&self, remote_name: &str, rel_path: &str) -> Result<DownloadStream, String> {
        let remote = self.resolved(remote_name)?;
        let clean = validate_rel_path(rel_path)?;
        let password = remote.read_password()?;
        let auth = basic_auth_header(&remote.username, password.as_deref());
        let url = format!("{}{}", remote.dav_url, percent_encode_path(&clean));
        let mut req = self.download_agent.get(&url);
        if let Some(a) = &auth {
            req = req.header("Authorization", a);
        }
        let resp = req.call().map_err(|e| format_transport_error(e, self.settings.system))?;
        let status = resp.status().as_u16();
        if status != 200 {
            return Err(format!("HTTP {status} downloading {remote_name}:/{clean}"));
        }
        let size = resp
            .headers()
            .get("content-length")
            .and_then(|v| v.to_str().ok())
            .and_then(|s| s.trim().parse::<u64>().ok());
        let mtime = resp
            .headers()
            .get("last-modified")
            .and_then(|v| v.to_str().ok())
            .and_then(parse_http_date);
        Ok(DownloadStream { size, mtime, reader: Box::new(resp.into_body().into_reader()) })
    }

    /// Mint (or reuse) a local HTTP/1.1 Range streaming URL for `rel_path`
    /// inside `remote_name`, starting speculative head + tail prefetch immediately.
    pub fn open_stream(
        &self,
        remote_name: &str,
        rel_path: &str,
        size_hint: Option<u64>,
        mtime_hint: Option<u32>,
    ) -> Result<crate::stream::StreamInfo, String> {
        let remote = self.resolved(remote_name)?;
        let clean = validate_rel_path(rel_path)?;
        let srv = {
            let mut guard = self.stream_server.lock().unwrap();
            if let Some(existing) = guard.as_ref() {
                existing.clone()
            } else {
                let created = crate::stream::StreamServer::start(self.settings.system)?;
                *guard = Some(created.clone());
                created
            }
        };
        srv.register(&remote, &clean, size_hint, mtime_hint)
    }

    /// Fetch a thumbnail image for `rel_path` inside `remote_name`.
    ///
    /// For Nextcloud remotes, queries the server's preview endpoint first so
    /// even multi-GB videos and huge photos return a small cached JPEG without
    /// downloading the file. Falls back to fetching small directly-decodable
    /// image files over WebDAV when the server has no preview endpoint.
    pub fn fetch_thumbnail(
        &self,
        remote_name: &str,
        rel_path: &str,
        size: u32,
        size_hint: Option<u64>,
    ) -> Result<ThumbnailData, String> {
        let remote = self.resolved(remote_name)?;
        let clean = validate_rel_path(rel_path)?;
        let px = size.clamp(32, 1920);
        let password = remote.read_password()?;
        let auth = basic_auth_header(&remote.username, password.as_deref());

        if remote.kind == RemoteKind::Nextcloud {
            // Nextcloud's /files/api/v1/thumbnail/{w}/{h}/ endpoint crops to the
            // requested w:h aspect ratio. Request 16:9 for videos so widescreen
            // clips are not cropped into a 1:1 square.
            let h = if is_video_ext(&clean) { (px * 9 / 16).max(32) } else { px };
            let url = format!(
                "{}/index.php/apps/files/api/v1/thumbnail/{px}/{h}/{}",
                remote.base_url,
                percent_encode_path(&clean)
            );
            let mut req = self.thumb_agent.get(&url).header("Accept", "image/*");
            if let Some(a) = &auth {
                req = req.header("Authorization", a);
            }
            if let Ok(resp) = req.call() {
                if resp.status().as_u16() == 200 {
                    let mime = resp
                        .headers()
                        .get("content-type")
                        .and_then(|v| v.to_str().ok())
                        .map(|s| s.split(';').next().unwrap_or("").trim().to_ascii_lowercase())
                        .unwrap_or_default();
                    if mime.starts_with("image/") {
                        let mut bytes = Vec::new();
                        if resp.into_body().into_reader().take((MAX_THUMBNAIL_BYTES + 1) as u64).read_to_end(&mut bytes).is_ok()
                            && !bytes.is_empty()
                            && bytes.len() <= MAX_THUMBNAIL_BYTES
                        {
                            return Ok(ThumbnailData { mime, bytes });
                        }
                    }
                }
            }
        }

        // Fallback for generic WebDAV (or Nextcloud when preview API returned
        // 404): fetch small raster/SVG images directly so the GUI can decode
        // and scale them.
        if is_direct_image_ext(&clean) && size_hint.is_none_or(|s| s > 0 && s <= MAX_RAW_IMAGE_THUMB_BYTES) {
            let url = format!("{}{}", remote.dav_url, percent_encode_path(&clean));
            let mut req = self.thumb_agent.get(&url);
            if let Some(a) = &auth {
                req = req.header("Authorization", a);
            }
            let resp = req.call().map_err(|e| format_transport_error(e, self.settings.system))?;
            if resp.status().as_u16() == 200 {
                let clen = resp
                    .headers()
                    .get("content-length")
                    .and_then(|v| v.to_str().ok())
                    .and_then(|s| s.trim().parse::<u64>().ok());
                if clen.is_none_or(|c| c <= MAX_RAW_IMAGE_THUMB_BYTES) {
                    let mime = resp
                        .headers()
                        .get("content-type")
                        .and_then(|v| v.to_str().ok())
                        .map(|s| s.split(';').next().unwrap_or("").trim().to_ascii_lowercase())
                        .unwrap_or_else(|| "application/octet-stream".into());
                    let mut bytes = Vec::new();
                    if resp
                        .into_body()
                        .into_reader()
                        .take(MAX_RAW_IMAGE_THUMB_BYTES + 1)
                        .read_to_end(&mut bytes)
                        .is_ok()
                        && !bytes.is_empty()
                        && (bytes.len() as u64) <= MAX_RAW_IMAGE_THUMB_BYTES
                    {
                        return Ok(ThumbnailData { mime, bytes });
                    }
                }
            }
        }

        Err("no preview available".into())
    }
}

fn is_direct_image_ext(path: &str) -> bool {
    let Some(ext) = path.rsplit('.').next() else { return false };
    matches!(
        ext.to_ascii_lowercase().as_str(),
        "jpg" | "jpeg" | "png" | "gif" | "bmp" | "webp" | "ico" | "svg"
    )
}

fn is_video_ext(path: &str) -> bool {
    let Some(ext) = path.rsplit('.').next() else { return false };
    matches!(
        ext.to_ascii_lowercase().as_str(),
        "mp4" | "m4v" | "mkv" | "webm" | "mov" | "avi" | "wmv" | "flv" | "ts" | "mts" | "m2ts" | "mpg" | "mpeg" | "ogv" | "3gp" | "asf" | "vob"
    )
}

/// Build the web URL for an item inside a remote (for "Open in Browser").
pub fn web_url(remote: &ResolvedRemote, rel_path: &str, is_dir: bool) -> String {
    let rel = rel_path.trim_matches('/');
    match remote.kind {
        RemoteKind::Nextcloud => {
            if is_dir {
                if rel.is_empty() {
                    format!("{}/apps/files/files?dir=/", remote.base_url)
                } else {
                    format!("{}/apps/files/files?dir=/{}", remote.base_url, percent_encode_path(rel))
                }
            } else {
                match rel.rsplit_once('/') {
                    Some((parent, name)) => format!(
                        "{}/apps/files/files?dir=/{}&scrollto={}",
                        remote.base_url,
                        percent_encode_path(parent),
                        percent_encode_component(name)
                    ),
                    None => format!("{}/apps/files/files?dir=/&scrollto={}", remote.base_url, percent_encode_component(rel)),
                }
            }
        }
        RemoteKind::Webdav => {
            if rel.is_empty() {
                remote.dav_url.clone()
            } else {
                format!("{}{}", remote.dav_url, percent_encode_path(rel))
            }
        }
    }
}

/// Resolve the optional local filesystem path corresponding to `rel_path` on `remote`.
pub fn local_path_for(remote: &ResolvedRemote, rel_path: &str) -> Option<String> {
    let base = remote.local_path.as_ref()?;
    let rel = rel_path.trim_matches('/');
    if rel.is_empty() {
        return Some(base.to_string_lossy().into_owned());
    }
    let mut p = PathBuf::from(base);
    for comp in rel.split('/').filter(|c| !c.is_empty()) {
        p.push(comp);
    }
    Some(p.to_string_lossy().into_owned())
}

// ---- applying a sync batch to Index -----------------------------------

/// Look up `(size, mtime)` for a remote file already present in `idx`,
/// avoiding an upstream `HEAD` round-trip when starting a stream.
pub fn lookup_remote_meta(idx: &Index, root_name: &[u8], rel_path: &str) -> Option<(u64, u32)> {
    let root_id = find_remote_root(idx, root_name)?;
    let id = resolve_under_root(idx, root_id, rel_path)?;
    if idx.is_dead(id) || idx.is_dir(id) {
        return None;
    }
    Some((idx.file_size(id), idx.mtime(id)))
}

fn find_remote_root(idx: &Index, root_name: &[u8]) -> Option<u32> {
    idx.roots().iter().copied().find(|&r| !idx.is_dead(r) && idx.is_remote(r) && idx.orig_name(r) == root_name)
}

fn count_subtree(idx: &Index, root_id: u32) -> (u64, u64) {
    let mut files = 0u64;
    let mut folders = 0u64;
    let mut stack = vec![root_id];
    while let Some(d) = stack.pop() {
        if idx.is_dead(d) || !idx.is_dir(d) {
            continue;
        }
        for &c in idx.children(d) {
            if idx.is_dead(c) {
                continue;
            }
            if idx.is_dir(c) {
                folders += 1;
                stack.push(c);
            } else {
                files += 1;
            }
        }
    }
    (files, folders)
}

/// Apply a [`SyncBatch`] to `idx` on the single-writer indexer thread.
/// Returns `(files, folders)` currently indexed under that remote root.
pub fn apply_sync(idx: &mut Index, batch: SyncBatch, touched: &mut Touched) -> (u64, u64) {
    let fs = REMOTE_FS_BASE.saturating_add(batch.remote_idx as u16);
    let root_id = match find_remote_root(idx, batch.root_name.as_bytes()) {
        Some(id) => id,
        None => idx.add_remote_root(batch.root_name.as_bytes(), fs),
    };
    let mut lower = Vec::new();
    for listing in batch.dirs {
        let Some(dir_id) = resolve_under_root(idx, root_id, &listing.relpath) else { continue };
        if idx.is_dead(dir_id) || !idx.is_dir(dir_id) {
            continue;
        }
        let mut by_name: HashMap<Vec<u8>, u32> = idx.children(dir_id).iter().map(|&c| (idx.orig_name(c).to_vec(), c)).collect();
        let mut added = false;
        for e in listing.entries {
            let name = e.name.as_bytes();
            lower.clear();
            lower_into(name, &mut lower);
            if let Some(cid) = by_name.remove(name) {
                let is_dir = idx.is_dir(cid);
                if is_dir == e.is_dir {
                    if idx.set_meta(cid, if e.is_dir { 0 } else { e.size }, e.mtime) {
                        touched.push(cid);
                    }
                    continue;
                }
                idx.remove_subtree(cid, touched);
            }
            let id = if e.is_dir {
                idx.add_dir(dir_id, name, &lower, F_REMOTE, e.mtime, fs, b"", false)
            } else {
                idx.add_file(dir_id, name, &lower, F_REMOTE, e.size, e.mtime, false)
            };
            touched.push(id);
            added = true;
        }
        for (_, gone_id) in by_name {
            idx.remove_subtree(gone_id, touched);
        }
        if added {
            idx.finish_children(dir_id);
        }
    }
    count_subtree(idx, root_id)
}

fn resolve_under_root(idx: &Index, root_id: u32, relpath: &str) -> Option<u32> {
    let mut cur = root_id;
    let mut lower = Vec::new();
    for comp in relpath.split('/').filter(|c| !c.is_empty()) {
        if !idx.is_dir(cur) || idx.is_dead(cur) {
            return None;
        }
        let b = comp.as_bytes();
        lower.clear();
        lower_into(b, &mut lower);
        cur = idx.child_by_name(cur, b, &lower)?;
    }
    Some(cur)
}

// ---- WebDAV / Nextcloud syncing ---------------------------------------

fn sync_remote(
    agent: &ureq::Agent,
    remote: &ResolvedRemote,
    settings: &Settings,
    saved_etags: &HashMap<String, String>,
    force_full: bool,
    cancel: &AtomicBool,
) -> Result<Option<(SyncBatch, HashMap<String, String>)>, String> {
    let password = remote.read_password()?;
    let auth = basic_auth_header(&remote.username, password.as_deref());

    // Fast path for Nextcloud: one Depth: 0 request checks the bubbling root etag.
    if remote.kind == RemoteKind::Nextcloud && !force_full {
        if let Some(prev_root) = saved_etags.get("") {
            if !prev_root.is_empty() {
                if let Some(cur_root) = propfind_etag(agent, &remote.dav_url, auth.as_deref(), settings.system)? {
                    if cur_root == *prev_root {
                        return Ok(None);
                    }
                }
            }
        }
    }

    // Bounded concurrent BFS walk over changed directories.
    struct QueueState {
        pending: VecDeque<String>,
        in_flight: usize,
        listings: Vec<RemoteDirListing>,
        new_etags: HashMap<String, String>,
        root_err: Option<String>,
    }

    let mut initial_etags = if force_full { HashMap::new() } else { saved_etags.clone() };
    if force_full {
        initial_etags.clear();
    }
    let state = Mutex::new(QueueState {
        pending: VecDeque::from([String::new()]),
        in_flight: 0,
        listings: Vec::new(),
        new_etags: initial_etags,
        root_err: None,
    });
    let cv = Condvar::new();
    let dav_path_dec = percent_decode(&remote.dav_path).trim_end_matches('/').to_string();

    std::thread::scope(|scope| {
        for _ in 0..remote.concurrency {
            scope.spawn(|| loop {
                let rel = {
                    let mut st = state.lock().unwrap();
                    loop {
                        if cancel.load(Ordering::Relaxed) || st.root_err.is_some() {
                            return;
                        }
                        if let Some(r) = st.pending.pop_front() {
                            st.in_flight += 1;
                            break r;
                        }
                        if st.in_flight == 0 {
                            return;
                        }
                        st = cv.wait(st).unwrap();
                    }
                };

                let url = if rel.is_empty() {
                    remote.dav_url.clone()
                } else {
                    format!("{}{}/", remote.dav_url, percent_encode_path(&rel))
                };
                let res = propfind_dir(agent, &url, auth.as_deref(), &dav_path_dec, &rel, settings.system);

                let mut st = state.lock().unwrap();
                st.in_flight -= 1;
                match res {
                    Ok((self_etag, raw_entries)) => {
                        if let Some(et) = self_etag {
                            st.new_etags.insert(rel.clone(), et);
                        }
                        let mut kept = Vec::with_capacity(raw_entries.len());
                        let mut live_subdirs = HashSet::new();
                        let mut lower = Vec::new();
                        for e in raw_entries {
                            let child_rel = if rel.is_empty() { e.name.clone() } else { format!("{rel}/{}", e.name) };
                            if remote.is_excluded_rel(&child_rel) {
                                continue;
                            }
                            let check_name: &[u8] = if cfg!(windows) {
                                lower.clear();
                                lower_into(e.name.as_bytes(), &mut lower);
                                &lower
                            } else {
                                e.name.as_bytes()
                            };
                            if settings.is_excluded_name(check_name) {
                                continue;
                            }
                            if e.is_dir {
                                live_subdirs.insert(child_rel.clone());
                                let unchanged = remote.kind == RemoteKind::Nextcloud
                                    && !force_full
                                    && !e.etag.is_empty()
                                    && saved_etags.get(&child_rel).is_some_and(|prev| prev == &e.etag);
                                if !unchanged {
                                    st.pending.push_back(child_rel);
                                }
                            }
                            kept.push(e);
                        }
                        // Drop cached etags for subtrees removed from this directory.
                        let prefix = if rel.is_empty() { String::new() } else { format!("{rel}/") };
                        st.new_etags.retain(|k, _| {
                            if k == &rel {
                                return true;
                            }
                            let Some(rest) = k.strip_prefix(&prefix) else { return true };
                            if rest.is_empty() {
                                return true;
                            }
                            let first = rest.split('/').next().unwrap_or("");
                            let immediate = if rel.is_empty() { first.to_string() } else { format!("{rel}/{first}") };
                            live_subdirs.contains(&immediate)
                        });
                        st.listings.push(RemoteDirListing { relpath: rel, entries: kept });
                    }
                    Err(e) => {
                        if rel.is_empty() {
                            st.root_err = Some(e);
                        } else {
                            warn!("remote {}: skipping folder {rel:?}: {e}", remote.name);
                        }
                    }
                }
                cv.notify_all();
            });
        }
    });

    if cancel.load(Ordering::Relaxed) {
        return Err("cancelled".into());
    }
    let mut st = state.into_inner().unwrap();
    if let Some(err) = st.root_err {
        return Err(err);
    }
    // Sort parent-before-child so every subfolder exists when its listing applies.
    st.listings.sort_by(|a, b| {
        let da = if a.relpath.is_empty() { 0 } else { a.relpath.matches('/').count() + 1 };
        let db = if b.relpath.is_empty() { 0 } else { b.relpath.matches('/').count() + 1 };
        da.cmp(&db).then_with(|| a.relpath.cmp(&b.relpath))
    });
    let remote_idx = 0; // filled in by caller? Let's pass index cleanly below.
    let _ = remote_idx;
    Ok(Some((
        SyncBatch {
            remote_idx: find_remote_index(settings, &remote.name),
            root_name: remote.root_name.clone(),
            full: force_full,
            dirs: st.listings,
        },
        st.new_etags,
    )))
}

fn apply_dav_path(remote: &mut ResolvedRemote, dav_path: &str) {
    let origin = remote.dav_url.strip_suffix(&remote.dav_path).unwrap_or(&remote.base_url).to_string();
    remote.dav_path = dav_path.to_string();
    remote.dav_url = format!("{origin}{dav_path}");
}

/// Ask Nextcloud's OCS user endpoint for the authenticated user's canonical ID,
/// returning `/remote.php/dav/files/<encoded-id>/` when available.
fn discover_nextcloud_dav_path(agent: &ureq::Agent, base_url: &str, auth: Option<&str>) -> Option<String> {
    let url = format!("{base_url}/ocs/v2.php/cloud/user?format=json");
    let mut req = agent.get(&url).header("OCS-APIRequest", "true");
    if let Some(a) = auth {
        req = req.header("Authorization", a);
    }
    let resp = req.call().ok()?;
    if resp.status().as_u16() != 200 {
        return None;
    }
    let text = resp.into_body().read_to_string().ok()?;
    let v: serde_json::Value = serde_json::from_str(&text).ok()?;
    let id = v["ocs"]["data"]["id"].as_str()?;
    if id.is_empty() {
        return None;
    }
    let base_path = match base_url.strip_prefix("https://").or_else(|| base_url.strip_prefix("http://")) {
        Some(rest) => match rest.find('/') {
            Some(i) => rest[i..].trim_end_matches('/'),
            None => "",
        },
        None => "",
    };
    Some(format!("{base_path}/remote.php/dav/files/{}/", percent_encode_component(id)))
}

fn find_remote_index(settings: &Settings, name: &str) -> usize {
    settings.remotes.iter().position(|r| r.name == name).unwrap_or(0)
}

fn propfind_etag(agent: &ureq::Agent, url: &str, auth: Option<&str>, system: bool) -> Result<Option<String>, String> {
    let xml = send_propfind(agent, url, auth, "0", PROPFIND_ETAG_ONLY, system)?;
    let parsed = parse_multistatus(&xml)?;
    Ok(parsed.into_iter().find_map(|r| if r.etag.is_empty() { None } else { Some(r.etag) }))
}

fn propfind_dir(
    agent: &ureq::Agent,
    url: &str,
    auth: Option<&str>,
    dav_path_dec: &str,
    dir_rel: &str,
    system: bool,
) -> Result<(Option<String>, Vec<RemoteEntry>), String> {
    let xml = send_propfind(agent, url, auth, "1", PROPFIND_BODY, system)?;
    let responses = parse_multistatus(&xml)?;
    let mut self_etag = None;
    let mut entries = Vec::new();
    let dir_prefix = if dir_rel.is_empty() { String::new() } else { format!("{dir_rel}/") };

    for r in responses {
        let Some(rel) = href_to_relpath(&r.href, dav_path_dec) else { continue };
        if rel == dir_rel {
            if !r.etag.is_empty() {
                self_etag = Some(r.etag);
            }
            continue;
        }
        let name = if dir_rel.is_empty() {
            if rel.is_empty() || rel.contains('/') {
                continue;
            }
            rel
        } else {
            let Some(rest) = rel.strip_prefix(&dir_prefix) else { continue };
            if rest.is_empty() || rest.contains('/') {
                continue;
            }
            rest.to_string()
        };
        if name == "." || name == ".." {
            continue;
        }
        entries.push(RemoteEntry {
            name,
            is_dir: r.is_dir,
            size: if r.is_dir { 0 } else { r.size },
            mtime: r.mtime,
            etag: r.etag,
        });
    }
    Ok((self_etag, entries))
}

fn send_propfind(agent: &ureq::Agent, url: &str, auth: Option<&str>, depth: &str, body: &str, system: bool) -> Result<String, String> {
    let method = ureq::http::Method::from_bytes(b"PROPFIND").map_err(|e| e.to_string())?;
    let mut builder = ureq::http::Request::builder()
        .method(method)
        .uri(url)
        .header("Depth", depth)
        .header("Content-Type", "application/xml; charset=utf-8");
    if let Some(a) = auth {
        builder = builder.header("Authorization", a);
    }
    let req = builder.body(body).map_err(|e| format!("building WebDAV request: {e}"))?;
    let resp = agent.run(req).map_err(|e| format_transport_error(e, system))?;
    let status = resp.status().as_u16();
    if status != 207 && status != 200 {
        return Err(match status {
            401 => "authentication failed (HTTP 401 — check username / app password)".into(),
            403 => "access denied (HTTP 403)".into(),
            404 => format!("not found (HTTP 404 at {url})"),
            _ => format!("WebDAV PROPFIND returned HTTP {status}"),
        });
    }
    resp.into_body().read_to_string().map_err(|e| format!("reading WebDAV response: {e}"))
}

pub(crate) fn format_transport_error(e: ureq::Error, system: bool) -> String {
    let msg = e.to_string();
    #[cfg(target_os = "linux")]
    if system && (msg.contains("unreachable") || msg.contains("Permission denied") || msg.contains("Address family") || msg.contains("failed to lookup")) {
        return format!(
            "{msg} (hint: if running the Linux systemd service, enable outbound network in /etc/systemd/system/trawlrd.service.d/remote.conf)"
        );
    }
    let _ = system;
    msg
}

// ---- WebDAV XML parsing -----------------------------------------------

struct RawResponse {
    href: String,
    is_dir: bool,
    size: u64,
    mtime: u32,
    etag: String,
}

fn local_name(raw: &[u8]) -> &[u8] {
    match raw.iter().rposition(|&b| b == b':') {
        Some(i) => &raw[i + 1..],
        None => raw,
    }
}

fn parse_multistatus(xml: &str) -> Result<Vec<RawResponse>, String> {
    let mut reader = Reader::from_str(xml);
    reader.config_mut().trim_text(false);
    let mut out = Vec::new();
    let mut in_response = false;
    let mut in_propstat = false;
    let mut in_resourcetype = false;

    let mut cur_href = String::new();
    let mut cur_is_dir = false;
    let mut cur_size: Option<u64> = None;
    let mut cur_oc_size: Option<u64> = None;
    let mut cur_mtime = 0u32;
    let mut cur_etag = String::new();

    // Per-propstat fields (only committed if <status> is 200 OK).
    let mut ps_status = String::new();
    let mut ps_is_dir = false;
    let mut ps_size: Option<u64> = None;
    let mut ps_oc_size: Option<u64> = None;
    let mut ps_mtime: Option<u32> = None;
    let mut ps_etag: Option<String> = None;

    let mut text_target: Option<&'static str> = None;
    let mut text_buf = String::new();

    loop {
        match reader.read_event() {
            Ok(Event::Start(e)) => {
                let qn = e.name();
                let tag = local_name(qn.as_ref());
                if tag.eq_ignore_ascii_case(b"response") {
                    in_response = true;
                    cur_href.clear();
                    cur_is_dir = false;
                    cur_size = None;
                    cur_oc_size = None;
                    cur_mtime = 0;
                    cur_etag.clear();
                } else if in_response && tag.eq_ignore_ascii_case(b"propstat") {
                    in_propstat = true;
                    ps_status.clear();
                    ps_is_dir = false;
                    ps_size = None;
                    ps_oc_size = None;
                    ps_mtime = None;
                    ps_etag = None;
                } else if in_response && !in_propstat && tag.eq_ignore_ascii_case(b"href") {
                    text_target = Some("href");
                    text_buf.clear();
                } else if in_propstat {
                    if tag.eq_ignore_ascii_case(b"status") {
                        text_target = Some("status");
                        text_buf.clear();
                    } else if tag.eq_ignore_ascii_case(b"resourcetype") {
                        in_resourcetype = true;
                    } else if in_resourcetype && tag.eq_ignore_ascii_case(b"collection") {
                        ps_is_dir = true;
                    } else if tag.eq_ignore_ascii_case(b"getcontentlength") {
                        text_target = Some("len");
                        text_buf.clear();
                    } else if tag.eq_ignore_ascii_case(b"size") {
                        text_target = Some("ocsize");
                        text_buf.clear();
                    } else if tag.eq_ignore_ascii_case(b"getlastmodified") {
                        text_target = Some("mtime");
                        text_buf.clear();
                    } else if tag.eq_ignore_ascii_case(b"getetag") {
                        text_target = Some("etag");
                        text_buf.clear();
                    }
                }
            }
            Ok(Event::Empty(e)) => {
                let qn = e.name();
                let tag = local_name(qn.as_ref());
                if in_propstat && in_resourcetype && tag.eq_ignore_ascii_case(b"collection") {
                    ps_is_dir = true;
                }
            }
            Ok(Event::Text(e)) => {
                if text_target.is_some() {
                    if let Ok(s) = e.decode() {
                        text_buf.push_str(&s);
                    }
                }
            }
            Ok(Event::GeneralRef(e)) => {
                if text_target.is_some() {
                    if let Ok(s) = e.decode() {
                        if let Some(ch) = decode_xml_entity(&s) {
                            text_buf.push(ch);
                        }
                    }
                }
            }
            Ok(Event::CData(e)) => {
                if text_target.is_some() {
                    text_buf.push_str(&String::from_utf8_lossy(e.as_ref()));
                }
            }
            Ok(Event::End(e)) => {
                let qn = e.name();
                let tag = local_name(qn.as_ref());
                if let Some(target) = text_target.take() {
                    let val = text_buf.trim();
                    match target {
                        "href" => cur_href = val.to_string(),
                        "status" => ps_status = val.to_string(),
                        "len" => ps_size = val.parse::<u64>().ok(),
                        "ocsize" => ps_oc_size = val.parse::<u64>().ok(),
                        "mtime" => ps_mtime = parse_http_date(val),
                        "etag" => ps_etag = Some(clean_etag(val)),
                        _ => {}
                    }
                    text_buf.clear();
                }
                if tag.eq_ignore_ascii_case(b"resourcetype") {
                    in_resourcetype = false;
                } else if tag.eq_ignore_ascii_case(b"propstat") && in_propstat {
                    in_propstat = false;
                    // Commit properties only from HTTP 200 propstats.
                    if ps_status.is_empty() || ps_status.contains(" 200 ") || ps_status.ends_with(" 200") {
                        if ps_is_dir {
                            cur_is_dir = true;
                        }
                        if ps_size.is_some() {
                            cur_size = ps_size;
                        }
                        if ps_oc_size.is_some() {
                            cur_oc_size = ps_oc_size;
                        }
                        if let Some(m) = ps_mtime {
                            cur_mtime = m;
                        }
                        if let Some(et) = ps_etag.take() {
                            if !et.is_empty() {
                                cur_etag = et;
                            }
                        }
                    }
                } else if tag.eq_ignore_ascii_case(b"response") && in_response {
                    in_response = false;
                    if !cur_href.is_empty() {
                        out.push(RawResponse {
                            href: std::mem::take(&mut cur_href),
                            is_dir: cur_is_dir,
                            size: cur_size.or(cur_oc_size).unwrap_or(0),
                            mtime: cur_mtime,
                            etag: std::mem::take(&mut cur_etag),
                        });
                    }
                }
            }
            Ok(Event::Eof) => break,
            Err(e) => return Err(format!("parsing WebDAV XML: {e}")),
            _ => {}
        }
    }
    Ok(out)
}

fn decode_xml_entity(name: &str) -> Option<char> {
    match name {
        "amp" => Some('&'),
        "lt" => Some('<'),
        "gt" => Some('>'),
        "quot" => Some('"'),
        "apos" => Some('\''),
        _ => {
            let rest = name.strip_prefix('#')?;
            let code = if let Some(hex) = rest.strip_prefix('x').or_else(|| rest.strip_prefix('X')) {
                u32::from_str_radix(hex, 16).ok()?
            } else {
                rest.parse::<u32>().ok()?
            };
            char::from_u32(code)
        }
    }
}

fn clean_etag(s: &str) -> String {
    let s = s.trim();
    let s = s.strip_prefix("W/").unwrap_or(s);
    s.trim_matches('"').to_string()
}

fn href_to_relpath(href: &str, dav_path_dec: &str) -> Option<String> {
    // Strip scheme + authority if server returned an absolute URL.
    let path_part = if let Some(rest) = href.strip_prefix("https://").or_else(|| href.strip_prefix("http://")) {
        match rest.find('/') {
            Some(i) => &rest[i..],
            None => "/",
        }
    } else {
        href
    };
    let path_part = path_part.split(['?', '#']).next().unwrap_or(path_part);
    let dec = percent_decode(path_part);
    let trimmed = dec.trim_end_matches('/');
    if trimmed == dav_path_dec {
        return Some(String::new());
    }
    let rest = if dav_path_dec.is_empty() {
        trimmed.strip_prefix('/')?
    } else {
        let after = trimmed.strip_prefix(dav_path_dec)?;
        after.strip_prefix('/')?
    };
    Some(rest.trim_matches('/').to_string())
}

// ---- helpers: URL encoding, Base64, HTTP dates, validation ------------

pub fn validate_rel_path(rel: &str) -> Result<String, String> {
    if rel.is_empty() || rel.contains('\0') || rel.contains('\\') || rel.starts_with('/') {
        return Err("invalid remote file path".into());
    }
    let clean = rel.trim_end_matches('/');
    if clean.is_empty() {
        return Err("remote file path cannot be empty".into());
    }
    for comp in clean.split('/') {
        if comp.is_empty() || comp == "." || comp == ".." {
            return Err("invalid remote file path".into());
        }
    }
    Ok(clean.to_string())
}

pub fn percent_encode_component(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    for b in s.bytes() {
        if b.is_ascii_alphanumeric() || matches!(b, b'-' | b'.' | b'_' | b'~') {
            out.push(b as char);
        } else {
            const HEX: &[u8; 16] = b"0123456789ABCDEF";
            out.push('%');
            out.push(HEX[(b >> 4) as usize] as char);
            out.push(HEX[(b & 0xF) as usize] as char);
        }
    }
    out
}

pub fn percent_encode_path(rel: &str) -> String {
    rel.split('/').filter(|c| !c.is_empty()).map(percent_encode_component).collect::<Vec<_>>().join("/")
}

pub fn percent_decode(s: &str) -> String {
    let bytes = s.as_bytes();
    let mut out = Vec::with_capacity(bytes.len());
    let mut i = 0;
    while i < bytes.len() {
        if bytes[i] == b'%' && i + 2 < bytes.len() {
            if let (Some(hi), Some(lo)) = (hex_val(bytes[i + 1]), hex_val(bytes[i + 2])) {
                out.push((hi << 4) | lo);
                i += 3;
                continue;
            }
        }
        out.push(bytes[i]);
        i += 1;
    }
    String::from_utf8_lossy(&out).into_owned()
}

fn hex_val(b: u8) -> Option<u8> {
    match b {
        b'0'..=b'9' => Some(b - b'0'),
        b'a'..=b'f' => Some(b - b'a' + 10),
        b'A'..=b'F' => Some(b - b'A' + 10),
        _ => None,
    }
}

pub(crate) fn basic_auth_header(username: &str, password: Option<&str>) -> Option<String> {
    if username.is_empty() && password.is_none() {
        return None;
    }
    let raw = format!("{username}:{}", password.unwrap_or(""));
    Some(format!("Basic {}", base64_encode(raw.as_bytes())))
}

pub(crate) fn base64_encode(input: &[u8]) -> String {
    const TABLE: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let mut out = String::with_capacity(input.len().div_ceil(3) * 4);
    for chunk in input.chunks(3) {
        let b0 = chunk[0] as u32;
        let b1 = chunk.get(1).copied().unwrap_or(0) as u32;
        let b2 = chunk.get(2).copied().unwrap_or(0) as u32;
        let n = (b0 << 16) | (b1 << 8) | b2;
        out.push(TABLE[((n >> 18) & 63) as usize] as char);
        out.push(TABLE[((n >> 12) & 63) as usize] as char);
        out.push(if chunk.len() > 1 { TABLE[((n >> 6) & 63) as usize] as char } else { '=' });
        out.push(if chunk.len() > 2 { TABLE[(n & 63) as usize] as char } else { '=' });
    }
    out
}

/// Parse RFC 7231 IMF-fixdate (`"Sat, 26 Dec 2026 17:27:00 GMT"`) or ISO 8601
/// UTC timestamps into Unix seconds clamped to `u32`.
pub fn parse_http_date(s: &str) -> Option<u32> {
    let s = s.trim();
    // RFC 7231: "Day, DD Mon YYYY HH:MM:SS GMT"
    if let Some((_, rest)) = s.split_once(',') {
        let parts: Vec<&str> = rest.split_whitespace().collect();
        if parts.len() >= 4 {
            let day: u32 = parts[0].parse().ok()?;
            let mon: u32 = match parts[1].to_ascii_lowercase().as_str() {
                "jan" => 1,
                "feb" => 2,
                "mar" => 3,
                "apr" => 4,
                "may" => 5,
                "jun" => 6,
                "jul" => 7,
                "aug" => 8,
                "sep" => 9,
                "oct" => 10,
                "nov" => 11,
                "dec" => 12,
                _ => return None,
            };
            let year: i64 = parts[2].parse().ok()?;
            let (h, m, sec) = parse_hms(parts[3])?;
            return to_unix(year, mon, day, h, m, sec);
        }
    }
    // ISO 8601 fallback: "YYYY-MM-DDTHH:MM:SSZ"
    if s.len() >= 19 && (s.as_bytes()[10] == b'T' || s.as_bytes()[10] == b' ') {
        let year: i64 = s[0..4].parse().ok()?;
        let mon: u32 = s[5..7].parse().ok()?;
        let day: u32 = s[8..10].parse().ok()?;
        let (h, m, sec) = parse_hms(&s[11..19])?;
        return to_unix(year, mon, day, h, m, sec);
    }
    None
}

fn parse_hms(s: &str) -> Option<(u32, u32, u32)> {
    let mut it = s.split(':');
    let h: u32 = it.next()?.parse().ok()?;
    let m: u32 = it.next()?.parse().ok()?;
    let sec: u32 = it.next()?.split('.').next()?.parse().ok()?;
    if h > 23 || m > 59 || sec > 60 {
        return None;
    }
    Some((h, m, sec.min(59)))
}

fn to_unix(year: i64, month: u32, day: u32, h: u32, m: u32, sec: u32) -> Option<u32> {
    if !(1..=12).contains(&month) || !(1..=31).contains(&day) {
        return None;
    }
    // Howard Hinnant's civil_from_days inverse: days since 1970-01-01.
    let y = year - if month <= 2 { 1 } else { 0 };
    let era = if y >= 0 { y } else { y - 399 } / 400;
    let yoe = (y - era * 400) as u64;
    let mp = if month > 2 { month - 3 } else { month + 9 } as u64;
    let doy = (153 * mp + 2) / 5 + day as u64 - 1;
    let doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    let days = era * 146097 + doe as i64 - 719468;
    let secs = days * 86400 + h as i64 * 3600 + m as i64 * 60 + sec as i64;
    Some(clamp_mtime(secs))
}

fn unix_now() -> u64 {
    SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_secs()).unwrap_or(0)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::{BufRead, BufReader, Write};
    use std::net::TcpListener;
    use std::sync::atomic::AtomicUsize;

    use crate::config::{Overrides, Settings};

    #[test]
    fn http_date_and_encoding() {
        // 2026-12-26 17:27:00 UTC
        let ts = parse_http_date("Sat, 26 Dec 2026 17:27:00 GMT").unwrap();
        assert_eq!(ts, 1798306020);
        assert_eq!(parse_http_date("2026-12-26T17:27:00Z").unwrap(), 1798306020);
        assert_eq!(parse_http_date("Thu, 01 Jan 1970 00:00:00 GMT").unwrap(), 0);
        assert_eq!(percent_encode_component("Alice Smith"), "Alice%20Smith");
        assert_eq!(percent_decode("Old%20HDD%20(2024)/Tom%20%26%20Jerry.mp4"), "Old HDD (2024)/Tom & Jerry.mp4");
        assert_eq!(base64_encode(b"user:pass"), "dXNlcjpwYXNz");
    }

    #[test]
    fn propfind_xml_handles_entities_and_namespaces() {
        let xml = r#"<?xml version="1.0"?>
        <d:multistatus xmlns:d="DAV:" xmlns:oc="http://owncloud.org/ns">
          <d:response>
            <d:href>/remote.php/dav/files/Alice%20Smith/</d:href>
            <d:propstat>
              <d:prop>
                <d:resourcetype><d:collection/></d:resourcetype>
                <d:getetag>"root-etag-1"</d:getetag>
              </d:prop>
              <d:status>HTTP/1.1 200 OK</d:status>
            </d:propstat>
          </d:response>
          <d:response>
            <d:href>/remote.php/dav/files/Alice%20Smith/Tom%20%26%20Jerry&#39;s%20Clip.mp4</d:href>
            <d:propstat>
              <d:prop>
                <d:resourcetype/>
                <d:getcontentlength>42000</d:getcontentlength>
                <d:getlastmodified>Sat, 26 Dec 2026 17:27:00 GMT</d:getlastmodified>
                <d:getetag>"file-etag"</d:getetag>
              </d:prop>
              <d:status>HTTP/1.1 200 OK</d:status>
            </d:propstat>
            <d:propstat>
              <d:prop><oc:size/></d:prop>
              <d:status>HTTP/1.1 404 Not Found</d:status>
            </d:propstat>
          </d:response>
          <d:response>
            <d:href>/remote.php/dav/files/Alice%20Smith/Videos/</d:href>
            <d:propstat>
              <d:prop>
                <d:resourcetype><d:collection/></d:resourcetype>
                <d:getlastmodified>Sat, 26 Dec 2026 17:27:00 GMT</d:getlastmodified>
                <d:getetag>"vid-etag-1"</d:getetag>
              </d:prop>
              <d:status>HTTP/1.1 200 OK</d:status>
            </d:propstat>
          </d:response>
        </d:multistatus>"#;

        let parsed = parse_multistatus(xml).unwrap();
        assert_eq!(parsed.len(), 3);
        assert_eq!(parsed[0].etag, "root-etag-1");
        assert!(parsed[0].is_dir);
        assert_eq!(parsed[1].href, "/remote.php/dav/files/Alice%20Smith/Tom%20%26%20Jerry's%20Clip.mp4");
        assert_eq!(parsed[1].size, 42000);
        assert!(!parsed[1].is_dir);
        assert!(parsed[2].is_dir);
        assert_eq!(parsed[2].etag, "vid-etag-1");
    }

    /// Minimal HTTP/1.1 mock Nextcloud WebDAV server for end-to-end sync,
    /// etag-skipping, and streaming download tests.
    struct MockWebDav {
        addr: String,
        stop: Arc<AtomicBool>,
        requests: Arc<AtomicUsize>,
        state: Arc<Mutex<MockTree>>,
        handle: Option<std::thread::JoinHandle<()>>,
    }

    struct MockTree {
        root_etag: String,
        videos_etag: String,
        docs_etag: String,
        extra_file: Option<(String, Vec<u8>)>,
    }

    impl Drop for MockWebDav {
        fn drop(&mut self) {
            self.stop.store(true, Ordering::Relaxed);
            let _ = std::net::TcpStream::connect(&self.addr);
            if let Some(h) = self.handle.take() {
                let _ = h.join();
            }
        }
    }

    impl MockWebDav {
        fn start() -> Self {
            let listener = TcpListener::bind("127.0.0.1:0").unwrap();
            let addr = listener.local_addr().unwrap().to_string();
            let stop = Arc::new(AtomicBool::new(false));
            let requests = Arc::new(AtomicUsize::new(0));
            let state = Arc::new(Mutex::new(MockTree {
                root_etag: "root-1".into(),
                videos_etag: "vid-1".into(),
                docs_etag: "doc-1".into(),
                extra_file: None,
            }));
            let (s_stop, s_req, s_state) = (stop.clone(), requests.clone(), state.clone());
            let handle = std::thread::spawn(move || {
                for conn in listener.incoming() {
                    if s_stop.load(Ordering::Relaxed) {
                        break;
                    }
                    let Ok(mut stream) = conn else { continue };
                    let mut reader = BufReader::new(stream.try_clone().unwrap());
                    let mut first = String::new();
                    if reader.read_line(&mut first).unwrap_or(0) == 0 {
                        continue;
                    }
                    let mut parts = first.split_whitespace();
                    let method = parts.next().unwrap_or("").to_string();
                    let path = parts.next().unwrap_or("").to_string();
                    let mut depth = String::new();
                    let mut auth_ok = false;
                    let mut content_len = 0usize;
                    loop {
                        let mut line = String::new();
                        if reader.read_line(&mut line).unwrap_or(0) == 0 || line == "\r\n" || line == "\n" {
                            break;
                        }
                        if let Some((k, v)) = line.split_once(':') {
                            if k.eq_ignore_ascii_case("depth") {
                                depth = v.trim().to_string();
                            } else if k.eq_ignore_ascii_case("authorization") {
                                auth_ok = v.trim() == format!("Basic {}", base64_encode(b"Alice Smith:secret-app-pw"));
                            } else if k.eq_ignore_ascii_case("content-length") {
                                content_len = v.trim().parse().unwrap_or(0);
                            }
                        }
                    }
                    if content_len > 0 {
                        let mut sink = vec![0u8; content_len];
                        let _ = reader.read_exact(&mut sink);
                    }
                    s_req.fetch_add(1, Ordering::Relaxed);
                    if !auth_ok {
                        let _ = stream.write_all(b"HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                        continue;
                    }
                    let tree = s_state.lock().unwrap();
                    if method == "GET" {
                        if path == "/index.php/apps/files/api/v1/thumbnail/256/144/Videos/clip.mp4" {
                            let body = b"\xff\xd8\xff\xe0fake-jpeg-thumb";
                            let hdr = format!(
                                "HTTP/1.1 200 OK\r\nContent-Type: image/jpeg\r\nContent-Length: {}\r\nConnection: close\r\n\r\n",
                                body.len()
                            );
                            let _ = stream.write_all(hdr.as_bytes());
                            let _ = stream.write_all(body);
                            continue;
                        }
                        let body: Option<Vec<u8>> = if path.ends_with("/Videos/clip.mp4") {
                            Some(b"hello-video-bytes-12345".to_vec())
                        } else if path.ends_with("/Docs/photo.png") {
                            Some(b"\x89PNG\r\n\x1a\nraw-png".to_vec())
                        } else if let Some((name, data)) = &tree.extra_file {
                            if path.ends_with(&format!("/Docs/{}", percent_encode_component(name))) {
                                Some(data.clone())
                            } else {
                                None
                            }
                        } else {
                            None
                        };
                        if let Some(b) = body {
                            let ct = if path.ends_with(".png") { "image/png" } else { "application/octet-stream" };
                            let hdr = format!(
                                "HTTP/1.1 200 OK\r\nContent-Type: {ct}\r\nContent-Length: {}\r\nLast-Modified: Sat, 26 Dec 2026 17:27:00 GMT\r\nConnection: close\r\n\r\n",
                                b.len()
                            );
                            let _ = stream.write_all(hdr.as_bytes());
                            let _ = stream.write_all(&b);
                        } else {
                            let _ = stream.write_all(b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                        }
                        continue;
                    }
                    let base = "/remote.php/dav/files/Alice%20Smith";
                    let xml = if path == format!("{base}/") {
                        if depth == "0" {
                            format!(
                                r#"<?xml version="1.0"?><d:multistatus xmlns:d="DAV:"><d:response><d:href>{base}/</d:href><d:propstat><d:prop><d:getetag>"{}"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>"#,
                                tree.root_etag
                            )
                        } else {
                            format!(
                                r#"<?xml version="1.0"?><d:multistatus xmlns:d="DAV:">
                                <d:response><d:href>{base}/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"{}"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>
                                <d:response><d:href>{base}/Videos/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"{}"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>
                                <d:response><d:href>{base}/Docs/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"{}"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>
                                <d:response><d:href>{base}/Excluded/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"ex-1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>
                                </d:multistatus>"#,
                                tree.root_etag, tree.videos_etag, tree.docs_etag
                            )
                        }
                    } else if path == format!("{base}/Videos/") {
                        format!(
                            r#"<?xml version="1.0"?><d:multistatus xmlns:d="DAV:">
                            <d:response><d:href>{base}/Videos/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"{}"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>
                            <d:response><d:href>{base}/Videos/clip.mp4</d:href><d:propstat><d:prop><d:getcontentlength>23</d:getcontentlength><d:getlastmodified>Sat, 26 Dec 2026 17:27:00 GMT</d:getlastmodified><d:getetag>"c1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>
                            </d:multistatus>"#,
                            tree.videos_etag
                        )
                    } else if path == format!("{base}/Docs/") {
                        let extra = match &tree.extra_file {
                            Some((name, data)) => format!(
                                r#"<d:response><d:href>{base}/Docs/{}</d:href><d:propstat><d:prop><d:getcontentlength>{}</d:getcontentlength><d:getlastmodified>Sat, 26 Dec 2026 17:27:00 GMT</d:getlastmodified><d:getetag>"e2"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>"#,
                                percent_encode_component(name),
                                data.len()
                            ),
                            None => String::new(),
                        };
                        format!(
                            r#"<?xml version="1.0"?><d:multistatus xmlns:d="DAV:">
                            <d:response><d:href>{base}/Docs/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"{}"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>
                            <d:response><d:href>{base}/Docs/notes.txt</d:href><d:propstat><d:prop><d:getcontentlength>10</d:getcontentlength><d:getlastmodified>Sat, 26 Dec 2026 17:27:00 GMT</d:getlastmodified><d:getetag>"n1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>
                            {extra}
                            </d:multistatus>"#,
                            tree.docs_etag
                        )
                    } else {
                        let _ = stream.write_all(b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                        continue;
                    };
                    let hdr = format!(
                        "HTTP/1.1 207 Multi-Status\r\nContent-Type: application/xml\r\nContent-Length: {}\r\nConnection: close\r\n\r\n",
                        xml.len()
                    );
                    let _ = stream.write_all(hdr.as_bytes());
                    let _ = stream.write_all(xml.as_bytes());
                }
            });
            MockWebDav { addr, stop, requests, state, handle: Some(handle) }
        }
    }

    #[test]
    fn incremental_etag_sync_and_download() {
        let srv = MockWebDav::start();
        let tmp = std::env::temp_dir().join(format!("trawlr-remote-test-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&tmp);
        std::fs::create_dir_all(&tmp).unwrap();
        let pw_file = tmp.join("nc.pass");
        std::fs::write(&pw_file, "secret-app-pw\n").unwrap();
        let cfg_file = tmp.join("config.toml");
        let root_val = if cfg!(windows) { "C:".to_string() } else { tmp.to_string_lossy().into_owned() };
        let local_base = if cfg!(windows) { r"C:\fake-nc" } else { "/tmp/fake-nc" };
        std::fs::write(
            &cfg_file,
            format!(
                r#"
roots = [{root:?}]
[[remote]]
name = "Nextcloud"
kind = "nextcloud"
url = "http://{addr}"
username = "Alice Smith"
password_file = {pw:?}
local_path = {local_base:?}
exclude = ["Excluded"]
poll_interval_seconds = 0
"#,
                root = root_val,
                addr = srv.addr,
                pw = pw_file.to_string_lossy(),
                local_base = local_base,
            ),
        )
        .unwrap();

        let settings = Arc::new(Settings::load(Overrides { config: Some(cfg_file), user_mode: true, ..Default::default() }).unwrap());
        let mgr = RemoteManager::new(settings.clone());
        let agent = build_agent(false);
        let cancel = AtomicBool::new(false);

        // 1. Initial sync walks root, Videos, Docs (skips Excluded) = 3 requests.
        let (batch, etags) = sync_remote(&agent, &settings.remotes[0], &settings, &HashMap::new(), false, &cancel).unwrap().unwrap();
        assert_eq!(srv.requests.load(Ordering::Relaxed), 3);
        let mut idx = Index::new();
        let mut touched = Touched::default();
        let (files, folders) = apply_sync(&mut idx, batch, &mut touched);
        assert_eq!((files, folders), (2, 2));
        assert!(idx.resolve_path(b"Nextcloud:/Videos/clip.mp4").is_some());
        assert!(idx.resolve_path(b"Nextcloud:/Docs/notes.txt").is_some());
        assert!(idx.resolve_path(b"Nextcloud:/Excluded").is_none());

        // 2. Poll when unchanged: 1 Depth: 0 request and returns None.
        srv.requests.store(0, Ordering::Relaxed);
        let unchanged = sync_remote(&agent, &settings.remotes[0], &settings, &etags, false, &cancel).unwrap();
        assert!(unchanged.is_none());
        assert_eq!(srv.requests.load(Ordering::Relaxed), 1);

        // 3. Modify Docs only: root + Docs bubble, Videos etag stays identical.
        // Expect 3 requests total (Depth:0 root, Depth:1 root, Depth:1 Docs — NOT Videos!).
        {
            let mut t = srv.state.lock().unwrap();
            t.root_etag = "root-2".into();
            t.docs_etag = "doc-2".into();
            t.extra_file = Some(("report.pdf".into(), b"pdf-content".to_vec()));
        }
        srv.requests.store(0, Ordering::Relaxed);
        let (batch2, _etags2) = sync_remote(&agent, &settings.remotes[0], &settings, &etags, false, &cancel).unwrap().unwrap();
        assert_eq!(srv.requests.load(Ordering::Relaxed), 3);
        assert_eq!(batch2.dirs.len(), 2); // root and Docs only!
        let mut touched2 = Touched::default();
        let (files2, folders2) = apply_sync(&mut idx, batch2, &mut touched2);
        assert_eq!((files2, folders2), (3, 2));
        assert!(idx.resolve_path(b"Nextcloud:/Videos/clip.mp4").is_some()); // preserved!
        assert!(idx.resolve_path(b"Nextcloud:/Docs/report.pdf").is_some()); // added!

        // 4. Streaming download works end-to-end.
        let mut dl = mgr.open_download("Nextcloud", "Videos/clip.mp4").unwrap();
        assert_eq!(dl.size, Some(23));
        assert_eq!(dl.mtime, Some(1798306020));
        let mut got = Vec::new();
        dl.reader.read_to_end(&mut got).unwrap();
        assert_eq!(got, b"hello-video-bytes-12345");

        // 5. Path traversal rejected.
        assert!(mgr.open_download("Nextcloud", "../etc/passwd").is_err());

        // 5b. Remote thumbnails: Nextcloud preview API + raw image fallback + non-image miss.
        let thumb = mgr.fetch_thumbnail("Nextcloud", "Videos/clip.mp4", 256, Some(23)).unwrap();
        assert_eq!(thumb.mime, "image/jpeg");
        assert_eq!(thumb.bytes, b"\xff\xd8\xff\xe0fake-jpeg-thumb");
        let raw_img = mgr.fetch_thumbnail("Nextcloud", "Docs/photo.png", 256, Some(15)).unwrap();
        assert_eq!(raw_img.mime, "image/png");
        assert_eq!(raw_img.bytes, b"\x89PNG\r\n\x1a\nraw-png");
        assert!(mgr.fetch_thumbnail("Nextcloud", "Docs/notes.txt", 256, Some(10)).is_err());
        assert!(mgr.fetch_thumbnail("Nextcloud", "../etc/passwd", 256, None).is_err());

        // 6. Web URL and local path helpers.
        assert_eq!(
            web_url(&settings.remotes[0], "Videos/clip.mp4", false),
            format!("http://{}/apps/files/files?dir=/Videos&scrollto=clip.mp4", srv.addr)
        );
        let expected_local = PathBuf::from(local_base).join("Videos").join("clip.mp4");
        assert_eq!(local_path_for(&settings.remotes[0], "Videos/clip.mp4").as_deref(), Some(expected_local.to_string_lossy().as_ref()));

        let _ = std::fs::remove_dir_all(&tmp);
    }
}
