#include "thumbnails.h"
#include "peercheck.h"
#include "platform.h"

#include <QBuffer>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QMetaObject>
#include <QPointer>
#include <QProcess>
#include <QStandardPaths>
#include <algorithm>
#include <atomic>

namespace {

constexpr int kWorkerCount = 4;
constexpr int kMemCacheLimit = 512;
constexpr int kMaxFailedCache = 4096;
constexpr int kMaxQueuedJobs = 96;
constexpr qint64 kMaxDirectImageBytes = 150LL * 1024 * 1024;
constexpr qint64 kMaxDiskCacheBytes = 256LL * 1024 * 1024;
constexpr qint64 kTrimDiskCacheTarget = 192LL * 1024 * 1024;

QString extLowerOf(const QString &name)
{
    const int dot = name.lastIndexOf(QLatin1Char('.'));
    if (dot <= 0 || dot + 1 >= name.size())
        return {};
    return name.mid(dot + 1).toLower();
}

QString diskCacheDir()
{
    QString dir = qEnvironmentVariable("TRAWLR_THUMB_CACHE_DIR");
    if (dir == QLatin1String("none"))
        return {};
    if (dir.isEmpty()) {
        dir = QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation);
        if (!dir.isEmpty())
            dir += QStringLiteral("/trawlr/thumbnails");
        else {
            dir = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
            if (!dir.isEmpty())
                dir += QStringLiteral("/thumbnails");
        }
    }
    if (dir.isEmpty())
        return {};
    dir = QDir::cleanPath(dir);
    if (!QDir::isAbsolutePath(dir) || QDir(dir).isRoot())
        return {};
    return dir;
}

QString diskCachePath(const QString &dir, const QString &key, const QLatin1String &ext)
{
    const QByteArray hash = QCryptographicHash::hash(key.toUtf8(), QCryptographicHash::Sha256).toHex();
    return dir + QLatin1Char('/') + QString::fromLatin1(hash) + ext;
}

QImage loadFromDiskCache(const QString &key)
{
    const QString dir = diskCacheDir();
    if (dir.isEmpty())
        return {};
    for (const QLatin1String ext : {QLatin1String(".jpg"), QLatin1String(".png")}) {
        const QString p = diskCachePath(dir, key, ext);
        if (!QFileInfo::exists(p))
            continue;
        QImage img(p);
        if (!img.isNull())
            return img;
    }
    return {};
}

void maybeTrimDiskCache(const QString &dir)
{
    static std::atomic<int> writes{0};
    if ((writes.fetch_add(1, std::memory_order_relaxed) % 200) != 199)
        return;
    QList<QFileInfo> files;
    qint64 total = 0;
    QDirIterator it(dir, QDir::Files | QDir::NoSymLinks);
    while (it.hasNext()) {
        it.next();
        const QFileInfo fi = it.fileInfo();
        if (fi.fileName().contains(QLatin1String(".tmp.")))
            continue;
        total += fi.size();
        files.append(fi);
    }
    if (total <= kMaxDiskCacheBytes)
        return;
    std::sort(files.begin(), files.end(), [](const QFileInfo &a, const QFileInfo &b) {
        return a.lastModified() < b.lastModified();
    });
    for (const QFileInfo &fi : files) {
        if (total <= kTrimDiskCacheTarget)
            break;
        if (QFile::remove(fi.filePath()))
            total -= fi.size();
    }
}

void saveToDiskCache(const QString &key, const QImage &img)
{
    if (img.isNull())
        return;
    const QString dir = diskCacheDir();
    if (dir.isEmpty())
        return;
    QDir().mkpath(dir);
    const bool hasAlpha = img.hasAlphaChannel();
    const QString finalPath = diskCachePath(dir, key, hasAlpha ? QLatin1String(".png") : QLatin1String(".jpg"));
    if (QFileInfo::exists(finalPath))
        return;
    static std::atomic<quint64> seq{0};
    const QString tmpPath = finalPath + QStringLiteral(".tmp.") + QString::number(seq.fetch_add(1, std::memory_order_relaxed));
    const bool ok = hasAlpha ? img.save(tmpPath, "PNG") : img.save(tmpPath, "JPG", 88);
    if (!ok) {
        QFile::remove(tmpPath);
        return;
    }
    if (!QFile::rename(tmpPath, finalPath))
        QFile::remove(tmpPath);
    maybeTrimDiskCache(dir);
}

QImage decodeImageBytes(const QByteArray &data, int maxPx)
{
    if (data.isEmpty())
        return {};
    QBuffer buf;
    buf.setData(data);
    if (!buf.open(QIODevice::ReadOnly))
        return {};
    QImageReader reader(&buf);
    reader.setAutoTransform(true);
    const QSize sz = reader.size();
    if (sz.isValid() && (sz.width() > maxPx || sz.height() > maxPx))
        reader.setScaledSize(sz.scaled(maxPx, maxPx, Qt::KeepAspectRatio));
    QImage img = reader.read();
    if (!img.isNull() && (img.width() > maxPx || img.height() > maxPx))
        img = img.scaled(maxPx, maxPx, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    return img;
}

QImage decodeLocalImage(const QString &path, int maxPx)
{
    const QFileInfo fi(path);
    if (!fi.isFile() || fi.size() <= 0 || fi.size() > kMaxDirectImageBytes)
        return {};
    QImageReader reader(path);
    reader.setAutoTransform(true);
    const QSize sz = reader.size();
    if (sz.isValid() && (sz.width() > maxPx || sz.height() > maxPx))
        reader.setScaledSize(sz.scaled(maxPx, maxPx, Qt::KeepAspectRatio));
    QImage img = reader.read();
    if (!img.isNull() && (img.width() > maxPx || img.height() > maxPx))
        img = img.scaled(maxPx, maxPx, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    return img;
}

QImage extractVideoWithFfmpeg(const QString &input, int maxPx)
{
    static const QString ffmpeg = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
    if (ffmpeg.isEmpty() || input.isEmpty())
        return {};
    const QString filter = QStringLiteral("scale=%1:%1:force_original_aspect_ratio=decrease").arg(maxPx);
    // Try seeking to 1 s first to skip black intro frames; fall back to 0 s for
    // very short clips where 1 s is past EOF.
    for (const QString &ss : {QStringLiteral("00:00:01"), QStringLiteral("0")}) {
        QProcess proc;
        proc.start(ffmpeg, {
            QStringLiteral("-v"), QStringLiteral("error"),
            QStringLiteral("-nostdin"),
            QStringLiteral("-ss"), ss,
            QStringLiteral("-i"), input,
            QStringLiteral("-frames:v"), QStringLiteral("1"),
            QStringLiteral("-vf"), filter,
            QStringLiteral("-f"), QStringLiteral("image2pipe"),
            QStringLiteral("-vcodec"), QStringLiteral("mjpeg"),
            QStringLiteral("-q:v"), QStringLiteral("5"),
            QStringLiteral("-"),
        });
        if (!proc.waitForFinished(15000)) {
            proc.kill();
            proc.waitForFinished(1000);
            return {};
        }
        if (proc.exitCode() == 0) {
            const QByteArray bytes = proc.readAllStandardOutput();
            QImage img = decodeImageBytes(bytes, maxPx);
            if (!img.isNull())
                return img;
        }
    }
    return {};
}

// Per-worker persistent IPC connection to trawlrd for remote thumbnails and
// fallback stream URLs so the main window's search socket is never delayed.
class WorkerDaemonConn {
public:
    QJsonObject call(const QJsonObject &req, int timeoutMs)
    {
        const QString sockPath = Platform::daemonSocket();
        if (m_sock.state() == QLocalSocket::ConnectedState && m_connectedPath != sockPath)
            m_sock.abort();
        if (m_sock.state() != QLocalSocket::ConnectedState) {
            m_sock.abort();
            m_buf.clear();
            m_sock.connectToServer(sockPath);
            if (!m_sock.waitForConnected(3000))
                return {};
            if (qEnvironmentVariableIsEmpty("TRAWLRD_SOCKET") && !PeerCheck::check(m_sock, PeerCheck::Want::Daemon).isEmpty()) {
                m_sock.abort();
                return {};
            }
            m_connectedPath = sockPath;
        }
        QJsonObject obj = req;
        const quint64 qid = ++m_nextQid;
        obj.insert(QStringLiteral("qid"), double(qid));
        const QByteArray line = QJsonDocument(obj).toJson(QJsonDocument::Compact) + '\n';
        if (m_sock.write(line) != line.size() || !m_sock.waitForBytesWritten(3000)) {
            m_sock.abort();
            return {};
        }
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < timeoutMs) {
            int nl = m_buf.indexOf('\n');
            while (nl < 0) {
                const int rem = qMax(100, timeoutMs - int(timer.elapsed()));
                if (!m_sock.waitForReadyRead(rem)) {
                    m_sock.abort();
                    return {};
                }
                m_buf += m_sock.readAll();
                nl = m_buf.indexOf('\n');
            }
            const QByteArray raw = m_buf.left(nl);
            m_buf.remove(0, nl + 1);
            const QJsonObject reply = QJsonDocument::fromJson(raw).object();
            if (reply.contains(QStringLiteral("event")))
                continue;
            return reply;
        }
        m_sock.abort();
        return {};
    }

private:
    QLocalSocket m_sock;
    QString m_connectedPath;
    QByteArray m_buf;
    quint64 m_nextQid = 0;
};

QImage generateLocalThumbnail(const QString &path, const QString &ext, int maxPx)
{
    if (path.isEmpty())
        return {};
    // Never open a Windows/macOS cloud-only placeholder directly: reading it
    // would force the sync client to download the entire file. Ask the OS
    // shell provider instead (Nextcloud/OneDrive cfapi thumbnailer).
    if (Platform::isCloudPlaceholder(path))
        return Platform::nativeThumbnail(path, maxPx);

    if (ThumbnailCache::isImageExt(ext)) {
        QImage img = decodeLocalImage(path, maxPx);
        if (!img.isNull())
            return img;
        return Platform::nativeThumbnail(path, maxPx);
    }
    if (ThumbnailCache::isVideoExt(ext)) {
        QImage img = Platform::nativeThumbnail(path, maxPx);
        if (!img.isNull())
            return img;
        return extractVideoWithFfmpeg(path, maxPx);
    }
    if (ext == QLatin1String("pdf"))
        return Platform::nativeThumbnail(path, maxPx);
    return {};
}

QImage generateRemoteThumbnail(const Row &row, const QString &ext, int maxPx, WorkerDaemonConn &conn)
{
    // 1. Ask trawlrd for a server-side thumbnail (Nextcloud preview API, or
    // small WebDAV image fallback). Never downloads multi-GB videos.
    const QJsonObject reply = conn.call({
        {QStringLiteral("op"), QStringLiteral("thumbnail")},
        {QStringLiteral("remote"), row.remote},
        {QStringLiteral("path"), row.remotePath},
        {QStringLiteral("size"), maxPx},
    }, 25000);
    if (reply.value(QStringLiteral("ok")).toBool()) {
        const QByteArray raw = QByteArray::fromBase64(reply.value(QStringLiteral("data")).toString().toLatin1());
        QImage img = decodeImageBytes(raw, maxPx);
        if (!img.isNull())
            return img;
    }

    // 2. If the remote also has a local/mounted copy (non-placeholder), try
    // extracting from it locally (e.g. rclone mount or synced file).
    const QString local = row.openablePath();
    if (!local.isEmpty()) {
        QImage img = generateLocalThumbnail(local, ext, maxPx);
        if (!img.isNull())
            return img;
    }

    // 3. Last resort for videos on generic WebDAV or servers without Movie
    // previews: mint a localhost HTTP Range stream URL and grab 1 frame.
    if (ThumbnailCache::isVideoExt(ext)) {
        const QJsonObject st = conn.call({
            {QStringLiteral("op"), QStringLiteral("stream")},
            {QStringLiteral("remote"), row.remote},
            {QStringLiteral("path"), row.remotePath},
        }, 10000);
        const QString url = st.value(QStringLiteral("url")).toString();
        if (st.value(QStringLiteral("ok")).toBool() && !url.isEmpty()) {
            QImage img = extractVideoWithFfmpeg(url, maxPx);
            if (!img.isNull())
                return img;
        }
    }
    return {};
}

} // namespace

ThumbnailCache *ThumbnailCache::instance()
{
    static ThumbnailCache *s_inst = nullptr;
    if (!s_inst) {
        s_inst = new ThumbnailCache(qApp);
        if (qApp)
            QObject::connect(qApp, &QCoreApplication::aboutToQuit, s_inst, &ThumbnailCache::shutdown);
    }
    return s_inst;
}

ThumbnailCache::ThumbnailCache(QObject *parent) : QObject(parent), m_mem(kMemCacheLimit)
{
    QImageReader::setAllocationLimit(128);
}

ThumbnailCache::~ThumbnailCache()
{
    shutdown();
}

void ThumbnailCache::shutdown()
{
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (m_stop && m_workers.empty())
            return;
        m_stop = true;
        m_queue.clear();
    }
    m_cv.notify_all();
    for (std::thread &t : m_workers) {
        if (t.joinable())
            t.join();
    }
    m_workers.clear();
    m_started = false;
}

bool ThumbnailCache::isImageExt(const QString &ext)
{
    static const QSet<QString> kExts = {
        QStringLiteral("jpg"),  QStringLiteral("jpeg"), QStringLiteral("png"),  QStringLiteral("gif"),
        QStringLiteral("bmp"),  QStringLiteral("webp"), QStringLiteral("ico"),  QStringLiteral("tif"),
        QStringLiteral("tiff"), QStringLiteral("svg"),  QStringLiteral("avif"), QStringLiteral("heic"),
        QStringLiteral("heif"), QStringLiteral("ppm"),  QStringLiteral("pgm"),  QStringLiteral("pbm"),
        QStringLiteral("xpm"),  QStringLiteral("qoi"),  QStringLiteral("jxl"),  QStringLiteral("psd"),
        QStringLiteral("cr2"),  QStringLiteral("nef"),  QStringLiteral("arw"),  QStringLiteral("dng"),
        QStringLiteral("orf"),  QStringLiteral("rw2"),
    };
    return kExts.contains(ext);
}

bool ThumbnailCache::isVideoExt(const QString &ext)
{
    static const QSet<QString> kExts = {
        QStringLiteral("mp4"),  QStringLiteral("m4v"),  QStringLiteral("mkv"),  QStringLiteral("webm"),
        QStringLiteral("mov"),  QStringLiteral("avi"),  QStringLiteral("wmv"),  QStringLiteral("flv"),
        QStringLiteral("ts"),   QStringLiteral("mts"),  QStringLiteral("m2ts"), QStringLiteral("mpg"),
        QStringLiteral("mpeg"), QStringLiteral("ogv"),  QStringLiteral("3gp"),  QStringLiteral("asf"),
        QStringLiteral("vob"),
    };
    return kExts.contains(ext);
}

bool ThumbnailCache::isPreviewable(const Row &row)
{
    if (row.isDir || row.gone)
        return false;
    const QString ext = extLowerOf(row.name);
    if (ext.isEmpty())
        return false;
    return isImageExt(ext) || isVideoExt(ext) || ext == QLatin1String("pdf");
}

QString ThumbnailCache::keyFor(const Row &row)
{
    return row.path() + QLatin1Char('\0') + QString::number(row.mtime) + QLatin1Char('\0') + QString::number(row.size);
}

QPixmap ThumbnailCache::lookup(const Row &row) const
{
    if (!isPreviewable(row))
        return {};
    const QPixmap *pm = m_mem.object(keyFor(row));
    return pm ? *pm : QPixmap();
}

void ThumbnailCache::setGeneration(quint64 generation)
{
    std::lock_guard<std::mutex> lk(m_mutex);
    m_generation = generation;
    // Drop queued (not yet started) jobs from older viewports and free their
    // pending markers so scrolling back can re-request them.
    QStringList dropped;
    auto it = m_queue.begin();
    while (it != m_queue.end()) {
        if (it->generation < generation) {
            dropped.append(it->key);
            it = m_queue.erase(it);
        } else {
            ++it;
        }
    }
    for (const QString &k : dropped)
        m_pending.remove(k);
}

void ThumbnailCache::clearMemory()
{
    m_mem.clear();
    m_failed.clear();
}

void ThumbnailCache::ensureWorkers()
{
    if (m_started)
        return;
    m_started = true;
    m_stop = false;
    m_workers.reserve(kWorkerCount);
    for (int i = 0; i < kWorkerCount; ++i)
        m_workers.emplace_back([this] { workerLoop(); });
}

void ThumbnailCache::request(const Row &row, quint64 generation)
{
    if (!isPreviewable(row))
        return;
    const QString key = keyFor(row);
    if (m_mem.contains(key) || m_failed.contains(key) || m_pending.contains(key))
        return;
    ensureWorkers();
    m_pending.insert(key);
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        while (int(m_queue.size()) >= kMaxQueuedJobs) {
            m_pending.remove(m_queue.back().key);
            m_queue.pop_back();
        }
        // Newest visible requests go to the front so the current viewport
        // resolves first.
        m_queue.push_front({key, row, generation});
    }
    m_cv.notify_one();
}

void ThumbnailCache::workerLoop()
{
    WorkerDaemonConn conn;
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lk(m_mutex);
            m_cv.wait(lk, [this] { return m_stop || !m_queue.empty(); });
            if (m_stop)
                return;
            job = std::move(m_queue.front());
            m_queue.pop_front();
        }

        QImage img = loadFromDiskCache(job.key);
        if (img.isNull()) {
            const QString ext = extLowerOf(job.row.name);
            img = job.row.isRemote()
                ? generateRemoteThumbnail(job.row, ext, kThumbPx, conn)
                : generateLocalThumbnail(job.row.path(), ext, kThumbPx);
            if (!img.isNull())
                saveToDiskCache(job.key, img);
        }

        QPointer<ThumbnailCache> self(this);
        QMetaObject::invokeMethod(
            this,
            [self, key = std::move(job.key), img = std::move(img)] {
                if (self)
                    self->deliver(key, img);
            },
            Qt::QueuedConnection);
    }
}

void ThumbnailCache::deliver(const QString &key, const QImage &image)
{
    m_pending.remove(key);
    if (image.isNull()) {
        if (m_failed.size() >= kMaxFailedCache)
            m_failed.clear();
        m_failed.insert(key);
        return;
    }
    m_mem.insert(key, new QPixmap(QPixmap::fromImage(image)));
    emit thumbnailReady(key);
}
