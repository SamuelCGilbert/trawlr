#include "platform.h"

#include <QBuffer>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include <QImageReader>
#include <QMap>
#include <QPointer>
#include <QProcess>
#include <QSettings>
#include <QStandardPaths>
#include <QUrl>
#include <algorithm>
#include <thread>

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <propvarutil.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <cstring>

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
    // QLocalSocket turns a bare name into \\.\pipe\trawlrd.
    return QStringLiteral("trawlrd");
}

QChar Platform::separator()
{
    return QLatin1Char('\\');
}

QString Platform::startServiceHint()
{
    return QStringLiteral("sc start trawlrd");
}

void Platform::showInFileManager(QObject *, const QStringList &paths, const QString &fallbackDir)
{
    // Explorer selects items one folder at a time: group them by folder.
    QMap<QString, QStringList> byDir;
    for (const QString &p : paths) {
        const int cut = p.lastIndexOf(QLatin1Char('\\'));
        if (cut > 0)
            byDir[p.left(cut == 2 ? 3 : cut)] << p; // "C:" is written "C:\"
    }
    bool shown = false;
    for (auto it = byDir.cbegin(); it != byDir.cend(); ++it) {
        PIDLIST_ABSOLUTE folder = ILCreateFromPathW(reinterpret_cast<const wchar_t *>(QDir::toNativeSeparators(it.key()).utf16()));
        if (!folder)
            continue;
        QList<PIDLIST_ABSOLUTE> items;
        for (const QString &p : it.value())
            if (PIDLIST_ABSOLUTE item = ILCreateFromPathW(reinterpret_cast<const wchar_t *>(p.utf16())))
                items << item;
        if (!items.isEmpty())
            shown = SUCCEEDED(SHOpenFolderAndSelectItems(folder, UINT(items.size()), const_cast<LPCITEMIDLIST *>(reinterpret_cast<const LPITEMIDLIST *>(items.constData())), 0)) || shown;
        for (PIDLIST_ABSOLUTE item : items)
            ILFree(item);
        ILFree(folder);
    }
    if (!shown && !fallbackDir.isEmpty())
        QDesktopServices::openUrl(QUrl::fromLocalFile(fallbackDir));
}

bool Platform::isCloudPlaceholder(const QString &path)
{
    // GetFileAttributesW reads the directory entry only; it does not recall
    // (hydrate) the file the way opening it does.
    const DWORD attributes = GetFileAttributesW(reinterpret_cast<const wchar_t *>(QDir::toNativeSeparators(path).utf16()));
    return attributesMeanNotOnDevice(attributes);
}

// The Cloud Files API (cldapi.dll, Windows 10 1709 and later), looked up at
// run time so neither the SDK's version guards nor older systems get in the way.
using SetPinState = HRESULT(WINAPI *)(HANDLE, int, int, void *);
using GetSyncRootInfoByPath = HRESULT(WINAPI *)(LPCWSTR, int, void *, DWORD, DWORD *);
static HMODULE cldapi()
{
    static const HMODULE dll = LoadLibraryExW(L"cldapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return dll;
}
template <typename F> static F cloudFunction(const char *name)
{
    return cldapi() ? reinterpret_cast<F>(reinterpret_cast<void *>(GetProcAddress(cldapi(), name))) : nullptr;
}
constexpr int kPinStateUnpinned = 2; // CF_PIN_STATE_UNPINNED
constexpr int kSetPinRecurse = 1;    // CF_SET_PIN_FLAG_RECURSE
constexpr int kSyncRootInfoBasic = 0; // CF_SYNC_ROOT_INFO_BASIC

bool Platform::canFreeUpSyncedSpace(const QString &path)
{
    static const auto info = cloudFunction<GetSyncRootInfoByPath>("CfGetSyncRootInfoByPath");
    if (!info || !cloudFunction<SetPinState>("CfSetPinState"))
        return false;
    const auto *native = reinterpret_cast<const wchar_t *>(QDir::toNativeSeparators(path).utf16());
    const DWORD attributes = GetFileAttributesW(native);
    if (attributes == INVALID_FILE_ATTRIBUTES)
        return false;
    // A file whose contents are still only in the cloud has nothing to free.
    if (!(attributes & FILE_ATTRIBUTE_DIRECTORY) && attributesMeanNotOnDevice(attributes))
        return false;
    // Only something under a registered sync root has a client to ask.
    quint64 buffer[16] = {};
    DWORD length = 0;
    return SUCCEEDED(info(native, kSyncRootInfoBasic, buffer, sizeof buffer, &length));
}

bool Platform::freeUpSyncedSpace(const QString &path)
{
    static const auto set = cloudFunction<SetPinState>("CfSetPinState");
    if (!set)
        return false;
    const auto *native = reinterpret_cast<const wchar_t *>(QDir::toNativeSeparators(path).utf16());
    const DWORD attributes = GetFileAttributesW(native);
    if (attributes == INVALID_FILE_ATTRIBUTES)
        return false;
    // Opening for attributes only never downloads (recalls) the contents.
    HANDLE h = CreateFileW(native, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    // "Online-only": the sync client drops the local data and keeps the item
    // as a placeholder. Fails on anything outside a sync root.
    const HRESULT hr = set(h, kPinStateUnpinned, (attributes & FILE_ATTRIBUTE_DIRECTORY) ? kSetPinRecurse : 0, nullptr);
    CloseHandle(h);
    return SUCCEEDED(hr);
}

void Platform::openLocal(QObject *ctx, const QString &path, std::function<void(bool)> done)
{
    QPointer<QObject> guard(ctx);
    std::thread([guard = std::move(guard), file = QDir::toNativeSeparators(path).toStdWString(), done = std::move(done)]() mutable {
        // The shell wants COM on the thread that asks it to open things.
        const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        SHELLEXECUTEINFOW info = {};
        info.cbSize = sizeof info;
        // Finish here rather than hand over to a thread of the shell's that
        // this one's exit could cut short.
        info.fMask = SEE_MASK_NOASYNC;
        info.lpFile = file.c_str();
        info.nShow = SW_SHOWNORMAL;
        const bool ok = ShellExecuteExW(&info);
        if (SUCCEEDED(com))
            CoUninitialize();
        QMetaObject::invokeMethod(
            QCoreApplication::instance(),
            [guard = std::move(guard), done = std::move(done), ok] {
                if (guard && done)
                    done(ok);
            },
            Qt::QueuedConnection);
    }).detach();
}

bool Platform::hasOpenWith()
{
    return true;
}

void Platform::openWith(QObject *ctx, const QString &path, std::function<void(bool)> done)
{
    if (g_openWithTestHandler) {
        const bool ok = g_openWithTestHandler(path);
        if (done)
            done(ok);
        return;
    }
    QPointer<QObject> guard(ctx);
    std::thread([guard = std::move(guard), file = QDir::toNativeSeparators(path).toStdWString(), done = std::move(done)]() mutable {
        const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        OPENASINFO info = {};
        info.pcszFile = file.c_str();
        info.pcszClass = nullptr;
        info.oaifInFlags = static_cast<OPEN_AS_INFO_FLAGS>(
            OAIF_ALLOW_REGISTRATION | OAIF_REGISTER_EXT | OAIF_EXEC);
        const HRESULT hr = SHOpenWithDialog(nullptr, &info);
        const bool ok = SUCCEEDED(hr) || hr == HRESULT_FROM_WIN32(ERROR_CANCELLED) || hr == E_ABORT;
        if (SUCCEEDED(com))
            CoUninitialize();
        QMetaObject::invokeMethod(
            QCoreApplication::instance(),
            [guard = std::move(guard), done = std::move(done), ok] {
                if (guard && done)
                    done(ok);
            },
            Qt::QueuedConnection);
    }).detach();
}

void Platform::showProperties(QObject *, const QStringList &paths)
{
    // Explorer's properties dialog takes one item at a time this way.
    for (const QString &p : paths.mid(0, 5)) {
        const std::wstring w = p.toStdWString();
        SHELLEXECUTEINFOW info = {};
        info.cbSize = sizeof info;
        info.fMask = SEE_MASK_INVOKEIDLIST;
        info.lpVerb = L"properties";
        info.lpFile = w.c_str();
        info.nShow = SW_SHOW;
        ShellExecuteExW(&info);
    }
}

namespace {

bool isSlowWindowsFs(const QString &fsName)
{
    const QString u = fsName.toUpper();
    return u.contains(QLatin1String("FUSE")) || u.contains(QLatin1String("WINFSP"))
        || u.contains(QLatin1String("RCLONE")) || u.contains(QLatin1String("DOKAN"))
        || u.contains(QLatin1String("WEBDAV")) || u.contains(QLatin1String("SSHFS"))
        || u.contains(QLatin1String("NFS")) || u.contains(QLatin1String("SMB"))
        || u.contains(QLatin1String("CIFS"));
}

struct WinPlayerCmd {
    QString exe;
    QStringList args;
    int urlSlot = -1;
    bool isVlc = false;
};

bool isUrlCapableWinPlayer(const QString &exeBaseLower)
{
    static const QStringList kPlayers = {
        QStringLiteral("vlc.exe"),       QStringLiteral("mpv.exe"),        QStringLiteral("mpvnet.exe"),
        QStringLiteral("mpc-hc.exe"),    QStringLiteral("mpc-hc64.exe"),   QStringLiteral("mpc-be.exe"),
        QStringLiteral("mpc-be64.exe"),  QStringLiteral("potplayer.exe"),  QStringLiteral("potplayermini.exe"),
        QStringLiteral("potplayermini64.exe"), QStringLiteral("smplayer.exe"), QStringLiteral("wmplayer.exe"),
        QStringLiteral("ffplay.exe"),    QStringLiteral("haruna.exe"),
    };
    return kPlayers.contains(exeBaseLower);
}

WinPlayerCmd resolveWinStreamPlayer(const QString &fileName)
{
    const QString suffix = QFileInfo(fileName).suffix();
    if (suffix.isEmpty())
        return {};
    const std::wstring ext = (QLatin1Char('.') + suffix).toStdWString();
    DWORD len = 0;
    if (AssocQueryStringW(ASSOCF_NONE, ASSOCSTR_COMMAND, ext.c_str(), L"open", nullptr, &len) != S_FALSE || len == 0)
        return {};
    std::wstring cmdLine(len, L'\0');
    if (FAILED(AssocQueryStringW(ASSOCF_NONE, ASSOCSTR_COMMAND, ext.c_str(), L"open", cmdLine.data(), &len)))
        return {};
    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(cmdLine.c_str(), &argc);
    if (!argv || argc <= 0) {
        if (argv)
            LocalFree(argv);
        return {};
    }
    WinPlayerCmd out;
    out.exe = QString::fromWCharArray(argv[0]);
    const QString base = QFileInfo(out.exe).fileName().toLower();
    if (!isUrlCapableWinPlayer(base)) {
        LocalFree(argv);
        return {};
    }
    out.isVlc = (base == QLatin1String("vlc.exe"));
    for (int i = 1; i < argc; ++i) {
        const QString tok = QString::fromWCharArray(argv[i]);
        if (tok == QLatin1String("%1") || tok == QLatin1String("%L") || tok == QLatin1String("%*")) {
            if (out.urlSlot < 0)
                out.urlSlot = out.args.size();
            out.args << QString();
        } else {
            out.args << tok;
        }
    }
    LocalFree(argv);
    return out;
}

} // namespace

bool Platform::isNetworkOrFusePath(const QString &path)
{
    if (path.isEmpty())
        return false;
    const QString native = QDir::toNativeSeparators(QDir::cleanPath(path));
    if (native.startsWith(QLatin1String("\\\\")))
        return true;
    // Cloud placeholders (Nextcloud virtual files, OneDrive Files On-Demand):
    // attribute read only, never triggers hydration.
    if (isCloudPlaceholder(native))
        return true;
    const std::wstring wpath = native.toStdWString();
    // Check the volume backing this path (handles WinFsp/rclone, Dokan, mapped network drives).
    wchar_t volPath[MAX_PATH] = {};
    if (GetVolumePathNameW(wpath.c_str(), volPath, MAX_PATH)) {
        if (GetDriveTypeW(volPath) == DRIVE_REMOTE)
            return true;
        wchar_t fsName[MAX_PATH] = {};
        if (GetVolumeInformationW(volPath, nullptr, 0, nullptr, nullptr, nullptr, fsName, MAX_PATH)) {
            if (isSlowWindowsFs(QString::fromWCharArray(fsName)))
                return true;
        }
    }
    // Check parent directories for a WinFsp/rclone mount-point reparse point
    // (when GetVolumeInformationW cannot traverse a user-session mount).
    QString dir = native;
    while (dir.size() > 3) {
        const DWORD da = GetFileAttributesW(dir.toStdWString().c_str());
        if (da != INVALID_FILE_ATTRIBUTES && (da & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
            wchar_t fsName[MAX_PATH] = {};
            const std::wstring withSlash = (dir + QLatin1Char('\\')).toStdWString();
            if (!GetVolumeInformationW(withSlash.c_str(), nullptr, 0, nullptr, nullptr, nullptr, fsName, MAX_PATH)
                || isSlowWindowsFs(QString::fromWCharArray(fsName)))
                return true;
        }
        const int sep = dir.lastIndexOf(QLatin1Char('\\'));
        if (sep <= 2)
            break;
        dir.truncate(sep);
    }
    return false;
}

bool Platform::canOpenStreamUrl(const QString &fileName)
{
    if (g_streamTestHandler)
        return true;
    return !resolveWinStreamPlayer(fileName).exe.isEmpty();
}

bool Platform::openStreamUrl(const QUrl &url, const QString &fileName)
{
    if (!url.isValid() || (url.scheme() != QLatin1String("http") && url.scheme() != QLatin1String("https")))
        return false;
    if (g_streamTestHandler)
        return g_streamTestHandler(url, fileName);
    WinPlayerCmd cmd = resolveWinStreamPlayer(fileName);
    if (cmd.exe.isEmpty())
        return false;
    const QString urlStr = url.toString();
    if (cmd.urlSlot >= 0 && cmd.urlSlot < cmd.args.size())
        cmd.args[cmd.urlSlot] = urlStr;
    else
        cmd.args << urlStr;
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
    return QProcess::startDetached(cmd.exe, cmd.args);
}

void Platform::openFullDiskAccessSettings() {}

void Platform::allowForeground()
{
    AllowSetForegroundWindow(ASFW_ANY);
}

static const char *const kRunKey = "HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Run";

bool Platform::hasStartAtLogin()
{
    return true;
}

bool Platform::startsAtLogin()
{
    return QSettings(QLatin1String(kRunKey), QSettings::NativeFormat).contains(QStringLiteral("Trawlr"));
}

void Platform::setStartAtLogin(bool on)
{
    QSettings run(QLatin1String(kRunKey), QSettings::NativeFormat);
    if (on)
        run.setValue(QStringLiteral("Trawlr"), QStringLiteral("\"%1\" --background").arg(QDir::toNativeSeparators(QCoreApplication::applicationFilePath())));
    else
        run.remove(QStringLiteral("Trawlr"));
}

static QImage hbitmapToQImage(HBITMAP hbm)
{
    if (!hbm)
        return {};
    BITMAP bm = {};
    if (GetObjectW(hbm, sizeof bm, &bm) == 0 || bm.bmWidth <= 0 || bm.bmHeight <= 0)
        return {};
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = bm.bmWidth;
    bi.bmiHeader.biHeight = -bm.bmHeight; // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    QImage img(bm.bmWidth, bm.bmHeight, QImage::Format_ARGB32);
    if (img.isNull())
        return {};
    HDC hdc = GetDC(nullptr);
    const int lines = GetDIBits(hdc, hbm, 0, UINT(bm.bmHeight), img.bits(), &bi, DIB_RGB_COLORS);
    ReleaseDC(nullptr, hdc);
    if (lines == 0)
        return {};

    // Many Windows thumbnail handlers (Media Foundation, JPEG, cfapi) produce
    // 32-bit DIBs with alpha bytes all zero; treat those as opaque RGB32.
    bool anyAlpha = false;
    const int totalPixels = bm.bmWidth * bm.bmHeight;
    const auto *px = reinterpret_cast<const quint32 *>(img.constBits());
    for (int i = 0; i < totalPixels; ++i) {
        if ((px[i] >> 24) != 0) {
            anyAlpha = true;
            break;
        }
    }
    if (!anyAlpha)
        img.reinterpretAsFormat(QImage::Format_RGB32);
    return img;
}

QImage Platform::nativeThumbnail(const QString &path, int maxPx)
{
    if (path.isEmpty() || maxPx <= 0)
        return {};
    const std::wstring native = QDir::toNativeSeparators(path).toStdWString();
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    QImage out;
    IShellItemImageFactory *factory = nullptr;
    if (SUCCEEDED(SHCreateItemFromParsingName(native.c_str(), nullptr, IID_PPV_ARGS(&factory))) && factory) {
        HBITMAP hbm = nullptr;
        const SIZE sz = {maxPx, maxPx};
        // SIIGBF_THUMBNAILONLY asks the shell (and cloud-file providers like
        // Nextcloud/OneDrive cfapi) for an actual preview thumbnail without
        // falling back to a generic file-type icon or hydrating cloud files.
        if (SUCCEEDED(factory->GetImage(sz, SIIGBF_THUMBNAILONLY, &hbm)) && hbm) {
            out = hbitmapToQImage(hbm);
            DeleteObject(hbm);
        }
        factory->Release();
    }
    if (SUCCEEDED(com))
        CoUninitialize();
    if (!out.isNull() && (out.width() > maxPx || out.height() > maxPx))
        out = out.scaled(maxPx, maxPx, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    return out;
}

namespace {

std::wstring mfUrlForSource(const QString &source)
{
    if (source.startsWith(QLatin1String("http://"), Qt::CaseInsensitive)
        || source.startsWith(QLatin1String("https://"), Qt::CaseInsensitive))
        return source.toStdWString();
    return QDir::toNativeSeparators(source).toStdWString();
}

IMFSourceReader *openMfReader(const QString &source)
{
    IMFAttributes *attrs = nullptr;
    if (FAILED(MFCreateAttributes(&attrs, 2)))
        return nullptr;
    attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    IMFSourceReader *reader = nullptr;
    const std::wstring wsrc = mfUrlForSource(source);
    const HRESULT hr = MFCreateSourceReaderFromURL(wsrc.c_str(), attrs, &reader);
    attrs->Release();
    return SUCCEEDED(hr) ? reader : nullptr;
}

QImage extractVideoViaFfmpegWin(const QString &source, double timestampSec, int maxPx)
{
    static const QString ffmpeg = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
    if (ffmpeg.isEmpty())
        return {};
    const QString filter = QStringLiteral("scale=%1:%1:force_original_aspect_ratio=decrease").arg(maxPx);
    const QString ss = QString::number(qMax(0.0, timestampSec), 'f', 2);
    QProcess proc;
    proc.start(ffmpeg, {
        QStringLiteral("-v"), QStringLiteral("error"),
        QStringLiteral("-nostdin"),
        QStringLiteral("-noaccurate_seek"),
        QStringLiteral("-probesize"), QStringLiteral("65536"),
        QStringLiteral("-analyzeduration"), QStringLiteral("0"),
        QStringLiteral("-flags2"), QStringLiteral("fast"),
        QStringLiteral("-ss"), ss,
        QStringLiteral("-i"), source,
        QStringLiteral("-frames:v"), QStringLiteral("1"),
        QStringLiteral("-vf"), filter,
        QStringLiteral("-f"), QStringLiteral("image2pipe"),
        QStringLiteral("-vcodec"), QStringLiteral("mjpeg"),
        QStringLiteral("-q:v"), QStringLiteral("5"),
        QStringLiteral("-"),
    });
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
}

// Per-worker reusable Media Foundation reader so consecutive scrub seeks on
// the same video skip re-opening HTTP/disk, re-parsing the moov atom, and
// recreating the hardware video decoder.
struct CachedMfReader {
    bool comInit = false;
    bool mfInit = false;
    QString source;
    IMFSourceReader *reader = nullptr;
    UINT32 width = 0;
    UINT32 height = 0;
    LONG stride = 0;
    double duration = -1.0;

    ~CachedMfReader() { reset(); }

    void releaseReader()
    {
        if (reader) {
            reader->Release();
            reader = nullptr;
        }
        source.clear();
        width = height = 0;
        stride = 0;
        duration = -1.0;
    }

    void reset()
    {
        releaseReader();
        if (mfInit) {
            MFShutdown();
            mfInit = false;
        }
        if (comInit) {
            CoUninitialize();
            comInit = false;
        }
    }

    bool ensureOpen(const QString &src)
    {
        if (reader && source == src)
            return true;
        releaseReader();
        if (!comInit)
            comInit = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
        if (!mfInit)
            mfInit = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
        if (!mfInit)
            return false;
        IMFSourceReader *r = openMfReader(src);
        if (!r)
            return false;

        PROPVARIANT var;
        PropVariantInit(&var);
        if (SUCCEEDED(r->GetPresentationAttribute(DWORD(MF_SOURCE_READER_MEDIASOURCE), MF_PD_DURATION, &var))) {
            if (var.vt == VT_UI8 && var.uhVal.QuadPart > 0)
                duration = double(var.uhVal.QuadPart) / 10000000.0;
            else if (var.vt == VT_I8 && var.hVal.QuadPart > 0)
                duration = double(var.hVal.QuadPart) / 10000000.0;
            PropVariantClear(&var);
        }

        r->SetStreamSelection(DWORD(MF_SOURCE_READER_ALL_STREAMS), FALSE);
        r->SetStreamSelection(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), TRUE);

        IMFMediaType *reqType = nullptr;
        bool typeOk = false;
        if (SUCCEEDED(MFCreateMediaType(&reqType)) && reqType) {
            reqType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            reqType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
            typeOk = SUCCEEDED(r->SetCurrentMediaType(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, reqType));
            reqType->Release();
        }
        if (!typeOk) {
            r->Release();
            return false;
        }

        IMFMediaType *actualType = nullptr;
        if (SUCCEEDED(r->GetCurrentMediaType(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &actualType)) && actualType) {
            MFGetAttributeSize(actualType, MF_MT_FRAME_SIZE, &width, &height);
            UINT32 rawStride = 0;
            if (SUCCEEDED(actualType->GetUINT32(MF_MT_DEFAULT_STRIDE, &rawStride)))
                stride = static_cast<LONG>(rawStride);
            actualType->Release();
        }
        reader = r;
        source = src;
        return true;
    }

    QImage readAt(double timestampSec)
    {
        if (!reader)
            return {};
        PROPVARIANT pos;
        PropVariantInit(&pos);
        pos.vt = VT_I8;
        pos.hVal.QuadPart = LONGLONG(qMax(0.0, timestampSec) * 10000000.0);
        const HRESULT shr = reader->SetCurrentPosition(GUID_NULL, pos);
        PropVariantClear(&pos);
        if (FAILED(shr)) {
            releaseReader();
            return {};
        }

        IMFSample *sample = nullptr;
        for (int attempt = 0; attempt < 8 && !sample; ++attempt) {
            DWORD flags = 0;
            LONGLONG ts = 0;
            const HRESULT rhr = reader->ReadSample(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, nullptr, &flags, &ts, &sample);
            if (FAILED(rhr)) {
                releaseReader();
                return {};
            }
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM)
                break;
            if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
                IMFMediaType *mt = nullptr;
                if (SUCCEEDED(reader->GetCurrentMediaType(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &mt)) && mt) {
                    MFGetAttributeSize(mt, MF_MT_FRAME_SIZE, &width, &height);
                    UINT32 rawStride = 0;
                    if (SUCCEEDED(mt->GetUINT32(MF_MT_DEFAULT_STRIDE, &rawStride)))
                        stride = static_cast<LONG>(rawStride);
                    mt->Release();
                }
            }
        }

        QImage out;
        if (sample && width > 0 && height > 0) {
            IMFMediaBuffer *buf = nullptr;
            if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
                BYTE *data = nullptr;
                DWORD curLen = 0;
                if (SUCCEEDED(buf->Lock(&data, nullptr, &curLen)) && data) {
                    const int rowBytes = int(width) * 4;
                    const int absStride = stride != 0 ? int(std::abs(stride)) : rowBytes;
                    if (absStride >= rowBytes && DWORD(absStride) * height <= curLen) {
                        QImage img(int(width), int(height), QImage::Format_RGB32);
                        if (!img.isNull()) {
                            const bool bottomUp = stride < 0;
                            for (UINT32 y = 0; y < height; ++y) {
                                const UINT32 srcY = bottomUp ? (height - 1 - y) : y;
                                std::memcpy(img.scanLine(int(y)), data + size_t(srcY) * size_t(absStride), size_t(rowBytes));
                            }
                            out = img;
                        }
                    }
                    buf->Unlock();
                }
                buf->Release();
            }
            sample->Release();
        }
        return out;
    }
};

CachedMfReader &threadMfReader()
{
    static thread_local CachedMfReader inst;
    return inst;
}

} // namespace

double Platform::probeVideoDuration(const QString &source)
{
    if (source.isEmpty())
        return -1.0;
    auto &mf = threadMfReader();
    if (mf.ensureOpen(source) && mf.duration > 0.0 && mf.duration < 86400.0 * 30.0)
        return mf.duration;

    static const QString ffprobe = QStandardPaths::findExecutable(QStringLiteral("ffprobe"));
    if (!ffprobe.isEmpty()) {
        QProcess proc;
        proc.start(ffprobe, {
            QStringLiteral("-v"), QStringLiteral("error"),
            QStringLiteral("-show_entries"), QStringLiteral("format=duration"),
            QStringLiteral("-of"), QStringLiteral("default=noprint_wrappers=1:nokey=1"),
            source,
        });
        if (proc.waitForFinished(10000) && proc.exitCode() == 0) {
            bool ok = false;
            const double secs = QString::fromUtf8(proc.readAllStandardOutput()).trimmed().toDouble(&ok);
            if (ok && secs > 0.0 && secs < 86400.0 * 30.0)
                return secs;
        } else if (proc.state() != QProcess::NotRunning) {
            proc.kill();
            proc.waitForFinished(1000);
        }
    }
    return -1.0;
}

QImage Platform::extractVideoFrame(const QString &source, double timestampSec, int maxPx)
{
    if (source.isEmpty() || maxPx <= 0)
        return {};
    auto &mf = threadMfReader();
    QImage out;
    if (mf.ensureOpen(source)) {
        out = mf.readAt(timestampSec);
        if (out.isNull() && mf.ensureOpen(source))
            out = mf.readAt(timestampSec);
    }
    if (!out.isNull()) {
        if (out.width() > maxPx || out.height() > maxPx)
            out = out.scaled(maxPx, maxPx, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        return out;
    }
    return extractVideoViaFfmpegWin(source, timestampSec, maxPx);
}
