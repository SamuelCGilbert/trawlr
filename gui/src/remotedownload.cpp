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
static QSet<QString> activePins;

static QString storageRoot(const char *variable, QStandardPaths::StandardLocation generic,
                           QStandardPaths::StandardLocation fallback, const QString &suffix)
{
    QString path = qEnvironmentVariable(variable);
    if (path.isEmpty()) {
        path = QStandardPaths::writableLocation(generic);
        if (!path.isEmpty())
            path += QStringLiteral("/trawlr");
        else
            path = QStandardPaths::writableLocation(fallback);
        if (path.isEmpty())
            return {};
        path += suffix;
    }
    path = QDir::cleanPath(path);
    const QFileInfo info(path);
    if (!QDir::isAbsolutePath(path) || QDir(path).isRoot() || info.isSymLink() || info.isJunction())
        return {};
    return path;
}

static QString cacheRoot()
{
    return storageRoot("TRAWLR_CACHE_DIR", QStandardPaths::GenericCacheLocation, QStandardPaths::CacheLocation, "/remotes");
}

static QString offlineRoot()
{
    return storageRoot("TRAWLR_OFFLINE_DIR", QStandardPaths::GenericDataLocation, QStandardPaths::AppDataLocation, "/offline");
}

static QString storagePath(QString path, const Row &row)
{
    if (path.isEmpty())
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

QString RemoteCache::pathFor(const Row &row)
{
    return row.isDir ? QString() : storagePath(cacheRoot(), row);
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

static RemoteCache::Usage scanFiles(const QString &root, QList<QFileInfo> *files = nullptr, QSet<QString> *keys = nullptr)
{
    RemoteCache::Usage usage;
    if (root.isEmpty())
        return usage;
    QDirIterator it(root, QDir::Files | QDir::NoSymLinks | QDir::Hidden, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        const QFileInfo file = it.fileInfo();
        if (partials.contains(file.filePath()))
            continue;
        // Both stores use <remote>/<path>. A top-level .part left by a
        // crash is neither a saved remote file nor part of offline usage.
        if (file.filePath().indexOf('/', root.size() + 1) < 0)
            continue;
        if (keys) {
            keys->insert(file.filePath().mid(root.size() + 1));
            continue;
        }
        usage.bytes += file.size();
        ++usage.files;
        if (files)
            files->append(file);
    }
    return usage;
}

RemoteCache::Usage RemoteCache::usage()
{
    return scanFiles(cacheRoot());
}

void RemoteCache::clear()
{
    QList<QFileInfo> files;
    scanFiles(cacheRoot(), &files);
    for (const QFileInfo &file : std::as_const(files))
        QFile::remove(file.filePath());
}

void RemoteCache::trim(qint64 maxBytes, const QString &keep)
{
    QList<QFileInfo> files;
    qint64 bytes = scanFiles(cacheRoot(), &files).bytes;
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

// ResultsView connects to pinEvents() during construction, preloading this
// shared index before the first paint. Only GUI-thread actions modify it.
static QSet<QString> readPins()
{
    QSet<QString> keys;
    scanFiles(offlineRoot(), nullptr, &keys);
    return keys;
}

static QSet<QString> &pinnedKeys()
{
    static QSet<QString> keys = readPins();
    return keys;
}

RemoteCache::PinEvents *RemoteCache::pinEvents()
{
    pinnedKeys();
    static PinEvents events;
    return &events;
}

void RemoteCache::refreshPinnedIndex()
{
    auto &keys = pinnedKeys();
    keys = readPins();
    emit pinEvents()->changed();
}

static QString pinKey(const Row &row)
{
    return row.remote + '/' + row.remotePath;
}

bool RemoteCache::isPinned(const Row &row)
{
    return row.isRemote() && !row.isDir && pinnedKeys().contains(pinKey(row));
}

bool RemoteCache::hasPinnedUnder(const Row &folder)
{
    if (!folder.isRemote() || !folder.isDir)
        return false;
    const QString prefix = pinKey(folder) + '/';
    const auto &keys = pinnedKeys();
    return std::any_of(keys.cbegin(), keys.cend(), [&prefix](const QString &key) { return key.startsWith(prefix); });
}

QString RemoteCache::offlinePathFor(const Row &row)
{
    if (!isPinned(row))
        return {};
    const QString path = storagePath(offlineRoot(), row);
    if (!path.isEmpty() && QFileInfo(path).isFile())
        return path;
    // The user may have removed a copy outside Trawlr.
    pinnedKeys().remove(pinKey(row));
    emit pinEvents()->changed();
    return {};
}

RemoteCache::Usage RemoteCache::offlineStats()
{
    return scanFiles(offlineRoot());
}

// Never follow links or remove another window's in-progress transfer.
static bool removeContents(const QString &path)
{
    const QDir dir(path);
    if (dir.exists() && !dir.isReadable())
        return false;
    bool ok = true;
    const auto entries = dir.entryInfoList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot | QDir::NoSymLinks);
    for (const QFileInfo &entry : entries) {
        const QString child = entry.filePath();
        if (entry.isJunction() || partials.contains(child))
            continue;
        if (entry.isDir()) {
            ok &= removeContents(child);
            dir.rmdir(child); // Can still contain a partial.
        } else if (entry.isFile()) {
            ok &= QFile::remove(child);
        }
    }
    return ok;
}

static bool removeCopy(const QString &root, const Row &row)
{
    const QString path = storagePath(root, row);
    if (path.isEmpty())
        return false;
    if (row.isDir) {
        if (!removeContents(path))
            return false;
    } else if (QFileInfo::exists(path) && !QFile::remove(path)) {
        return false;
    }
    QString dir = row.isDir ? path : QFileInfo(path).path();
    while (dir != root && QDir().rmdir(dir))
        dir = QFileInfo(dir).path();
    return true;
}

bool RemoteCache::freeSpace(const Row &row)
{
    const bool cached = removeCopy(cacheRoot(), row);
    if (!removeCopy(offlineRoot(), row)) {
        refreshPinnedIndex();
        return false;
    }
    const QString key = pinKey(row);
    if (row.isDir) {
        const QString prefix = key + '/';
        if (pinnedKeys().removeIf([&prefix](const QString &k) { return k.startsWith(prefix); }))
            emit pinEvents()->changed();
    } else if (pinnedKeys().remove(key)) {
        emit pinEvents()->changed();
    }
    return cached;
}

bool RemoteCache::hasCopy(const Row &row)
{
    if (!row.isRemote())
        return false;
    if (row.isDir) {
        const QString cached = storagePath(cacheRoot(), row);
        return hasPinnedUnder(row) || (!cached.isEmpty() && QFileInfo(cached).isDir());
    }
    return isPinned(row) || QFileInfo(pathFor(row)).isFile();
}

bool RemoteCache::clearAllOffline()
{
    const QString root = offlineRoot();
    if (root.isEmpty())
        return false;
    const bool ok = removeContents(root);
    refreshPinnedIndex();
    return ok && pinnedKeys().isEmpty();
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

void RemoteDownloader::start(const Row &row, Destination destination)
{
    const QString root = destination == Offline ? offlineRoot() : cacheRoot();
    m_path = storagePath(root, row);
    if (row.isDir || m_path.isEmpty())
        return fail(tr("Invalid remote file path."));
    // Keep offline partials outside the remote trees, so a crash can never
    // turn an incomplete transfer into a pin (even for real .part files).
    QString part = destination == Offline
        ? root + '/' + QUuid::createUuid().toString(QUuid::Id128) + ".part"
        : m_path + QStringLiteral(".part");
    if (partials.contains(part) || activePins.contains(m_path))
        return fail(tr("This file is downloading in another window."));
    if (!QDir().mkpath(QFileInfo(part).path()))
        return fail(tr("Could not create the cache folder."));
    // A .part sibling can itself be a real cached file or a leftover from a crash.
    if (QFileInfo::exists(part))
        part = m_path + '.' + QUuid::createUuid().toString(QUuid::Id128) + ".part";
    m_part.setFileName(part);
    if (!m_part.open(QIODevice::WriteOnly | QIODevice::NewOnly))
        return fail(m_part.errorString());
    partials.insert(part);
    if (destination == Offline) {
        m_pin = row;
        activePins.insert(m_path);
    }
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
        activePins.remove(m_path);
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
    if (m_pin.isRemote()) {
        // A concurrent cleanup may have pruned the parent during the transfer.
        if (storagePath(offlineRoot(), m_pin) != m_path || !QDir().mkpath(QFileInfo(m_path).path()))
            return fail(tr("Could not create the offline folder."));
        activePins.remove(m_path);
    }
    m_part.close();
    partials.remove(m_part.fileName());
    // Unlike QFile::rename, this atomically replaces an older cached version.
    std::error_code error;
    std::filesystem::rename(QFileInfo(m_part).filesystemFilePath(), QFileInfo(m_path).filesystemFilePath(), error);
    if (error) {
        m_part.remove();
        return fail(tr("Could not replace the cached file."));
    }
    if (m_pin.isRemote()) {
        pinnedKeys().insert(pinKey(m_pin));
        emit RemoteCache::pinEvents()->changed();
    }
    emit finished(m_path);
}

RemoteDeleter::RemoteDeleter(QObject *parent) : QObject(parent)
{
    connect(&m_socket, &QLocalSocket::connected, this, [this] {
        if (qEnvironmentVariableIsEmpty("TRAWLRD_SOCKET")) {
            const QString why = PeerCheck::check(m_socket, PeerCheck::Want::Daemon);
            if (!why.isEmpty())
                return failRest(why);
        }
        sendNext();
    });
    connect(&m_socket, &QLocalSocket::readyRead, this, &RemoteDeleter::readReplies);
    connect(&m_socket, &QLocalSocket::errorOccurred, this, [this](QLocalSocket::LocalSocketError) { failRest(m_socket.errorString()); });
}

void RemoteDeleter::start(const QList<Row> &rows)
{
    m_rows = rows;
    emit progress(0, int(m_rows.size()));
    if (m_rows.isEmpty())
        return failRest(QString());
    m_socket.connectToServer(Platform::daemonSocket());
}

void RemoteDeleter::sendNext()
{
    if (m_next >= m_rows.size())
        return failRest(QString());
    const Row &row = m_rows.at(m_next);
    const QJsonObject request{{"op", "delete"}, {"qid", double(m_next + 1)}, {"remote", row.remote}, {"path", row.remotePath}};
    const QByteArray line = QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n';
    if (m_socket.write(line) != line.size())
        failRest(m_socket.errorString());
}

void RemoteDeleter::readReplies()
{
    while (!m_finished && m_socket.canReadLine()) {
        const QJsonObject reply = QJsonDocument::fromJson(m_socket.readLine(64 * 1024)).object();
        if (reply.contains("event"))
            continue;
        const QString error = reply.value("error").toString();
        // Refused before the item was looked at: not allowed, too busy, or a
        // service from before deleting on servers existed.
        if (quint64(reply.value("qid").toDouble()) != quint64(m_next + 1)) {
            if (error.startsWith(QLatin1String("unknown op")))
                return failRest(tr("The Trawlr service is too old to delete on servers. Update Trawlr, then try again."));
            return failRest(error.isEmpty() ? tr("The Trawlr service did not answer as expected.") : error);
        }
        const Row row = m_rows.at(m_next++);
        if (reply.value("ok").toBool())
            emit deleted(row);
        else
            m_failures << QStringLiteral("%1: %2").arg(row.name, error.isEmpty() ? tr("not deleted") : error);
        emit progress(m_next, int(m_rows.size()));
        sendNext();
    }
}

void RemoteDeleter::failRest(const QString &why)
{
    if (m_finished)
        return;
    m_finished = true;
    for (int i = m_next; i < m_rows.size(); ++i)
        m_failures << QStringLiteral("%1: %2").arg(m_rows.at(i).name, why);
    m_next = int(m_rows.size());
    m_socket.disconnect(this);
    m_socket.abort();
    // Not from inside the socket's own signal: the receiver may delete this.
    QMetaObject::invokeMethod(this, [this] { emit finished(m_failures); }, Qt::QueuedConnection);
}
