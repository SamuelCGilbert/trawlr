#include "hoverpreview.h"
#include "peercheck.h"
#include "platform.h"
#include "theme.h"
#include "thumbnails.h"

#include <QApplication>
#include <QBuffer>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QGuiApplication>
#include <QImageReader>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QMetaObject>
#include <QPainter>
#include <QPainterPath>
#include <QPointer>
#include <QScreen>
#include <QSettings>
#include <QWheelEvent>
#include <algorithm>
#include <cmath>

namespace {

constexpr int kSizes[] = {200, 260, 320, 400, 480, 580, 680, 800, 960};
constexpr int kSizeCount = int(sizeof(kSizes) / sizeof(kSizes[0]));
constexpr int kFramePad = 8;
constexpr int kHiResPx = 960;
constexpr qint64 kMaxDirectImageBytes = 150LL * 1024 * 1024;
const QString kHoverSizeKey = QStringLiteral("view/hoverPreviewSize");

QString extLowerOf(const QString &name)
{
    const int dot = name.lastIndexOf(QLatin1Char('.'));
    if (dot <= 0 || dot + 1 >= name.size())
        return {};
    return name.mid(dot + 1).toLower();
}

QString formatTimestamp(double secs)
{
    const int total = qMax(0, int(std::floor(secs + 0.5)));
    const int h = total / 3600;
    const int m = (total % 3600) / 60;
    const int s = total % 60;
    if (h > 0)
        return QStringLiteral("%1:%2:%3").arg(h).arg(m, 2, 10, QLatin1Char('0')).arg(s, 2, 10, QLatin1Char('0'));
    return QStringLiteral("%1:%2").arg(m, 2, 10, QLatin1Char('0')).arg(s, 2, 10, QLatin1Char('0'));
}

QString frameCacheKey(const QString &rowKey, double sec)
{
    return rowKey + QLatin1Char('#') + QString::number(qMax(0, int(std::round(sec))));
}

int nearestSizeIndex(int px)
{
    int best = 0;
    int bestDiff = std::abs(kSizes[0] - px);
    for (int i = 1; i < kSizeCount; ++i) {
        const int d = std::abs(kSizes[i] - px);
        if (d < bestDiff) {
            bestDiff = d;
            best = i;
        }
    }
    return best;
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

class HoverDaemonConn {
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
        obj.insert(QStringLiteral("qid"), double(++m_nextQid));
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

QString resolveVideoSource(const Row &row, HoverDaemonConn &conn)
{
    if (!row.isRemote()) {
        const QString p = row.path();
        if (p.isEmpty() || Platform::isCloudPlaceholder(p))
            return {};
        return p;
    }
    // Prefer a fast local copy (e.g. synced non-placeholder file on disk),
    // otherwise mint a localhost HTTP Range stream URL via trawlrd so seeking
    // stays sub-second even on multi-GB cloud videos.
    const QString local = row.openablePath();
    if (!local.isEmpty() && !Platform::isNetworkOrFusePath(local))
        return local;

    const QJsonObject st = conn.call({
        {QStringLiteral("op"), QStringLiteral("stream")},
        {QStringLiteral("remote"), row.remote},
        {QStringLiteral("path"), row.remotePath},
    }, 10000);
    const QString url = st.value(QStringLiteral("url")).toString();
    if (st.value(QStringLiteral("ok")).toBool() && !url.isEmpty())
        return url;

    return local;
}

QImage loadHighRes(const Row &row, int maxPx, HoverDaemonConn &conn)
{
    const QString ext = extLowerOf(row.name);
    if (row.isRemote()) {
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
        const QString local = row.openablePath();
        if (!local.isEmpty() && ThumbnailCache::isImageExt(ext))
            return decodeLocalImage(local, maxPx);
        if (ThumbnailCache::isVideoExt(ext)) {
            const QString src = resolveVideoSource(row, conn);
            if (!src.isEmpty())
                return Platform::extractVideoFrame(src, 1.0, maxPx);
        }
        return {};
    }

    const QString p = row.path();
    if (p.isEmpty())
        return {};
    if (Platform::isCloudPlaceholder(p))
        return Platform::nativeThumbnail(p, maxPx);
    if (ThumbnailCache::isImageExt(ext)) {
        QImage img = decodeLocalImage(p, maxPx);
        if (!img.isNull())
            return img;
        return Platform::nativeThumbnail(p, maxPx);
    }
    if (ThumbnailCache::isVideoExt(ext)) {
        QImage img = Platform::extractVideoFrame(p, 1.0, maxPx);
        if (!img.isNull())
            return img;
        return Platform::nativeThumbnail(p, maxPx);
    }
    if (ext == QLatin1String("pdf"))
        return Platform::nativeThumbnail(p, maxPx);
    return {};
}

} // namespace

HoverPreviewPopup::HoverPreviewPopup(QWidget *parent)
    : QWidget(parent, Qt::ToolTip | Qt::FramelessWindowHint | Qt::WindowDoesNotAcceptFocus | Qt::WindowTransparentForInput),
      m_hiResCache(64),
      m_frameCache(96)
{
    setAttribute(Qt::WA_TranslucentBackground);
    setAttribute(Qt::WA_ShowWithoutActivating);
    setAttribute(Qt::WA_TransparentForMouseEvents);

    m_targetPx = qBound(kMinPreviewPx, QSettings().value(kHoverSizeKey, kDefaultPreviewPx).toInt(), kMaxPreviewPx);

    m_scrubDebounce.setSingleShot(true);
    m_scrubDebounce.setInterval(80);
    connect(&m_scrubDebounce, &QTimer::timeout, this, &HoverPreviewPopup::scheduleScrubDecode);

    if (qApp)
        connect(qApp, &QCoreApplication::aboutToQuit, this, &HoverPreviewPopup::shutdown);
}

HoverPreviewPopup::~HoverPreviewPopup()
{
    shutdown();
}

void HoverPreviewPopup::shutdown()
{
    m_scrubDebounce.stop();
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_stop = true;
        m_hasPending = false;
    }
    m_cv.notify_all();
    if (m_worker.joinable())
        m_worker.join();
    m_started = false;
}

void HoverPreviewPopup::ensureWorker()
{
    if (m_started)
        return;
    m_started = true;
    m_stop = false;
    m_worker = std::thread([this] { workerLoop(); });
}

void HoverPreviewPopup::dispatchWork(const WorkItem &item)
{
    ensureWorker();
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_pending = item;
        m_hasPending = true;
    }
    m_cv.notify_one();
}

void HoverPreviewPopup::showFor(const Row &row, const QRect &anchorGlobal, const QPixmap &initialThumb)
{
    const QString key = ThumbnailCache::keyFor(row);
    const bool sameRow = (key == m_rowKey && isVisible());
    m_anchorGlobal = anchorGlobal;
    if (sameRow) {
        updateLayoutAndPosition();
        return;
    }

    m_scrubDebounce.stop();
    m_row = row;
    m_rowKey = key;
    m_isVideo = ThumbnailCache::isVideoExt(extLowerOf(row.name));
    m_scrubActive = false;
    m_scrubLoading = false;
    m_scrubPos = 0.0;
    m_scrubWheelAccum = 0;
    m_duration = m_durations.value(key, -1.0);
    m_hasHiRes = false;
    ++m_token;

    if (const QPixmap *cached = m_hiResCache.object(key)) {
        m_pixmap = *cached;
        m_hasHiRes = true;
    } else {
        m_pixmap = initialThumb;
    }

    updateLayoutAndPosition();
    if (!isVisible())
        show();
    update();

    const int curMax = m_pixmap.isNull() ? 0 : qMax(m_pixmap.width(), m_pixmap.height());
    if (!m_hasHiRes && (m_pixmap.isNull() || curMax < m_targetPx)) {
        WorkItem item;
        item.token = m_token;
        item.row = m_row;
        item.rowKey = m_rowKey;
        item.isScrub = false;
        item.maxPx = kHiResPx;
        dispatchWork(item);
    }
}

void HoverPreviewPopup::updateFallbackThumb(const QString &rowKey, const QPixmap &thumb)
{
    if (!isVisible() || rowKey != m_rowKey || m_hasHiRes || m_scrubActive || thumb.isNull())
        return;
    if (m_pixmap.isNull() || qMax(thumb.width(), thumb.height()) > qMax(m_pixmap.width(), m_pixmap.height())) {
        m_pixmap = thumb;
        updateLayoutAndPosition();
        update();
    }
}

void HoverPreviewPopup::hidePreview()
{
    m_scrubDebounce.stop();
    ++m_token;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_hasPending = false;
    }
    m_rowKey.clear();
    m_scrubActive = false;
    m_scrubLoading = false;
    m_sizeWheelAccum = 0;
    m_scrubWheelAccum = 0;
    if (isVisible())
        hide();
}

void HoverPreviewPopup::setPreviewSize(int px)
{
    const int clamped = qBound(kMinPreviewPx, px, kMaxPreviewPx);
    if (clamped == m_targetPx)
        return;
    m_targetPx = clamped;
    QSettings().setValue(kHoverSizeKey, m_targetPx);
    if (!isVisible())
        return;
    updateLayoutAndPosition();
    update();

    const int curMax = m_pixmap.isNull() ? 0 : qMax(m_pixmap.width(), m_pixmap.height());
    if (!m_hasHiRes && !m_scrubActive && curMax < m_targetPx && !m_rowKey.isEmpty()) {
        WorkItem item;
        item.token = m_token;
        item.row = m_row;
        item.rowKey = m_rowKey;
        item.isScrub = false;
        item.maxPx = kHiResPx;
        dispatchWork(item);
    }
}

void HoverPreviewPopup::resetPreviewSize()
{
    setPreviewSize(kDefaultPreviewPx);
}

bool HoverPreviewPopup::adjustSizeByWheel(QWheelEvent *e)
{
    if (!isVisible() || !(e->modifiers() & Qt::ControlModifier))
        return false;
    const int delta = e->angleDelta().y() != 0 ? e->angleDelta().y() : e->angleDelta().x();
    if (delta != 0) {
        if ((delta > 0 && m_sizeWheelAccum < 0) || (delta < 0 && m_sizeWheelAccum > 0))
            m_sizeWheelAccum = 0;
        m_sizeWheelAccum += delta;
        int idx = nearestSizeIndex(m_targetPx);
        while (m_sizeWheelAccum >= 120) {
            idx = qMin(kSizeCount - 1, idx + 1);
            m_sizeWheelAccum -= 120;
        }
        while (m_sizeWheelAccum <= -120) {
            idx = qMax(0, idx - 1);
            m_sizeWheelAccum += 120;
        }
        setPreviewSize(kSizes[idx]);
    }
    e->accept();
    return true;
}

bool HoverPreviewPopup::scrubByWheel(QWheelEvent *e)
{
    if (!isVisible() || !m_isVideo || (e->modifiers() & Qt::ControlModifier))
        return false;
    const int delta = e->angleDelta().y() != 0 ? e->angleDelta().y() : e->angleDelta().x();
    if (delta == 0) {
        e->accept();
        return true;
    }
    if ((delta > 0 && m_scrubWheelAccum < 0) || (delta < 0 && m_scrubWheelAccum > 0))
        m_scrubWheelAccum = 0;
    m_scrubWheelAccum += delta;

    // Scroll down advances forward through the video; scroll up rewinds.
    int steps = 0;
    while (m_scrubWheelAccum <= -120) {
        ++steps;
        m_scrubWheelAccum += 120;
    }
    while (m_scrubWheelAccum >= 120) {
        --steps;
        m_scrubWheelAccum -= 120;
    }
    if (steps != 0) {
        const double stepSec = m_duration > 0.0 ? qBound(1.0, m_duration / 24.0, 30.0) : 10.0;
        double next = m_scrubPos + double(steps) * stepSec;
        if (m_duration > 0.0)
            next = qBound(0.0, next, qMax(0.0, m_duration - 0.5));
        else
            next = qMax(0.0, next);
        m_scrubPos = next;
        m_scrubActive = true;

        const QString fkey = frameCacheKey(m_rowKey, m_scrubPos);
        if (const QPixmap *cached = m_frameCache.object(fkey)) {
            m_pixmap = *cached;
            m_scrubLoading = false;
            updateLayoutAndPosition();
        } else {
            m_scrubLoading = true;
            m_scrubDebounce.start();
        }
        update();
    }
    e->accept();
    return true;
}

void HoverPreviewPopup::scheduleScrubDecode()
{
    if (!isVisible() || !m_isVideo || m_rowKey.isEmpty())
        return;
    WorkItem item;
    item.token = m_token;
    item.row = m_row;
    item.rowKey = m_rowKey;
    item.isScrub = true;
    item.timestampSec = m_scrubPos;
    item.needDuration = (m_duration <= 0.0);
    item.knownSource = m_sources.value(m_rowKey);
    item.maxPx = kHiResPx;
    dispatchWork(item);
}

void HoverPreviewPopup::workerLoop()
{
    HoverDaemonConn conn;
    for (;;) {
        WorkItem item;
        {
            std::unique_lock<std::mutex> lk(m_mutex);
            m_cv.wait(lk, [this] { return m_stop || m_hasPending; });
            if (m_stop)
                return;
            item = std::move(m_pending);
            m_hasPending = false;
        }

        QImage img;
        double duration = -1.0;
        QString source = item.knownSource;

        if (item.isScrub) {
            if (source.isEmpty())
                source = resolveVideoSource(item.row, conn);
            if (!source.isEmpty()) {
                if (item.needDuration)
                    duration = Platform::probeVideoDuration(source);
                double seekSec = item.timestampSec;
                if (duration > 0.0)
                    seekSec = qBound(0.0, seekSec, qMax(0.0, duration - 0.5));
                img = Platform::extractVideoFrame(source, seekSec, item.maxPx);
                if (img.isNull() && seekSec > 0.0)
                    img = Platform::extractVideoFrame(source, 0.0, item.maxPx);
            }
        } else {
            img = loadHighRes(item.row, item.maxPx, conn);
        }

        QPointer<HoverPreviewPopup> self(this);
        QMetaObject::invokeMethod(
            this,
            [self, tok = item.token, key = item.rowKey, scrub = item.isScrub, ts = item.timestampSec,
             img = std::move(img), duration, source = std::move(source)] {
                if (self)
                    self->onWorkFinished(tok, key, scrub, ts, img, duration, source);
            },
            Qt::QueuedConnection);
    }
}

void HoverPreviewPopup::onWorkFinished(quint64 token, const QString &rowKey, bool isScrub, double timestampSec,
                                       const QImage &img, double durationSec, const QString &resolvedSource)
{
    if (!resolvedSource.isEmpty())
        m_sources.insert(rowKey, resolvedSource);
    if (durationSec > 0.0)
        m_durations.insert(rowKey, durationSec);

    if (!img.isNull()) {
        QPixmap pm = QPixmap::fromImage(img);
        if (isScrub) {
            const double effectiveTs = durationSec > 0.0 ? qBound(0.0, timestampSec, qMax(0.0, durationSec - 0.5)) : timestampSec;
            m_frameCache.insert(frameCacheKey(rowKey, effectiveTs), new QPixmap(pm));
        } else {
            m_hiResCache.insert(rowKey, new QPixmap(pm));
        }
        if (token == m_token && rowKey == m_rowKey && isVisible()) {
            if (isScrub) {
                if (durationSec > 0.0) {
                    m_duration = durationSec;
                    m_scrubPos = qBound(0.0, m_scrubPos, qMax(0.0, m_duration - 0.5));
                }
                m_scrubLoading = false;
                m_pixmap = pm;
            } else if (!m_scrubActive) {
                m_hasHiRes = true;
                m_pixmap = pm;
            }
            updateLayoutAndPosition();
            update();
        }
        return;
    }

    if (token == m_token && rowKey == m_rowKey && isVisible()) {
        if (durationSec > 0.0) {
            m_duration = durationSec;
            m_scrubPos = qBound(0.0, m_scrubPos, qMax(0.0, m_duration - 0.5));
        }
        if (isScrub)
            m_scrubLoading = false;
        update();
    }
}

QSize HoverPreviewPopup::computeCardSize() const
{
    QScreen *scr = QGuiApplication::screenAt(m_anchorGlobal.center());
    if (!scr)
        scr = QGuiApplication::primaryScreen();
    int maxEdge = m_targetPx;
    if (scr) {
        const QRect avail = scr->availableGeometry();
        maxEdge = qMin(maxEdge, qMin(int(avail.width() * 0.78), int(avail.height() * 0.82)) - 2 * kFramePad);
    }
    maxEdge = qMax(140, maxEdge);

    QSize imgSz(maxEdge, maxEdge * 9 / 16);
    if (!m_pixmap.isNull() && !m_pixmap.size().isEmpty()) {
        imgSz = m_pixmap.size().scaled(maxEdge, maxEdge, Qt::KeepAspectRatio);
        // If we currently only have a low-res 256px fallback thumbnail, still
        // size the popup to the requested preview size so it looks full-sized
        // while the hi-res frame arrives.
        const int curMax = qMax(imgSz.width(), imgSz.height());
        if (curMax > 0 && curMax < maxEdge) {
            const qreal scale = qreal(maxEdge) / qreal(curMax);
            imgSz = QSize(qRound(imgSz.width() * scale), qRound(imgSz.height() * scale));
        }
    }
    return QSize(imgSz.width() + 2 * kFramePad, imgSz.height() + 2 * kFramePad);
}

void HoverPreviewPopup::updateLayoutAndPosition()
{
    const QSize sz = computeCardSize();
    resize(sz);

    QScreen *scr = QGuiApplication::screenAt(m_anchorGlobal.center());
    if (!scr)
        scr = QGuiApplication::primaryScreen();
    const QRect avail = scr ? scr->availableGeometry().adjusted(10, 10, -10, -10) : QRect(0, 0, 1920, 1080);

    const int gap = 14;
    int x = m_anchorGlobal.right() + gap;
    if (x + sz.width() > avail.right()) {
        const int leftX = m_anchorGlobal.left() - gap - sz.width();
        if (leftX >= avail.left())
            x = leftX;
        else
            x = qBound(avail.left(), avail.right() - sz.width(), avail.right());
    }
    int y = m_anchorGlobal.center().y() - sz.height() / 2;
    y = qBound(avail.top(), y, qMax(avail.top(), avail.bottom() - sz.height()));
    move(x, y);
}

void HoverPreviewPopup::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::SmoothPixmapTransform, true);

    const Theme::Colors &c = Theme::colors();
    const QRectF card = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);

    p.setPen(QPen(c.border, 1.0));
    p.setBrush(c.surface);
    p.drawRoundedRect(card, 10, 10);

    const QRectF imgRect = QRectF(rect()).adjusted(kFramePad, kFramePad, -kFramePad, -kFramePad);
    if (!m_pixmap.isNull()) {
        QPainterPath clip;
        clip.addRoundedRect(imgRect, 6, 6);
        p.save();
        p.setClipPath(clip);
        p.drawPixmap(imgRect, m_pixmap, QRectF(m_pixmap.rect()));
        p.restore();
    } else {
        p.setPen(Qt::NoPen);
        p.setBrush(c.field);
        p.drawRoundedRect(imgRect, 6, 6);
    }

    // Minimal scrub bar + timestamp overlay for videos while scrubbing.
    if (m_isVideo && m_scrubActive) {
        const QString label = m_duration > 0.0
            ? formatTimestamp(m_scrubPos) + QStringLiteral(" / ") + formatTimestamp(m_duration)
            : formatTimestamp(m_scrubPos);
        QFont f = font();
        f.setPointSizeF(qMax(9.0, f.pointSizeF() * 0.88));
        f.setWeight(QFont::DemiBold);
        p.setFont(f);
        const QFontMetrics fm(f);
        const int pillW = fm.horizontalAdvance(label) + 16;
        const int pillH = fm.height() + 8;

        // Scrubber bar along the bottom edge of the video frame.
        const qreal barMargin = 10.0;
        const qreal barH = 4.0;
        const QRectF track(imgRect.left() + barMargin, imgRect.bottom() - barMargin - barH,
                           qMax(20.0, imgRect.width() - 2.0 * barMargin), barH);
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(0, 0, 0, 150));
        p.drawRoundedRect(track.adjusted(-2, -2, 2, 2), 4, 4);

        const qreal frac = m_duration > 0.0 ? qBound(0.0, m_scrubPos / m_duration, 1.0) : 0.0;
        if (frac > 0.0) {
            QRectF fill = track;
            fill.setWidth(track.width() * frac);
            p.setBrush(c.accent);
            p.drawRoundedRect(fill, 2, 2);
        }

        // Timestamp pill above the right end of the scrub bar.
        const QRectF pill(track.right() - pillW, track.top() - pillH - 6, pillW, pillH);
        p.setBrush(QColor(0, 0, 0, m_scrubLoading ? 145 : 185));
        p.drawRoundedRect(pill, 5, 5);
        p.setPen(Qt::white);
        p.drawText(pill, Qt::AlignCenter, label);
    }
}
