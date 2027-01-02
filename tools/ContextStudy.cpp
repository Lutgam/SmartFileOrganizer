// SmartFile Organizer — what helps choosing the archive folder?
//
//   sfo_context_study <bge.gguf> <corpus_dir>...
//
// Each corpus_dir holds manifest.json and the eval_results.json of an earlier `sfo_eval --run`,
// so the language model is not needed again. For every variant below it prints how often the
// first choice and one of the first three choices is the labelled folder, and how accurate the
// most certain half of the files is. Nothing is tuned here; the weight of the examples is shown
// for several values.
//
// "examples" stands for files the user has already put away: each file is classified with the
// labels of all other files of the corpus (leave-one-out), never with its own.

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <random>

#include "ai/EmbeddingEngine.h"
#include "core/DocumentParser.h"
#include "core/DrawerCategoryLut.h"
#include "core/DrawerClassifier.h"

namespace {

struct Case {
    QString path, expected, folder, name, content;
    QStringList tags;
    QVector<float> own; // embedding used to find similar files
};

QJsonObject readJson(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(f.readAll()).object() : QJsonObject();
}

struct Result {
    QString best;
    bool first = false, three = false;
    float margin = 0;
};

Result judge(const QStringList &drawers, const QVector<float> &scores, const QString &expected)
{
    Result r;
    if (scores.isEmpty())
        return r;
    QVector<int> order(scores.size());
    for (int i = 0; i < order.size(); ++i)
        order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return scores[a] > scores[b]; });
    r.best = drawers[order[0]];
    r.first = r.best == expected;
    for (int i = 0; i < 3; ++i)
        r.three = r.three || drawers[order[i]] == expected;
    r.margin = scores[order[0]] - scores[order[1]];
    return r;
}

void report(const char *name, QVector<Result> results)
{
    const int n = results.size();
    const int first = std::count_if(results.begin(), results.end(), [](const Result &r) { return r.first; });
    const int three = std::count_if(results.begin(), results.end(), [](const Result &r) { return r.three; });
    std::stable_sort(results.begin(), results.end(), [](const Result &a, const Result &b) { return a.margin > b.margin; });
    const int half = (n + 1) / 2;
    const int sure = std::count_if(results.begin(), results.begin() + half, [](const Result &r) { return r.first; });
    printf("%-34s first %3d/%d %5.1f%%   in top 3 %3d %5.1f%%   surest half %2d/%d %5.1f%%\n", name, first, n,
           100.0 * first / n, three, 100.0 * three / n, sure, half, 100.0 * sure / half);
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    const QStringList args = app.arguments();
    if (args.size() < 3) {
        fprintf(stderr, "usage: sfo_context_study <bge.gguf> <corpus_dir>...\n");
        return 2;
    }
    EmbeddingEngine engine;
    const SfDrawerCategoryLut lut = SfDrawerCategoryLut::builtinDefault();
    DrawerClassifier classifier(lut, [&](const QString &t) { return engine.embedText(t); });
    if (!engine.loadModel(args[1].toStdString()) || !classifier.build()) {
        fprintf(stderr, "Embedding model load failed\n");
        return 3;
    }
    const QStringList drawers = classifier.drawers();

    for (const QString &corpus : args.mid(2)) {
        const QDir dir(corpus);
        QVector<Case> cases;
        for (const QJsonValue &v : readJson(dir.filePath("eval_results.json")).value("cases").toArray()) {
            const QJsonObject o = v.toObject();
            Case c;
            c.path = o.value("path").toString();
            c.expected = o.value("expected_drawer").toString();
            const QString parent = QFileInfo(c.path).path();
            c.folder = parent == "." ? QString() : parent;
            c.name = QFileInfo(c.path).completeBaseName().replace('_', ' ');
            for (const QJsonValue &t : o.value("tags").toArray())
                c.tags << t.toString();
            c.content = DocumentParser::extractTextForAi(dir.filePath(c.path)).left(1000);
            c.own = engine.embedText((c.tags + QStringList{c.name}).join(' '));
            cases << c;
        }
        printf("\n== %s (%lld files)\n", qPrintable(dir.dirName()), (long long)cases.size());
        if (cases.isEmpty())
            continue;

        const auto run = [&](const char *name, auto textOf, float exampleWeight = 0, bool sameFolderOnly = false) {
            QVector<Result> results;
            for (const Case &c : cases) {
                QVector<float> s = classifier.scores(textOf(c));
                if (s.isEmpty())
                    s.fill(0, drawers.size());
                if (exampleWeight > 0) {
                    for (int d = 0; d < drawers.size(); ++d) {
                        float nearest = 0; // similarity to the closest file already in this folder
                        for (const Case &other : cases) {
                            if (other.path != c.path && other.expected == drawers[d]
                                && (!sameFolderOnly || other.folder == c.folder))
                                nearest = std::max(nearest, EmbeddingEngine::similarity(c.own, other.own));
                        }
                        s[d] += exampleWeight * nearest;
                    }
                }
                results << judge(drawers, s, c.expected);
            }
            report(name, results);
            return results;
        };
        const auto tags = [](const Case &c) { return c.tags; };
        const bool folders = std::any_of(cases.begin(), cases.end(), [](const Case &c) { return !c.folder.isEmpty(); });

        // Baselines without the language model.
        int keyword = 0, keywordName = 0;
        for (const Case &c : cases) {
            keyword += lut.primaryDrawer({c.name + ' ' + c.content}) == c.expected;
            keywordName += lut.primaryDrawer({c.name}) == c.expected;
        }
        printf("%-34s first %3d/%lld %5.1f%%\n", "no LLM: keywords, name", keywordName, (long long)cases.size(), 100.0 * keywordName / cases.size());
        printf("%-34s first %3d/%lld %5.1f%%\n", "no LLM: keywords, name+content", keyword, (long long)cases.size(), 100.0 * keyword / cases.size());
        run("no LLM: meaning, name", [](const Case &c) { return QStringList{c.name}; });
        run("no LLM: meaning, name+content", [](const Case &c) { return QStringList{c.name + QLatin1Char(' ') + c.content}; });

        const auto base = run("LLM tags", tags);
        run("LLM tags + name", [](const Case &c) { return c.tags + QStringList{c.name}; });
        if (folders) {
            run("LLM tags + folder", [](const Case &c) { return c.tags + QStringList{c.folder}; });
            run("LLM tags + name + folder", [](const Case &c) { return c.tags + QStringList{c.name, c.folder}; });
        }
        run("LLM tags + examples x0.25", tags, 0.25f);
        run("LLM tags + examples x0.5", tags, 0.5f);
        const auto best = run("LLM tags + examples x1", tags, 1.0f);
        run("LLM tags + examples x2", tags, 2.0f);
        run("examples only (x1000)", tags, 1000.0f);
        if (folders)
            run("LLM tags + same-folder ex. x1", tags, 1.0f, true);

        // How many files must the user have put away first? Average over random choices of k
        // files; other versions of a file (same first 6 letters, same folder) never count.
        const int n = cases.size();
        QVector<QVector<float>> baseScores, similar(n, QVector<float>(n));
        for (const Case &c : cases)
            baseScores << classifier.scores(c.tags);
        for (int i = 0; i < n; ++i) {
            for (int j = 0; j < n; ++j) {
                const bool version = cases[i].folder == cases[j].folder && cases[i].name.left(6) == cases[j].name.left(6);
                similar[i][j] = i == j || version ? 0 : EmbeddingEngine::similarity(cases[i].own, cases[j].own);
            }
        }
        for (const float weight : {0.25f, 0.5f, 1.0f}) {
            printf("examples x%.2f, no other versions, k files known:", weight);
            std::mt19937 random(1);
            for (const int k : {0, 5, 10, 15, 20, n}) {
                if (k > n)
                    continue;
                int hits = 0, total = 0;
                for (int trial = 0; trial < (k == 0 || k == n ? 1 : 300); ++trial) {
                    QVector<int> known(n);
                    for (int i = 0; i < n; ++i)
                        known[i] = i;
                    std::shuffle(known.begin(), known.end(), random);
                    known.resize(k);
                    for (int i = 0; i < n; ++i) {
                        if (k < n && known.contains(i))
                            continue;
                        QVector<float> s = baseScores[i];
                        for (int d = 0; d < s.size(); ++d) {
                            float nearest = 0;
                            for (int j : std::as_const(known)) {
                                if (cases[j].expected == drawers[d])
                                    nearest = std::max(nearest, similar[i][j]);
                            }
                            s[d] += weight * nearest;
                        }
                        hits += judge(drawers, s, cases[i].expected).first;
                        ++total;
                    }
                }
                printf("  %d: %.1f%%", k, 100.0 * hits / std::max(1, total));
            }
            printf("\n");
        }

        int better = 0, worse = 0;
        for (int i = 0; i < cases.size(); ++i) {
            better += best[i].first && !base[i].first;
            worse += base[i].first && !best[i].first;
        }
        printf("examples x1 against tags alone: %d files better, %d worse\n", better, worse);
    }
    return 0;
}
