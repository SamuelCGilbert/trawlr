//! The protocol clients search through, over a Unix socket (or, on Windows,
//! a named pipe).
//!
//! One JSON object per line in each direction. A client sends `query` and
//! gets the total number of matches plus the first rows; the full result set
//! stays here, and the client pages through it with `rows` as the user
//! scrolls. When a change to the index affects a session's current query, the
//! daemon pushes `{"event":"changed"}` once and the client re-runs the query.

use std::io::{BufRead, BufReader, Read, Write};
#[cfg(unix)]
use std::os::fd::AsRawFd;
#[cfg(unix)]
use std::os::unix::fs::PermissionsExt;
#[cfg(unix)]
use std::os::unix::net::{UnixListener, UnixStream};
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::Arc;
#[cfg(unix)]
use std::time::Duration;
use std::time::Instant;

use parking_lot::Mutex;
use serde::{Deserialize, Serialize};
use serde_json::json;

use crate::index::{Index, Touched, F_DIR, F_REMOTE, F_SYMLINK, NONE, SEP};
use crate::indexer::{Msg, Shared};
use crate::query::{self, Compiled, QueryOpts, Sort};
use crate::remote;
use crate::util::lossy;
#[cfg(unix)]
use crate::{info, warn};

pub const PROTOCOL: u32 = 1;

pub struct SessionShared {
    query: Mutex<Option<Arc<Compiled>>>,
    /// Set once the client has been told its results are out of date, and
    /// cleared by its next query, so a busy disk sends one nudge, not a flood.
    notified: AtomicBool,
    /// Writing to the client failed (it stopped reading): no more nudges.
    dead: AtomicBool,
    out: Mutex<Box<dyn Write + Send>>,
}

/// Connections served at once. Each holds a thread and, while it has a
/// search open, the search's results; a window or a `trawlr` command is one.
const MAX_SESSIONS: usize = 64;
static SESSIONS: AtomicUsize = AtomicUsize::new(0);

/// Counts a session for as long as it lives.
struct Slot;

impl Slot {
    fn take() -> Option<Slot> {
        let n = SESSIONS.fetch_add(1, Ordering::AcqRel);
        if n >= MAX_SESSIONS {
            SESSIONS.fetch_sub(1, Ordering::AcqRel);
            return None;
        }
        Some(Slot)
    }
}

impl Drop for Slot {
    fn drop(&mut self) {
        SESSIONS.fetch_sub(1, Ordering::AcqRel);
    }
}

/// A full rescan or rebuild reads the whole disk: one a minute at most,
/// whoever asks.
static LAST_RESCAN: Mutex<Option<Instant>> = Mutex::new(None);

impl SessionShared {
    fn send(&self, value: &serde_json::Value) -> bool {
        let mut line = serde_json::to_vec(value).unwrap_or_default();
        line.push(b'\n');
        self.out.lock().write_all(&line).is_ok()
    }
}

/// Tell the sessions whose current query matches any touched entry.
pub fn notify_changed(sh: &Shared, touched: &Touched) {
    let sessions = sh.sessions.lock().clone();
    if sessions.is_empty() {
        return;
    }
    let mut hit = Vec::new();
    {
        let idx = sh.index.read();
        for s in sessions {
            if s.notified.load(Ordering::Relaxed) || s.dead.load(Ordering::Relaxed) {
                continue;
            }
            let Some(q) = s.query.lock().clone() else { continue };
            if touched.overflow || touched.ids.iter().any(|&id| query::matches_entry(&idx, &q, id)) {
                hit.push(s);
            }
        }
    }
    // Written by a thread of their own, not this one (the indexer): a
    // client that stops reading must hold up neither searches nor indexing.
    for s in hit {
        s.notified.store(true, Ordering::Relaxed);
        let _ = notifier().send(s);
    }
}

fn notifier() -> &'static std::sync::mpsc::Sender<Arc<SessionShared>> {
    static TX: std::sync::OnceLock<std::sync::mpsc::Sender<Arc<SessionShared>>> = std::sync::OnceLock::new();
    TX.get_or_init(|| {
        let (tx, rx) = std::sync::mpsc::channel::<Arc<SessionShared>>();
        let _ = std::thread::Builder::new().name("notifier".into()).spawn(move || {
            for s in rx {
                if !s.dead.load(Ordering::Relaxed) && !s.send(&json!({"event": "changed"})) {
                    s.dead.store(true, Ordering::Relaxed);
                }
            }
        });
        tx
    })
}

pub fn notify_all(sh: &Shared) {
    notify_changed(sh, &Touched { ids: Vec::new(), overflow: true });
}

#[derive(Deserialize, Default)]
#[serde(default)]
struct Request {
    op: String,
    qid: u64,
    q: String,
    sort: String,
    desc: bool,
    case: bool,
    /// `bool` for `op: "query"` (match full path), or `string` for `op: "download"`,
    /// `"stream"` and `"delete"` (remote-relative path).
    path: serde_json::Value,
    regex: bool,
    word: bool,
    offset: u64,
    limit: u64,
    /// Folders to leave out of the results, with everything in them.
    exclude: Vec<String>,
    deep: bool,
    rebuild: bool,
    /// Remote source name for `op: "download"`, `"stream"`, `"thumbnail"` and `"delete"`.
    remote: String,
    /// Requested thumbnail edge length in pixels for `op: "thumbnail"`.
    size: u32,
}

#[derive(Serialize)]
struct Row {
    /// Name.
    n: String,
    /// Folder the entry is in.
    p: String,
    /// Size in bytes (0 for folders).
    s: u64,
    /// Modification time, seconds since the epoch.
    m: u32,
    #[serde(skip_serializing_if = "std::ops::Not::not")]
    d: bool,
    #[serde(skip_serializing_if = "std::ops::Not::not")]
    l: bool,
    /// Deleted since the query ran.
    #[serde(skip_serializing_if = "std::ops::Not::not")]
    gone: bool,
    /// Hex of the exact path bytes, when they are not valid UTF-8 and the
    /// text fields above are therefore approximate.
    #[serde(skip_serializing_if = "Option::is_none")]
    raw: Option<String>,
    /// Remote source name (e.g. "Nextcloud"), omitted for local files.
    #[serde(skip_serializing_if = "Option::is_none")]
    remote: Option<String>,
    /// Relative POSIX path inside the remote source, omitted for local files.
    #[serde(skip_serializing_if = "Option::is_none")]
    rpath: Option<String>,
    /// Resolved local path if `local_path` is configured on this remote.
    #[serde(skip_serializing_if = "Option::is_none")]
    local: Option<String>,
    /// Web URL for opening the item or folder in a browser.
    #[serde(skip_serializing_if = "Option::is_none")]
    web: Option<String>,
}

fn rows(sh: &Shared, idx: &Index, ids: &[u32]) -> Vec<Row> {
    let mut out = Vec::with_capacity(ids.len());
    let mut last_parent = NONE;
    let mut parent_path: Vec<u8> = Vec::new();
    let mut last_root = NONE;
    for &id in ids {
        if id >= idx.len() {
            continue;
        }
        let p = idx.parent(id);
        if p != last_parent {
            parent_path = if p == NONE { Vec::new() } else { idx.path_of(p) };
            last_root = if p == NONE { id } else { idx.root_of(p) };
            last_parent = p;
        }
        let name = idx.orig_name(id);
        let f = idx.flags(id);
        let is_remote = f & F_REMOTE != 0;
        // The folder a top-level entry is in is shown as `/`, `C:\`, or `Nextcloud:/`.
        let mut drive = Vec::new();
        let shown: &[u8] = if parent_path.is_empty() && p != NONE {
            b"/"
        } else if (cfg!(windows) || is_remote) && parent_path.ends_with(b":") {
            drive.extend_from_slice(&parent_path);
            drive.push(SEP);
            &drive
        } else {
            &parent_path
        };
        let raw = if std::str::from_utf8(name).is_err() || std::str::from_utf8(&parent_path).is_err() {
            let mut full = parent_path.clone();
            full.push(SEP);
            full.extend_from_slice(name);
            Some(full.iter().map(|b| format!("{b:02x}")).collect())
        } else {
            None
        };
        let (remote_name, rpath, local, web) = if is_remote && last_root != NONE {
            let root_bytes = idx.orig_name(last_root);
            if let Some(rcfg) = sh.remotes.by_root_name(root_bytes) {
                let name_str = lossy(name);
                let parent_rel = if parent_path.len() > root_bytes.len() && parent_path.starts_with(root_bytes) {
                    let tail = &parent_path[root_bytes.len()..];
                    let tail = tail.strip_prefix(&[SEP]).unwrap_or(tail);
                    let s = lossy(tail);
                    if cfg!(windows) { s.replace('\\', "/") } else { s }
                } else {
                    String::new()
                };
                let rel = if parent_rel.is_empty() { name_str } else { format!("{parent_rel}/{name_str}") };
                let loc = remote::local_path_for(rcfg, &rel);
                let web_u = remote::web_url(rcfg, &rel, f & F_DIR != 0);
                (Some(rcfg.name.clone()), Some(rel), loc, Some(web_u))
            } else {
                (None, None, None, None)
            }
        } else {
            (None, None, None, None)
        };
        out.push(Row {
            n: lossy(name),
            p: lossy(shown),
            s: idx.file_size(id),
            m: idx.mtime(id),
            d: f & F_DIR != 0,
            l: f & F_SYMLINK != 0,
            gone: idx.is_dead(id),
            raw,
            remote: remote_name,
            rpath,
            local,
            web,
        });
    }
    out
}

fn window(ids: &[u32], offset: u64, limit: u64) -> &[u32] {
    let a = (offset as usize).min(ids.len());
    let b = a.saturating_add(limit.clamp(1, 5000) as usize).min(ids.len());
    &ids[a..b]
}

pub fn status(sh: &Shared) -> serde_json::Value {
    let mut v = {
        let idx = sh.index.read();
        json!({
        "ok": true,
        "protocol": PROTOCOL,
        "version": env!("CARGO_PKG_VERSION"),
        "state": sh.state_name(),
        "mode": if sh.settings.system { "system" } else { "user" },
        "files": idx.live_count() - idx.dir_count(),
        "folders": idx.dir_count(),
        "memory_mb": idx.mem_bytes() >> 20,
        "events": sh.events.load(Ordering::Relaxed),
        "uptime_secs": sh.started.elapsed().as_secs(),
        "stream": true,
        "thumbnail": true,
        })
    };
    // What is indexed and how it is watched differs per system.
    if let Some(map) = v.as_object_mut() {
        crate::indexer::status_details(sh, map);
        let remotes = sh.remotes.status_json();
        if !remotes.is_empty() {
            map.insert("remotes".into(), json!(remotes));
        }
    }
    v
}

/// Whether a client may search, known when it connects (Unix) or only once
/// it has sent something (a Windows pipe client can only be identified then).
pub enum Access {
    Known(bool),
    AfterFirstRequest(Box<dyn FnOnce() -> bool + Send>),
}

const DENIED: &str = if cfg!(windows) {
    "this user is not allowed to search the index (see allowed_users and allowed_groups in C:\\ProgramData\\Trawlr\\config.toml)"
} else if cfg!(target_os = "macos") {
    "this user is not allowed to search the index (see allowed_users and allowed_groups in /Library/Application Support/Trawlr/config.toml)"
} else {
    "this user is not allowed to search the system index (see allowed_users and allowed_groups in /etc/trawlrd/config.toml)"
};

#[cfg(unix)]
fn handle(sh: Arc<Shared>, stream: UnixStream) {
    let uid = crate::peer::peer_uid(stream.as_raw_fd());
    let me = unsafe { libc::geteuid() };
    let allowed = match uid {
        Some(u) => u == me || sh.settings.may_search(u),
        None => false,
    };
    let _ = stream.set_write_timeout(Some(Duration::from_secs(10)));
    let Ok(read_half) = stream.try_clone() else { return };
    session(sh, read_half, Box::new(stream), Access::Known(allowed));
}

/// Serve one client until it disconnects.
pub fn session(sh: Arc<Shared>, input: impl Read, output: Box<dyn Write + Send>, access: Access) {
    let session = Arc::new(SessionShared { query: Mutex::new(None), notified: AtomicBool::new(false), dead: AtomicBool::new(false), out: Mutex::new(output) });
    let Some(_slot) = Slot::take() else {
        session.send(&json!({"ok": false, "error": "trawlrd is serving too many connections; try again"}));
        return;
    };
    let mut late_check = match access {
        Access::Known(false) => {
            session.send(&json!({"ok": false, "error": DENIED}));
            return;
        }
        Access::Known(true) => None,
        Access::AfterFirstRequest(f) => Some(f),
    };

    let mut results: Vec<u32> = Vec::new();
    let mut epoch = 0u64;
    let mut qid = 0u64;
    let mut reader = BufReader::new(input);
    let mut line = Vec::new();
    if late_check.is_none() {
        sh.sessions.lock().push(session.clone());
    }
    loop {
        line.clear();
        match (&mut reader).take(1 << 20).read_until(b'\n', &mut line) {
            Ok(0) | Err(_) => break,
            Ok(_) => {}
        }
        if !line.ends_with(b"\n") {
            break;
        }
        if let Some(check) = late_check.take() {
            if !check() {
                session.send(&json!({"ok": false, "error": DENIED}));
                return;
            }
            sh.sessions.lock().push(session.clone());
        }
        let req: Request = match serde_json::from_slice(&line) {
            Ok(r) => r,
            Err(e) => {
                if !session.send(&json!({"ok": false, "error": format!("bad request: {e}")})) {
                    break;
                }
                continue;
            }
        };
        let reply = match req.op.as_str() {
            "status" => status(&sh),
            "query" => {
                let t0 = Instant::now();
                let opts = QueryOpts { case: req.case, path: req.path.as_bool().unwrap_or(false), regex: req.regex, word: req.word };
                let idx = sh.index.read();
                match query::compile(&req.q, opts, &idx).map(|c| c.excluding(&req.exclude, &idx)) {
                    Err(e) => json!({"qid": req.qid, "error": e}),
                    Ok(compiled) => {
                        let mut ids = query::execute(&idx, &compiled, Sort::parse(&req.sort));
                        if req.desc {
                            ids.reverse();
                        }
                        // Registered while the index is still read-locked: a
                        // change applied after this point is sure to find it.
                        *session.query.lock() = Some(Arc::new(compiled));
                        session.notified.store(false, Ordering::Relaxed);
                        results = ids;
                        epoch = idx.epoch;
                        qid = req.qid;
                        let page = rows(&sh, &idx, window(&results, req.offset, req.limit.max(1)));
                        drop(idx);
                        json!({
                            "qid": qid,
                            "total": results.len(),
                            "offset": req.offset,
                            "rows": page,
                            "ms": t0.elapsed().as_secs_f64() * 1000.0,
                            "state": sh.state_name(),
                            "stream": true,
                            "thumbnail": true,
                        })
                    }
                }
            }
            "rows" => {
                let idx = sh.index.read();
                if req.qid != qid || epoch != idx.epoch {
                    json!({"qid": req.qid, "stale": true})
                } else {
                    let page = rows(&sh, &idx, window(&results, req.offset, req.limit.max(1)));
                    drop(idx);
                    json!({"qid": qid, "offset": req.offset, "rows": page})
                }
            }
            "download" => {
                let rel_path = req.path.as_str().unwrap_or("");
                match sh.remotes.open_download(&req.remote, rel_path) {
                    Ok(mut dl) => {
                        // Detach from async change notifications before switching
                        // this connection to a raw binary stream.
                        session.dead.store(true, Ordering::Relaxed);
                        let mut hdr = json!({"ok": true});
                        if let Some(m) = hdr.as_object_mut() {
                            if let Some(s) = dl.size {
                                m.insert("size".into(), json!(s));
                            }
                            if let Some(t) = dl.mtime {
                                m.insert("mtime".into(), json!(t));
                            }
                        }
                        let mut line = serde_json::to_vec(&hdr).unwrap_or_default();
                        line.push(b'\n');
                        let mut out = session.out.lock();
                        if out.write_all(&line).is_ok() {
                            let mut buf = [0u8; 256 * 1024];
                            loop {
                                match dl.reader.read(&mut buf) {
                                    Ok(0) => break,
                                    Ok(n) => {
                                        if out.write_all(&buf[..n]).is_err() {
                                            break;
                                        }
                                    }
                                    Err(_) => break,
                                }
                            }
                            let _ = out.flush();
                        }
                        break;
                    }
                    Err(e) => json!({"ok": false, "error": e}),
                }
            }
            "delete" => {
                let rel_path = req.path.as_str().unwrap_or("");
                match sh.remotes.delete(&req.remote, rel_path) {
                    Ok(()) => json!({"ok": true, "qid": req.qid}),
                    Err(e) => json!({"ok": false, "qid": req.qid, "error": e}),
                }
            }
            "stream" => {
                let rel_path = req.path.as_str().unwrap_or("");
                let (size_hint, mtime_hint) = {
                    let idx = sh.index.read();
                    sh.remotes
                        .by_name(&req.remote)
                        .and_then(|r| remote::lookup_remote_meta(&idx, r.root_name.as_bytes(), rel_path))
                        .map(|(s, m)| (Some(s), Some(m)))
                        .unwrap_or((None, None))
                };
                match sh.remotes.open_stream(&req.remote, rel_path, size_hint, mtime_hint) {
                    Ok(st) => json!({"ok": true, "qid": req.qid, "url": st.url, "size": st.size, "mtime": st.mtime}),
                    Err(e) => json!({"ok": false, "qid": req.qid, "error": e}),
                }
            }
            "thumbnail" => {
                let rel_path = req.path.as_str().unwrap_or("");
                let px = if req.size == 0 { 256 } else { req.size };
                let size_hint = {
                    let idx = sh.index.read();
                    sh.remotes
                        .by_name(&req.remote)
                        .and_then(|r| remote::lookup_remote_meta(&idx, r.root_name.as_bytes(), rel_path))
                        .map(|(s, _)| s)
                };
                match sh.remotes.fetch_thumbnail(&req.remote, rel_path, px, size_hint) {
                    Ok(t) => json!({
                        "ok": true,
                        "qid": req.qid,
                        "mime": t.mime,
                        "data": remote::base64_encode(&t.bytes),
                    }),
                    Err(e) => json!({"ok": false, "qid": req.qid, "error": e}),
                }
            }
            "rescan" => {
                let mut last = LAST_RESCAN.lock();
                if last.is_some_and(|t| t.elapsed() < std::time::Duration::from_secs(60)) {
                    json!({"ok": false, "error": "a rescan was started less than a minute ago"})
                } else {
                    *last = Some(Instant::now());
                    let _ = sh.tx.send(Msg::Rescan { deep: req.deep, rebuild: req.rebuild });
                    json!({"ok": true})
                }
            }
            other => json!({"ok": false, "error": format!("unknown op {other:?}")}),
        };
        if !session.send(&reply) {
            break;
        }
    }
    sh.sessions.lock().retain(|s| !Arc::ptr_eq(s, &session));
}

#[cfg(unix)]
pub fn bind(sh: &Shared) -> std::io::Result<UnixListener> {
    let path = &sh.settings.socket;
    if let Some(dir) = path.parent() {
        std::fs::create_dir_all(dir)?;
        if !sh.settings.system {
            // In a shared place such as /tmp, the folder may have been made
            // by someone else, who could then swap our socket for theirs.
            use std::os::unix::fs::MetadataExt;
            let m = std::fs::symlink_metadata(dir)?;
            if !m.is_dir() || m.uid() != unsafe { libc::geteuid() } {
                return Err(std::io::Error::new(std::io::ErrorKind::PermissionDenied, format!("{} belongs to another user", dir.display())));
            }
            std::fs::set_permissions(dir, std::fs::Permissions::from_mode(0o700))?;
        }
    }
    // A leftover socket file from a previous run is fine to replace, but not
    // one a live daemon is listening on.
    if UnixStream::connect(path).is_ok() {
        return Err(std::io::Error::new(std::io::ErrorKind::AddrInUse, format!("another trawlrd is already serving {}", path.display())));
    }
    let _ = std::fs::remove_file(path);
    let listener = UnixListener::bind(path)?;
    // The system socket is open to all; who may actually search is decided
    // per connection from the peer's user id.
    std::fs::set_permissions(path, std::fs::Permissions::from_mode(if sh.settings.system { 0o666 } else { 0o600 }))?;
    info!("listening on {}", path.display());
    Ok(listener)
}

#[cfg(unix)]
pub fn serve(sh: Arc<Shared>, listener: UnixListener) {
    for conn in listener.incoming() {
        match conn {
            Ok(stream) => {
                let sh = sh.clone();
                let _ = std::thread::Builder::new().name("client".into()).spawn(move || handle(sh, stream));
            }
            Err(e) => {
                warn!("accept: {e}");
                std::thread::sleep(Duration::from_millis(200));
            }
        }
    }
}
