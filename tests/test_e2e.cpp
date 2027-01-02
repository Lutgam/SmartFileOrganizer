#include "AppDriver.h"

/// What happens to the user's files and tags from analysis to archiving, undo and the next
/// start. No model is needed: its answers are fed in where the app would receive them.
class TestE2e : public QObject
{
    Q_OBJECT

private slots:
    void init();
    void cleanup();

    void usesOnlyTestFolders();
    void handAssignedCategoryDecidesFolder();
    void everyCategoryCanBeAssigned();
    void folderCanBeCorrectedBeforeArchiving();
    void draggedTagSurvivesClassification();
    void archiveAndUndoKeepEveryFile();
    void archiveLeavesCategorySettingsAlone();
    void archiveNeverOverwrites();
    void undoNeverOverwrites();
    void stateSurvivesReopening();
    void interruptedArchiveIsRolledBack();

private:
    /// Four analysed documents, two of them in subfolders.
    void addDocuments();

    std::unique_ptr<TestWorkspace> m_ws;
    std::unique_ptr<AppDriver> m_app;
    QStringList m_files;
};

static const QString kUndoQuestion = QStringLiteral("全部搬回原路徑");
static const QString kTravel = QStringLiteral("🏖️ 旅遊與生活票證");
static const QString kFinance = QStringLiteral("📊 財務與試算表");
static const QString kSociety = QStringLiteral("⚖️ 法商與人文社會");
static const QString kAi = QStringLiteral("🤖 AI與資料科學");

void TestE2e::init()
{
    m_ws = std::make_unique<TestWorkspace>();
    m_app = std::make_unique<AppDriver>(m_ws->root());
    m_files.clear();
}

void TestE2e::cleanup()
{
    if (!QTest::currentTestFailed())
        QCOMPARE(m_app->missingDialogs(), QStringList());
    m_app.reset();
    m_ws.reset();
}

void TestE2e::addDocuments()
{
    m_files = {m_ws->write(QStringLiteral("日本 溫泉旅館 預約信.txt"), "onsen\r\n\xE6\xBA\xAB\xE6\xB3\x89\n"),
               m_ws->write(QStringLiteral("report final.md"), "# report\n"),
               m_ws->write(QStringLiteral("專案 資料/深度學習 CNN 比較.txt"), QByteArray("\0\xFF\x1A binary", 10)),
               m_ws->write(QStringLiteral("專案 資料/讀書 筆記/社會學 摘要.txt"), "symbolic\n")};
    m_app->open();
    m_app->giveAnalysis(m_files[0], {QStringLiteral("溫泉旅館"), QStringLiteral("預約信")});
    m_app->giveAnalysis(m_files[1], {QStringLiteral("會議紀錄")});
    m_app->giveAnalysis(m_files[2], {QStringLiteral("機器學習"), QStringLiteral("影像辨識")});
    m_app->giveAnalysis(m_files[3], {QStringLiteral("社會學"), QStringLiteral("符號互動論")});
}

void TestE2e::usesOnlyTestFolders()
{
    m_app->open();
    QCOMPARE(m_app->workspace(), m_ws->root());
    // Would fail if the app set its own names after the test had chosen them.
    QCOMPARE(QCoreApplication::organizationName(), QStringLiteral("SmartFileOrganizer-e2e"));
    QCOMPARE(QCoreApplication::applicationName(), QStringLiteral("SmartFileOrganizer-e2e"));
    QVERIFY(QSettings().fileName().startsWith(QDir::tempPath()));
    QVERIFY(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation)
                .contains(QStringLiteral("qttest")));
}

void TestE2e::handAssignedCategoryDecidesFolder()
{
    addDocuments();
    const QString file = m_files[3];
    QCOMPARE(m_app->archiveFolder(file), kSociety); // keyword table
    m_app->giveClassification({{file, kAi}, {m_files[2], kAi}});
    QCOMPARE(m_app->archiveFolder(file), kAi); // meaning of the tags

    QVERIFY(m_app->assignCategory(file, kTravel));
    QCOMPARE(m_app->archiveFolder(file), kTravel);
    QVERIFY(m_app->assignCategory(file, kFinance)); // replaces the first choice
    QCOMPARE(m_app->archiveFolder(file), kFinance);
    QCOMPARE(m_app->archiveFolder(m_files[2]), kAi); // other files are not affected

    // A later automatic run does not take the choice back.
    m_app->giveClassification({{file, kSociety}});
    QCOMPARE(m_app->archiveFolder(file), kFinance);

    const QMap<QString, QByteArray> before = m_ws->documents();
    QVERIFY(m_app->select(file));
    m_app->expectArchiveDialog();
    QVERIFY(m_app->archive());
    QMap<QString, QByteArray> expected = before;
    expected.insert(kFinance + QStringLiteral("/社會學 摘要.txt"),
                    expected.take(QStringLiteral("專案 資料/讀書 筆記/社會學 摘要.txt")));
    QCOMPARE(m_ws->documents(), expected); // only the selected file has moved
}

void TestE2e::everyCategoryCanBeAssigned()
{
    addDocuments();
    const QString file = m_files[1];
    m_app->giveClassification({{file, kSociety}});
    const auto assignments = [&] {
        QStringList out;
        for (const QString &category : m_app->categories()) {
            const QString tag = QStringLiteral("[AI] ") + category.toLower();
            if (m_app->tags(file).contains(tag))
                out << tag;
        }
        return out;
    };
    const auto assignAll = [&] {
        for (const QString &category : m_app->categories()) {
            if (category == QStringLiteral("📦 雜項"))
                continue; // means "not assigned"
            QVERIFY2(m_app->assignCategory(file, category), qPrintable(category));
            QCOMPARE(m_app->archiveFolder(file), category);
            QCOMPARE(assignments(), QStringList{QStringLiteral("[AI] ") + category.toLower()}); // replaced, not added
        }
    };
    QVERIFY(m_app->categories().size() >= 19);
    assignAll();

    // Stored tags are lower case, the names of the user's own categories need not be.
    const QString own = QStringLiteral("🏺 My PDF Files");
    m_ws->write(QStringLiteral("categories_config.json"),
                QStringLiteral("{\"%1\": [\"陶器\"], \"%2\": [\"社會學\"]}").arg(own, kSociety).toUtf8());
    m_app->reopen();
    QVERIFY(m_app->categories().contains(own));
    assignAll();
}

void TestE2e::folderCanBeCorrectedBeforeArchiving()
{
    addDocuments();
    const QString changed = m_files[3];
    const QString other = m_files[2];
    m_app->giveClassification({{changed, kAi}, {other, kFinance}}, {kAi, kTravel, kSociety});
    const QMap<QString, QByteArray> before = m_ws->documents();

    // Cancelling keeps files and categories as they are, whatever was chosen in between.
    QVERIFY(m_app->select({}));
    m_app->expectArchiveDialog({{changed, kTravel}}, QMessageBox::Cancel);
    QVERIFY(m_app->archive());
    QCOMPARE(m_ws->documents(), before);
    QCOMPARE(m_app->archiveFolder(changed), kAi);

    // The dialog says where every file goes and offers the closest categories first.
    QCOMPARE(m_app->shownFolders().size(), m_files.size());
    for (const QString &file : std::as_const(m_files))
        QCOMPARE(m_app->shownFolders().value(file), m_app->archiveFolder(file));
    const QStringList offered = m_app->offeredDrawers().value(changed);
    QCOMPARE(offered.mid(0, 4), QStringList({kAi, kTravel, kSociety, QString()}));
    QCOMPARE(offered.size(), m_app->categories().size()); // all but the misc one, plus the separator
    QCOMPARE(offered.count(kTravel), 1);

    m_app->expectArchiveDialog({{changed, kTravel}});
    QVERIFY(m_app->archive());
    const QString moved = m_ws->path(kTravel + QLatin1Char('/') + QFileInfo(changed).fileName());
    QVERIFY(QFile::exists(moved));
    QVERIFY(QFile::exists(m_ws->path(kFinance + QLatin1Char('/') + QFileInfo(other).fileName())));
    QCOMPARE(m_ws->documents().size(), before.size());

    // The choice is remembered like one made with the assign button.
    m_app->giveClassification({{moved, kAi}}, {kAi, kTravel, kSociety});
    QCOMPARE(m_app->archiveFolder(moved), kTravel);
    m_app->reopen();
    QCOMPARE(m_app->archiveFolder(moved), kTravel);
}

void TestE2e::draggedTagSurvivesClassification()
{
    addDocuments();
    // Without an embedding model the button uses the keyword table.
    m_app->expectDialog(QStringLiteral("已套用"));
    QVERIFY(m_app->classifyTags());
    QTRY_VERIFY(!m_app->classificationRunning());
    QCOMPARE(m_app->archiveFolder(m_files[3]), kSociety);

    QVERIFY(m_app->dragTagToCategory(QStringLiteral("[AI] 社會學"), kTravel));
    QCOMPARE(m_app->archiveFolder(m_files[3]), kTravel);
    m_app->expectDialog(QStringLiteral("已套用"));
    QVERIFY(m_app->classifyTags());
    QTRY_VERIFY(!m_app->classificationRunning());
    QCOMPARE(m_app->archiveFolder(m_files[3]), kTravel);

    m_app->reopen();
    QCOMPARE(m_app->archiveFolder(m_files[3]), kTravel);
}

void TestE2e::archiveAndUndoKeepEveryFile()
{
    addDocuments();
    QVERIFY(m_app->assignCategory(m_files[0], kTravel));
    const QMap<QString, QByteArray> before = m_ws->documents();
    QCOMPARE(before.size(), m_files.size());
    QVERIFY(!m_app->canUndo());

    QMap<QString, QByteArray> expected;
    QStringList moved;
    QList<QStringList> tags;
    for (const QString &file : std::as_const(m_files)) {
        const QString relative = m_app->archiveFolder(file) + QLatin1Char('/') + QFileInfo(file).fileName();
        expected.insert(relative, before.value(file.mid(m_ws->root().size() + 1)));
        moved << m_ws->path(relative);
        tags << m_app->tags(file);
        QVERIFY(!tags.last().isEmpty());
    }

    QVERIFY(m_app->select(QString()));
    m_app->expectArchiveDialog();
    QVERIFY(m_app->archive());
    QCOMPARE(m_ws->documents(), expected);
    QVERIFY(!QFile::exists(m_app->journalPath()));
    for (int i = 0; i < m_files.size(); ++i) {
        QCOMPARE(m_app->tags(moved[i]), tags[i]);
        QCOMPARE(m_app->tags(m_files[i]), QStringList());
        QVERIFY2(m_app->isAnalyzed(moved[i]), qPrintable(moved[i]));
        // Archiving again would leave the file where it is.
        QCOMPARE(m_app->archiveFolder(moved[i]), QFileInfo(moved[i]).dir().dirName());
    }

    m_app->expectDialog(kUndoQuestion, QMessageBox::Yes);
    QVERIFY(m_app->undo());
    QCOMPARE(m_ws->documents(), before);
    QVERIFY(!QFile::exists(m_app->journalPath()));
    QVERIFY(!m_app->canUndo());
    for (int i = 0; i < m_files.size(); ++i) {
        QCOMPARE(m_app->tags(m_files[i]), tags[i]);
        QCOMPARE(m_app->tags(moved[i]), QStringList());
        QVERIFY2(m_app->isAnalyzed(m_files[i]), qPrintable(m_files[i]));
    }
}

void TestE2e::archiveLeavesCategorySettingsAlone()
{
    const QString own = QStringLiteral("🏺 我的收藏");
    const QString config = m_ws->write(QStringLiteral("categories_config.json"),
                                       QStringLiteral("{\"%1\": [\"陶器\"]}").arg(own).toUtf8());
    addDocuments();
    QVERIFY(m_app->categories().contains(own));
    m_app->giveSystemTag(config, QStringLiteral("🧩設定"));

    QVERIFY(m_app->select(QString()));
    m_app->expectArchiveDialog();
    QVERIFY(m_app->archive());
    QVERIFY(QFile::exists(config));
    m_app->reopen();
    QVERIFY(m_app->categories().contains(own)); // without its file the app starts from the defaults

    // Nothing else to archive: the app says so instead of offering its own file.
    QVERIFY(m_app->select(config));
    m_app->expectDialog(LanguageManager::instance().getText(QStringLiteral("physical_archive_no_moves")));
    QVERIFY(m_app->archive());
    QVERIFY(QFile::exists(config));
}

void TestE2e::archiveNeverOverwrites()
{
    const QString name = QStringLiteral("會議 紀錄.txt");
    const QString first = m_ws->write(name, "first");
    const QString second = m_ws->write(QStringLiteral("子 資料夾/") + name, "second");
    const QString third = m_ws->write(QStringLiteral("發票.txt"), "third");
    m_ws->write(kFinance + QStringLiteral("/發票.txt"), "already there");
    m_app->open();
    for (const QString &file : {first, second, third}) {
        m_app->giveAnalysis(file, {QStringLiteral("文件") + QString::number(file.size())});
        QVERIFY(m_app->assignCategory(file, file == third ? kFinance : kTravel));
    }

    // Two files want the same new place, and the third one's place is taken.
    QVERIFY(m_app->select(QString()));
    m_app->expectArchiveDialog();
    m_app->expectDialog(QStringLiteral("發票.txt"));
    QVERIFY(m_app->archive());

    const QMap<QString, QByteArray> after = m_ws->documents();
    QCOMPARE(after.size(), 4);
    QCOMPARE(after.value(kFinance + QStringLiteral("/發票.txt")), QByteArray("already there"));
    QCOMPARE(after.value(QStringLiteral("發票.txt")), QByteArray("third"));
    const bool firstMoved = !QFile::exists(first);
    QCOMPARE(after.value(kTravel + QLatin1Char('/') + name), QByteArray(firstMoved ? "first" : "second"));
    const QString stayed = firstMoved ? second : first;
    QCOMPARE(after.value(stayed.mid(m_ws->root().size() + 1)), QByteArray(firstMoved ? "second" : "first"));
    QVERIFY(!m_app->tags(stayed).isEmpty()); // files left in place keep their tags
    QVERIFY(!m_app->tags(third).isEmpty());

    // Only files that were moved are moved back.
    m_app->expectDialog(kUndoQuestion, QMessageBox::Yes);
    QVERIFY(m_app->undo());
    const QMap<QString, QByteArray> restored = m_ws->documents();
    QCOMPARE(restored.size(), 4);
    QCOMPARE(restored.value(name), QByteArray("first"));
    QCOMPARE(restored.value(QStringLiteral("子 資料夾/") + name), QByteArray("second"));
    QCOMPARE(restored.value(kFinance + QStringLiteral("/發票.txt")), QByteArray("already there"));
}

void TestE2e::undoNeverOverwrites()
{
    addDocuments();
    for (const QString &file : std::as_const(m_files))
        QVERIFY(m_app->assignCategory(file, kTravel));
    const QMap<QString, QByteArray> before = m_ws->documents();
    QVERIFY(m_app->select(QString()));
    m_app->expectArchiveDialog();
    QVERIFY(m_app->archive());

    // A new file has taken an old place: it stays, and so does the archived one.
    m_ws->write(QStringLiteral("report final.md"), "newer");
    m_app->expectDialog(kUndoQuestion, QMessageBox::Yes);
    m_app->expectDialog(QStringLiteral("report final.md"));
    QVERIFY(m_app->undo());
    QMap<QString, QByteArray> expected = before;
    expected.insert(kTravel + QStringLiteral("/report final.md"), before.value(QStringLiteral("report final.md")));
    expected.insert(QStringLiteral("report final.md"), "newer");
    QCOMPARE(m_ws->documents(), expected);

    // Once the place is free, undo can be repeated for the rest.
    QVERIFY(QFile::remove(m_files[1]));
    QVERIFY(m_app->canUndo());
    m_app->expectDialog(kUndoQuestion, QMessageBox::Yes);
    QVERIFY(m_app->undo());
    QCOMPARE(m_ws->documents(), before);
    QVERIFY(!m_app->tags(m_files[1]).isEmpty());
}

void TestE2e::stateSurvivesReopening()
{
    addDocuments();
    m_app->giveClassification({{m_files[1], kFinance}, {m_files[2], kSociety}});
    QVERIFY(m_app->assignCategory(m_files[0], kTravel));
    QVERIFY(m_app->select(m_files[0]));
    m_app->expectArchiveDialog();
    QVERIFY(m_app->archive());
    m_files[0] = m_ws->path(kTravel + QLatin1Char('/') + QFileInfo(m_files[0]).fileName());

    const auto state = [this] {
        QStringList out;
        for (const QString &file : std::as_const(m_files)) {
            out << file << m_app->tags(file) << m_app->archiveFolder(file) << m_app->classification(file)
                << (m_app->isAnalyzed(file) ? QStringLiteral("analyzed") : QStringLiteral("not analyzed"));
        }
        return out;
    };
    const QStringList before = state();
    const QMap<QString, QByteArray> documents = m_ws->documents();
    QCOMPARE(m_app->archiveFolder(m_files[0]), kTravel);
    QCOMPARE(m_app->archiveFolder(m_files[1]), kFinance);
    QCOMPARE(m_app->classification(m_files[2]), kSociety);

    m_app->reopen();
    QCOMPARE(state(), before);
    QCOMPARE(m_ws->documents(), documents);
    QVERIFY(!m_app->canUndo());
}

void TestE2e::interruptedArchiveIsRolledBack()
{
    addDocuments();
    const QMap<QString, QByteArray> before = m_ws->documents();
    const QStringList tags = m_app->tags(m_files[3]);
    const QString journal = m_app->journalPath();
    m_app->close();

    // The app was killed after moving a file and before saving its tags.
    const QString moved = m_ws->path(kSociety + QStringLiteral("/社會學 摘要.txt"));
    QVERIFY(SafeFileOps::appendToJournal(journal, {m_files[3], moved}));
    QVERIFY(SafeFileOps::moveFile(m_files[3], moved));

    m_app->expectDialog(QStringLiteral("上次歸檔作業未正常完成"), QMessageBox::Yes);
    m_app->open();
    QCOMPARE(m_ws->documents(), before);
    QCOMPARE(m_app->tags(m_files[3]), tags);
    QVERIFY(!QFile::exists(journal));
}

int main(int argc, char **argv)
{
    return runEndToEndTest<TestE2e>(argc, argv, "45000");
}

#include "test_e2e.moc"
