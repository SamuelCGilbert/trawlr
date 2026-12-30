#include "platform.h"

#include <QBuffer>
#include <QCryptographicHash>
#include <QDBusConnection>
#include <QImageReader>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDesktopServices>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QMimeDatabase>
#include <QProcess>
#include <QStandardPaths>
#include <QTextStream>
#include <QUrl>
#include <algorithm>

static std::function<bool(const QUrl &, const QString &)> g_streamTestHandler;
static std::function<bool(const QString &)> g_openWithTestHandler;

void Platform::setStreamUrlHandlerForTest(std::function<bool(const QUrl &, const QString &)> handler)
{
    g_streamTestHandler = std::move(handler);
}

void Platform::setOpenWithHandlerForTest(std::function<bool(const QString &)> handler)
{
    g_openWithTestHandler = std::move(handler);
}

QString Platform::daemonSocket()
{
    const QByteArray env = qgetenv("TRAWLRD_SOCKET");
    if (!env.isEmpty())
        return QString::fromLocal8Bit(env);
    const QString system = QStringLiteral("/run/trawlrd/trawlrd.sock");
    if (QFileInfo::exists(system))
        return system;
    const QByteArray runtime = qgetenv("XDG_RUNTIME_DIR");
    if (!runtime.isEmpty())
        return QString::fromLocal8Bit(runtime) + QStringLiteral("/trawlrd/trawlrd.sock");
    return system;
}

QChar Platform::separator()
{
    return QLatin1Char('/');
}

QString Platform::startServiceHint()
{
    return QStringLiteral("systemctl start trawlrd");
}

// Ask the file manager, over the desktop-neutral FileManager1 interface, to
// show the items in their folders (or their properties). Falls back to
// simply opening the folder if nobody answers.
static void fileManagerCall(QObject *ctx, const QString &method, const QStringList &paths, const QString &fallbackDir)
{
    QStringList urls;
    for (const QString &p : paths)
        urls << QUrl::fromLocalFile(p).toString();
    QDBusMessage m = QDBusMessage::createMethodCall(QStringLiteral("org.freedesktop.FileManager1"), QStringLiteral("/org/freedesktop/FileManager1"),
                                                    QStringLiteral("org.freedesktop.FileManager1"), method);
    m << urls << QString();
    auto *w = new QDBusPendingCallWatcher(QDBusConnection::sessionBus().asyncCall(m), ctx);
    QObject::connect(w, &QDBusPendingCallWatcher::finished, ctx, [w, fallbackDir] {
        if (w->isError() && !fallbackDir.isEmpty())
            QDesktopServices::openUrl(QUrl::fromLocalFile(fallbackDir));
        w->deleteLater();
    });
}

void Platform::showInFileManager(QObject *ctx, const QStringList &paths, const QString &fallbackDir)
{
    fileManagerCall(ctx, QStringLiteral("ShowItems"), paths, fallbackDir);
}

void Platform::showProperties(QObject *ctx, const QStringList &paths)
{
    fileManagerCall(ctx, QStringLiteral("ShowItemProperties"), paths, QString());
}

namespace {

struct MountEntry {
    QString mountPoint;
    QString fsType;
};

QString unescapeProcMount(const QByteArray &raw)
{
    QByteArray out;
    out.reserve(raw.size());
    for (int i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\\' && i + 3 < raw.size()) {
            bool ok = false;
            const int v = raw.mid(i + 1, 3).toInt(&ok, 8);
            if (ok) {
                out.append(char(v));
                i += 3;
                continue;
            }
        }
        out.append(raw[i]);
    }
    return QFile::decodeName(out);
}

bool isSlowRemoteFsType(const QString &fsType)
{
    const QString t = fsType.toLower();
    if (t == QLatin1String("cifs") || t == QLatin1String("smb3") || t == QLatin1String("smbfs")
        || t == QLatin1String("nfs") || t == QLatin1String("nfs4") || t == QLatin1String("davfs"))
        return true;
    // FUSE mounts that back onto network/cloud storage (rclone, sshfs, davfs, gvfs, etc.).
    // Local FUSE filesystems like fuseblk (NTFS) or fuse.encfs are excluded.
    if (t == QLatin1String("fuse") || t.startsWith(QLatin1String("fuse."))) {
        if (t == QLatin1String("fuseblk"))
            return false;
        return t.contains(QLatin1String("rclone")) || t.contains(QLatin1String("sshfs"))
            || t.contains(QLatin1String("dav")) || t.contains(QLatin1String("gvfs"))
            || t.contains(QLatin1String("s3")) || t.contains(QLatin1String("smb"))
            || t.contains(QLatin1String("ftp")) || t.contains(QLatin1String("webdav"))
            || t.contains(QLatin1String("nextcloud")) || t.contains(QLatin1String("onedrive"))
            || t == QLatin1String("fuse");
    }
    return false;
}

const QList<MountEntry> &cachedMounts()
{
    static QList<MountEntry> mounts;
    static QElapsedTimer age;
    if (!age.isValid() || age.elapsed() > 5000) {
        mounts.clear();
        QFile f(QStringLiteral("/proc/self/mounts"));
        if (f.open(QIODevice::ReadOnly)) {
            const QList<QByteArray> lines = f.readAll().split('\n');
            for (const QByteArray &line : lines) {
                const QList<QByteArray> fields = line.split(' ');
                if (fields.size() >= 3) {
                    mounts.append({unescapeProcMount(fields[1]), QString::fromLatin1(fields[2])});
                }
            }
        }
        age.restart();
    }
    return mounts;
}

QStringList mimeAppsFiles()
{
    QStringList out;
    const QString cfg = qEnvironmentVariable("XDG_CONFIG_HOME", QDir::homePath() + QStringLiteral("/.config"));
    const QString dataHome = qEnvironmentVariable("XDG_DATA_HOME", QDir::homePath() + QStringLiteral("/.local/share"));
    out << cfg + QStringLiteral("/mimeapps.list")
        << dataHome + QStringLiteral("/applications/mimeapps.list")
        << QStringLiteral("/etc/xdg/mimeapps.list")
        << QStringLiteral("/usr/local/share/applications/mimeapps.list")
        << QStringLiteral("/usr/share/applications/mimeapps.list");
    return out;
}

QString lookupDefaultDesktopForMime(const QString &mime)
{
    if (mime.isEmpty())
        return {};
    for (const QString &file : mimeAppsFiles()) {
        QFile f(file);
        if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
            continue;
        QTextStream in(&f);
        bool inDefault = false;
        while (!in.atEnd()) {
            const QString line = in.readLine().trimmed();
            if (line.isEmpty() || line.startsWith(QLatin1Char('#')))
                continue;
            if (line.startsWith(QLatin1Char('['))) {
                inDefault = (line == QLatin1String("[Default Applications]"));
                continue;
            }
            if (!inDefault)
                continue;
            const int eq = line.indexOf(QLatin1Char('='));
            if (eq <= 0)
                continue;
            if (line.left(eq).trimmed() == mime) {
                const QStringList candidates = line.mid(eq + 1).split(QLatin1Char(';'), Qt::SkipEmptyParts);
                if (!candidates.isEmpty())
                    return candidates.first().trimmed();
            }
        }
    }
    // Fallback to xdg-mime when distro defaults live in mimeinfo.cache / desktop-specific files.
    QProcess proc;
    proc.start(QStringLiteral("xdg-mime"), {QStringLiteral("query"), QStringLiteral("default"), mime});
    if (proc.waitForFinished(1500) && proc.exitCode() == 0)
        return QString::fromUtf8(proc.readAllStandardOutput()).trimmed();
    return {};
}

QString findDesktopFile(const QString &desktopId)
{
    if (desktopId.isEmpty())
        return {};
    QStringList dirs;
    const QString dataHome = qEnvironmentVariable("XDG_DATA_HOME", QDir::homePath() + QStringLiteral("/.local/share"));
    dirs << dataHome + QStringLiteral("/applications")
         << dataHome + QStringLiteral("/flatpak/exports/share/applications")
         << QStringLiteral("/usr/local/share/applications")
         << QStringLiteral("/usr/share/applications")
         << QStringLiteral("/var/lib/flatpak/exports/share/applications");
    for (const QString &d : dirs) {
        const QString p = d + QLatin1Char('/') + desktopId;
        if (QFileInfo::exists(p))
            return p;
    }
    return {};
}

QString readDesktopExec(const QString &desktopPath)
{
    QFile f(desktopPath);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
        return {};
    QTextStream in(&f);
    bool inEntry = false;
    while (!in.atEnd()) {
        const QString line = in.readLine().trimmed();
        if (line.startsWith(QLatin1Char('['))) {
            inEntry = (line == QLatin1String("[Desktop Entry]"));
            continue;
        }
        if (inEntry && line.startsWith(QLatin1String("Exec=")))
            return line.mid(5).trimmed();
    }
    return {};
}

QStringList splitExecTokens(const QString &execLine)
{
    QStringList out;
    QString cur;
    bool inQuote = false;
    QChar quoteChar;
    bool hasToken = false;
    for (int i = 0; i < execLine.size(); ++i) {
        const QChar c = execLine[i];
        if (inQuote) {
            if (c == QLatin1Char('\\') && quoteChar == QLatin1Char('"') && i + 1 < execLine.size()) {
                cur += execLine[++i];
            } else if (c == quoteChar) {
                inQuote = false;
            } else {
                cur += c;
            }
        } else if (c == QLatin1Char('"') || c == QLatin1Char('\'')) {
            inQuote = true;
            quoteChar = c;
            hasToken = true;
        } else if (c == QLatin1Char('\\') && i + 1 < execLine.size()) {
            cur += execLine[++i];
            hasToken = true;
        } else if (c.isSpace()) {
            if (hasToken) {
                out << cur;
                cur.clear();
                hasToken = false;
            }
        } else {
            cur += c;
            hasToken = true;
        }
    }
    if (hasToken)
        out << cur;
    return out;
}

struct StreamPlayerCmd {
    QString program;
    QStringList args;
    int urlSlot = -1;
    bool isVlc = false;
};

StreamPlayerCmd resolveStreamPlayer(const QString &fileName)
{
    const QString mime = QMimeDatabase().mimeTypeForFile(fileName, QMimeDatabase::MatchExtension).name();
    const QString desktopId = lookupDefaultDesktopForMime(mime);
    const QString desktopPath = findDesktopFile(desktopId);
    const QString execLine = readDesktopExec(desktopPath);
    if (execLine.isEmpty())
        return {};
    const QStringList raw = splitExecTokens(execLine);
    if (raw.isEmpty())
        return {};

    StreamPlayerCmd cmd;
    cmd.program = raw.first();
    const QString base = QFileInfo(cmd.program).fileName().toLower();
    cmd.isVlc = (base == QLatin1String("vlc"));
    bool acceptsUrl = false;
    for (int i = 1; i < raw.size(); ++i) {
        const QString &tok = raw[i];
        if (tok == QLatin1String("%u") || tok == QLatin1String("%U")) {
            acceptsUrl = true;
            if (cmd.urlSlot < 0)
                cmd.urlSlot = cmd.args.size();
            cmd.args << QString(); // placeholder filled at launch time
            continue;
        }
        if (tok == QLatin1String("%f") || tok == QLatin1String("%F")
            || tok == QLatin1String("%i") || tok == QLatin1String("%c") || tok == QLatin1String("%k")
            || tok == QLatin1String("%d") || tok == QLatin1String("%D")
            || tok == QLatin1String("%n") || tok == QLatin1String("%N")
            || tok == QLatin1String("%v") || tok == QLatin1String("%m")) {
            continue;
        }
        if (tok.contains(QLatin1String("org.videolan.VLC"), Qt::CaseInsensitive))
            cmd.isVlc = true;
        cmd.args << tok;
    }
    if (!acceptsUrl)
        return {};
    return cmd;
}

} // namespace

bool Platform::isNetworkOrFusePath(const QString &path)
{
    if (path.isEmpty())
        return false;
    const QString clean = QDir::cleanPath(path);
    const QList<MountEntry> &mounts = cachedMounts();
    int bestLen = -1;
    QString bestFs;
    for (const MountEntry &m : mounts) {
        const QString &mp = m.mountPoint;
        if (mp.isEmpty())
            continue;
        const bool match = (mp == QLatin1String("/"))
            || (clean == mp)
            || (clean.startsWith(mp) && clean.size() > mp.size() && clean[mp.size()] == QLatin1Char('/'));
        if (match && mp.size() > bestLen) {
            bestLen = mp.size();
            bestFs = m.fsType;
        }
    }
    return isSlowRemoteFsType(bestFs);
}

bool Platform::canOpenStreamUrl(const QString &fileName)
{
    if (g_streamTestHandler)
        return true;
    return !resolveStreamPlayer(fileName).program.isEmpty();
}

bool Platform::openStreamUrl(const QUrl &url, const QString &fileName)
{
    if (!url.isValid() || (url.scheme() != QLatin1String("http") && url.scheme() != QLatin1String("https")))
        return false;
    if (g_streamTestHandler)
        return g_streamTestHandler(url, fileName);
    StreamPlayerCmd cmd = resolveStreamPlayer(fileName);
    if (cmd.program.isEmpty())
        return false;
    const QString urlStr = url.toString();
    if (cmd.urlSlot >= 0 && cmd.urlSlot < cmd.args.size())
        cmd.args[cmd.urlSlot] = urlStr;
    else
        cmd.args << urlStr;
    // VLC defaults to a 1000 ms network buffer on HTTP URLs even when streaming
    // from localhost. Because trawlrd already maintains a RAM read-ahead cache on
    // 127.0.0.1, 150 ms starts and scrubs nearly instantaneously.
    if (cmd.isVlc) {
        const bool hasNetCache = std::any_of(cmd.args.cbegin(), cmd.args.cend(), [](const QString &a) {
            return a.startsWith(QLatin1String("--network-caching"));
        });
        const int pos = cmd.urlSlot >= 0 ? cmd.urlSlot : cmd.args.size() - 1;
        if (!hasNetCache) {
            cmd.args.insert(pos, QStringLiteral("--http-reconnect"));
            cmd.args.insert(pos, QStringLiteral("--network-caching=150"));
        }
    }
    return QProcess::startDetached(cmd.program, cmd.args);
}

void Platform::openFullDiskAccessSettings() {}

bool Platform::isCloudPlaceholder(const QString &)
{
    return false;
}

bool Platform::canFreeUpSyncedSpace(const QString &)
{
    return false;
}

bool Platform::freeUpSyncedSpace(const QString &)
{
    return false;
}

void Platform::openLocal(QObject *, const QString &path, std::function<void(bool)> done)
{
    // Desktop portals and xdg-open start the app without waiting for it.
    const bool ok = QDesktopServices::openUrl(QUrl::fromLocalFile(path));
    if (done)
        done(ok);
}

bool Platform::hasOpenWith()
{
    return bool(g_openWithTestHandler);
}

void Platform::openWith(QObject *, const QString &path, std::function<void(bool)> done)
{
    const bool ok = g_openWithTestHandler ? g_openWithTestHandler(path) : false;
    if (done)
        done(ok);
}

void Platform::allowForeground() {}

bool Platform::hasStartAtLogin()
{
    return false;
}

bool Platform::startsAtLogin()
{
    return false;
}

void Platform::setStartAtLogin(bool) {}

QImage Platform::nativeThumbnail(const QString &path, int maxPx)
{
    if (path.isEmpty() || maxPx <= 0)
        return {};
    const QFileInfo fi(path);
    if (!fi.isFile())
        return {};

    // 1. Check freedesktop thumbnail cache (~/.cache/thumbnails/) for an
    // instant hit when Dolphin/Nautilus already generated a preview.
    const QByteArray uri = QUrl::fromLocalFile(fi.absoluteFilePath()).toEncoded();
    const QString md5 = QString::fromLatin1(QCryptographicHash::hash(uri, QCryptographicHash::Md5).toHex());
    const QString cacheBase = qEnvironmentVariable("XDG_CACHE_HOME", QDir::homePath() + QStringLiteral("/.cache"))
        + QStringLiteral("/thumbnails/");
    const qint64 mtime = fi.lastModified().toSecsSinceEpoch();
    static const char *const kBuckets[] = {"x-large/", "large/", "normal/"};
    for (const char *bucket : kBuckets) {
        const QString thumbPath = cacheBase + QLatin1String(bucket) + md5 + QStringLiteral(".png");
        if (!QFileInfo::exists(thumbPath))
            continue;
        QImage img(thumbPath);
        if (img.isNull())
            continue;
        const QString cachedMtime = img.text(QStringLiteral("Thumb::MTime"));
        if (!cachedMtime.isEmpty()) {
            bool ok = false;
            const qint64 tm = cachedMtime.toLongLong(&ok);
            if (ok && std::abs(tm - mtime) > 2)
                continue;
        }
        if (img.width() > maxPx || img.height() > maxPx)
            img = img.scaled(maxPx, maxPx, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        return img;
    }

    // 2. First-page PDF preview via pdftoppm when installed.
    if (fi.suffix().compare(QLatin1String("pdf"), Qt::CaseInsensitive) == 0) {
        static const QString pdftoppm = QStandardPaths::findExecutable(QStringLiteral("pdftoppm"));
        if (!pdftoppm.isEmpty()) {
            QProcess proc;
            proc.start(pdftoppm, {QStringLiteral("-png"), QStringLiteral("-f"), QStringLiteral("1"),
                                  QStringLiteral("-l"), QStringLiteral("1"), QStringLiteral("-singlefile"),
                                  QStringLiteral("-scale-to"), QString::number(maxPx), path});
            if (proc.waitForFinished(10000) && proc.exitCode() == 0) {
                QImage img;
                if (img.loadFromData(proc.readAllStandardOutput(), "PNG") && !img.isNull())
                    return img;
            } else if (proc.state() != QProcess::NotRunning) {
                proc.kill();
                proc.waitForFinished(1000);
            }
        }
    }
    return {};
}

double Platform::probeVideoDuration(const QString &source)
{
    if (source.isEmpty())
        return -1.0;
    static const QString ffprobe = QStandardPaths::findExecutable(QStringLiteral("ffprobe"));
    if (ffprobe.isEmpty())
        return -1.0;
    QProcess proc;
    proc.start(ffprobe, {
        QStringLiteral("-v"), QStringLiteral("error"),
        QStringLiteral("-show_entries"), QStringLiteral("format=duration"),
        QStringLiteral("-of"), QStringLiteral("default=noprint_wrappers=1:nokey=1"),
        source,
    });
    if (!proc.waitForFinished(10000)) {
        proc.kill();
        proc.waitForFinished(1000);
        return -1.0;
    }
    if (proc.exitCode() != 0)
        return -1.0;
    bool ok = false;
    const double secs = QString::fromUtf8(proc.readAllStandardOutput()).trimmed().toDouble(&ok);
    return (ok && secs > 0.0 && secs < 86400.0 * 30.0) ? secs : -1.0;
}

QImage Platform::extractVideoFrame(const QString &source, double timestampSec, int maxPx)
{
    if (source.isEmpty() || maxPx <= 0)
        return {};
    static const QString ffmpeg = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
    if (ffmpeg.isEmpty())
        return {};
    const QString filter = QStringLiteral("scale=%1:%1:force_original_aspect_ratio=decrease").arg(maxPx);
    const QString ss = QString::number(qMax(0.0, timestampSec), 'f', 2);

    auto run = [&](bool fastKeySeek) -> QImage {
        QStringList args = {QStringLiteral("-v"), QStringLiteral("error"), QStringLiteral("-nostdin")};
        if (fastKeySeek) {
            args << QStringLiteral("-noaccurate_seek")
                 << QStringLiteral("-probesize") << QStringLiteral("65536")
                 << QStringLiteral("-analyzeduration") << QStringLiteral("0")
                 << QStringLiteral("-flags2") << QStringLiteral("fast");
        }
        args << QStringLiteral("-ss") << ss
             << QStringLiteral("-i") << source
             << QStringLiteral("-frames:v") << QStringLiteral("1")
             << QStringLiteral("-vf") << filter
             << QStringLiteral("-f") << QStringLiteral("image2pipe")
             << QStringLiteral("-vcodec") << QStringLiteral("mjpeg")
             << QStringLiteral("-q:v") << QStringLiteral("5")
             << QStringLiteral("-");
        QProcess proc;
        proc.start(ffmpeg, args);
        if (!proc.waitForFinished(12000)) {
            proc.kill();
            proc.waitForFinished(1000);
            return {};
        }
        if (proc.exitCode() != 0)
            return {};
        const QByteArray data = proc.readAllStandardOutput();
        if (data.isEmpty())
            return {};
        QBuffer buf;
        buf.setData(data);
        if (!buf.open(QIODevice::ReadOnly))
            return {};
        QImageReader reader(&buf);
        reader.setAutoTransform(true);
        QImage img = reader.read();
        if (!img.isNull() && (img.width() > maxPx || img.height() > maxPx))
            img = img.scaled(maxPx, maxPx, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        return img;
    };

    QImage img = run(true);
    if (img.isNull())
        img = run(false);
    return img;
}
