#ifndef APPDRIVER_H
#define APPDRIVER_H

#include <QtTest/QtTest>
#include <QApplication>
#include <QComboBox>
#include <QDialog>
#include <QDirIterator>
#include <QLabel>
#include <QMessageBox>
#include <QProgressDialog>
#include <QSettings>
#include <QStandardPaths>
#include <QTemporaryDir>

#include <cstdio>
#include <memory>

#include "core/SafeFileOps.h"
#include "gui/LanguageManager.h"
#include "gui/MainWindow.h"

/// Runs the real main window for the end-to-end tests, and is the only test code that may
/// look inside it. It presses the buttons a user would press. Dialogs have to be announced
/// with expectDialog(): any other dialog is closed and fails the running test with its text.
class AppDriver : public QObject
{
public:
    /// \a chatModel and \a embeddingModel are optional model files.
    explicit AppDriver(const QString &workspace, const QString &chatModel = {}, const QString &embeddingModel = {})
        : m_workspace(workspace), m_hasEmbeddingModel(!embeddingModel.isEmpty())
    {
        QSettings s;
        s.setValue(QStringLiteral("LastWorkspace"), workspace);
        // Too small to be a model: loading fails at once and the app does not offer a download.
        QFile noModel(QFileInfo(s.fileName()).dir().filePath(QStringLiteral("no-model.gguf")));
        QDir().mkpath(QFileInfo(noModel).absolutePath());
        if (!noModel.open(QIODevice::WriteOnly))
            qFatal("cannot write the placeholder model");
        s.setValue(QStringLiteral("ai/model_path"), chatModel.isEmpty() ? noModel.fileName() : chatModel);
        s.setValue(QStringLiteral("ai/embedding_model_path"), embeddingModel);
        s.setValue(QStringLiteral("ui/first_run_done"), true);
        // The temp folder can lie below AppData or a build folder, whose files the app would skip.
        s.setValue(QStringLiteral("workspace/system_file_bypass_filter"), false);
        s.sync();

        m_dialogTimer.setInterval(50);
        connect(&m_dialogTimer, &QTimer::timeout, this, [this] { answerDialog(); });
        m_dialogTimer.start(); // the window can already ask something while it is being built
    }

    // ----- Application -----
    void open()
    {
        // Without a usable workspace the app falls back to the home folder: never let it.
        if (!QFileInfo(m_workspace).isDir()
            || QSettings().value(QStringLiteral("LastWorkspace")).toString() != m_workspace)
            qFatal("the test workspace is not in the settings");
        m_window = std::make_unique<MainWindow>();
        m_window->m_embeddingModelUnusable = !m_hasEmbeddingModel; // one may be installed on this computer
        m_window->chkRecursive->setChecked(true);
        m_window->show();
    }
    void close()
    {
        m_window->close();
        m_window.reset();
    }
    void reopen()
    {
        close();
        open();
    }
    QString workspace() const { return m_window->rootPath; }
    bool waitForModel(int timeoutMs)
    {
        return QTest::qWaitFor([this] { return m_window->modelLoadWatcher->isFinished(); }, timeoutMs)
               && m_window->m_llamaEngine->isModelLoaded();
    }

    // ----- Dialogs -----
    /// The next dialog has to contain \a text and is answered with \a button. Message boxes
    /// have no title on macOS, so give a part of their text.
    void expectDialog(const QString &text, QMessageBox::StandardButton button = QMessageBox::Ok)
    {
        m_expected.append({text, button});
    }
    /// \a choices: file -> drawer picked from the list in the "move to" column.
    void expectArchiveDialog(const QHash<QString, QString> &choices = {},
                             QMessageBox::StandardButton button = QMessageBox::Ok)
    {
        m_archiveChoices = choices;
        expectDialog(QStringLiteral("實體歸檔規劃"), button);
    }
    /// What the last archive dialog said before any choice: file -> folder.
    QHash<QString, QString> shownFolders() const { return m_shownFolders; }
    /// The drawers it offered for the files in choices, in order; an empty entry is the separator.
    QHash<QString, QStringList> offeredDrawers() const { return m_offeredDrawers; }
    /// Announced dialogs that have not appeared.
    QStringList missingDialogs() const
    {
        QStringList out;
        for (const auto &e : m_expected)
            out << e.first;
        return out;
    }

    // ----- What a user does -----
    /// Selects one file in the list, or nothing for an empty path.
    bool select(const QString &file)
    {
        QListWidget *list = m_window->fileList;
        list->clearSelection();
        for (int i = 0; i < list->count(); ++i) {
            if (QDir::cleanPath(list->item(i)->data(Qt::UserRole).toString()) == file)
                list->setCurrentItem(list->item(i), QItemSelectionModel::ClearAndSelect);
        }
        return QDir::cleanPath(m_window->currentFilePath()) == (file.isEmpty() ? QStringLiteral(".") : file)
               || (file.isEmpty() && m_window->currentFilePath().isEmpty());
    }
    bool assignCategory(const QString &file, const QString &drawer)
    {
        QComboBox *combo = m_window->m_cmbForceCategory;
        const int index = combo->findData(drawer);
        combo->setCurrentIndex(index);
        return index >= 0 && select(file) && press(m_window->m_btnAssignForceCategory);
    }
    /// Same as dropping the tag on a category in the tag tree.
    bool dragTagToCategory(const QString &tag, const QString &drawer)
    {
        QTreeWidget *tree = m_window->m_aiTagTreeWidget;
        QTreeWidgetItem *item = nullptr;
        QTreeWidgetItem *target = nullptr;
        for (QTreeWidgetItemIterator it(tree); *it; ++it) {
            const QString data = (*it)->data(0, Qt::UserRole).toString();
            if (data == tag)
                item = *it;
            else if (data == QStringLiteral("SF_DRAWER:") + drawer)
                target = *it;
        }
        if (!item || !item->parent() || !target)
            return false;
        item->parent()->removeChild(item);
        target->addChild(item);
        m_window->syncAiTagHierarchyFromTree();
        return true;
    }
    /// Archives the selected file, or every tagged file when nothing is selected.
    bool archive() { return press(m_window->btnPhysicalArchive); }
    bool undo() { return press(m_window->btnUndoPhysicalArchive); }
    bool canUndo() const { return m_window->btnUndoPhysicalArchive->isEnabled(); }
    bool startAnalysis() { return press(m_window->m_btnStartAnalysis); }
    bool analysisRunning() const
    {
        return m_window->m_isBatchMode || m_window->initialScanWatcher->isRunning()
               || m_window->watcher->isRunning();
    }
    bool classifyTags() { return press(m_window->btnAutoMergeTags); }
    bool classificationRunning() const
    {
        const QTimer *pending = m_window->m_drawerClassifyTimer;
        return m_window->m_isConsolidatingTags || (pending && pending->isActive());
    }

    // ----- Results that normally come from a model -----
    void giveAnalysis(const QString &file, const QStringList &tags)
    {
        m_window->persistAnalysisResultForFile(
            file, {{QStringLiteral("summary"), QStringLiteral("測試摘要：") + QFileInfo(file).fileName()},
                   {QStringLiteral("tags"), QJsonArray::fromStringList(tags)}},
            SafeFileOps::fileSha256(file)); // the analysis worker hashes the file as well
        QApplication::processEvents();
    }
    /// As the scan before an analysis does for file types it recognises by name.
    void giveSystemTag(const QString &file, const QString &tag) { m_window->tagManager.addTag(file, tag); }
    /// As if the embedding model had put each file in the given category.
    void giveClassification(const QHash<QString, QString> &drawerOfFile, const QStringList &suggestions = {})
    {
        TagClusterWorkerResult result;
        result.newAiTagToDrawerKey = m_window->m_aiTagToDrawerKey;
        for (auto it = drawerOfFile.begin(); it != drawerOfFile.end(); ++it) {
            result.tagSetToDrawer.insert(classificationKey(it.key()), it.value());
            result.tagSetToSuggestions.insert(classificationKey(it.key()), suggestions);
        }
        m_window->m_tagClusterSilent = true;
        m_window->applyTagClusterDrawerUi_commit(result);
    }

    // ----- What the app knows -----
    QStringList tags(const QString &file) const
    {
        const std::vector<QString> tags = m_window->tagManager.getTags(file);
        return QStringList(tags.begin(), tags.end());
    }
    bool isAnalyzed(const QString &file) const { return m_window->pathHasUsableAnalysisSummary(file); }
    /// Where archiving would put the file.
    QString archiveFolder(const QString &file) const { return m_window->archiveFolderForFile(file); }
    /// Category chosen from the meaning of the file's tags, empty if it has not been classified.
    QString classification(const QString &file) const
    {
        return m_window->m_tagSetToDrawer.value(classificationKey(file));
    }
    QStringList categories() const { return m_window->m_categoryLut.drawerKeys(); }
    QString journalPath() const { return m_window->archiveJournalAbsPath(); }

private:
    static bool press(QPushButton *button)
    {
        if (!button->isEnabled())
            return false;
        button->click();
        return true;
    }

    /// The app's own key: the tags in the model's order, without categories assigned by hand.
    QString classificationKey(const QString &file) const
    {
        QStringList tags = m_window->tagManager.aiTagsInModelOrder(file);
        tags.removeIf([this](const QString &tag) { return categories().contains(tag); });
        return tags.join(QLatin1Char('\n'));
    }

    static QString describe(const QDialog *dialog)
    {
        QStringList text{dialog->windowTitle()};
        if (const auto *box = qobject_cast<const QMessageBox *>(dialog)) {
            text << box->text();
        } else {
            for (const QLabel *label : dialog->findChildren<QLabel *>())
                text << label->text();
        }
        return text.join(QStringLiteral(" | "));
    }

    void answerDialog()
    {
        auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        if (!dialog || qobject_cast<QProgressDialog *>(dialog)) // a progress window closes itself
            return;
        const QString text = describe(dialog);
        if (!m_expected.isEmpty() && text.contains(m_expected.first().first)) {
            const QMessageBox::StandardButton button = m_expected.takeFirst().second;
            auto *box = qobject_cast<QMessageBox *>(dialog);
            if (!box) {
                if (auto *files = dialog->findChild<QTreeWidget *>())
                    useArchiveDialog(files);
                button == QMessageBox::Ok ? dialog->accept() : dialog->reject();
            }
            else if (QAbstractButton *b = box->button(button))
                b->click();
            else
                fail(QStringLiteral("Dialog without the expected button: ") + text, dialog);
            return;
        }
        fail(QStringLiteral("Unexpected dialog: ") + text, dialog);
    }

    void useArchiveDialog(QTreeWidget *files)
    {
        m_shownFolders.clear();
        m_offeredDrawers.clear();
        for (int i = 0; i < files->topLevelItemCount(); ++i) {
            QTreeWidgetItem *item = files->topLevelItem(i);
            const QString path = item->data(0, Qt::UserRole).toString();
            m_shownFolders.insert(path, item->text(1));
            if (!m_archiveChoices.contains(path))
                continue;
            emit files->itemClicked(item, 1);
            auto *combo = files->viewport()->findChild<QComboBox *>();
            const int index = combo ? combo->findData(m_archiveChoices.value(path)) : -1;
            if (index < 0) {
                QTest::qFail(qPrintable(QStringLiteral("Cannot choose a folder for ") + path), __FILE__, __LINE__);
                return;
            }
            for (int k = 0; k < combo->count(); ++k)
                m_offeredDrawers[path] << combo->itemData(k).toString();
            combo->setCurrentIndex(index);
            emit combo->activated(index);
            QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete); // closes this list before the next
        }
    }

    static void fail(const QString &message, QDialog *dialog)
    {
        QTest::qFail(qPrintable(message), __FILE__, __LINE__);
        dialog->reject(); // the harmless answer, so that the test can go on to its end
    }

    QString m_workspace;
    bool m_hasEmbeddingModel;
    QTimer m_dialogTimer;
    QHash<QString, QString> m_archiveChoices, m_shownFolders;
    QHash<QString, QStringList> m_offeredDrawers;
    QList<QPair<QString, QMessageBox::StandardButton>> m_expected;
    std::unique_ptr<MainWindow> m_window;
};

/// A temporary folder with documents in it. The names contain Chinese characters and spaces.
class TestWorkspace
{
public:
    TestWorkspace()
    {
        if (!m_dir.isValid() || !QDir(m_dir.path()).mkdir(QStringLiteral("測試 工作區")))
            qFatal("cannot create the test workspace");
        m_root = QFileInfo(m_dir.filePath(QStringLiteral("測試 工作區"))).canonicalFilePath();
    }

    QString root() const { return m_root; }
    QString path(const QString &relative) const { return m_root + QLatin1Char('/') + relative; }
    QString write(const QString &relative, const QByteArray &bytes) const
    {
        QFile f(path(relative));
        QDir().mkpath(QFileInfo(f).absolutePath());
        if (!f.open(QIODevice::WriteOnly) || f.write(bytes) != bytes.size())
            qFatal("cannot write a test file");
        return f.fileName();
    }

    /// Content of every document by relative path, without the files the app keeps for itself.
    QMap<QString, QByteArray> documents() const
    {
        QMap<QString, QByteArray> out;
        QDirIterator it(m_root, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            QFile f(it.next());
            const QString relative = f.fileName().mid(m_root.size() + 1);
            if (relative.startsWith(QLatin1String(".smartfile/")) || relative == QLatin1String("categories_config.json"))
                continue;
            out.insert(relative, f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray("unreadable"));
        }
        return out;
    }

private:
    QTemporaryDir m_dir;
    QString m_root;
};

/// main() of the end-to-end tests. Settings go to a temporary folder and app data to Qt's
/// test folder, so a test never touches the user's own. (Do not redirect HOME as well: on
/// macOS that turns the test folder off.)
template <typename Test>
int runEndToEndTest(int argc, char **argv, const char *functionTimeoutMs)
{
    const auto setDefault = [](const char *name, const char *value) {
        if (!qEnvironmentVariableIsSet(name))
            qputenv(name, value);
    };
    setDefault("QT_QPA_PLATFORM", "offscreen");
    setDefault("QT_FORCE_STDERR_LOGGING", "1"); // otherwise Qt Test prints nothing to a pipe on Windows
    setDefault("QTEST_FUNCTION_TIMEOUT", functionTimeoutMs); // a hang names the test function and aborts

    QTemporaryDir settings;
    if (!settings.isValid())
        qFatal("cannot create a temporary settings folder");
    QStandardPaths::setTestModeEnabled(true);
    QSettings::setDefaultFormat(QSettings::IniFormat); // not the registry or the macOS preferences
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings.path());

    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    QApplication app(argc, argv);
    QApplication::setOrganizationName(QStringLiteral("SmartFileOrganizer-e2e"));
    QApplication::setApplicationName(QStringLiteral("SmartFileOrganizer-e2e"));

    const QString appData = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    if (!appData.contains(QStringLiteral("qttest")) || !QDir(appData).removeRecursively())
        qFatal("the app data folder is not an empty test folder");

    Test test;
    const int result = QTest::qExec(&test, argc, argv);
    QDir(appData).removeRecursively();
    return result;
}

#endif // APPDRIVER_H
