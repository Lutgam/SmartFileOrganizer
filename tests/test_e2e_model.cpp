#include "AppDriver.h"

/// The same journey with real models. Only checks what has to hold however good the answers
/// are, so a very small model is enough.
///   SFO_E2E_MODEL            chat model, required
///   SFO_E2E_EMBEDDING_MODEL  embedding model; without it the chat model's own embeddings are
///                            used, which run the same code but classify poorly
class TestE2eModel : public QObject
{
    Q_OBJECT

public:
    static constexpr int kSkipped = 77; ///< exit code that CTest reports as skipped
    static QString chatModel() { return qEnvironmentVariable("SFO_E2E_MODEL"); }

private slots:
    void initTestCase();
    void cleanup();

    void analyzeArchiveUndoReopen();
    void classifyByMeaning();

private:
    static constexpr int kTimeoutMs = 240000;

    std::unique_ptr<TestWorkspace> m_ws;
    std::unique_ptr<AppDriver> m_app;
};

static const QString kTravel = QStringLiteral("🏖️ 旅遊與生活票證");

void TestE2eModel::initTestCase()
{
    if (chatModel().isEmpty())
        QSKIP("Set SFO_E2E_MODEL to a chat model (.gguf) to run these tests");
    QVERIFY2(QFileInfo(chatModel()).isFile(), qPrintable(QStringLiteral("No such file: ") + chatModel()));
}

void TestE2eModel::cleanup()
{
    if (m_app && !QTest::currentTestFailed())
        QCOMPARE(m_app->missingDialogs(), QStringList());
    m_app.reset();
    m_ws.reset();
}

void TestE2eModel::analyzeArchiveUndoReopen()
{
    m_ws = std::make_unique<TestWorkspace>();
    const QStringList files = {
        m_ws->write(QStringLiteral("日本 溫泉旅館 預約信.txt"),
                    "您好，我們已收到您十月三日入住箱根溫泉旅館兩晚的預約，含早晚餐，請於下午三點後辦理入住。"),
        m_ws->write(QStringLiteral("課堂 筆記/深度學習 CNN 比較.md"),
                    "# CNN\n比較 ResNet 與 VGG 的參數量、訓練時間與影像分類準確率。殘差連接讓網路可以更深。"),
        m_ws->write(QStringLiteral("budget 2026.csv"), "item,amount\nrent,12000\nfood,8000\ntransport,1500\n")};
    const QMap<QString, QByteArray> before = m_ws->documents();

    m_app = std::make_unique<AppDriver>(m_ws->root(), chatModel());
    m_app->open();
    QVERIFY(m_app->waitForModel(kTimeoutMs));

    m_app->expectDialog(QStringLiteral("已完成 3 個檔案分析"));
    QVERIFY(m_app->startAnalysis());
    QTRY_VERIFY_WITH_TIMEOUT(m_app->missingDialogs().isEmpty() && !m_app->analysisRunning(), kTimeoutMs);
    QTRY_VERIFY_WITH_TIMEOUT(!m_app->classificationRunning(), kTimeoutMs);
    QCOMPARE(m_ws->documents(), before); // analysis only reads
    for (const QString &file : files) {
        QVERIFY2(m_app->isAnalyzed(file), qPrintable(file));
        QVERIFY2(!m_app->tags(file).isEmpty(), qPrintable(file));
        QVERIFY2(!m_app->archiveFolder(file).isEmpty(), qPrintable(file));
    }

    QVERIFY(m_app->assignCategory(files[1], kTravel));
    QCOMPARE(m_app->archiveFolder(files[1]), kTravel);
    QMap<QString, QByteArray> archived;
    QStringList moved;
    QList<QStringList> tags;
    for (const QString &file : files) {
        const QString relative = m_app->archiveFolder(file) + QLatin1Char('/') + QFileInfo(file).fileName();
        archived.insert(relative, before.value(file.mid(m_ws->root().size() + 1)));
        moved << m_ws->path(relative);
        tags << m_app->tags(file);
    }

    QVERIFY(m_app->select(QString()));
    m_app->expectArchiveDialog();
    QVERIFY(m_app->archive());
    QCOMPARE(m_ws->documents(), archived);
    for (int i = 0; i < files.size(); ++i)
        QCOMPARE(m_app->tags(moved[i]), tags[i]);

    m_app->expectDialog(QStringLiteral("全部搬回原路徑"), QMessageBox::Yes);
    QVERIFY(m_app->undo());
    QCOMPARE(m_ws->documents(), before);

    m_app->reopen();
    for (int i = 0; i < files.size(); ++i) {
        QCOMPARE(m_app->tags(files[i]), tags[i]);
        QVERIFY2(m_app->isAnalyzed(files[i]), qPrintable(files[i]));
        QCOMPARE(m_app->archiveFolder(files[i]), QFileInfo(moved[i]).dir().dirName());
    }
}

void TestE2eModel::classifyByMeaning()
{
    const QString prototypes = QDir(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation))
                                   .filePath(QStringLiteral("drawer_prototypes.bin"));

    m_ws = std::make_unique<TestWorkspace>();
    const QStringList files = {m_ws->write(QStringLiteral("機票 訂位.txt"), "a"),
                               m_ws->write(QStringLiteral("神經 網路.txt"), "b"),
                               m_ws->write(QStringLiteral("子 資料夾/資產負債表.txt"), "c")};
    // A few categories are enough: each keyword costs one run of the embedding model.
    m_ws->write(QStringLiteral("categories_config.json"),
                QStringLiteral("{\"%1\": [\"機票\", \"住宿\"], \"🤖 AI與資料科學\": [\"機器學習\"],"
                               " \"📊 財務與試算表\": [\"會計\", \"預算\"]}").arg(kTravel).toUtf8());
    // Fixed tags instead of a chat model's, so that every file has something to classify.
    const QString embeddingModel = qEnvironmentVariable("SFO_E2E_EMBEDDING_MODEL", chatModel());
    m_app = std::make_unique<AppDriver>(m_ws->root(), QString(), embeddingModel);
    m_app->open();
    m_app->giveAnalysis(files[0], {QStringLiteral("機票"), QStringLiteral("旅行")});
    m_app->giveAnalysis(files[1], {QStringLiteral("神經網路"), QStringLiteral("影像辨識")});
    m_app->giveAnalysis(files[2], {QStringLiteral("會計"), QStringLiteral("財務報表")});

    // Archiving classifies whatever has not been classified yet, before it moves anything.
    QVERIFY(m_app->assignCategory(files[1], kTravel));
    QVERIFY(m_app->select(files[1]));
    m_app->expectArchiveDialog();
    QVERIFY(m_app->archive());
    const QString archived = m_ws->path(kTravel + QStringLiteral("/神經 網路.txt"));
    QVERIFY(QFile::exists(archived)); // the choice made by hand comes first
    QVERIFY(QFile::exists(prototypes)); // the category descriptions were computed and kept

    const QStringList now = {files[0], archived, files[2]};
    QStringList folders;
    QStringList classifications;
    for (const QString &file : now) {
        const QString drawer = m_app->classification(file);
        qInfo().noquote() << QFileInfo(file).fileName() << "->" << drawer;
        QVERIFY2(m_app->categories().contains(drawer), qPrintable(file + QStringLiteral(" -> ") + drawer));
        classifications << drawer;
        folders << m_app->archiveFolder(file);
    }
    QCOMPARE(folders[1], kTravel);

    m_app->reopen();
    for (int i = 0; i < now.size(); ++i) {
        QCOMPARE(m_app->classification(now[i]), classifications[i]);
        QCOMPARE(m_app->archiveFolder(now[i]), folders[i]);
    }
}

int main(int argc, char **argv)
{
    const int result = runEndToEndTest<TestE2eModel>(argc, argv, "500000");
    return result == 0 && TestE2eModel::chatModel().isEmpty() ? TestE2eModel::kSkipped : result;
}

#include "test_e2e_model.moc"
