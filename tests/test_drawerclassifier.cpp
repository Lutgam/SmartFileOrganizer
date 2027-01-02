#include <QtTest/QtTest>
#include <cmath>

#include "core/DrawerClassifier.h"

/// The real model is not available here. Texts that share characters get similar vectors,
/// which is enough to check the classifier's own logic.
static QVector<float> fakeEmbed(const QString &text)
{
    QVector<float> v(256, 0.0f);
    for (QChar c : text.toLower()) {
        if (c.isLetterOrNumber())
            v[c.unicode() % 251] += 1.0f;
    }
    v[255] = 1.0f; // component shared by every text, like a real model
    float squares = 0.0f;
    for (float x : v)
        squares += x * x;
    for (float &x : v)
        x /= std::sqrt(squares);
    return v;
}

class TestDrawerClassifier : public QObject
{
    Q_OBJECT

private slots:
    void picksDrawerByMeaningOfAllTags();
    void everyTagCountsOnItsOwn();
    void closestDrawersAreOrdered();
    void nothingToClassifyIsMisc();
    void savedPrototypesGiveSameScores();
    void restoreRejectsOtherModelOrDamage();
    void failedOrCancelledBuildIsReported();
};

void TestDrawerClassifier::picksDrawerByMeaningOfAllTags()
{
    DrawerClassifier c(SfDrawerCategoryLut::builtinDefault(), fakeEmbed);
    QVERIFY(c.build());
    QCOMPARE(c.scores({QStringLiteral("機票")}).size(), c.drawers().size());
    QVERIFY(!c.drawers().contains(QStringLiteral("📦 雜項")));
    QCOMPARE(c.bestDrawer(c.scores({QStringLiteral("線性代數"), QStringLiteral("微積分"), QStringLiteral("機率")})),
             QStringLiteral("🔬 STEM與醫學專業"));
    QCOMPARE(c.bestDrawer(c.scores({QStringLiteral("機票"), QStringLiteral("飯店訂房"), QStringLiteral("行程")})),
             QStringLiteral("🏖️ 旅遊與生活票證"));
}

void TestDrawerClassifier::everyTagCountsOnItsOwn()
{
    DrawerClassifier c(SfDrawerCategoryLut::builtinDefault(), fakeEmbed);
    QVERIFY(c.build());
    const QString a = QStringLiteral("機票"), b = QStringLiteral("行程");
    const QVector<float> text = c.scores({a + QLatin1Char(' ') + b}), sa = c.scores({a}), sb = c.scores({b});
    const QVector<float> both = c.scores({a, QStringLiteral(" "), b}); // blank tags do not count
    QCOMPARE(both.size(), text.size());
    for (qsizetype d = 0; d < both.size(); ++d)
        QVERIFY(std::abs(both[d] - (text[d] + (sa[d] + sb[d]) / 2 + std::max(sa[d], sb[d])) / 3) < 1e-5f);
    QCOMPARE(c.scores({a, b}), c.scores({a, b})); // the second time from memory
}

void TestDrawerClassifier::closestDrawersAreOrdered()
{
    DrawerClassifier c(SfDrawerCategoryLut::builtinDefault(), fakeEmbed);
    QVERIFY(c.build());
    const QVector<float> scores = c.scores({QStringLiteral("機票"), QStringLiteral("飯店訂房")});
    const QStringList closest = c.closestDrawers(scores, 3);
    QCOMPARE(closest.size(), 3);
    QCOMPARE(closest.first(), c.bestDrawer(scores));
    for (int i = 1; i < 3; ++i)
        QVERIFY(scores[c.drawers().indexOf(closest[i - 1])] >= scores[c.drawers().indexOf(closest[i])]);
    QCOMPARE(c.closestDrawers(scores, 99).size(), c.drawers().size());
    QVERIFY(c.closestDrawers({}, 3).isEmpty());
}

void TestDrawerClassifier::nothingToClassifyIsMisc()
{
    DrawerClassifier c(SfDrawerCategoryLut::builtinDefault(), fakeEmbed);
    QVERIFY(c.scores({QStringLiteral("機票")}).isEmpty()); // not built yet
    QVERIFY(c.build());
    QVERIFY(c.scores({}).isEmpty());
    QCOMPARE(c.bestDrawer({}), QStringLiteral("📦 雜項"));
}

void TestDrawerClassifier::savedPrototypesGiveSameScores()
{
    DrawerClassifier built(SfDrawerCategoryLut::builtinDefault(), fakeEmbed);
    QVERIFY(built.build());
    DrawerClassifier restored(SfDrawerCategoryLut::builtinDefault(), fakeEmbed);
    QVERIFY(restored.restore(built.save(QStringLiteral("m1")), QStringLiteral("m1")));
    const QStringList tags{QStringLiteral("資料庫"), QStringLiteral("查詢")};
    QCOMPARE(restored.scores(tags), built.scores(tags));
}

void TestDrawerClassifier::restoreRejectsOtherModelOrDamage()
{
    DrawerClassifier built(SfDrawerCategoryLut::builtinDefault(), fakeEmbed);
    QVERIFY(built.build());
    const QByteArray data = built.save(QStringLiteral("m1"));
    DrawerClassifier c(SfDrawerCategoryLut::builtinDefault(), fakeEmbed);
    QVERIFY(!c.restore(data, QStringLiteral("m2")));
    QVERIFY(!c.restore(data.left(data.size() / 2), QStringLiteral("m1")));
    QVERIFY(!c.restore({}, QStringLiteral("m1")));
}

void TestDrawerClassifier::failedOrCancelledBuildIsReported()
{
    DrawerClassifier failing(SfDrawerCategoryLut::builtinDefault(), [](const QString &) { return QVector<float>(); });
    QVERIFY(!failing.build());
    DrawerClassifier cancelled(SfDrawerCategoryLut::builtinDefault(), fakeEmbed);
    QVERIFY(!cancelled.build([] { return true; }));
}

QTEST_GUILESS_MAIN(TestDrawerClassifier)
#include "test_drawerclassifier.moc"
