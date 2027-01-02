#include <QtTest/QtTest>
#include <QCryptographicHash>
#include <QTemporaryDir>

#include "core/SafeFileOps.h"

class TestSafeFileOps : public QObject
{
    Q_OBJECT

private slots:
    void init() { m_dir = std::make_unique<QTemporaryDir>(); }

    void moveFile_createsFolderAndKeepsContent();
    void moveFile_neverOverwrites();
    void duplicates_oneCopyAlwaysRemains();
    void duplicates_staleHashIsRefused();
    void duplicates_symlinkIsNotACopy();
    void duplicates_twoSpellingsAreOneFile();
    void duplicates_ungroupedIdenticalFiles();
    void sha256_matchesQtAndCanBeCancelled();
    void duplicates_cancelledCheckRemovesNothing();
    void movedFiles_foundByContent();
    void movedFiles_cancelled();
    void journal_survivesTornLastLine();
    void journal_readsVersion1();

private:
    QString write(const QString &name, const QByteArray &bytes) const
    {
        const QString path = m_dir->filePath(name);
        QFile f(path);
        if (!f.open(QIODevice::WriteOnly) || f.write(bytes) != bytes.size())
            qFatal("cannot write test file");
        return path;
    }
    static QByteArray read(const QString &path)
    {
        QFile f(path);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
    }

    std::unique_ptr<QTemporaryDir> m_dir;
};

void TestSafeFileOps::moveFile_createsFolderAndKeepsContent()
{
    const QString from = write(QStringLiteral("報告.txt"), "content");
    const QString to = m_dir->filePath(QStringLiteral("🎓 大學學業與通識/報告.txt"));
    QVERIFY(SafeFileOps::moveFile(from, to));
    QVERIFY(!QFile::exists(from));
    QCOMPARE(read(to), QByteArray("content"));
}

void TestSafeFileOps::moveFile_neverOverwrites()
{
    const QString from = write(QStringLiteral("a.txt"), "new");
    const QString to = write(QStringLiteral("b.txt"), "old");
    QVERIFY(!SafeFileOps::moveFile(from, to));
    QCOMPARE(read(from), QByteArray("new"));
    QCOMPARE(read(to), QByteArray("old"));
}

void TestSafeFileOps::duplicates_oneCopyAlwaysRemains()
{
    const QString a = write(QStringLiteral("a.txt"), "same");
    const QString b = write(QStringLiteral("b.txt"), "same");
    const QMap<QString, QSet<QString>> groups{{SafeFileOps::fileSha256(a), {a, b}}};

    QCOMPARE(SafeFileOps::checkDuplicateSelection({a}, groups).removable, QStringList{a});

    const auto all = SafeFileOps::checkDuplicateSelection({a, b}, groups);
    QVERIFY(all.removable.isEmpty());
    QCOMPARE(all.refused.size(), 2);
}

void TestSafeFileOps::duplicates_staleHashIsRefused()
{
    const QString a = write(QStringLiteral("a.txt"), "same");
    const QString b = write(QStringLiteral("b.txt"), "same");
    const QMap<QString, QSet<QString>> groups{{SafeFileOps::fileSha256(a), {a, b}}};
    write(QStringLiteral("b.txt"), "edited since the scan");

    QCOMPARE(SafeFileOps::checkDuplicateSelection({a}, groups).refused, QStringList{a});
    QCOMPARE(SafeFileOps::checkDuplicateSelection({b}, groups).refused, QStringList{b});
}

void TestSafeFileOps::duplicates_symlinkIsNotACopy()
{
#ifdef Q_OS_WIN
    QSKIP("QFile::link() creates shortcuts on Windows");
#else
    const QString a = write(QStringLiteral("a.txt"), "same");
    const QString link = m_dir->filePath(QStringLiteral("link.txt"));
    QVERIFY(QFile::link(a, link));
    const QMap<QString, QSet<QString>> groups{{SafeFileOps::fileSha256(a), {a, link}}};
    QCOMPARE(SafeFileOps::checkDuplicateSelection({a}, groups).refused, QStringList{a});
#endif
}

void TestSafeFileOps::duplicates_twoSpellingsAreOneFile()
{
    const QString upper = write(QStringLiteral("Report.txt"), "only copy");
    const QString lower = m_dir->filePath(QStringLiteral("report.txt"));
    if (!QFile::exists(lower))
        QSKIP("case-sensitive file system");
    const QMap<QString, QSet<QString>> groups{{SafeFileOps::fileSha256(upper), {upper, lower}}};
    QCOMPARE(SafeFileOps::checkDuplicateSelection({upper}, groups).refused, QStringList{upper});
}

void TestSafeFileOps::duplicates_ungroupedIdenticalFiles()
{
    const QString a = write(QStringLiteral("a.txt"), "same");
    const QString b = write(QStringLiteral("b.txt"), "same");
    const QString other = write(QStringLiteral("c.txt"), "different");
    const auto check = SafeFileOps::checkDuplicateSelection({a, b, other}, {});
    QCOMPARE(check.refused, (QStringList{a, b}));
    QCOMPARE(check.removable, QStringList{other});
}

void TestSafeFileOps::sha256_matchesQtAndCanBeCancelled()
{
    const QByteArray bytes = QByteArray("0123456789").repeated(250000); // several read chunks
    const QString path = write(QStringLiteral("big.bin"), bytes);
    const QString expected =
        QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
    QCOMPARE(SafeFileOps::fileSha256(path), expected);
    QCOMPARE(SafeFileOps::fileSha256(path, []() { return false; }), expected);

    int polls = 0;
    QVERIFY(SafeFileOps::fileSha256(path, [&polls]() { return ++polls == 2; }).isEmpty());
    QCOMPARE(polls, 2);

    const QString empty = write(QStringLiteral("empty.bin"), {});
    QCOMPARE(SafeFileOps::fileSha256(empty).left(8), QStringLiteral("e3b0c442"));
    QVERIFY(SafeFileOps::fileSha256(m_dir->filePath(QStringLiteral("missing"))).isEmpty());
}

void TestSafeFileOps::duplicates_cancelledCheckRemovesNothing()
{
    const QString a = write(QStringLiteral("a.txt"), "same");
    const QString b = write(QStringLiteral("b.txt"), "same");
    const QMap<QString, QSet<QString>> groups{{SafeFileOps::fileSha256(a), {a, b}}};
    const auto check = SafeFileOps::checkDuplicateSelection({a}, groups, []() { return true; });
    QVERIFY(check.removable.isEmpty());
}

void TestSafeFileOps::movedFiles_foundByContent()
{
    QVERIFY(QDir(m_dir->path()).mkpath(QStringLiteral("子資料夾/.hidden")));
    const QString moved = write(QStringLiteral("子資料夾/新名稱.txt"), "moved");
    const QString tagged = write(QStringLiteral("tagged.txt"), "tagged");
    const QString hidden = write(QStringLiteral("子資料夾/.hidden/copy.txt"), "hidden");
    write(QStringLiteral("other.txt"), "other");
    const QHash<QString, QString> missing{{SafeFileOps::fileSha256(moved), QStringLiteral("/old/moved.txt")},
                                          {SafeFileOps::fileSha256(tagged), QStringLiteral("/old/tagged.txt")},
                                          {SafeFileOps::fileSha256(hidden), QStringLiteral("/old/hidden.txt")}};
    const auto isKnown = [&tagged](const QString &path) { return path == tagged; };
    const auto moves = SafeFileOps::findMovedFiles(m_dir->path(), missing, isKnown);
    QCOMPARE(moves, (QList<SafeFileOps::Move>{{QStringLiteral("/old/moved.txt"), moved}}));
}

void TestSafeFileOps::movedFiles_cancelled()
{
    const QString moved = write(QStringLiteral("a.txt"), "moved");
    const QHash<QString, QString> missing{{SafeFileOps::fileSha256(moved), QStringLiteral("/old/a.txt")}};
    const auto none = [](const QString &) { return false; };
    QVERIFY(SafeFileOps::findMovedFiles(m_dir->path(), missing, none, []() { return true; }).isEmpty());
}

void TestSafeFileOps::journal_survivesTornLastLine()
{
    const QString journal = m_dir->filePath(QStringLiteral(".smartfile/archive_journal.json"));
    const SafeFileOps::Move first(QStringLiteral("/a/甲.txt"), QStringLiteral("/b/甲.txt"));
    const SafeFileOps::Move second(QStringLiteral("/a/2"), QStringLiteral("/b/2"));
    QVERIFY(SafeFileOps::appendToJournal(journal, first));
    QVERIFY(SafeFileOps::appendToJournal(journal, second));
    QFile f(journal);
    QVERIFY(f.open(QIODevice::Append));
    f.write("{\"from\":\"/a/3\",\"t");
    f.close();

    const auto moves = SafeFileOps::readJournal(journal);
    QCOMPARE(moves.size(), 2);
    QCOMPARE(moves.first(), first);
    QCOMPARE(moves.last(), second);
}

void TestSafeFileOps::journal_readsVersion1()
{
    const QString journal = write(QStringLiteral("old.json"),
                                  "{\"moves\":[{\"from\":\"/a\",\"to\":\"/b\"}],\"status\":\"in_progress\"}");
    QCOMPARE(SafeFileOps::readJournal(journal).size(), 1);
}

QTEST_GUILESS_MAIN(TestSafeFileOps)
#include "test_safefileops.moc"
