#pragma once
#include "client.h"

#include <QElapsedTimer>
#include <QFile>

namespace RemoteCache {
struct Usage {
    qint64 bytes = 0;
    int files = 0;
};

QString pathFor(const Row &row);
QString lookup(const Row &row);
Usage usage();
void clear();
void trim(qint64 maxBytes, const QString &keep = {});
} // namespace RemoteCache

// One transfer on its own socket. Destroying it also cancels the transfer.
class RemoteDownloader : public QObject {
    Q_OBJECT
public:
    explicit RemoteDownloader(QObject *parent = nullptr);
    ~RemoteDownloader() override;
    void start(const Row &row);
    void cancel();

signals:
    void progress(qint64 received, qint64 total);
    void finished(const QString &path);
    void failed(const QString &error);

private:
    void readData();
    void finish();
    void fail(const QString &message);

    QLocalSocket m_socket;
    QFile m_part;
    QString m_path;
    bool m_header = false;
    qint64 m_size = -1;
    qint64 m_received = 0;
    qint64 m_mtime = 0;
    QElapsedTimer m_lastProgress;
};
