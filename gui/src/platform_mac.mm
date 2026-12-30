// macOS: Finder, the launchd daemon's socket, and a login item.
#include "platform.h"

#include <QBuffer>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QProcess>
#include <QStandardPaths>
#include <QUrl>

#import <AppKit/AppKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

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
    const QString system = QStringLiteral("/var/run/trawlrd/trawlrd.sock");
    if (QFileInfo::exists(system))
        return system;
    // A daemon run as this user (trawlrd without sudo).
    const QByteArray runtime = qgetenv("XDG_RUNTIME_DIR");
    if (!runtime.isEmpty())
        return QString::fromLocal8Bit(runtime) + QStringLiteral("/trawlrd/trawlrd.sock");
    const QString user = QStringLiteral("/tmp/trawlrd-%1/trawlrd/trawlrd.sock").arg(getuid());
    return QFileInfo::exists(user) ? user : system;
}

QChar Platform::separator()
{
    return QLatin1Char('/');
}

QString Platform::startServiceHint()
{
    return QStringLiteral("sudo launchctl kickstart system/io.trawlr.trawlrd");
}

void Platform::showInFileManager(QObject *, const QStringList &paths, const QString &fallbackDir)
{
    @autoreleasepool {
        NSMutableArray<NSURL *> *urls = [NSMutableArray arrayWithCapacity:paths.size()];
        for (const QString &p : paths)
            [urls addObject:[NSURL fileURLWithPath:p.toNSString()]];
        if (urls.count > 0) {
            [[NSWorkspace sharedWorkspace] activateFileViewerSelectingURLs:urls];
            return;
        }
    }
    if (!fallbackDir.isEmpty())
        QDesktopServices::openUrl(QUrl::fromLocalFile(fallbackDir));
}

// Finder's Get Info windows, through AppleScript. macOS asks once whether
// Trawlr may control Finder.
void Platform::showProperties(QObject *, const QStringList &paths)
{
    QStringList args;
    for (const QString &p : paths.mid(0, 5)) {
        QString quoted = p;
        quoted.replace(QLatin1Char('\\'), QLatin1String("\\\\")).replace(QLatin1Char('"'), QLatin1String("\\\""));
        args << QStringLiteral("-e") << QStringLiteral("tell application \"Finder\" to open information window of (POSIX file \"%1\" as alias)").arg(quoted);
    }
    if (args.isEmpty())
        return;
    args << QStringLiteral("-e") << QStringLiteral("tell application \"Finder\" to activate");
    QProcess::startDetached(QStringLiteral("/usr/bin/osascript"), args);
}

bool Platform::isCloudPlaceholder(const QString &path)
{
    // stat reads metadata only; it does not materialize a dataless file.
    struct stat st;
    return ::stat(QFile::encodeName(path).constData(), &st) == 0 && flagsMeanDataless(st.st_flags);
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
    // Launch Services starts the app without waiting for it.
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

namespace {

QString defaultMacPlayerApp(const QString &fileName, QString *bundleIdOut = nullptr)
{
    const QString suffix = QFileInfo(fileName).suffix();
    if (suffix.isEmpty())
        return {};
    @autoreleasepool {
        UTType *type = [UTType typeWithFilenameExtension:suffix.toNSString()];
        if (!type)
            return {};
        NSURL *appUrl = [[NSWorkspace sharedWorkspace] URLForApplicationToOpenContentType:type];
        if (!appUrl)
            return {};
        NSBundle *bundle = [NSBundle bundleWithURL:appUrl];
        const QString bid = bundle.bundleIdentifier ? QString::fromNSString(bundle.bundleIdentifier) : QString();
        static const QStringList kStreamApps = {
            QStringLiteral("org.videolan.vlc"),
            QStringLiteral("com.colliderli.iina"),
            QStringLiteral("io.mpv"),
            QStringLiteral("com.apple.QuickTimePlayerX"),
            QStringLiteral("com.firecore.infuse"),
            QStringLiteral("com.eltima.elmedia6"),
        };
        if (!kStreamApps.contains(bid, Qt::CaseInsensitive))
            return {};
        if (bundleIdOut)
            *bundleIdOut = bid;
        return QString::fromNSString(appUrl.path);
    }
}

} // namespace

bool Platform::isNetworkOrFusePath(const QString &path)
{
    if (path.isEmpty())
        return false;
    if (isCloudPlaceholder(path))
        return true;
    struct statfs sfs;
    QString check = QDir::cleanPath(path);
    while (!check.isEmpty()) {
        if (::statfs(QFile::encodeName(check).constData(), &sfs) == 0) {
            const QString fs = QString::fromLatin1(sfs.f_fstypename).toLower();
            return fs.contains(QLatin1String("fuse")) || fs.contains(QLatin1String("rclone"))
                || fs == QLatin1String("smbfs") || fs == QLatin1String("afpfs")
                || fs == QLatin1String("nfs") || fs == QLatin1String("webdav");
        }
        const int sep = check.lastIndexOf(QLatin1Char('/'));
        if (sep <= 0)
            break;
        check.truncate(sep);
    }
    return false;
}

bool Platform::canOpenStreamUrl(const QString &fileName)
{
    if (g_streamTestHandler)
        return true;
    return !defaultMacPlayerApp(fileName).isEmpty();
}

bool Platform::openStreamUrl(const QUrl &url, const QString &fileName)
{
    if (!url.isValid() || (url.scheme() != QLatin1String("http") && url.scheme() != QLatin1String("https")))
        return false;
    if (g_streamTestHandler)
        return g_streamTestHandler(url, fileName);
    QString bid;
    const QString appPath = defaultMacPlayerApp(fileName, &bid);
    if (appPath.isEmpty())
        return false;
    QStringList args{QStringLiteral("-a"), appPath};
    if (bid.compare(QLatin1String("org.videolan.vlc"), Qt::CaseInsensitive) == 0)
        args << QStringLiteral("--args") << QStringLiteral("--network-caching=150") << QStringLiteral("--http-reconnect") << url.toString();
    else
        args << url.toString();
    return QProcess::startDetached(QStringLiteral("/usr/bin/open"), args);
}

void Platform::openFullDiskAccessSettings()
{
    QDesktopServices::openUrl(QUrl(QStringLiteral("x-apple.systempreferences:com.apple.preference.security?Privacy_AllFiles")));
}

// A launchd agent of the user's own: macOS starts it at every sign-in.
static QString agentPath()
{
    return QDir::homePath() + QStringLiteral("/Library/LaunchAgents/io.trawlr.Trawlr.plist");
}

bool Platform::hasStartAtLogin()
{
    return true;
}

bool Platform::startsAtLogin()
{
    return QFile::exists(agentPath());
}

void Platform::setStartAtLogin(bool on)
{
    if (!on) {
        QFile::remove(agentPath());
        return;
    }
    QString exe = QCoreApplication::applicationFilePath().toHtmlEscaped();
    const QString plist = QStringLiteral(
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\">\n<dict>\n"
        "\t<key>Label</key>\n\t<string>io.trawlr.Trawlr</string>\n"
        "\t<key>ProgramArguments</key>\n\t<array>\n\t\t<string>%1</string>\n\t\t<string>--background</string>\n\t</array>\n"
        "\t<key>RunAtLoad</key>\n\t<true/>\n"
        "\t<key>LimitLoadToSessionType</key>\n\t<string>Aqua</string>\n"
        "\t<key>ProcessType</key>\n\t<string>Interactive</string>\n"
        "</dict>\n</plist>\n").arg(exe);
    QDir().mkpath(QFileInfo(agentPath()).path());
    QFile f(agentPath());
    if (f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        f.write(plist.toUtf8());
}

QImage Platform::nativeThumbnail(const QString &, int)
{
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
    if (!proc.waitForFinished(10000) || proc.exitCode() != 0) {
        if (proc.state() != QProcess::NotRunning) {
            proc.kill();
            proc.waitForFinished(1000);
        }
        return -1.0;
    }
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
        if (!proc.waitForFinished(12000) || proc.exitCode() != 0) {
            if (proc.state() != QProcess::NotRunning) {
                proc.kill();
                proc.waitForFinished(1000);
            }
            return {};
        }
        QBuffer buf;
        buf.setData(proc.readAllStandardOutput());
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
