// Floating large preview card shown when hovering a file's thumbnail in the
// results list.
//
// - Displays only the enlarged preview (no file metadata text), sized with
//   Ctrl+MouseWheel up to 1920 px and persisted in QSettings.
// - For videos (both local and remote/networked), scrolling the wheel while
//   the popup is open scrubs through the video timeline with proactive
//   parallel frame prefetching and a minimal progress bar + timestamp overlay.
#pragma once
#include "client.h"

#include <QCache>
#include <QHash>
#include <QImage>
#include <QPixmap>
#include <QRect>
#include <QSet>
#include <QTimer>
#include <QWidget>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

class QWheelEvent;

class HoverPreviewPopup : public QWidget {
    Q_OBJECT
public:
    static constexpr int kDefaultPreviewPx = 500;
    static constexpr int kMinPreviewPx = 200;
    static constexpr int kMaxPreviewPx = 1920;

    explicit HoverPreviewPopup(QWidget *parent = nullptr);
    ~HoverPreviewPopup() override;

    // Show (or update) the floating preview for `row`, anchored next to
    // `anchorGlobal` (screen coordinates of the hovered thumbnail).
    void showFor(const Row &row, const QRect &anchorGlobal, const QPixmap &initialThumb);
    // Update the initial thumbnail if it arrived while the popup is open.
    void updateFallbackThumb(const QString &rowKey, const QPixmap &thumb);
    void hidePreview();

    QString currentRowKey() const { return m_rowKey; }
    bool isVideo() const { return m_isVideo; }
    int previewSize() const { return m_targetPx; }
    void setPreviewSize(int px);
    void resetPreviewSize();

    // Ctrl+Wheel resizes the hover preview popup.
    bool adjustSizeByWheel(QWheelEvent *e);
    // Plain Wheel scrubs through the hovered video.
    bool scrubByWheel(QWheelEvent *e);

    double scrubPosition() const { return m_scrubPos; }
    double videoDuration() const { return m_duration; }

    void shutdown();

protected:
    void paintEvent(QPaintEvent *e) override;

private:
    enum class JobKind { HighRes, Prewarm, Scrub, Prefetch };

    struct WorkItem {
        JobKind kind = JobKind::HighRes;
        quint64 token = 0;
        Row row;
        QString rowKey;
        double timestampSec = 0.0;
        bool needDuration = false;
        QString knownSource;
        int maxPx = 1280;
    };

    void ensureWorkers();
    void workerLoop();
    void dispatchInteractive(const WorkItem &item);
    void enqueuePrefetch(const WorkItem &item);
    void clearPrefetchLocked();
    void scheduleScrubDecode();
    void scheduleNeighborPrefetch(int dir);
    void startVideoPrewarm();
    void onWorkFinished(JobKind kind, quint64 token, const QString &rowKey, double timestampSec,
                        const QImage &img, double durationSec, const QString &resolvedSource);
    double scrubStepSec() const;
    int desiredFetchPx() const;
    void updateLayoutAndPosition();
    QSize computeCardSize() const;

    Row m_row;
    QString m_rowKey;
    QRect m_anchorGlobal;
    QPixmap m_pixmap;
    bool m_isVideo = false;
    int m_loadedHiResPx = 0;

    int m_targetPx = kDefaultPreviewPx;
    int m_sizeWheelAccum = 0;
    int m_scrubWheelAccum = 0;

    bool m_scrubActive = false;
    bool m_scrubLoading = false;
    int m_lastScrubDir = 1;
    double m_scrubPos = 0.0;
    double m_duration = -1.0;
    QTimer m_scrubDebounce;
    QTimer m_prewarmTimer;

    quint64 m_token = 0;
    QCache<QString, QPixmap> m_hiResCache;
    QCache<QString, QPixmap> m_frameCache;
    QHash<QString, double> m_durations;
    QHash<QString, QString> m_sources;
    QSet<QString> m_prefetchInFlight;

    std::mutex m_mutex;
    std::condition_variable m_cv;
    bool m_hasInteractive = false;
    WorkItem m_interactive;
    std::deque<WorkItem> m_prefetchQueue;
    bool m_stop = false;
    bool m_started = false;
    std::vector<std::thread> m_workers;
};
