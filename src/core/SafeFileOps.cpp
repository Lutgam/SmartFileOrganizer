#include "SafeFileOps.h"
#include "PathUtils.h"

#include <QCryptographicHash>
#include <QDebug>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

namespace SafeFileOps {

QString fileSha256(const QString &path, const Cancelled &cancelled)
{
    QFile f(path);
    if (!QFileInfo(path).isFile() || !f.open(QIODevice::ReadOnly))
        return QString();
    QCryptographicHash hash(QCryptographicHash::Sha256);
    QByteArray chunk(1024 * 1024, Qt::Uninitialized);
    qint64 n = 0;
    while ((n = f.read(chunk.data(), chunk.size())) > 0) {
        if (cancelled && cancelled())
            return QString();
        hash.addData(QByteArrayView(chunk.constData(), n));
    }
    return n == 0 ? QString::fromLatin1(hash.result().toHex()) : QString();
}

/// Same value for every path that names the same file on disk.
static QString fileIdentity(const QFileInfo &file)
{
    const QString path = file.canonicalFilePath(); // resolves links, and case on macOS
#ifdef Q_OS_WIN
    return path.toCaseFolded(); // Qt keeps the caller's spelling on Windows
#else
    return path;
#endif
}

bool moveFile(const QString &from, const QString &to)
{
    if (!QFileInfo(from).isFile() || QFileInfo::exists(to))
        return false;
    if (!QDir().mkpath(QFileInfo(to).absolutePath()))
        return false;

    // QFile::rename() already falls back to copy + delete across volumes.
    QFile f(from);
    if (f.rename(to))
        return true;
    qWarning() << "Move failed" << from << "->" << to << f.errorString();
    return false;
}

DuplicateSelection checkDuplicateSelection(const QStringList &selected,
                                           const QMap<QString, QSet<QString>> &pathsByHash,
                                           const Cancelled &cancelled)
{
    // Compare physical files: one file can be listed under two spellings (Reports/ and
    // reports/ on a case-insensitive disk) or through a link.
    QHash<QString, QString> recordedHash;
    for (auto group = pathsByHash.constBegin(); group != pathsByHash.constEnd(); ++group) {
        for (const QString &path : group.value())
            recordedHash.insert(path, group.key());
    }

    QSet<QString> selectedFiles;
    QHash<QString, QString> hashOf;              // selected path -> current content hash
    QHash<QString, QSet<QString>> filesByHash;   // current hash -> selected physical files
    for (const QString &path : selected) {
        const QString file = fileIdentity(QFileInfo(path));
        const QString hash = fileSha256(path, cancelled);
        selectedFiles.insert(file);
        hashOf.insert(path, hash);
        filesByHash[hash].insert(file);
    }

    QHash<QString, bool> copyRemains;
    for (auto it = filesByHash.constBegin(); it != filesByHash.constEnd(); ++it) {
        bool remains = false;
        for (const QString &path : pathsByHash.value(it.key())) {
            const QFileInfo fi(path);
            remains = remains || (!fi.isSymLink() && !selectedFiles.contains(fileIdentity(fi))
                                  && fileSha256(path, cancelled) == it.key());
        }
        copyRemains.insert(it.key(), remains);
    }

    DuplicateSelection out;
    for (const QString &path : selected) {
        const QString hash = hashOf.value(path);
        const bool inGroup = recordedHash.contains(path);
        const bool unchanged = !inGroup || recordedHash.value(path) == hash;
        const bool needsCopy = inGroup || filesByHash.value(hash).size() > 1;
        const bool safe = !hash.isEmpty() && unchanged && !QFileInfo(path).isSymLink()
                          && (!needsCopy || copyRemains.value(hash));
        (safe ? out.removable : out.refused) << path;
    }
    return out;
}

QList<Move> findMovedFiles(const QString &root, QHash<QString, QString> missingByHash,
                           const std::function<bool(const QString &)> &isKnown, const Cancelled &cancelled)
{
    constexpr qint64 kMaxHashBytes = 256LL * 1024 * 1024;
    constexpr int kMaxCandidatesPerRun = 500;
    QList<Move> moves;
    int hashed = 0;
    QDirIterator it(root, QDir::Files | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext() && !missingByHash.isEmpty() && hashed < kMaxCandidatesPerRun) {
        if (cancelled && cancelled())
            return {};
        const QString path = QDir::cleanPath(it.next());
        if (PathUtils::isInDotFolder(path, root) || isKnown(path))
            continue;
        const QFileInfo fi(path);
        if (fi.size() <= 0 || fi.size() > kMaxHashBytes)
            continue;
        const QString from = missingByHash.take(fileSha256(path, cancelled));
        ++hashed;
        if (!from.isEmpty())
            moves << Move(from, path);
    }
    return moves;
}

bool appendToJournal(const QString &journalPath, const Move &move)
{
    QDir().mkpath(QFileInfo(journalPath).absolutePath());
    QFile f(journalPath);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Append))
        return false;
    const QJsonObject entry{{QStringLiteral("from"), move.first}, {QStringLiteral("to"), move.second}};
    const QByteArray line = QJsonDocument(entry).toJson(QJsonDocument::Compact) + '\n';
    return f.write(line) == line.size() && f.flush();
}

QList<Move> readJournal(const QString &journalPath)
{
    QList<Move> moves;
    const auto add = [&moves](const QJsonObject &o) {
        const Move m(o.value(QStringLiteral("from")).toString(), o.value(QStringLiteral("to")).toString());
        if (!m.first.isEmpty() && !m.second.isEmpty())
            moves << m;
    };
    QFile f(journalPath);
    if (!f.open(QIODevice::ReadOnly))
        return moves;
    while (!f.atEnd()) {
        const QJsonObject o = QJsonDocument::fromJson(f.readLine()).object();
        // Version 1.0 wrote a single object holding every move.
        const QJsonArray v1 = o.value(QStringLiteral("moves")).toArray();
        for (const QJsonValue &m : v1)
            add(m.toObject());
        add(o);
    }
    return moves;
}

} // namespace SafeFileOps
