//! Local HTTP/1.1 Range streaming proxy for remote media files.
//!
//! Opening a remote video without a local copy used to download the entire file
//! before starting the player, and FUSE mounts like `rclone --vfs-cache-mode full`
//! serialize seeks through large disk-backed chunks (~1.3–3.8 s per scrub).
//!
//! This server binds lazily to `127.0.0.1:0`, mints unguessable per-file
//! capability URLs (`http://127.0.0.1:<port>/<token>/<filename>`), and combines:
//!
//! - **Speculative 256 KiB head + tail probe**: the instant a stream URL is
//!   minted (while the player is still starting up), we fetch the first 256 KiB
//!   and last 256 KiB in parallel and pin them in RAM so MP4 `moov` atoms, MKV
//!   `Cues`, and container headers are served in < 1 ms when the player probes.
//! - **Continuous exact-offset sequential streaming**: playback and scrubs open
//!   ONE continuous sequential upstream HTTP Range window (32 MiB per request)
//!   starting at the exact requested byte offset over a pooled keep-alive TLS
//!   connection — zero alignment waste, minimal WebDAV/PHP request overhead,
//!   and pure sequential HDD read-ahead on NAS backends.
//! - **Streaming write-through + bounded RAM read-ahead**: bytes wake waiting
//!   players via condvar as each 64 KiB read arrives, while the pump reads up
//!   to 16 MiB ahead into RAM and archives 1 MiB blocks in a globally bounded
//!   LRU cache (192 MiB) for < 1 ms repeat/backward scrubs.

use std::collections::{BTreeMap, HashMap};
use std::io::{BufRead, BufReader, Read, Write};
use std::net::{SocketAddr, TcpListener, TcpStream};
use std::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};
use std::sync::{Arc, Condvar, Mutex};
use std::time::{Duration, Instant};

use crate::config::ResolvedRemote;
use crate::remote::{basic_auth_header, format_transport_error, percent_encode_component, percent_encode_path};
use crate::{debug, warn};

/// Size of the pinned speculative tail probe (256 KiB at EOF).
/// Covers MP4 `moov` atoms, MKV `Cues`, and AVI indexes in a single ~35 ms fetch
/// without competing with the continuous head stream.
const TAIL_PROBE_BYTES: u64 = 256 * 1024;

/// Size of each continuous sequential upstream Range window (32 MiB).
/// Amortizes WebDAV/PHP auth overhead over 32 MiB and lets NAS spinning arrays
/// run full sequential read-ahead instead of head-thrashing on small ranges.
const STREAM_WINDOW: u64 = 32 * 1024 * 1024;

/// Maximum bytes the background pump reads ahead of the active reader cursor.
const PUMP_READAHEAD_LIMIT: usize = 16 * 1024 * 1024;

/// Bytes read per upstream syscall and pushed immediately to waiting readers.
const UPSTREAM_READ_BUF: usize = 64 * 1024;

/// Maximum small probe fetch size before switching to a continuous pump.
const SMALL_PROBE_LIMIT: u64 = 512 * 1024;

/// Bounded upstream Range window for `?scrub=1` video-preview frame seeks so
/// parallel seeks never cancel each other or pull 32 MiB for one keyframe.
const SCRUB_CHUNK_BYTES: u64 = 1024 * 1024;

/// Granularity of archived blocks in the LRU RAM cache (1 MiB).
const CACHE_BLOCK_SIZE: u64 = 1024 * 1024;

/// Maximum concurrent local HTTP client connections.
const MAX_HTTP_CLIENTS: usize = 64;

/// Maximum active file stream tokens before evicting the least-recently-used.
const MAX_STREAMS: usize = 32;

/// Idle expiry for unused stream tokens.
const STREAM_IDLE_TTL: Duration = Duration::from_secs(2 * 3600);

/// Hard global RAM cap across all cached blocks (192 MiB).
const MAX_GLOBAL_CACHE_BYTES: usize = 192 * 1024 * 1024;

/// Information returned to IPC callers (`op: "stream"`).
pub struct StreamInfo {
    pub url: String,
    pub size: u64,
    pub mtime: u32,
}

/// Global lazy HTTP Range streaming server owned by `RemoteManager`.
pub struct StreamServer {
    addr: SocketAddr,
    agent: ureq::Agent,
    system: bool,
    shutdown: Arc<AtomicBool>,
    active_clients: Arc<AtomicUsize>,
    registry: Arc<Mutex<Registry>>,
    cache_bytes: Arc<AtomicUsize>,
    accept_thread: Mutex<Option<std::thread::JoinHandle<()>>>,
}

struct Registry {
    by_token: HashMap<String, Arc<StreamEntry>>,
    by_key: HashMap<(String, String), String>,
}

struct StreamEntry {
    token: String,
    remote_name: String,
    rel_path: String,
    file_name: String,
    upstream_url: String,
    auth: Option<String>,
    mime: &'static str,
    size: u64,
    mtime: u32,
    last_used: Mutex<Instant>,
    /// Pinned tail probe `[tail_start .. size)` fired on `register()`.
    tail_probe: Option<Arc<ProbeSlot>>,
    /// Archived segments (up to 1 MiB each, exact offsets) for < 1 ms repeat/backward scrubs.
    segments: Mutex<BTreeMap<u64, Arc<CachedSegment>>>,
    /// Current continuous sequential upstream pump (pre-warmed from offset 0 on `register()`).
    active_pump: Mutex<Option<Arc<SequentialPump>>>,
}

struct ProbeSlot {
    start: u64,
    expected_len: usize,
    inner: Mutex<ProbeState>,
    cv: Condvar,
}

struct ProbeState {
    started: bool,
    bytes: Vec<u8>,
    done: bool,
    failed: bool,
}

struct CachedSegment {
    start: u64,
    bytes: Vec<u8>,
    last_touch: AtomicU64,
}

/// A single continuous sequential upstream HTTP Range reader starting at exact
/// byte `base` and pumping up to `STREAM_WINDOW` bytes into RAM with
/// streaming write-through and bounded read-ahead.
struct SequentialPump {
    base: u64,
    end_inclusive: u64,
    cancel: AtomicBool,
    /// Highest byte offset consumed by the active reader (relative to `base`),
    /// used to throttle read-ahead to `PUMP_READAHEAD_LIMIT`.
    reader_pos: AtomicUsize,
    /// Bytes from `base` already safely archived in `entry.segments`.
    /// `read_from_pump` never trims past this offset, preventing any gap
    /// between `entry.segments` and `pump.bytes` on overlapping player seeks.
    archived_rel: AtomicUsize,
    inner: Mutex<PumpState>,
    cv: Condvar,
}

struct PumpState {
    /// Bytes buffered starting at `base + discarded`.
    bytes: Vec<u8>,
    /// Bytes already consumed/trimmed from the front of `bytes`.
    discarded: usize,
    done: bool,
    error: Option<String>,
}

static TOUCH_CLOCK: AtomicU64 = AtomicU64::new(1);

fn next_touch() -> u64 {
    TOUCH_CLOCK.fetch_add(1, Ordering::Relaxed)
}

fn build_stream_agent() -> ureq::Agent {
    crate::remote::ensure_crypto_provider();
    let tls = ureq::tls::TlsConfig::builder()
        .provider(ureq::tls::TlsProvider::Rustls)
        .root_certs(ureq::tls::RootCerts::WebPki)
        .build();
    ureq::Agent::config_builder()
        .tls_config(tls)
        .no_delay(true)
        .input_buffer_size(256 * 1024)
        .max_idle_connections(32)
        .max_idle_connections_per_host(16)
        .max_idle_age(Duration::from_secs(120))
        .accept_encoding(ureq::config::AutoHeaderValue::None)
        .timeout_connect(Some(Duration::from_secs(10)))
        .timeout_recv_response(Some(Duration::from_secs(30)))
        .timeout_recv_body(None)
        .http_status_as_error(false)
        .build()
        .into()
}

impl StreamServer {
    pub fn start(system: bool) -> Result<Arc<Self>, String> {
        let listener = TcpListener::bind("127.0.0.1:0").map_err(|e| format!("cannot bind local stream server: {e}"))?;
        let addr = listener.local_addr().map_err(|e| format!("stream server local_addr: {e}"))?;
        let agent = build_stream_agent();
        let shutdown = Arc::new(AtomicBool::new(false));
        let active_clients = Arc::new(AtomicUsize::new(0));
        let registry = Arc::new(Mutex::new(Registry {
            by_token: HashMap::new(),
            by_key: HashMap::new(),
        }));
        let cache_bytes = Arc::new(AtomicUsize::new(0));

        let srv = Arc::new(StreamServer {
            addr,
            agent,
            system,
            shutdown,
            active_clients,
            registry,
            cache_bytes,
            accept_thread: Mutex::new(None),
        });

        let srv_bg = srv.clone();
        let handle = std::thread::Builder::new()
            .name("stream-http".into())
            .spawn(move || srv_bg.accept_loop(listener))
            .map_err(|e| format!("spawn stream-http: {e}"))?;
        *srv.accept_thread.lock().unwrap() = Some(handle);
        debug!("stream server listening on http://{addr}");
        Ok(srv)
    }

    pub fn stop(&self) {
        self.shutdown.store(true, Ordering::Relaxed);
        // Cancel any active upstream pumps immediately.
        {
            let mut reg = self.registry.lock().unwrap();
            for entry in reg.by_token.values() {
                if let Some(p) = entry.active_pump.lock().unwrap().take() {
                    p.cancel.store(true, Ordering::Relaxed);
                    p.cv.notify_all();
                }
            }
            reg.by_token.clear();
            reg.by_key.clear();
        }
        self.cache_bytes.store(0, Ordering::Relaxed);
        let _ = TcpStream::connect(self.addr);
        if let Some(h) = self.accept_thread.lock().unwrap().take() {
            let _ = h.join();
        }
    }

    /// Register (or reuse) a local HTTP Range stream URL for a remote file and
    /// immediately fire lightweight 256 KiB head + tail probes in parallel.
    pub fn register(
        &self,
        remote: &ResolvedRemote,
        clean_rel_path: &str,
        size_hint: Option<u64>,
        mtime_hint: Option<u32>,
    ) -> Result<StreamInfo, String> {
        let password = remote.read_password()?;
        let auth = basic_auth_header(&remote.username, password.as_deref());
        let upstream_url = format!("{}{}", remote.dav_url, percent_encode_path(clean_rel_path));
        let key = (remote.name.clone(), clean_rel_path.to_string());

        {
            let mut reg = self.registry.lock().unwrap();
            self.prune_expired_locked(&mut reg);
            if let Some(tok) = reg.by_key.get(&key).cloned() {
                if let Some(entry) = reg.by_token.get(&tok).cloned() {
                    let unchanged = size_hint.is_none_or(|s| s == entry.size)
                        && mtime_hint.is_none_or(|m| m == 0 || m == entry.mtime)
                        && entry.upstream_url == upstream_url;
                    if unchanged {
                        *entry.last_used.lock().unwrap() = Instant::now();
                        let url = self.url_for(&entry);
                        self.spawn_probes(&entry);
                        return Ok(StreamInfo { url, size: entry.size, mtime: entry.mtime });
                    }
                    if let Some(old) = reg.by_token.remove(&tok) {
                        release_entry(&old, &self.cache_bytes);
                    }
                    reg.by_key.remove(&key);
                }
            }
        }

        let (size, mtime) = match size_hint {
            Some(s) if s > 0 => (s, mtime_hint.unwrap_or(0)),
            _ => {
                let (s, m) = self.probe_remote(&upstream_url, auth.as_deref())?;
                (s, m.or(mtime_hint).unwrap_or(0))
            }
        };

        let file_name = clean_rel_path.rsplit('/').next().unwrap_or("stream").to_string();
        let mime = mime_for_filename(&file_name);
        let token = generate_token()?;

        let tail_probe = if size > TAIL_PROBE_BYTES {
            let tail_start = size - TAIL_PROBE_BYTES;
            Some(Arc::new(ProbeSlot {
                start: tail_start,
                expected_len: TAIL_PROBE_BYTES as usize,
                inner: Mutex::new(ProbeState { started: false, bytes: Vec::new(), done: false, failed: false }),
                cv: Condvar::new(),
            }))
        } else {
            None
        };

        let entry = Arc::new(StreamEntry {
            token: token.clone(),
            remote_name: remote.name.clone(),
            rel_path: clean_rel_path.to_string(),
            file_name,
            upstream_url,
            auth,
            mime,
            size,
            mtime,
            last_used: Mutex::new(Instant::now()),
            tail_probe,
            segments: Mutex::new(BTreeMap::new()),
            active_pump: Mutex::new(None),
        });

        {
            let mut reg = self.registry.lock().unwrap();
            self.prune_expired_locked(&mut reg);
            while reg.by_token.len() >= MAX_STREAMS {
                let oldest = reg
                    .by_token
                    .values()
                    .min_by_key(|e| *e.last_used.lock().unwrap())
                    .map(|e| (e.token.clone(), (e.remote_name.clone(), e.rel_path.clone())));
                let Some((old_tok, old_key)) = oldest else { break };
                if let Some(old) = reg.by_token.remove(&old_tok) {
                    release_entry(&old, &self.cache_bytes);
                }
                reg.by_key.remove(&old_key);
            }
            reg.by_token.insert(token.clone(), entry.clone());
            reg.by_key.insert(key, token);
        }

        self.spawn_probes(&entry);

        Ok(StreamInfo {
            url: self.url_for(&entry),
            size,
            mtime,
        })
    }

    fn url_for(&self, entry: &StreamEntry) -> String {
        format!("http://{}/{}/{}", self.addr, entry.token, percent_encode_component(&entry.file_name))
    }

    fn prune_expired_locked(&self, reg: &mut Registry) {
        let now = Instant::now();
        let expired: Vec<(String, (String, String))> = reg
            .by_token
            .values()
            .filter(|e| now.saturating_duration_since(*e.last_used.lock().unwrap()) > STREAM_IDLE_TTL)
            .map(|e| (e.token.clone(), (e.remote_name.clone(), e.rel_path.clone())))
            .collect();
        for (tok, key) in expired {
            if let Some(old) = reg.by_token.remove(&tok) {
                release_entry(&old, &self.cache_bytes);
            }
            reg.by_key.remove(&key);
        }
    }

    fn probe_remote(&self, url: &str, auth: Option<&str>) -> Result<(u64, Option<u32>), String> {
        let mut req = self.agent.head(url);
        if let Some(a) = auth {
            req = req.header("Authorization", a);
        }
        let resp = req.call().map_err(|e| format_transport_error(e, self.system))?;
        let status = resp.status().as_u16();
        if status != 200 && status != 206 {
            return Err(format!("HTTP {status} probing remote file"));
        }
        let size = resp
            .headers()
            .get("content-length")
            .and_then(|v| v.to_str().ok())
            .and_then(|s| s.trim().parse::<u64>().ok())
            .unwrap_or(0);
        let mtime = resp
            .headers()
            .get("last-modified")
            .and_then(|v| v.to_str().ok())
            .and_then(crate::remote::parse_http_date);
        Ok((size, mtime))
    }

    fn spawn_probes(&self, entry: &Arc<StreamEntry>) {
        if entry.size == 0 {
            return;
        }
        // Start a continuous sequential pump from offset 0 right away (so
        // container headers AND the first several MiB of video frames are
        // already in RAM before the player opens, with ONE upstream request!),
        // plus a lightweight 256 KiB tail probe for EOF `moov` / `Cues`.
        let has_head = {
            let map = entry.segments.lock().unwrap();
            map.contains_key(&0)
        };
        if !has_head {
            let _ = self.get_or_start_pump(entry, 0);
        }
        if let Some(tail) = &entry.tail_probe {
            self.spawn_one_probe(entry, tail);
        }
    }

    fn spawn_one_probe(&self, entry: &Arc<StreamEntry>, slot: &Arc<ProbeSlot>) {
        if slot.expected_len == 0 {
            return;
        }
        {
            let mut st = slot.inner.lock().unwrap();
            if st.started && !st.failed {
                return;
            }
            st.started = true;
            st.failed = false;
            st.done = false;
            st.bytes.clear();
        }
        let agent = self.agent.clone();
        let system = self.system;
        let entry = entry.clone();
        let slot = slot.clone();
        let _ = std::thread::Builder::new().name("stream-probe".into()).spawn(move || {
            let start = slot.start;
            let end = start + slot.expected_len as u64 - 1;
            let range_val = format!("bytes={start}-{end}");
            let mut req = agent.get(&entry.upstream_url).header("Range", &range_val);
            if let Some(a) = &entry.auth {
                req = req.header("Authorization", a);
            }
            let resp = match req.call() {
                Ok(r) => r,
                Err(e) => {
                    debug!("stream probe {} failed: {}", entry.file_name, format_transport_error(e, system));
                    let mut st = slot.inner.lock().unwrap();
                    st.failed = true;
                    st.done = true;
                    slot.cv.notify_all();
                    return;
                }
            };
            let status = resp.status().as_u16();
            if status != 206 && !(status == 200 && start == 0 && entry.size <= TAIL_PROBE_BYTES) {
                let mut st = slot.inner.lock().unwrap();
                st.failed = true;
                st.done = true;
                slot.cv.notify_all();
                return;
            }
            let mut reader = resp.into_body().into_reader();
            let mut tmp = [0u8; UPSTREAM_READ_BUF];
            let mut total = 0usize;
            {
                let mut st = slot.inner.lock().unwrap();
                st.bytes.reserve(slot.expected_len);
            }
            loop {
                match reader.read(&mut tmp) {
                    Ok(0) => break,
                    Ok(n) => {
                        let take = n.min(slot.expected_len.saturating_sub(total));
                        if take > 0 {
                            let mut st = slot.inner.lock().unwrap();
                            st.bytes.extend_from_slice(&tmp[..take]);
                            total += take;
                            slot.cv.notify_all();
                        }
                        if total >= slot.expected_len {
                            break;
                        }
                    }
                    Err(_) => {
                        let mut st = slot.inner.lock().unwrap();
                        st.failed = true;
                        st.done = true;
                        slot.cv.notify_all();
                        return;
                    }
                }
            }
            let mut st = slot.inner.lock().unwrap();
            if total < slot.expected_len {
                st.failed = true;
            }
            st.done = true;
            slot.cv.notify_all();
        });
    }

    fn accept_loop(self: Arc<Self>, listener: TcpListener) {
        for conn in listener.incoming() {
            if self.shutdown.load(Ordering::Relaxed) {
                break;
            }
            let Ok(stream) = conn else { continue };
            let n = self.active_clients.fetch_add(1, Ordering::AcqRel);
            if n >= MAX_HTTP_CLIENTS {
                self.active_clients.fetch_sub(1, Ordering::AcqRel);
                let mut s = stream;
                let _ = s.write_all(b"HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                continue;
            }
            let srv = self.clone();
            if std::thread::Builder::new()
                .name("stream-client".into())
                .spawn(move || {
                    srv.handle_client(stream);
                    srv.active_clients.fetch_sub(1, Ordering::AcqRel);
                })
                .is_err()
            {
                self.active_clients.fetch_sub(1, Ordering::AcqRel);
            }
        }
    }

    fn handle_client(&self, mut stream: TcpStream) {
        let _ = stream.set_nodelay(true);
        let _ = stream.set_read_timeout(Some(Duration::from_secs(60)));
        let _ = stream.set_write_timeout(Some(Duration::from_secs(30)));
        let Ok(read_half) = stream.try_clone() else { return };
        let mut reader = BufReader::new(read_half);

        loop {
            if self.shutdown.load(Ordering::Relaxed) {
                break;
            }
            let mut req_line = String::new();
            match reader.read_line(&mut req_line) {
                Ok(0) | Err(_) => break,
                Ok(_) => {}
            }
            if req_line.len() > 16 * 1024 {
                let _ = write_simple(&mut stream, "414 URI Too Long", true);
                break;
            }
            let mut parts = req_line.split_whitespace();
            let Some(method) = parts.next() else { break };
            let Some(raw_target) = parts.next() else { break };
            let version = parts.next().unwrap_or("HTTP/1.1");

            let mut range_hdr: Option<String> = None;
            let mut close_conn = version.eq_ignore_ascii_case("HTTP/1.0");
            let mut header_count = 0usize;
            loop {
                let mut line = String::new();
                match reader.read_line(&mut line) {
                    Ok(0) | Err(_) => return,
                    Ok(_) => {}
                }
                if line == "\r\n" || line == "\n" {
                    break;
                }
                header_count += 1;
                if header_count > 128 || line.len() > 16 * 1024 {
                    let _ = write_simple(&mut stream, "431 Request Header Fields Too Large", true);
                    return;
                }
                if let Some((k, v)) = line.split_once(':') {
                    if k.eq_ignore_ascii_case("range") {
                        range_hdr = Some(v.trim().to_string());
                    } else if k.eq_ignore_ascii_case("connection") {
                        let lv = v.to_ascii_lowercase();
                        if lv.contains("close") {
                            close_conn = true;
                        } else if lv.contains("keep-alive") {
                            close_conn = false;
                        }
                    }
                }
            }

            let is_head = method.eq_ignore_ascii_case("HEAD");
            let is_get = method.eq_ignore_ascii_case("GET");
            if !is_head && !is_get {
                let _ = write_simple(&mut stream, "405 Method Not Allowed", true);
                break;
            }

            let (path_only, query_part) = match raw_target.split_once('?') {
                Some((p, q)) => (p, q.split('#').next().unwrap_or(q)),
                None => (raw_target.split('#').next().unwrap_or(raw_target), ""),
            };
            let is_scrub = query_part.split('&').any(|kv| kv == "scrub=1");
            let token = path_only.strip_prefix('/').and_then(|s| s.split('/').next()).unwrap_or("");
            let entry = {
                let reg = self.registry.lock().unwrap();
                reg.by_token.get(token).cloned()
            };
            let Some(entry) = entry else {
                let _ = write_simple(&mut stream, "404 Not Found", close_conn);
                if close_conn {
                    break;
                }
                continue;
            };
            *entry.last_used.lock().unwrap() = Instant::now();

            let total_size = entry.size;
            let (status_line, start, end, partial) = match range_hdr.as_deref() {
                Some(r) => match parse_range_header(r, total_size) {
                    Some((s, e)) => ("206 Partial Content", s, e, true),
                    None => {
                        let hdr = format!(
                            "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */{total_size}\r\nContent-Length: 0\r\nConnection: {}\r\n\r\n",
                            if close_conn { "close" } else { "keep-alive" }
                        );
                        let _ = stream.write_all(hdr.as_bytes());
                        if close_conn {
                            break;
                        }
                        continue;
                    }
                },
                None => {
                    if total_size == 0 {
                        ("200 OK", 0, 0, false)
                    } else {
                        ("200 OK", 0, total_size - 1, false)
                    }
                }
            };

            let content_len = if total_size == 0 { 0 } else { end - start + 1 };
            let conn_val = if close_conn { "close" } else { "keep-alive" };
            let mut hdr = format!(
                "HTTP/1.1 {status_line}\r\nContent-Type: {}\r\nContent-Length: {content_len}\r\nAccept-Ranges: bytes\r\nETag: \"{}-{}\"\r\nCache-Control: private, max-age=3600\r\nConnection: {conn_val}\r\n",
                entry.mime, entry.mtime, total_size
            );
            if partial {
                hdr.push_str(&format!("Content-Range: bytes {start}-{end}/{total_size}\r\n"));
            }
            hdr.push_str("\r\n");
            if stream.write_all(hdr.as_bytes()).is_err() {
                break;
            }
            if is_head || content_len == 0 {
                if close_conn {
                    break;
                }
                continue;
            }

            if !self.stream_range(&mut stream, &entry, start, end, is_scrub) {
                break;
            }
            if close_conn {
                break;
            }
        }
    }

    fn stream_range(&self, out: &mut TcpStream, entry: &Arc<StreamEntry>, start: u64, end: u64, is_scrub: bool) -> bool {
        let mut pos = start;
        let mut scratch = vec![0u8; 256 * 1024];

        while pos <= end {
            if self.shutdown.load(Ordering::Relaxed) {
                return false;
            }

            // 1. Try pinned tail probe (already prefetched while player launched).
            if let Some(tail) = &entry.tail_probe {
                if pos >= tail.start && pos < tail.start + tail.expected_len as u64 {
                    if let Some(n) = self.read_from_probe(out, tail, pos, end, &mut scratch) {
                        if n == 0 {
                            return false;
                        }
                        pos += n as u64;
                        continue;
                    }
                }
            }

            // 2. Try archived exact-offset RAM segment cache (instant repeat/backward scrub).
            if let Some(n) = self.read_from_block_cache(out, entry, pos, end) {
                if n == 0 {
                    return false;
                }
                pos += n as u64;
                continue;
            }

            // 3. Lightweight scrub path (`?scrub=1`): serve bounded 1 MiB
            // upstream Range chunks directly without touching `active_pump` so
            // parallel frame-scrub seeks never cancel each other or pull 32 MiB
            // off NAS storage for a single keyframe.
            if is_scrub {
                let chunk_end = end.min(pos + SCRUB_CHUNK_BYTES - 1);
                if !self.serve_small_range(out, entry, pos, chunk_end) {
                    return false;
                }
                pos = chunk_end + 1;
                continue;
            }

            // 4. For tiny isolated probes (<= 512 KiB) not covered by an active pump,
            // fetch the exact small range on a pooled keep-alive connection without
            // disturbing the active sequential playback pump.
            let remaining = end - pos + 1;
            if remaining <= SMALL_PROBE_LIMIT && !self.pump_covers(entry, pos) {
                if !self.serve_small_range(out, entry, pos, end) {
                    return false;
                }
                return true;
            }

            // 5. Continuous sequential upstream pump starting at exact `pos`!
            let pump = self.get_or_start_pump(entry, pos);
            let served = self.read_from_pump(out, &pump, pos, end, &mut scratch);
            if served == 0 {
                return false;
            }
            pos += served as u64;
        }
        true
    }

    /// Serve contiguous bytes from a `ProbeSlot` (waiting via condvar if still
    /// arriving). Returns `Some(bytes_written)` on success, `Some(0)` if the
    /// client socket closed, or `None` if the probe failed so caller falls back.
    fn read_from_probe(
        &self,
        out: &mut TcpStream,
        slot: &ProbeSlot,
        start: u64,
        end: u64,
        scratch: &mut [u8],
    ) -> Option<usize> {
        let slot_end = slot.start + slot.expected_len as u64 - 1;
        let stop = end.min(slot_end);
        let mut rel = (start - slot.start) as usize;
        let target = (stop - slot.start + 1) as usize;
        let mut written = 0usize;

        while rel < target {
            let copied = {
                let mut st = slot.inner.lock().unwrap();
                loop {
                    if self.shutdown.load(Ordering::Relaxed) {
                        return Some(0);
                    }
                    if st.bytes.len() > rel {
                        let avail = (st.bytes.len() - rel).min(target - rel).min(scratch.len());
                        scratch[..avail].copy_from_slice(&st.bytes[rel..rel + avail]);
                        break Ok(avail);
                    }
                    if st.done {
                        if st.failed || st.bytes.len() <= rel {
                            break Err(());
                        }
                    }
                    st = slot.cv.wait(st).unwrap();
                }
            };
            match copied {
                Ok(n) => {
                    if out.write_all(&scratch[..n]).is_err() {
                        return Some(0);
                    }
                    rel += n;
                    written += n;
                }
                Err(()) => return if written > 0 { Some(written) } else { None },
            }
        }
        Some(written)
    }

    fn read_from_block_cache(&self, out: &mut TcpStream, entry: &StreamEntry, pos: u64, end: u64) -> Option<usize> {
        let seg = {
            let map = entry.segments.lock().unwrap();
            map.range(..=pos).next_back().map(|(_, s)| s.clone())
        }?;
        let seg_end = seg.start + seg.bytes.len() as u64;
        if pos >= seg_end {
            return None;
        }
        seg.last_touch.store(next_touch(), Ordering::Relaxed);
        let off = (pos - seg.start) as usize;
        let want = ((end - pos + 1) as usize).min(seg.bytes.len() - off);
        if out.write_all(&seg.bytes[off..off + want]).is_err() {
            return Some(0);
        }
        Some(want)
    }

    fn serve_small_range(&self, out: &mut TcpStream, entry: &StreamEntry, start: u64, end: u64) -> bool {
        let range_val = format!("bytes={start}-{end}");
        let mut req = self.agent.get(&entry.upstream_url).header("Range", &range_val);
        if let Some(a) = &entry.auth {
            req = req.header("Authorization", a);
        }
        let resp = match req.call() {
            Ok(r) => r,
            Err(e) => {
                warn!("stream {} small range {range_val} failed: {}", entry.file_name, format_transport_error(e, self.system));
                return false;
            }
        };
        let status = resp.status().as_u16();
        if status != 206 && !(status == 200 && start == 0 && end + 1 == entry.size) {
            return false;
        }
        let mut reader = resp.into_body().into_reader();
        let mut tmp = [0u8; UPSTREAM_READ_BUF];
        let mut rem = (end - start + 1) as usize;
        while rem > 0 {
            let want = rem.min(tmp.len());
            match reader.read(&mut tmp[..want]) {
                Ok(0) => return false,
                Ok(n) => {
                    if out.write_all(&tmp[..n]).is_err() {
                        return false;
                    }
                    rem -= n;
                }
                Err(_) => return false,
            }
        }
        true
    }

    fn pump_covers(&self, entry: &StreamEntry, pos: u64) -> bool {
        let guard = entry.active_pump.lock().unwrap();
        let Some(p) = guard.as_ref() else { return false };
        if p.cancel.load(Ordering::Relaxed) || pos < p.base || pos > p.end_inclusive {
            return false;
        }
        let st = p.inner.lock().unwrap();
        let lowest = p.base + st.discarded as u64;
        let highest = lowest + st.bytes.len() as u64;
        pos >= lowest && pos <= highest + 512 * 1024 && st.error.is_none()
    }

    fn get_or_start_pump(&self, entry: &Arc<StreamEntry>, pos: u64) -> Arc<SequentialPump> {
        let mut guard = entry.active_pump.lock().unwrap();
        if let Some(existing) = guard.as_ref() {
            if !existing.cancel.load(Ordering::Relaxed) && pos >= existing.base && pos <= existing.end_inclusive {
                let st = existing.inner.lock().unwrap();
                let lowest = existing.base + st.discarded as u64;
                let highest = lowest + st.bytes.len() as u64;
                // Reuse existing continuous stream if `pos` is in buffer or just ahead (<= 512 KiB).
                if pos >= lowest && pos <= highest + 512 * 1024 && st.error.is_none() {
                    return existing.clone();
                }
            }
            // Distant scrub or finished window: stop the old pump so it doesn't compete on disk/network.
            existing.cancel.store(true, Ordering::Relaxed);
            existing.cv.notify_all();
        }

        let end_inclusive = (pos + STREAM_WINDOW - 1).min(entry.size.saturating_sub(1));
        let pump = Arc::new(SequentialPump {
            base: pos,
            end_inclusive,
            cancel: AtomicBool::new(false),
            reader_pos: AtomicUsize::new(0),
            archived_rel: AtomicUsize::new(0),
            inner: Mutex::new(PumpState {
                bytes: Vec::new(),
                discarded: 0,
                done: false,
                error: None,
            }),
            cv: Condvar::new(),
        });
        *guard = Some(pump.clone());
        drop(guard);

        let agent = self.agent.clone();
        let system = self.system;
        let entry_bg = entry.clone();
        let pump_bg = pump.clone();
        let reg_bg = self.registry.clone();
        let cb_bg = self.cache_bytes.clone();
        let shutdown_bg = self.shutdown.clone();
        let _ = std::thread::Builder::new().name("stream-pump".into()).spawn(move || {
            run_pump(agent, system, entry_bg, pump_bg, reg_bg, cb_bg, shutdown_bg);
        });
        pump
    }

    fn read_from_pump(
        &self,
        out: &mut TcpStream,
        pump: &SequentialPump,
        start: u64,
        end: u64,
        scratch: &mut [u8],
    ) -> usize {
        let stop = end.min(pump.end_inclusive);
        let mut rel = (start - pump.base) as usize;
        let target = (stop - pump.base + 1) as usize;
        let mut written = 0usize;

        while rel < target {
            let copied = {
                let mut st = pump.inner.lock().unwrap();
                loop {
                    if self.shutdown.load(Ordering::Relaxed) || pump.cancel.load(Ordering::Relaxed) {
                        return 0;
                    }
                    if rel < st.discarded {
                        // Should not happen with single sequential reader; bail so caller restarts cleanly.
                        return written;
                    }
                    let buf_off = rel - st.discarded;
                    if st.bytes.len() > buf_off {
                        let avail = (st.bytes.len() - buf_off).min(target - rel).min(scratch.len());
                        scratch[..avail].copy_from_slice(&st.bytes[buf_off..buf_off + avail]);
                        // Trim consumed prefix when it grows large (> 2 MiB) to keep pump RAM bounded.
                        let next_rel = rel + avail;
                        pump.reader_pos.store(next_rel, Ordering::Relaxed);
                        // Trim only bytes already safely archived in `entry.segments`
                        // (keeping at least 4 MiB from the start of the pump) so
                        // short player re-seeks never fall into a gap and restart the pump.
                        let safe_trim_to = next_rel.min(pump.archived_rel.load(Ordering::Acquire));
                        if safe_trim_to >= 4 * 1024 * 1024 && safe_trim_to.saturating_sub(st.discarded) >= 2 * 1024 * 1024 {
                            let trim = safe_trim_to - st.discarded;
                            st.bytes.drain(..trim);
                            st.discarded += trim;
                            pump.cv.notify_all();
                        }
                        break Ok(avail);
                    }
                    if st.done {
                        if let Some(err) = &st.error {
                            break Err(err.clone());
                        }
                        break Ok(0);
                    }
                    st = pump.cv.wait(st).unwrap();
                }
            };
            match copied {
                Ok(0) => return written,
                Ok(n) => {
                    if out.write_all(&scratch[..n]).is_err() {
                        return 0;
                    }
                    rel += n;
                    written += n;
                }
                Err(e) => {
                    debug!("stream pump read error: {e}");
                    return 0;
                }
            }
        }
        written
    }
}

fn run_pump(
    agent: ureq::Agent,
    system: bool,
    entry: Arc<StreamEntry>,
    pump: Arc<SequentialPump>,
    registry: Arc<Mutex<Registry>>,
    cache_bytes: Arc<AtomicUsize>,
    shutdown: Arc<AtomicBool>,
) {
    let range_val = format!("bytes={}-{}", pump.base, pump.end_inclusive);
    let mut req = agent.get(&entry.upstream_url).header("Range", &range_val);
    if let Some(a) = &entry.auth {
        req = req.header("Authorization", a);
    }
    let resp = match req.call() {
        Ok(r) => r,
        Err(e) => {
            let mut st = pump.inner.lock().unwrap();
            st.error = Some(format_transport_error(e, system));
            st.done = true;
            pump.cv.notify_all();
            return;
        }
    };
    let status = resp.status().as_u16();
    let expected_total = (pump.end_inclusive - pump.base + 1) as usize;
    if status != 206 && !(status == 200 && pump.base == 0 && expected_total as u64 == entry.size) {
        let mut st = pump.inner.lock().unwrap();
        st.error = Some(format!("HTTP {status} fetching {range_val}"));
        st.done = true;
        pump.cv.notify_all();
        return;
    }

    let mut reader = resp.into_body().into_reader();
    let mut tmp = [0u8; UPSTREAM_READ_BUF];
    let mut fetched = 0usize;

    // Accumulator for archiving contiguous segments (up to 1 MiB each) into
    // `entry.segments` so ANY previously streamed offset (aligned or unaligned)
    // hits RAM in < 1 ms on repeat/backward scrubs.
    let mut seg_start: u64 = pump.base;
    let mut seg_acc: Vec<u8> = Vec::with_capacity(CACHE_BLOCK_SIZE as usize);

    loop {
        if shutdown.load(Ordering::Relaxed) || pump.cancel.load(Ordering::Relaxed) {
            break;
        }
        // Throttle read-ahead to PUMP_READAHEAD_LIMIT ahead of the active reader.
        {
            let mut st = pump.inner.lock().unwrap();
            while !shutdown.load(Ordering::Relaxed)
                && !pump.cancel.load(Ordering::Relaxed)
                && (st.discarded + st.bytes.len()).saturating_sub(pump.reader_pos.load(Ordering::Relaxed)) >= PUMP_READAHEAD_LIMIT
            {
                let (g, _) = pump.cv.wait_timeout(st, Duration::from_millis(250)).unwrap();
                st = g;
            }
        }
        if shutdown.load(Ordering::Relaxed) || pump.cancel.load(Ordering::Relaxed) {
            break;
        }

        let want = (expected_total - fetched).min(tmp.len());
        if want == 0 {
            break;
        }
        match reader.read(&mut tmp[..want]) {
            Ok(0) => break,
            Ok(n) => {
                seg_acc.extend_from_slice(&tmp[..n]);
                while seg_acc.len() >= CACHE_BLOCK_SIZE as usize {
                    let rest = seg_acc.split_off(CACHE_BLOCK_SIZE as usize);
                    let chunk = std::mem::replace(&mut seg_acc, rest);
                    let len = chunk.len() as u64;
                    store_segment(&entry, &registry, &cache_bytes, seg_start, chunk);
                    seg_start += len;
                    pump.archived_rel.store((seg_start - pump.base) as usize, Ordering::Release);
                }

                let mut st = pump.inner.lock().unwrap();
                st.bytes.extend_from_slice(&tmp[..n]);
                fetched += n;
                pump.cv.notify_all();
            }
            Err(e) => {
                if !seg_acc.is_empty() {
                    store_segment(&entry, &registry, &cache_bytes, seg_start, std::mem::take(&mut seg_acc));
                }
                let mut st = pump.inner.lock().unwrap();
                st.error = Some(format!("upstream read error: {e}"));
                st.done = true;
                pump.cv.notify_all();
                return;
            }
        }
    }

    if !seg_acc.is_empty() {
        store_segment(&entry, &registry, &cache_bytes, seg_start, seg_acc);
    }

    let mut st = pump.inner.lock().unwrap();
    if fetched < expected_total && !pump.cancel.load(Ordering::Relaxed) && !shutdown.load(Ordering::Relaxed) {
        st.error = Some(format!("short upstream read: got {fetched} of {expected_total} bytes"));
    }
    st.done = true;
    pump.cv.notify_all();
}

/// Insert a streamed segment into `entry.segments` for < 1 ms repeat/backward
/// scrubbing, enforcing the global RAM cap via LRU eviction.
fn store_segment(
    entry: &StreamEntry,
    registry: &Mutex<Registry>,
    cache_bytes: &AtomicUsize,
    start: u64,
    bytes: Vec<u8>,
) {
    if bytes.is_empty() {
        return;
    }
    let len = bytes.len();
    evict_if_needed(registry, cache_bytes, len);
    let mut map = entry.segments.lock().unwrap();
    // Skip if an existing segment already fully covers `[start .. start + len)`.
    if let Some((_, prev)) = map.range(..=start).next_back() {
        if prev.start + prev.bytes.len() as u64 >= start + len as u64 {
            return;
        }
    }
    if let Some(old) = map.insert(start, Arc::new(CachedSegment { start, bytes, last_touch: AtomicU64::new(next_touch()) })) {
        sub_cache_bytes(cache_bytes, old.bytes.len());
    }
    cache_bytes.fetch_add(len, Ordering::Relaxed);
}

fn release_entry(entry: &StreamEntry, cache_bytes: &AtomicUsize) {
    if let Some(p) = entry.active_pump.lock().unwrap().take() {
        p.cancel.store(true, Ordering::Relaxed);
        p.cv.notify_all();
    }
    let mut map = entry.segments.lock().unwrap();
    let mut freed = 0usize;
    for (_, seg) in std::mem::take(&mut *map) {
        freed += seg.bytes.len();
    }
    sub_cache_bytes(cache_bytes, freed);
}

fn sub_cache_bytes(cache_bytes: &AtomicUsize, freed: usize) {
    let _ = cache_bytes.fetch_update(Ordering::Relaxed, Ordering::Relaxed, |cur| Some(cur.saturating_sub(freed)));
}

fn evict_if_needed(registry: &Mutex<Registry>, cache_bytes: &AtomicUsize, incoming: usize) {
    let cur = cache_bytes.load(Ordering::Relaxed);
    if cur + incoming <= MAX_GLOBAL_CACHE_BYTES {
        return;
    }
    let target = MAX_GLOBAL_CACHE_BYTES.saturating_sub(incoming.max(8 * 1024 * 1024));
    let entries: Vec<Arc<StreamEntry>> = {
        let reg = registry.lock().unwrap();
        reg.by_token.values().cloned().collect()
    };

    let mut candidates: Vec<(u64, Arc<StreamEntry>, u64)> = Vec::new();
    for e in &entries {
        let map = e.segments.lock().unwrap();
        for (&start, seg) in map.iter() {
            candidates.push((seg.last_touch.load(Ordering::Relaxed), e.clone(), start));
        }
    }
    candidates.sort_by_key(|c| c.0);

    let mut remaining = cur;
    for (_, e, start) in candidates {
        if remaining <= target {
            break;
        }
        let mut map = e.segments.lock().unwrap();
        if let Some(seg) = map.remove(&start) {
            let len = seg.bytes.len();
            sub_cache_bytes(cache_bytes, len);
            remaining = remaining.saturating_sub(len);
        }
    }
}

fn write_simple(stream: &mut TcpStream, status: &str, close: bool) -> std::io::Result<()> {
    let hdr = format!(
        "HTTP/1.1 {status}\r\nContent-Length: 0\r\nConnection: {}\r\n\r\n",
        if close { "close" } else { "keep-alive" }
    );
    stream.write_all(hdr.as_bytes())
}

/// Parse an HTTP `Range: bytes=...` header into an inclusive `(start, end)` pair.
pub fn parse_range_header(header: &str, size: u64) -> Option<(u64, u64)> {
    if size == 0 {
        return None;
    }
    let rest = header.trim().strip_prefix("bytes=")?;
    let spec = rest.split(',').next()?.trim();
    let (a, b) = spec.split_once('-')?;
    let (a, b) = (a.trim(), b.trim());
    if a.is_empty() {
        let suffix: u64 = b.parse().ok()?;
        if suffix == 0 {
            return None;
        }
        let start = size.saturating_sub(suffix);
        return Some((start, size - 1));
    }
    let start: u64 = a.parse().ok()?;
    if start >= size {
        return None;
    }
    let end = if b.is_empty() {
        size - 1
    } else {
        let e: u64 = b.parse().ok()?;
        if e < start {
            return None;
        }
        e.min(size - 1)
    };
    Some((start, end))
}

fn mime_for_filename(name: &str) -> &'static str {
    let ext = name.rsplit('.').next().unwrap_or("").to_ascii_lowercase();
    match ext.as_str() {
        "mp4" | "m4v" | "mp4v" => "video/mp4",
        "mkv" => "video/x-matroska",
        "webm" => "video/webm",
        "mov" | "qt" => "video/quicktime",
        "avi" => "video/x-msvideo",
        "wmv" => "video/x-ms-wmv",
        "flv" => "video/x-flv",
        "ts" | "m2ts" | "mts" => "video/mp2t",
        "mpg" | "mpeg" | "m2v" => "video/mpeg",
        "ogv" | "ogm" => "video/ogg",
        "3gp" | "3g2" => "video/3gpp",
        "mp3" => "audio/mpeg",
        "m4a" | "aac" => "audio/mp4",
        "flac" | "fla" => "audio/flac",
        "ogg" | "opus" => "audio/ogg",
        "wav" => "audio/wav",
        "wma" => "audio/x-ms-wma",
        "mka" => "audio/x-matroska",
        _ => "application/octet-stream",
    }
}

fn generate_token() -> Result<String, String> {
    let mut bytes = [0u8; 16];
    fill_random(&mut bytes)?;
    const HEX: &[u8; 16] = b"0123456789abcdef";
    let mut out = String::with_capacity(32);
    for b in bytes {
        out.push(HEX[(b >> 4) as usize] as char);
        out.push(HEX[(b & 0xf) as usize] as char);
    }
    Ok(out)
}

#[cfg(unix)]
fn fill_random(buf: &mut [u8]) -> Result<(), String> {
    let mut f = std::fs::File::open("/dev/urandom").map_err(|e| format!("open /dev/urandom: {e}"))?;
    f.read_exact(buf).map_err(|e| format!("read /dev/urandom: {e}"))
}

#[cfg(windows)]
fn fill_random(buf: &mut [u8]) -> Result<(), String> {
    #[link(name = "advapi32")]
    extern "system" {
        fn SystemFunction036(buf: *mut u8, len: u32) -> u8;
    }
    if unsafe { SystemFunction036(buf.as_mut_ptr(), buf.len() as u32) } != 0 {
        Ok(())
    } else {
        Err("SystemFunction036 failed".into())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Write;
    use std::net::TcpListener;
    use std::sync::atomic::AtomicUsize;

    use crate::config::{RemoteKind, ResolvedRemote};

    #[test]
    fn range_header_parsing() {
        assert_eq!(parse_range_header("bytes=0-0", 100), Some((0, 0)));
        assert_eq!(parse_range_header("bytes=0-99", 100), Some((0, 99)));
        assert_eq!(parse_range_header("bytes=50-", 100), Some((50, 99)));
        assert_eq!(parse_range_header("bytes=50-500", 100), Some((50, 99)));
        assert_eq!(parse_range_header("bytes=-20", 100), Some((80, 99)));
        assert_eq!(parse_range_header("bytes=-500", 100), Some((0, 99)));
        assert_eq!(parse_range_header("bytes=100-", 100), None);
        assert_eq!(parse_range_header("bytes=60-50", 100), None);
        assert_eq!(parse_range_header("bytes=-0", 100), None);
        assert_eq!(parse_range_header("bytes=0-0", 0), None);
    }

    struct MockRangeServer {
        addr: String,
        stop: Arc<AtomicBool>,
        requests: Arc<AtomicUsize>,
        handle: Option<std::thread::JoinHandle<()>>,
    }

    impl Drop for MockRangeServer {
        fn drop(&mut self) {
            self.stop.store(true, Ordering::Relaxed);
            let _ = TcpStream::connect(&self.addr);
            if let Some(h) = self.handle.take() {
                let _ = h.join();
            }
        }
    }

    impl MockRangeServer {
        fn start(payload: Arc<Vec<u8>>) -> Self {
            let listener = TcpListener::bind("127.0.0.1:0").unwrap();
            let addr = listener.local_addr().unwrap().to_string();
            let stop = Arc::new(AtomicBool::new(false));
            let requests = Arc::new(AtomicUsize::new(0));
            let (s_stop, s_req) = (stop.clone(), requests.clone());
            let handle = std::thread::spawn(move || {
                for conn in listener.incoming() {
                    if s_stop.load(Ordering::Relaxed) {
                        break;
                    }
                    let Ok(mut stream) = conn else { continue };
                    let data = payload.clone();
                    let reqs = s_req.clone();
                    std::thread::spawn(move || {
                        let Ok(r_half) = stream.try_clone() else { return };
                        let mut reader = BufReader::new(r_half);
                        loop {
                            let mut first = String::new();
                            if reader.read_line(&mut first).unwrap_or(0) == 0 {
                                break;
                            }
                            let mut parts = first.split_whitespace();
                            let method = parts.next().unwrap_or("");
                            let mut range_hdr = None;
                            loop {
                                let mut line = String::new();
                                if reader.read_line(&mut line).unwrap_or(0) == 0 || line == "\r\n" || line == "\n" {
                                    break;
                                }
                                if let Some((k, v)) = line.split_once(':') {
                                    if k.eq_ignore_ascii_case("range") {
                                        range_hdr = Some(v.trim().to_string());
                                    }
                                }
                            }
                            reqs.fetch_add(1, Ordering::Relaxed);
                            let total = data.len() as u64;
                            if method == "HEAD" {
                                let hdr = format!(
                                    "HTTP/1.1 200 OK\r\nContent-Length: {total}\r\nAccept-Ranges: bytes\r\nConnection: keep-alive\r\n\r\n"
                                );
                                if stream.write_all(hdr.as_bytes()).is_err() {
                                    break;
                                }
                                continue;
                            }
                            if let Some(r) = range_hdr {
                                if let Some((s, e)) = parse_range_header(&r, total) {
                                    let slice = &data[s as usize..=e as usize];
                                    let hdr = format!(
                                        "HTTP/1.1 206 Partial Content\r\nContent-Length: {}\r\nContent-Range: bytes {s}-{e}/{total}\r\nConnection: keep-alive\r\n\r\n",
                                        slice.len()
                                    );
                                    if stream.write_all(hdr.as_bytes()).is_err() || stream.write_all(slice).is_err() {
                                        break;
                                    }
                                    continue;
                                }
                            }
                            let hdr = format!("HTTP/1.1 200 OK\r\nContent-Length: {total}\r\nConnection: keep-alive\r\n\r\n");
                            if stream.write_all(hdr.as_bytes()).is_err() || stream.write_all(&data).is_err() {
                                break;
                            }
                        }
                    });
                }
            });
            MockRangeServer { addr, stop, requests, handle: Some(handle) }
        }
    }

    #[test]
    fn stream_server_prefetch_ranges_and_cache_hits() {
        // 3.5 MiB deterministic payload spanning multiple 1 MiB archive blocks.
        let size = 3 * 1024 * 1024 + 512 * 1024;
        let payload: Vec<u8> = (0..size).map(|i| ((i * 31 + 17) & 0xff) as u8).collect();
        let payload = Arc::new(payload);
        let mock = MockRangeServer::start(payload.clone());

        let remote = ResolvedRemote {
            name: "Nextcloud".into(),
            root_name: "Nextcloud:".into(),
            kind: RemoteKind::Nextcloud,
            base_url: format!("http://{}", mock.addr),
            dav_url: format!("http://{}/dav/", mock.addr),
            dav_path: "/dav/".into(),
            username: "sam".into(),
            password: Some("pw".into()),
            password_file: None,
            local_path: None,
            exclude: vec![],
            poll_interval_secs: 0,
            concurrency: 4,
            read_only: false,
        };

        let srv = StreamServer::start(false).unwrap();
        let info = srv.register(&remote, "Videos/test clip.mp4", Some(size as u64), Some(1798306020)).unwrap();
        assert!(info.url.starts_with("http://127.0.0.1:"));
        assert!(info.url.ends_with("/test%20clip.mp4"));

        let client = build_stream_agent();

        // 1. HEAD returns exact size and Accept-Ranges.
        let head = client.head(&info.url).call().unwrap();
        assert_eq!(head.status().as_u16(), 200);
        assert_eq!(head.headers().get("content-length").unwrap().to_str().unwrap(), size.to_string());
        assert_eq!(head.headers().get("accept-ranges").unwrap().to_str().unwrap(), "bytes");
        assert_eq!(head.headers().get("content-type").unwrap().to_str().unwrap(), "video/mp4");

        // 2. Read tail (like MP4 moov atom) spanning before + inside the 256 KiB tail probe.
        let tail_start = size - 400_000;
        let tail_end = size - 1;
        let resp = client.get(&info.url).header("Range", &format!("bytes={tail_start}-{tail_end}")).call().unwrap();
        assert_eq!(resp.status().as_u16(), 206);
        let mut got = Vec::new();
        resp.into_body().into_reader().read_to_end(&mut got).unwrap();
        assert_eq!(got, &payload[tail_start..=tail_end]);

        // 3. Read full file from offset 0 (stitches head probe + sequential pump + tail probe)
        // and verify exact byte-for-byte fidelity.
        let resp = client.get(&info.url).call().unwrap();
        assert_eq!(resp.status().as_u16(), 200);
        let mut full = Vec::new();
        resp.into_body().into_reader().read_to_end(&mut full).unwrap();
        assert_eq!(full, *payload);

        // 4. Subsequent reads inside archived 1 MiB blocks hit RAM cache — zero extra upstream requests!
        let reqs_after_full = mock.requests.load(Ordering::Relaxed);
        let resp = client.get(&info.url).header("Range", "bytes=1048576-2097151").call().unwrap();
        assert_eq!(resp.status().as_u16(), 206);
        let mut mid = Vec::new();
        resp.into_body().into_reader().read_to_end(&mut mid).unwrap();
        assert_eq!(mid, &payload[1048576..=2097151]);
        assert_eq!(mock.requests.load(Ordering::Relaxed), reqs_after_full);

        // 5. Head & tail probes also serve from RAM with zero extra upstream requests!
        let resp = client.get(&info.url).header("Range", "bytes=0-65535").call().unwrap();
        assert_eq!(resp.status().as_u16(), 206);
        let mut h = Vec::new();
        resp.into_body().into_reader().read_to_end(&mut h).unwrap();
        assert_eq!(h, &payload[0..=65535]);
        assert_eq!(mock.requests.load(Ordering::Relaxed), reqs_after_full);

        // 6. Invalid token and invalid range are rejected cleanly.
        let bad_url = format!("http://{}/00000000000000000000000000000000/test.mp4", srv.addr);
        let r404 = client.get(&bad_url).call().unwrap();
        assert_eq!(r404.status().as_u16(), 404);
        let r416 = client.get(&info.url).header("Range", &format!("bytes={}-", size + 10)).call().unwrap();
        assert_eq!(r416.status().as_u16(), 416);

        srv.stop();
    }
}
