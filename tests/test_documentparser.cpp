#include <QtTest/QtTest>
#include <QTemporaryDir>
#include <QFile>
#include <QThread>

#include "core/DocumentParser.h"
#include "miniz.h"

#include <array>
#include <memory>
#include <vector>

/// Unit tests for DocumentParser text extraction, sanitization and truncation.
class TestDocumentParser : public QObject
{
    Q_OBJECT

private slots:
    void extractText_plainTxt();
    void extractText_cjkContent();
    void extractTextForAi_txt();
    void truncateForAi_caps();
    void sanitizeTextForAi_keepsNormalText();
    void extractText_missingFile();
    void extractPdf_onWorkerThreads();
    void extractMetadataContext_binaryFile();
    void extractMetadataContext_missingFile();
    void office_extractsText_data();
    void office_extractsText();
    void office_damagedFileIsNotContent();
    void plainTextHead_encodings();
    void plainTextHead_binaryIsEmpty();

private:
    QString writeZip(const QString &path, const QList<QPair<QByteArray, QByteArray>> &entries) const
    {
        mz_zip_archive zip;
        memset(&zip, 0, sizeof(zip));
        if (!mz_zip_writer_init_heap(&zip, 0, 0))
            return QString();
        for (const auto &e : entries)
            mz_zip_writer_add_mem(&zip, e.first.constData(), e.second.constData(),
                                  static_cast<size_t>(e.second.size()), MZ_DEFAULT_COMPRESSION);
        void *bytes = nullptr;
        size_t size = 0;
        mz_zip_writer_finalize_heap_archive(&zip, &bytes, &size);
        QFile f(path);
        const bool ok = f.open(QIODevice::WriteOnly)
                        && f.write(static_cast<const char *>(bytes), static_cast<qint64>(size)) == qint64(size);
        mz_free(bytes);
        mz_zip_writer_end(&zip);
        return ok ? path : QString();
    }

    QString writeTempFile(const QString &dir, const QString &name, const QByteArray &bytes) const
    {
        const QString p = dir + QLatin1Char('/') + name;
        QFile f(p);
        if (!f.open(QIODevice::WriteOnly))
            return QString();
        f.write(bytes);
        f.close();
        return p;
    }
};

void TestDocumentParser::extractText_plainTxt()
{
    QTemporaryDir dir;
    const QString p = writeTempFile(dir.path(), QStringLiteral("plain.txt"),
                                    QByteArrayLiteral("hello smartfile organizer"));
    QVERIFY(!p.isEmpty());

    const QString out = DocumentParser::extractTextForAi(p);
    QVERIFY(out.contains(QStringLiteral("hello smartfile organizer")));
}

void TestDocumentParser::extractText_cjkContent()
{
    QTemporaryDir dir;
    const QString content = QStringLiteral("這是一份繁體中文的測試文件，包含資料庫期末考解答。");
    const QString p = writeTempFile(dir.path(), QStringLiteral("中文檔名測試.txt"), content.toUtf8());
    QVERIFY(!p.isEmpty());

    const QString out = DocumentParser::extractTextForAi(p);
    QVERIFY(out.contains(QStringLiteral("資料庫期末考解答")));
}

void TestDocumentParser::extractTextForAi_txt()
{
    QTemporaryDir dir;
    const QString content = QStringLiteral("AI 分析用的內文。");
    const QString p = writeTempFile(dir.path(), QStringLiteral("forai.txt"), content.toUtf8());
    QVERIFY(!p.isEmpty());

    bool pdfMetadataOnly = false;
    const QString out = DocumentParser::extractTextForAi(p, &pdfMetadataOnly);
    QVERIFY(out.contains(QStringLiteral("AI 分析用的內文")));
    QVERIFY(!pdfMetadataOnly);
}

void TestDocumentParser::truncateForAi_caps()
{
    const QString longText(DocumentParser::kAiTextMaxChars * 2, QLatin1Char('x'));
    const QString out = DocumentParser::truncateForAi(longText);
    QVERIFY(out.size() <= DocumentParser::kAiTextMaxChars + 64); // allow ellipsis marker slack
}

void TestDocumentParser::sanitizeTextForAi_keepsNormalText()
{
    const QString in = QStringLiteral("正常文字 normal text 123");
    const QString out = DocumentParser::sanitizeTextForAi(in);
    QVERIFY(out.contains(QStringLiteral("正常文字")));
    QVERIFY(out.contains(QStringLiteral("normal text")));
}

void TestDocumentParser::extractText_missingFile()
{
    const QString out = DocumentParser::extractTextQString(QStringLiteral("/nonexistent/no_such_file.txt"));
    QVERIFY(out.trimmed().isEmpty());
}

/// The app extracts PDFs on pool threads, which have no event loop.
void TestDocumentParser::extractPdf_onWorkerThreads()
{
    QTemporaryDir dir;
    const QString p = dir.filePath(QStringLiteral("worker.pdf"));
    const QByteArray content = "BT /F1 24 Tf 20 100 Td (Worker thread text) Tj ET";
    const QList<QByteArray> objects{
        "<</Type/Catalog/Pages 2 0 R>>",
        "<</Type/Pages/Kids[3 0 R]/Count 1>>",
        "<</Type/Page/Parent 2 0 R/MediaBox[0 0 400 200]/Contents 4 0 R/Resources<</Font<</F1 5 0 R>>>>>>",
        "<</Length " + QByteArray::number(content.size()) + ">>stream\n" + content + "\nendstream",
        "<</Type/Font/Subtype/Type1/BaseFont/Helvetica>>"};
    QByteArray pdf = "%PDF-1.4\n";
    QByteArray xref = "xref\n0 6\n0000000000 65535 f \n";
    for (int i = 0; i < objects.size(); ++i) {
        xref += QByteArray::number(pdf.size()).rightJustified(10, '0') + " 00000 n \n";
        pdf += QByteArray::number(i + 1) + " 0 obj" + objects[i] + "endobj\n";
    }
    const QByteArray start = QByteArray::number(pdf.size());
    pdf += xref + "trailer<</Size 6/Root 1 0 R>>\nstartxref\n" + start + "\n%%EOF\n";
    QFile f(p);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(pdf);
    f.close();

    const QString expected = DocumentParser::extractPdfText(p);
#if !defined(HAVE_QT_PDF) && !defined(HAVE_POPPLER_QT6)
    QSKIP("built without PDF support");
#endif
    QCOMPARE(expected, QStringLiteral("Worker thread text"));

    std::array<QString, 4> results;
    std::vector<std::unique_ptr<QThread>> workers;
    for (QString &result : results) {
        workers.emplace_back(QThread::create([&result, &p]() { result = DocumentParser::extractPdfText(p); }));
        workers.back()->start();
    }
    for (const auto &worker : workers)
        worker->wait();
    for (const QString &result : results)
        QCOMPARE(result, expected);
}

void TestDocumentParser::extractMetadataContext_binaryFile()
{
    // An unreadable-content file (binary bytes) must still yield a metadata
    // descriptor containing filename, MIME and size so it can be classified.
    QTemporaryDir dir;
    const QString p = writeTempFile(dir.path(), QStringLiteral("掃描檔案.bin"),
                                    QByteArrayLiteral("\x00\x01\x02\xFF\xFE binary"));
    QVERIFY(!p.isEmpty());

    const QString meta = DocumentParser::extractMetadataContext(p);
    QVERIFY(!meta.trimmed().isEmpty());
    QVERIFY(meta.contains(QStringLiteral("掃描檔案.bin")));   // filename
    QVERIFY(meta.contains(QStringLiteral("MIME")));            // mime field present
    QVERIFY(meta.contains(QStringLiteral("KB")));              // size field present
}

void TestDocumentParser::extractMetadataContext_missingFile()
{
    const QString meta = DocumentParser::extractMetadataContext(QStringLiteral("/nonexistent/x.jpg"));
    QVERIFY(meta.trimmed().isEmpty());
}

void TestDocumentParser::office_extractsText_data()
{
    QTest::addColumn<QString>("fileName");
    QTest::addColumn<QByteArray>("entry");
    QTest::addColumn<QString>("xml");
    QTest::addColumn<QString>("expected");

    QTest::newRow("docx") << QStringLiteral("報告.docx") << QByteArray("word/document.xml")
        << QStringLiteral("<w:document xmlns:w=\"w\"><w:p><w:r><w:t>資料庫期末報告</w:t></w:r></w:p></w:document>")
        << QStringLiteral("資料庫期末報告");
    QTest::newRow("pptx") << QStringLiteral("簡報.pptx") << QByteArray("ppt/slides/slide1.xml")
        << QStringLiteral("<p:sld xmlns:p=\"p\" xmlns:a=\"a\"><a:p><a:r><a:t>行銷企劃</a:t></a:r></a:p></p:sld>")
        << QStringLiteral("行銷企劃");
    QTest::newRow("odt") << QStringLiteral("文件.odt") << QByteArray("content.xml")
        << QStringLiteral("<office:text xmlns:office=\"o\" xmlns:text=\"t\"><text:p>會議紀錄</text:p></office:text>")
        << QStringLiteral("會議紀錄");
    QTest::newRow("epub") << QStringLiteral("書.epub") << QByteArray("OEBPS/ch1.xhtml")
        << QStringLiteral("<html><body><p>第一章</p></body></html>") << QStringLiteral("第一章");
    QTest::newRow("xlsx numbers only") << QStringLiteral("數字.xlsx") << QByteArray("xl/worksheets/sheet1.xml")
        << QStringLiteral("<worksheet><sheetData><row><c><v>12345</v></c></row></sheetData></worksheet>")
        << QStringLiteral("12345");
}

void TestDocumentParser::office_extractsText()
{
    QFETCH(QString, fileName);
    QFETCH(QByteArray, entry);
    QFETCH(QString, xml);
    QFETCH(QString, expected);

    QTemporaryDir dir;
    const QString p = writeZip(dir.filePath(fileName), {{entry, xml.toUtf8()}});
    QVERIFY(!p.isEmpty());
    const QString out = DocumentParser::extractTextQString(p);
    QVERIFY2(out.contains(expected), qPrintable(out));
}

void TestDocumentParser::office_damagedFileIsNotContent()
{
    QTemporaryDir dir;
    for (const QString &name : {QStringLiteral("a.docx"), QStringLiteral("b.xlsx"), QStringLiteral("c.pptx")}) {
        const QString p = writeTempFile(dir.path(), name, QByteArray("PK\x03\x04 truncated \0\0", 18));
        QVERIFY2(DocumentParser::extractTextQString(p).isEmpty(), qPrintable(name));

        bool metadataOnly = false;
        DocumentParser::extractTextForAi(p, &metadataOnly);
        QVERIFY2(metadataOnly, qPrintable(name));
    }
}

void TestDocumentParser::plainTextHead_encodings()
{
    QTemporaryDir dir;
    const QString text = QStringLiteral("中文內容");

    // Cutting the read in the middle of a character must not make UTF-8 look like another encoding.
    const QString utf8 = writeTempFile(dir.path(), QStringLiteral("u8.txt"), text.toUtf8());
    QVERIFY(DocumentParser::readPlainTextHead(utf8, 7).startsWith(QStringLiteral("中文")));

    QStringEncoder utf16(QStringEncoder::Utf16LE, QStringConverter::Flag::WriteBom);
    const QByteArray utf16Bytes = utf16.encode(text);
    const QString u16 = writeTempFile(dir.path(), QStringLiteral("u16.txt"), utf16Bytes);
    QCOMPARE(DocumentParser::readPlainTextHead(u16, 8000), text);

    QStringDecoder big5("Big5");
    if (!big5.isValid())
        QSKIP("Qt was built without ICU");
    const QString legacy = writeTempFile(dir.path(), QStringLiteral("big5.txt"),
                                         QByteArray::fromHex("a4a4a4e5a4bae065"));
    QCOMPARE(DocumentParser::readPlainTextHead(legacy, 4), QStringLiteral("中文"));
}

void TestDocumentParser::plainTextHead_binaryIsEmpty()
{
    QTemporaryDir dir;
    const QString p = writeTempFile(dir.path(), QStringLiteral("app.db"), QByteArray("SQLite format 3\0\x10", 17));
    QVERIFY(DocumentParser::readPlainTextHead(p, 8000).isEmpty());
}

QTEST_GUILESS_MAIN(TestDocumentParser)
#include "test_documentparser.moc"
