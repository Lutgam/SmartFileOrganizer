#include "DrawerClassifier.h"

#include <QCryptographicHash>
#include <QDataStream>
#include <QHash>
#include <QIODevice>
#include <QRegularExpression>
#include <algorithm>
#include <cmath>
#include <numeric>

namespace {

const QString kMiscDrawer = QStringLiteral("📦 雜項");

// All sentence vectors of a model share a large common component. Removing most of it
// spreads the scores and was worth 1-5 points of accuracy on the synthetic corpus.
constexpr float kCenterWeight = 0.8f;

// Below this, tags were unrelated to every drawer (correct answers start around 0.19).
constexpr float kMinScore = 0.18f;

QString drawerDescription(const QString &drawer)
{
    static const QHash<QString, QString> kDescriptions = {
        {QStringLiteral("🎓 大學學業與通識"), QStringLiteral("大學課程的作業、期中期末考、考古題、課堂筆記、講義、課程報告、畢業專題與通識課")},
        {QStringLiteral("🔬 STEM與醫學專業"), QStringLiteral("數學、物理、化學、生物、工程、統計學與醫學、護理、藥理的專業知識")},
        {QStringLiteral("⚖️ 法商與人文社會"), QStringLiteral("法律、經濟學、企業管理理論、歷史、哲學、文學、心理學、社會學、政治與藝術史")},
        {QStringLiteral("🤖 AI與資料科學"), QStringLiteral("人工智慧、機器學習、深度學習、神經網路、語言模型、模型訓練與資料科學")},
        {QStringLiteral("⚙️ 系統與底層開發"), QStringLiteral("作業系統、編譯器、驅動程式、C 與 C++ 底層程式、Linux、伺服器維運與容器")},
        {QStringLiteral("🌐 網頁與後端開發"), QStringLiteral("網站前端與後端程式、HTML、CSS、JavaScript、API 伺服器與網頁框架")},
        {QStringLiteral("📱 行動與跨平台開發"), QStringLiteral("手機 App 開發、Android、iOS、Kotlin、Swift、Flutter 與 React Native")},
        {QStringLiteral("✈️ 語文檢定與留學"), QStringLiteral("英文與日文等語言學習、單字文法、多益托福雅思檢定、留學申請與簽證")},
        {QStringLiteral("🏖️ 旅遊與生活票證"), QStringLiteral("旅遊行程、機票車票、飯店訂房、門票、租屋合約與日常生活票券")},
        {QStringLiteral("💼 商務與職場管理"), QStringLiteral("工作會議記錄、專案管理、報價單、商業合約、履歷求職與公司行政")},
        {QStringLiteral("🎨 設計與影音剪輯"), QStringLiteral("平面設計、UI 介面設計、字體素材、影片剪輯、攝影修圖、劇本與音樂")},
        {QStringLiteral("📝 一般文件與排版"), QStringLiteral("一般書信、公告、文件範本、個人隨筆、說明文件與排版格式")},
        {QStringLiteral("🗄️ 數據工程與資料庫"), QStringLiteral("資料庫設計、SQL 查詢、資料表結構、資料管線、ETL 與資料倉儲")},
        {QStringLiteral("📊 財務與試算表"), QStringLiteral("記帳、預算、報稅、發票、財務報表、投資與試算表")},
        {QStringLiteral("🌱 農業環境與食品"), QStringLiteral("農業種植、園藝、環境保護、生態、氣候、食品、食譜與營養")},
        {QStringLiteral("📚 教育師培與教學"), QStringLiteral("教案、教學設計、班級經營、教師資格考、師資培育與學校輔導")},
        {QStringLiteral("🛡️ 軍事與國防政策"), QStringLiteral("軍事、國防政策、武器裝備、戰略、兵役與全民國防教育")},
        {QStringLiteral("🎮 遊戲與互動開發"), QStringLiteral("電玩遊戲開發、遊戲引擎、關卡設計、角色數值與遊戲企劃")},
        {QStringLiteral("📥 暫存與系統備份"), QStringLiteral("暫存檔、備份檔、系統記錄檔、未命名與測試用的檔案")},
    };
    const QString text = kDescriptions.value(drawer);
    return text.isEmpty() ? drawer.section(QLatin1Char(' '), 1).trimmed() : text; // user-defined: its name
}

void addTo(QVector<float> &sum, const QVector<float> &v, float weight = 1.0f)
{
    if (sum.isEmpty())
        sum.fill(0.0f, v.size());
    for (qsizetype i = 0; i < std::min(sum.size(), v.size()); ++i)
        sum[i] += weight * v[i];
}

QVector<float> normalized(QVector<float> v)
{
    double squares = 0.0;
    for (float x : v)
        squares += double(x) * x;
    const float length = static_cast<float>(std::sqrt(std::max(squares, 1e-12)));
    for (float &x : v)
        x /= length;
    return v;
}

} // namespace

DrawerClassifier::DrawerClassifier(const SfDrawerCategoryLut &lut, Embed embed) : m_embed(std::move(embed))
{
    // "c", "os", "pr" and similar only work as file suffixes; as words they mean nothing.
    static const QRegularExpression tooShort(QStringLiteral("^[.a-z0-9]{1,3}$"),
                                             QRegularExpression::CaseInsensitiveOption);
    for (auto it = lut.keywordMap().constBegin(); it != lut.keywordMap().constEnd(); ++it) {
        if (it.key().isEmpty() || it.key() == kMiscDrawer)
            continue;
        QStringList words = it.value();
        words.removeIf([](const QString &w) { return w.trimmed().isEmpty() || tooShort.match(w.trimmed()).hasMatch(); });
        m_drawers << it.key();
        m_keywords << words;
    }
}

bool DrawerClassifier::build(const std::function<bool()> &cancelled)
{
    m_prototypes.clear();
    m_center.clear();
    m_tagSimilarities.clear();

    QVector<QVector<QVector<float>>> keywordVectors;
    QVector<QVector<float>> descriptionVectors;
    QVector<float> total;
    for (qsizetype d = 0; d < m_drawers.size(); ++d) {
        QVector<QVector<float>> vectors;
        for (const QString &word : std::as_const(m_keywords[d])) {
            if (cancelled && cancelled())
                return false;
            const QVector<float> v = m_embed(word);
            if (v.isEmpty())
                return false;
            addTo(total, v);
            vectors << v;
        }
        const QVector<float> description = m_embed(drawerDescription(m_drawers[d]));
        if (description.isEmpty())
            return false;
        keywordVectors << vectors;
        descriptionVectors << description;
    }
    if (total.isEmpty())
        return false;

    m_center = normalized(total);
    for (qsizetype d = 0; d < m_drawers.size(); ++d) {
        QVector<float> prototype = centered(descriptionVectors[d]);
        QVector<float> words;
        for (const QVector<float> &v : std::as_const(keywordVectors[d]))
            addTo(words, centered(v));
        if (!words.isEmpty())
            addTo(prototype, normalized(words));
        m_prototypes << normalized(prototype);
    }
    return true;
}

QVector<float> DrawerClassifier::centered(const QVector<float> &v) const
{
    QVector<float> out = v;
    addTo(out, m_center, -kCenterWeight);
    return normalized(out);
}

QVector<float> DrawerClassifier::scores(const QStringList &tags) const
{
    const QString text = tags.join(QLatin1Char(' ')).trimmed();
    if (text.isEmpty() || m_prototypes.isEmpty())
        return {};
    QVector<float> out = similarities(text);
    if (out.isEmpty())
        return {};

    QVector<float> sum, highest;
    int count = 0;
    for (const QString &tag : tags) {
        if (tag.trimmed().isEmpty())
            continue;
        auto known = m_tagSimilarities.constFind(tag);
        if (known == m_tagSimilarities.constEnd())
            known = m_tagSimilarities.insert(tag, similarities(tag.trimmed()));
        const QVector<float> &s = known.value();
        if (s.isEmpty())
            return {};
        if (highest.isEmpty())
            highest = s;
        for (qsizetype d = 0; d < s.size(); ++d)
            highest[d] = std::max(highest[d], s[d]);
        addTo(sum, s);
        ++count;
    }
    for (qsizetype d = 0; d < out.size(); ++d)
        out[d] = (out[d] + sum[d] / float(count) + highest[d]) / 3.0f;
    return out;
}

QVector<float> DrawerClassifier::similarities(const QString &text) const
{
    const QVector<float> raw = m_embed(text);
    if (raw.size() != m_center.size())
        return {};
    const QVector<float> v = centered(raw);
    QVector<float> out;
    for (const QVector<float> &p : m_prototypes) {
        float dot = 0.0f;
        for (qsizetype i = 0; i < v.size(); ++i)
            dot += v[i] * p[i];
        out << dot;
    }
    return out;
}

QString DrawerClassifier::bestDrawer(const QVector<float> &scores) const
{
    const auto best = std::max_element(scores.begin(), scores.end());
    if (best == scores.end() || *best < kMinScore || scores.size() != m_drawers.size())
        return kMiscDrawer;
    return m_drawers[best - scores.begin()];
}

QStringList DrawerClassifier::closestDrawers(const QVector<float> &scores, int count) const
{
    if (scores.size() != m_drawers.size())
        return {};
    QVector<qsizetype> order(scores.size());
    std::iota(order.begin(), order.end(), qsizetype(0));
    std::stable_sort(order.begin(), order.end(), [&](qsizetype a, qsizetype b) { return scores[a] > scores[b]; });
    QStringList out;
    for (qsizetype i = 0; i < std::min<qsizetype>(count, order.size()); ++i)
        out << m_drawers[order[i]];
    return out;
}

QByteArray DrawerClassifier::fingerprint(const QString &modelId) const
{
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(QByteArrayLiteral("drawer-prototypes-1"));
    hash.addData(modelId.toUtf8());
    for (qsizetype d = 0; d < m_drawers.size(); ++d)
        hash.addData((m_drawers[d] + drawerDescription(m_drawers[d]) + m_keywords[d].join(QLatin1Char('\n'))).toUtf8());
    return hash.result();
}

QByteArray DrawerClassifier::save(const QString &modelId) const
{
    QByteArray data;
    QDataStream out(&data, QIODevice::WriteOnly);
    out.setVersion(QDataStream::Qt_6_0);
    out << fingerprint(modelId) << m_center << m_prototypes;
    return data;
}

bool DrawerClassifier::restore(const QByteArray &data, const QString &modelId)
{
    QDataStream in(data);
    in.setVersion(QDataStream::Qt_6_0);
    QByteArray savedFingerprint;
    in >> savedFingerprint;
    if (savedFingerprint != fingerprint(modelId))
        return false;
    QVector<float> center;
    QVector<QVector<float>> prototypes;
    in >> center >> prototypes;
    if (in.status() != QDataStream::Ok || prototypes.size() != m_drawers.size())
        return false;
    m_center = center;
    m_prototypes = prototypes;
    m_tagSimilarities.clear();
    return true;
}
