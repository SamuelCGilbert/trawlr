// Asynchronous file preview thumbnail loader and cache for local, mounted,
// and remote (Nextcloud / WebDAV) files.
//
// Everything heavy (disk I/O, image decoding, Windows Shell thumbnail queries,
// ffmpeg frame extraction, and daemon thumbnail/stream RPCs) runs on a small
// pool of background threads. Lookup on the UI thread is an O(1) memory hit.
#pragma once
#include "client.h"

#include <QCache>
#include <QImage>
#include <QObject>
#include <QPixmap>
#include <QSet>
#include <QString>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

class ThumbnailCache : public QObject {
    Q_OBJECT
public:
    static constexpr int kThumbPx = 256;

    static ThumbnailCache *instance();

    explicit ThumbnailCache(QObject *parent = nullptr);
    ~ThumbnailCache() override;

    // Whether this file's extension is one we can generate a preview for.
    static bool isPreviewable(const Row &row);
    static bool isImageExt(const QString &extLower);
    static bool isVideoExt(const QString &extLower);

    // Stable cache key incorporating path, mtime and size.
    static QString keyFor(const Row &row);

    // Fast UI-thread lookup. Returns a null pixmap if not yet loaded.
    QPixmap lookup(const Row &row) const;

    // Enqueue a thumbnail load for `row` if not cached, failed, or in flight.
    void request(const Row &row, quint64 generation);

    // Advance the viewport generation and drop stale queued (not yet started)
    // requests so visible rows always win during rapid scrolling.
    void setGeneration(quint64 generation);

    // Clear in-memory caches (e.g. after settings/test changes).
    void clearMemory();

    // Stop background workers cleanly (called automatically at quit).
    void shutdown();

signals:
    void thumbnailReady(const QString &key);

private:
    struct Job {
        QString key;
        Row row;
        quint64 generation = 0;
    };

    void ensureWorkers();
    void workerLoop();
    void deliver(const QString &key, const QImage &image);

    mutable QCache<QString, QPixmap> m_mem;
    QSet<QString> m_pending;
    QSet<QString> m_failed;

    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<Job> m_queue;
    quint64 m_generation = 0;
    bool m_stop = false;
    bool m_started = false;
    std::vector<std::thread> m_workers;
};
