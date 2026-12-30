// What differs between Linux, Windows and macOS outside the window itself:
// where the index service listens, how paths are written, the file manager.
#pragma once
#include <QChar>
#include <QImage>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <functional>

namespace Platform {

// Where trawlrd listens: a socket path, or a pipe name on Windows.
QString daemonSocket();

// What joins the parts of a path the service sends: '/', or '\' on Windows.
QChar separator();

// The command that starts the service, for messages.
QString startServiceHint();

// Show the items selected in their folders in the file manager. Opens
// `fallbackDir` if the file manager cannot be asked.
void showInFileManager(QObject *ctx, const QStringList &paths, const QString &fallbackDir);

// Windows cloud-file attributes that mean the data is not on this device
// yet: reading or opening the file makes the sync client (Nextcloud, OneDrive)
// download it first, and the shell waits for the whole file.
constexpr quint32 kAttrOffline = 0x1000;             // FILE_ATTRIBUTE_OFFLINE
constexpr quint32 kAttrRecallOnOpen = 0x40000;       // FILE_ATTRIBUTE_RECALL_ON_OPEN
constexpr quint32 kAttrRecallOnDataAccess = 0x400000; // FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS
constexpr bool attributesMeanNotOnDevice(quint32 attributes)
{
    return attributes != 0xFFFFFFFFu // INVALID_FILE_ATTRIBUTES
        && (attributes & (kAttrOffline | kAttrRecallOnOpen | kAttrRecallOnDataAccess)) != 0;
}

// macOS File Provider: a "dataless" file whose contents are still in the cloud.
constexpr quint32 kFlagDataless = 0x40000000; // SF_DATALESS
constexpr bool flagsMeanDataless(quint32 flags) { return (flags & kFlagDataless) != 0; }

// Whether `path` is a cloud placeholder whose contents a sync client has not
// downloaded yet (Windows cloud files, macOS File Provider). Only reads the
// file's attributes, which never downloads anything. Always false on Linux.
bool isCloudPlaceholder(const QString &path);

// Whether `path` is a file or folder in a sync client's folder (Nextcloud,
// OneDrive) with contents on this device that the client can drop while
// keeping the cloud copy, as Explorer's "Free up space" does; and asking it
// to. Windows only: elsewhere a sync client's local copy cannot be removed
// without deleting it on the server too.
bool canFreeUpSyncedSpace(const QString &path);
bool freeUpSyncedSpace(const QString &path);

// Open a local file or folder in its default app, then call `done` (on the
// window's thread, only while `ctx` is alive) with whether that worked. On
// Windows this runs off the window's thread: the shell can wait minutes for a
// sync client to download a file before it starts the app.
void openLocal(QObject *ctx, const QString &path, std::function<void(bool)> done);

// Whether this platform exposes a native "Open With..." chooser dialog
// (Windows' SHOpenWithDialog).
bool hasOpenWith();

// Show the system's "Open With..." dialog for a local file, letting the user
// pick an app (and optionally set it as the default) and launch it. Runs off
// the UI thread on Windows; calls `done` on the window's thread (while `ctx`
// is alive) with false only on failure (canceling the dialog reports true).
void openWith(QObject *ctx, const QString &path, std::function<void(bool)> done);

// Test hook: intercept "Open With..." invocations without showing a system dialog.
void setOpenWithHandlerForTest(std::function<bool(const QString &)> handler);

// Open the file manager's properties dialog for the items.
void showProperties(QObject *ctx, const QStringList &paths);

// Whether `path` sits on a FUSE/network mount (rclone, sshfs, davfs, WinFsp,
// SMB/NFS) or is an unhydrated cloud placeholder, where Trawlr's built-in
// HTTP Range streaming proxy is much faster than opening the mount path.
bool isNetworkOrFusePath(const QString &path);

// Whether the default media player for `fileName` accepts HTTP stream URLs
// directly (so opening a remote video can stream immediately instead of
// downloading the entire file or traversing FUSE).
bool canOpenStreamUrl(const QString &fileName);

// Launch the user's default media player for `fileName` with an HTTP stream
// URL (`http://127.0.0.1:<port>/<token>/<filename>`), applying low-latency
// local-proxy flags where supported (e.g. VLC `--network-caching=150`).
bool openStreamUrl(const QUrl &url, const QString &fileName);

// Test hook: intercept stream launches without spawning an external player.
void setStreamUrlHandlerForTest(std::function<bool(const QUrl &, const QString &)> handler);

// Let the program this launch is handing over to take the foreground.
// Windows only lets the program the user is working with bring a window to
// the front, and passes that right on only when asked to.
void allowForeground();

// Open the Full Disk Access list in System Settings (macOS; nothing elsewhere).
void openFullDiskAccessSettings();

// Whether Trawlr starts (in the tray) when the user signs in. Windows and
// macOS have this here; on Linux the desktop's own autostart settings do it.
bool hasStartAtLogin();
bool startsAtLogin();
void setStartAtLogin(bool on);

// Platform-native thumbnail extraction (Windows Shell IShellItemImageFactory,
// Linux freedesktop cache / PDF helper). Safe to call from worker threads.
// Never downloads/hydrates Windows cloud placeholders.
QImage nativeThumbnail(const QString &path, int maxPx);

// Probe duration (in seconds, <= 0 if unknown) and extract a video frame at
// `timestampSec` from a local/mounted file path or localhost HTTP stream URL.
// Safe to call from background worker threads.
double probeVideoDuration(const QString &source);
QImage extractVideoFrame(const QString &source, double timestampSec, int maxPx);

} // namespace Platform
