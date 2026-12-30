//! `trawlr --play PLAYER ARGS...`: start a media player, but hand it Trawlr's
//! local HTTP Range stream instead of a file that sits on a slow network or
//! FUSE mount (rclone, sshfs, NFS, SMB, ...) of a remote Trawlr indexes.
//!
//! The file manager opens videos through this (see
//! `dist/io.trawlr.Trawlr-play.desktop`), so a double-click in the folder
//! gets the same fast seeking as opening the file from the search window.
//! Everything here is best effort: when a path is local, unknown, or the
//! daemon cannot be asked, the player gets the argument unchanged.

use std::path::{Path, PathBuf};

/// A remote that Trawlr indexes and the local folder it is mounted at.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct MountedRemote {
    pub name: String,
    pub local_path: PathBuf,
}

/// The local path an argument names: an absolute path or a `file://` URI.
/// Other arguments (options, `http://` URLs, relative names) give `None`.
pub fn local_path_arg(arg: &str) -> Option<PathBuf> {
    if let Some(rest) = arg.strip_prefix("file://") {
        // file:///abs/path or file://localhost/abs/path
        let path = rest.strip_prefix("localhost").unwrap_or(rest);
        if !path.starts_with('/') {
            return None;
        }
        let path = path.split(['?', '#']).next().unwrap_or(path);
        return Some(PathBuf::from(crate::remote::percent_decode(path)));
    }
    if arg.starts_with('/') {
        return Some(PathBuf::from(arg));
    }
    None
}

/// The remote and remote-relative path (`a/b/c.mkv`) that `path` is under,
/// choosing the deepest matching mount.
pub fn remote_for_path(path: &Path, remotes: &[MountedRemote]) -> Option<(String, String)> {
    let mut best: Option<(&MountedRemote, String)> = None;
    for r in remotes {
        let Ok(rel) = path.strip_prefix(&r.local_path) else { continue };
        let rel = rel.to_str()?.replace('\\', "/");
        if rel.is_empty() {
            continue;
        }
        if best.as_ref().map_or(true, |(b, _)| r.local_path.as_os_str().len() > b.local_path.as_os_str().len()) {
            best = Some((r, rel));
        }
    }
    best.map(|(r, rel)| (r.name.clone(), rel))
}

/// Whether a filesystem type is backed by the network or a cloud service,
/// where reading through the mount is slower than Trawlr's own stream.
/// Local FUSE filesystems (fuseblk for NTFS, encfs, ...) are not.
pub fn is_slow_remote_fs(fstype: &str) -> bool {
    let t = fstype.to_ascii_lowercase();
    if matches!(t.as_str(), "cifs" | "smb3" | "smbfs" | "nfs" | "nfs4" | "davfs" | "9p" | "afs" | "ceph") {
        return true;
    }
    if t == "fuse" || t.starts_with("fuse.") {
        if t == "fuseblk" {
            return false;
        }
        return ["rclone", "sshfs", "dav", "gvfs", "s3", "smb", "ftp", "nextcloud", "onedrive", "gdrive", "google", "dropbox"]
            .iter()
            .any(|k| t.contains(k));
    }
    false
}

/// Whether `path` is on a slow network/cloud mount (Linux). Elsewhere a path
/// under a remote's local folder is taken to be such a mount.
#[cfg(target_os = "linux")]
pub fn on_slow_mount(path: &Path) -> bool {
    use std::os::unix::ffi::OsStrExt;
    let p = path.as_os_str().as_bytes();
    let mut best: Option<(usize, String)> = None;
    for m in crate::mounts::read_mounts() {
        let mp = m.mount_point.as_slice();
        let under = mp == b"/" || p == mp || (p.starts_with(mp) && p.get(mp.len()) == Some(&b'/'));
        if under && best.as_ref().map_or(true, |(len, _)| mp.len() > *len) {
            best = Some((mp.len(), m.fstype));
        }
    }
    best.is_some_and(|(_, t)| is_slow_remote_fs(&t))
}

#[cfg(not(target_os = "linux"))]
pub fn on_slow_mount(_path: &Path) -> bool {
    true
}

/// Whether the program is VLC, which gets flags tuned for a localhost stream.
pub fn is_vlc(program: &str) -> bool {
    let base = Path::new(program).file_name().and_then(|n| n.to_str()).unwrap_or(program).to_ascii_lowercase();
    matches!(base.as_str(), "vlc" | "vlc.exe" | "cvlc")
}

/// Rewrite the player's arguments: each file argument that `stream_url` can
/// turn into a stream URL is replaced by it. For VLC the first replaced
/// argument is preceded by a small network buffer (trawlrd already keeps a
/// read-ahead cache on 127.0.0.1) and reconnecting, unless the caller set a
/// buffer itself. Returns the new arguments and how many were replaced.
pub fn rewrite_player_args(program: &str, args: &[String], mut stream_url: impl FnMut(&str) -> Option<String>) -> (Vec<String>, usize) {
    let vlc = is_vlc(program);
    let has_cache = args.iter().any(|a| a.starts_with("--network-caching"));
    let mut out = Vec::with_capacity(args.len() + 2);
    let mut replaced = 0;
    for a in args {
        match stream_url(a) {
            Some(url) => {
                if replaced == 0 && vlc && !has_cache {
                    out.push("--network-caching=150".to_string());
                    out.push("--http-reconnect".to_string());
                }
                out.push(url);
                replaced += 1;
            }
            None => out.push(a.clone()),
        }
    }
    (out, replaced)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn nc() -> Vec<MountedRemote> {
        vec![
            MountedRemote { name: "Nextcloud".into(), local_path: "/home/u/Nextcloud-Cloud".into() },
            MountedRemote { name: "Deep".into(), local_path: "/home/u/Nextcloud-Cloud/Shared".into() },
        ]
    }

    #[test]
    fn file_args() {
        assert_eq!(local_path_arg("/a/b c.mkv"), Some(PathBuf::from("/a/b c.mkv")));
        assert_eq!(local_path_arg("file:///a/b%20c%20(2).mp4"), Some(PathBuf::from("/a/b c (2).mp4")));
        assert_eq!(local_path_arg("file://localhost/a/x.mp4"), Some(PathBuf::from("/a/x.mp4")));
        assert_eq!(local_path_arg("--started-from-file"), None);
        assert_eq!(local_path_arg("http://127.0.0.1/x"), None);
        assert_eq!(local_path_arg("rel.mp4"), None);
    }

    #[test]
    fn maps_to_deepest_remote() {
        let r = nc();
        assert_eq!(
            remote_for_path(Path::new("/home/u/Nextcloud-Cloud/Videos/a b.mkv"), &r),
            Some(("Nextcloud".into(), "Videos/a b.mkv".into()))
        );
        assert_eq!(remote_for_path(Path::new("/home/u/Nextcloud-Cloud/Shared/x.mp4"), &r), Some(("Deep".into(), "x.mp4".into())));
        assert_eq!(remote_for_path(Path::new("/home/u/Nextcloud-Cloudy/x.mp4"), &r), None);
        assert_eq!(remote_for_path(Path::new("/home/u/Nextcloud-Cloud"), &r), None);
        assert_eq!(remote_for_path(Path::new("/tmp/x.mp4"), &r), None);
    }

    #[test]
    fn slow_fs_types() {
        assert!(is_slow_remote_fs("fuse.rclone"));
        assert!(is_slow_remote_fs("nfs4"));
        assert!(is_slow_remote_fs("cifs"));
        assert!(!is_slow_remote_fs("fuseblk"));
        assert!(!is_slow_remote_fs("ext4"));
        assert!(!is_slow_remote_fs("fuse.encfs"));
    }

    #[test]
    fn rewrites_only_mapped_args_and_tunes_vlc() {
        let args: Vec<String> = ["--started-from-file", "/m/a.mkv", "/local/b.mkv", "/m/c.mkv"].iter().map(|s| s.to_string()).collect();
        let url = |a: &str| a.strip_prefix("/m/").map(|n| format!("http://127.0.0.1:1/t/{n}"));
        let (out, n) = rewrite_player_args("/usr/bin/vlc", &args, url);
        assert_eq!(n, 2);
        assert_eq!(
            out,
            ["--started-from-file", "--network-caching=150", "--http-reconnect", "http://127.0.0.1:1/t/a.mkv", "/local/b.mkv", "http://127.0.0.1:1/t/c.mkv"]
        );
        let (out, n) = rewrite_player_args("mpv", &args, url);
        assert_eq!(n, 2);
        assert!(!out.iter().any(|a| a.starts_with("--network-caching")));
        let (out, n) = rewrite_player_args("vlc", &args, |_| None);
        assert_eq!((out, n), (args.clone(), 0));
    }
}
