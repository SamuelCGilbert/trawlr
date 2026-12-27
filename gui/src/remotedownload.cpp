#include "remotedownload.h"
#include "fileops.h"
#include "peercheck.h"

#include <QDateTime>
#include <QDirIterator>
#include <QJsonDocument>
#include <QSet>
#include <QStandardPaths>
#include <QUuid>
#include <algorithm>
#include <filesystem>

// Multiple windows share this cache. Never serve, evict or clear an active
// partial file, even if another remote file really has a ".part" suffix.
static QSet<QString> partials;

static QString cacheRoot()
{
    QString path = qEnvironmentVariable("TRAWLR_CACHE_DIR");
    if (path.isEmpty()) {
        path = QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation);
        if (!path.isEmpty())
            path += QStringLiteral("/trawlr/remotes");
        else {
            path = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
            if (path.isEmpty())
                return {};
            path += QStringLiteral("/remotes");
        }
    }
    path = QDir::cleanPath(path);
    const QFileInfo info(path);
    if (!QDir::isAbsolutePath(path) || QDir(path).isRoot() || info.isSymLink() || info.isJunction())
        return {};
    return path;
}

QString RemoteCache::pathFor(const Row &row)
{
    QString path = cacheRoot();
    if (path.isEmpty() || row.isDir)
        return {};
    QStringList parts = row.remotePath.split('/');
    parts.prepend(row.remote);
    for (const QString &part : parts) {
        if (part.contains('\\') || part.contains(':') || !FileOps::invalidNameReason(part).isEmpty())
            return {};
        path += '/' + part;
        const QFileInfo info(path);
        if (info.isSymLink() || info.isJunction() || partials.contains(path))
            return {};
    }
    return path;
}

QString RemoteCache::lookup(const Row &row)
{
    const QString path = pathFor(row);
    if (path.isEmpty())
        return {};
    const QFileInfo info(path);
    if (!info.isFile() || info.size() != row.size ||
        (row.mtime > 0 && std::abs(info.lastModified().toSecsSinceEpoch() - row.mtime) > 2))
        return {};
    // Touch access time explicitly, even on noatime mounts. Modification time
    // belongs to the remote and must stay unchanged for validation.
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    file.setFileTime(QDateTime::currentDateTimeUtc(), QFileDevice::FileAccessTime);
    return path;
}

static RemoteCache::Usage scanCache(QList<QFileInfo> *files = nullptr)
{
    RemoteCache::Usage usage;
    const QString root = cacheRoot();
    if (root.isEmpty())
        return usage;
    QDirIterator it(root, QDir::Files | QDir::NoSymLinks | QDir::Hidden, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        const QFileInfo file = it.fileInfo();
        if (partials.contains(file.filePath()))
            continue;
        usage.bytes += file.size();
        ++usage.files;
        if (files)
            files->append(file);
    }
    return usage;
}

RemoteCache::Usage RemoteCache::usage()
{
    return scanCache();
}

void RemoteCache::clear()
{
    QList<QFileInfo> files;
    scanCache(&files);
    for (const QFileInfo &file : std::as_const(files))
        QFile::remove(file.filePath());
}

void RemoteCache::trim(qint64 maxBytes, const QString &keep)
{
    QList<QFileInfo> files;
    qint64 bytes = scanCache(&files).bytes;
    if (bytes <= maxBytes)
        return;
    std::sort(files.begin(), files.end(), [](const QFileInfo &a, const QFileInfo &b) { return a.lastRead() < b.lastRead(); });
    for (const QFileInfo &file : std::as_const(files)) {
        // Even an oversized file must survive until the desktop has opened it.
        if (file.filePath() != keep && QFile::remove(file.filePath()))
            bytes -= file.size();
        if (bytes <= maxBytes)
            break;
    }
}

RemoteDownloader::RemoteDownloader(QObject *parent) : QObject(parent)
{
    m_socket.setReadBufferSize(256 * 1024);
    connect(&m_socket, &QLocalSocket::readyRead, this, &RemoteDownloader::readData);
    connect(&m_socket, &QLocalSocket::disconnected, this, &RemoteDownloader::finish);
    connect(&m_socket, &QLocalSocket::errorOccurred, this, [this](QLocalSocket::LocalSocketError error) {
        // A normal EOF can report PeerClosedError before disconnected.
        if (error != QLocalSocket::PeerClosedError)
            fail(m_socket.errorString());
    });
}

RemoteDownloader::~RemoteDownloader()
{
    cancel();
}

void RemoteDownloader::start(const Row &row)
{
    m_path = RemoteCache::pathFor(row);
    if (m_path.isEmpty())
        return fail(tr("Invalid remote file path."));
    if (!QDir().mkpath(QFileInfo(m_path).path()))
        return fail(tr("Could not create the cache folder."));
    QString part = m_path + QStringLiteral(".part");
    if (partials.contains(part))
        return fail(tr("This file is downloading in another window."));
    // A .part sibling can itself be a real cached file or a leftover from a crash.
    if (QFileInfo::exists(part))
        part = m_path + '.' + QUuid::createUuid().toString(QUuid::Id128) + ".part";
    m_part.setFileName(part);
    if (!m_part.open(QIODevice::WriteOnly | QIODevice::NewOnly))
        return fail(m_part.errorString());
    partials.insert(part);
#ifdef Q_OS_UNIX
    if (!m_part.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner))
        return fail(m_part.errorString());
#endif
    m_mtime = row.mtime;
    connect(&m_socket, &QLocalSocket::connected, this, [this, row] {
        if (qEnvironmentVariableIsEmpty("TRAWLRD_SOCKET")) {
            const QString why = PeerCheck::check(m_socket, PeerCheck::Want::Daemon);
            if (!why.isEmpty())
                return fail(why);
        }
        const QJsonObject request{{"op", "download"}, {"remote", row.remote}, {"path", row.remotePath}};
        const QByteArray line = QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n';
        if (m_socket.write(line) != line.size())
            fail(m_socket.errorString());
    });
    m_socket.connectToServer(Platform::daemonSocket());
}

void RemoteDownloader::cancel()
{
    m_socket.disconnect(this);
    m_socket.abort();
    if (m_part.isOpen()) {
        partials.remove(m_part.fileName());
        m_part.remove();
    }
}

void RemoteDownloader::fail(const QString &message)
{
    cancel();
    emit failed(message);
}

void RemoteDownloader::readData()
{
    if (!m_header) {
        constexpr int maxHeader = 64 * 1024;
        if (!m_socket.canReadLine()) {
            if (m_socket.bytesAvailable() >= maxHeader)
                fail(tr("Download header is too long."));
            return;
        }
        const QByteArray line = m_socket.readLine(maxHeader);
        if (!line.endsWith('\n'))
            return fail(tr("Download header is too long."));
        const QJsonObject header = QJsonDocument::fromJson(line).object();
        if (!header.value("ok").toBool())
            return fail(header.value("error").toString(tr("Invalid download response.")));
        m_header = true;
        m_size = header.value("size").toInteger(-1);
        m_mtime = header.value("mtime").toInteger(m_mtime);
        m_lastProgress.start();
        emit progress(0, m_size);
    }
    // The same read can contain a header, a newline and arbitrary binary data.
    const QByteArray data = m_socket.readAll();
    m_received += data.size();
    if (m_size >= 0 && m_received > m_size)
        return fail(tr("Received more data than expected."));
    if (!data.isEmpty() && m_part.write(data) != data.size())
        return fail(m_part.errorString());
    if (m_received == data.size() || m_lastProgress.elapsed() >= 40 || m_received == m_size) {
        emit progress(m_received, m_size);
        m_lastProgress.restart();
    }
}

void RemoteDownloader::finish()
{
    if (m_socket.bytesAvailable())
        readData();
    if (!m_part.isOpen())
        return;
    if (!m_header || (m_size >= 0 && m_received != m_size))
        return fail(tr("The download ended early."));
    if (!m_part.flush())
        return fail(m_part.errorString());
    if (m_mtime > 0 && !m_part.setFileTime(QDateTime::fromSecsSinceEpoch(m_mtime), QFileDevice::FileModificationTime))
        return fail(m_part.errorString());
    m_part.close();
    partials.remove(m_part.fileName());
    // Unlike QFile::rename, this atomically replaces an older cached version.
    std::error_code error;
    std::filesystem::rename(QFileInfo(m_part).filesystemFilePath(), QFileInfo(m_path).filesystemFilePath(), error);
    if (error) {
        m_part.remove();
        return fail(tr("Could not replace the cached file."));
    }
    emit finished(m_path);
}
