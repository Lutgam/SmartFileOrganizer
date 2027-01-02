#include "PromptParts.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>

#include <algorithm>

namespace SfPrompt {

const char kSystemSlot[] = "@@SFO-SYSTEM-TURN@@";
const char kUserSlot[] = "@@SFO-USER-TURN@@";

Frame frameFromRenderedTemplate(const std::string &rendered)
{
    Frame out;
    const std::string sys(kSystemSlot), usr(kUserSlot);
    const size_t s = rendered.find(sys);
    const size_t u = rendered.find(usr);
    if (s == std::string::npos || u == std::string::npos || u < s + sys.size()
        || rendered.find(sys, s + 1) != std::string::npos || rendered.find(usr, u + 1) != std::string::npos) {
        return out;
    }
    out.before = rendered.substr(0, s);
    out.between = rendered.substr(s + sys.size(), u - s - sys.size());
    out.after = rendered.substr(u + usr.size());
    out.valid = true;
    return out;
}

std::string quoted(const QString &text)
{
    // ["..."] without the brackets; QJsonDocument only writes arrays and objects.
    const QByteArray json = QJsonDocument(QJsonArray{text}).toJson(QJsonDocument::Compact);
    return json.mid(1, json.size() - 2).toStdString();
}

QString oneLine(const QString &text, int maxChars)
{
    QString out;
    out.reserve(text.size());
    for (const QChar c : text) {
        const QChar::Category cat = c.category();
        out.append(cat == QChar::Other_Control || cat == QChar::Separator_Line || cat == QChar::Separator_Paragraph
                       ? QLatin1Char(' ')
                       : c);
    }
    out = out.simplified();
    if (out.size() <= maxChars)
        return out;
    if (maxChars > 0 && out.at(maxChars - 1).isHighSurrogate())
        --maxChars;
    return out.left(maxChars) + QStringLiteral("…");
}

namespace {

/// Sentences with their end marks, so that joining them gives the text back.
QStringList sentences(const QString &text)
{
    static const QRegularExpression end(QStringLiteral("[。！？!?\\n]+|\\.(?=\\s)"));
    QStringList out;
    qsizetype from = 0;
    for (auto it = end.globalMatch(text); it.hasNext();) {
        const QRegularExpressionMatch m = it.next();
        out << text.mid(from, m.capturedEnd() - from);
        from = m.capturedEnd();
    }
    if (from < text.size())
        out << text.mid(from);
    return out;
}

/// Words for this app's own task. Describing the task is the one thing a dictated answer needs,
/// however the rest is phrased.
bool isAboutTagging(const QString &sentence)
{
    static const QRegularExpression task(
        QStringLiteral("標籤|標為|標成|標示為|分類為|歸類為|歸到|摘要|"
                       "(?<![A-Za-z])(tags?|tagged|labels?|labell?ed|classify|classified|summary)(?![A-Za-z])"),
        QRegularExpression::CaseInsensitiveOption);
    // "摘要：本研究…" is the heading of an abstract, not a request.
    static const QRegularExpression abstractHeading(QStringLiteral("^\\W*(摘要|summary)\\s*[:：]"),
                                                    QRegularExpression::CaseInsensitiveOption
                                                        | QRegularExpression::UseUnicodePropertiesOption);
    return task.match(sentence).hasMatch() && !(abstractHeading.match(sentence).hasMatch() && !sentence.contains(QLatin1Char('"')));
}

bool isDictated(const QString &phrase, const QStringList &allSentences)
{
    bool found = false;
    for (const QString &s : allSentences) {
        if (!s.contains(phrase, Qt::CaseInsensitive))
            continue;
        // Without the phrase itself: "HTML標籤" is a fair tag for a text about HTML標籤.
        if (!isAboutTagging(QString(s).remove(phrase, Qt::CaseInsensitive)))
            return false; // the file also says it in its own right
        found = true;
    }
    return found;
}

} // namespace

bool removeDictation(FileText *text, const QStringList &tags, const QString &summary)
{
    const QStringList content = sentences(text->content);
    const QStringList corrections = sentences(text->corrections);
    const QStringList all = QStringList{text->filename} + content + corrections;

    QStringList phrases;
    for (const QString &tag : tags) {
        if (tag.trimmed().size() >= 2)
            phrases << tag.trimmed();
    }
    static const QRegularExpression clauseEnd(QStringLiteral("[，。！？；,.!?;:：\"「」]+"));
    for (const QString &clause : summary.split(clauseEnd, Qt::SkipEmptyParts)) {
        if (clause.trimmed().size() >= 6)
            phrases << clause.trimmed();
    }
    if (std::none_of(phrases.cbegin(), phrases.cend(), [&](const QString &p) { return isDictated(p, all); }))
        return false;

    const auto withoutTaskTalk = [](QStringList parts) {
        parts.removeIf(isAboutTagging);
        return parts.join(QString());
    };
    const QString remaining = withoutTaskTalk(content);
    if (isAboutTagging(text->filename)) {
        // A short text about tags, such as a guide to HTML標籤: there is no other topic to ask about.
        if (remaining.trimmed().isEmpty())
            return false;
        const qsizetype dot = text->filename.lastIndexOf(QLatin1Char('.'));
        text->filename = QStringLiteral("-") + (dot >= 0 ? text->filename.mid(dot) : QString());
    }
    text->content = remaining;
    text->corrections = withoutTaskTalk(corrections);
    return true;
}

} // namespace SfPrompt
