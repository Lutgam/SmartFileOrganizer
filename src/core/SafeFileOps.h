#ifndef SAFEFILEOPS_H
#define SAFEFILEOPS_H

#include <QList>
#include <QMap>
#include <QPair>
#include <QSet>
#include <QString>
#include <QStringList>

/// File operations that act on the user's own documents. None of them overwrites an
/// existing file or deletes one without a way back.
namespace SafeFileOps {

using Move = QPair<QString, QString>; // (from, to)

/// Lowercase hex SHA-256 of a regular file, empty if it cannot be read.
QString fileSha256(const QString &path);

/// Moves a file, creating the target folder. Refuses to replace an existing target.
/// Falls back to copy + delete across volumes; on failure the source is left in place.
bool moveFile(const QString &from, const QString &to);

struct DuplicateSelection {
    QStringList removable;
    QStringList refused;
};

/// Splits a selection from a duplicate report into files that are safe to remove and files
/// that are not. A file from a same-content group is removable only while another unselected
/// file still has that content now; recorded hashes can be out of date. The same applies to
/// files outside every group when identical ones are selected together.
DuplicateSelection checkDuplicateSelection(const QStringList &selected,
                                           const QMap<QString, QSet<QString>> &pathsByHash);

/// Append-only record of moves in progress (one JSON object per line), so an interrupted
/// run can be rolled back. A torn last line only loses a move that had not started.
bool appendToJournal(const QString &journalPath, const Move &move);
QList<Move> readJournal(const QString &journalPath);

} // namespace SafeFileOps

#endif // SAFEFILEOPS_H
