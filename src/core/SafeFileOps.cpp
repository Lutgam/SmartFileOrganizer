#include "SafeFileOps.h"

#include <QCryptographicHash>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

namespace SafeFileOps {

QString fileSha256(const QString &path)
{
    QFile f(path);
    if (!QFileInfo(path).isFile() || !f.open(QIODevice::ReadOnly))
        return QString();
    QCryptographicHash hash(QCryptographicHash::Sha256);
    return hash.addData(&f) ? QString::fromLatin1(hash.result().toHex()) : QString();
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
                                           const QMap<QString, QSet<QString>> &pathsByHash)
{
    const QSet<QString> chosen(selected.begin(), selected.end());
    DuplicateSelection out;
    QSet<QString> decided;

    for (auto group = pathsByHash.constBegin(); group != pathsByHash.constEnd(); ++group) {
        const QSet<QString> picked = group.value() & chosen;
        if (picked.isEmpty())
            continue;

        bool copyRemains = false;
        for (const QString &path : group.value()) {
            if (!chosen.contains(path) && !QFileInfo(path).isSymLink() && fileSha256(path) == group.key()) {
                copyRemains = true;
                break;
            }
        }
        for (const QString &path : picked) {
            const bool safe = copyRemains && !QFileInfo(path).isSymLink() && fileSha256(path) == group.key();
            (safe ? out.removable : out.refused) << path;
            decided.insert(path);
        }
    }
    for (const QString &path : chosen) {
        if (!decided.contains(path))
            out.removable << path;
    }
    out.removable.sort();
    out.refused.sort();
    return out;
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
