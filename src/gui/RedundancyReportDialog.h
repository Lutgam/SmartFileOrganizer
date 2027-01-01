#ifndef REDUNDANCYREPORTDIALOG_H
#define REDUNDANCYREPORTDIALOG_H

#include <QDialog>
#include <QMap>
#include <QSet>
#include <QStringList>

class QLabel;
class QTreeWidget;

/// Grouped redundancy: same-content (hash) vs same-name / different hash. Check files to delete.
class RedundancyReportDialog : public QDialog {
    Q_OBJECT
public:
    explicit RedundancyReportDialog(QWidget *parent,
                                    int filesAnalyzed,
                                    int newTagAdds,
                                    int hashDuplicatePathCount,
                                    int nameConflictPathCount,
                                    const QMap<QString, QSet<QString>> &hashToPaths,
                                    const QMap<QString, QSet<QString>> &baseNameToPaths);

    /// Asks for confirmation, then moves the files to the trash (never deletes them).
    /// Refuses files whose last identical copy would disappear. Returns what was moved.
    static QStringList confirmAndMoveToTrash(QWidget *parent, const QStringList &selected,
                                             const QMap<QString, QSet<QString>> &pathsByHash);

signals:
    void redundantFilesRemoved(const QStringList &absolutePaths);

private slots:
    void onExecuteDelete();

private:
    void appendHashSection(const QMap<QString, QSet<QString>> &hashToPaths);
    void appendNameConflictSection(const QMap<QString, QSet<QString>> &baseNameToPaths);

    QTreeWidget *m_tree = nullptr;
    QMap<QString, QSet<QString>> m_pathsByHash;
};

#endif // REDUNDANCYREPORTDIALOG_H
