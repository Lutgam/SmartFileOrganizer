#include "MainWindow.h"
#include "../ai/PromptParts.h"
#include "../core/DocumentParser.h"
#include "../core/DrawerCategoryLut.h"

#include <QAbstractItemView>
#include <QAbstractProxyModel>
#include <QAbstractAnimation>
#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QDesktopServices>
#include <QDropEvent>
#include <QEvent>
#include <QDir>
#include <QDirIterator>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFileIconProvider>
#include <QFrame>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QMenu>
#include <QMessageBox>
#include <QMetaObject>
#include <QMimeDatabase>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPixmap>
#include <QRegularExpression>
#include <QMessageLogContext>
#include <QResizeEvent>
#include <QScrollArea>
#include <QHeaderView>
#include <QScrollBar>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QSet>
#include <QSettings>
#include <QSpinBox>
#include <QVector>
#include <QTime>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <QWidget>
#include <QTextCursor>
#include <QTextOption>
#include <QMutexLocker>
#include <QMetaObject>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QHeaderView>
#include <QSizePolicy>
#include <QSpacerItem>
#include <QSplitter>
#include <QStackedWidget>
#include <QStyledItemDelegate>
#include <QPainter>
#include <QPaintEvent>
#include <QFont>
#include <QFontMetrics>
#include <QStyleOptionViewItem>
#include <QStyle>
#include <QThreadPool>
#include <QThread>
#include <QScopeGuard>

#include <algorithm>
#include <exception>
#include <functional>
#include <map>
#include <utility>

#include "GraphWidget.h"
#include "LanguageManager.h"
#include "RedundancyReportDialog.h"
#include "SettingsDialog.h"
#include "ModelDownloadDialog.h"
#include "RulesDialog.h"
#include "core/DrawerClassifier.h"
#include "core/PathUtils.h"
#include "core/SafeFileOps.h"

#include <QtGlobal>

#ifdef Q_OS_WIN
#  include <windows.h>
#elif defined(Q_OS_DARWIN)
#  include <sys/sysctl.h>
#  include <IOKit/ps/IOPowerSources.h>
#endif

/// True when the machine is currently draining its battery (no AC power).
static bool sfRunningOnBattery()
{
#if defined(Q_OS_DARWIN)
    const CFTypeRef info = IOPSCopyPowerSourcesInfo();
    if (!info)
        return false;
    const CFStringRef type = IOPSGetProvidingPowerSourceType(info);
    const bool onBattery =
        type && CFStringCompare(type, CFSTR("Battery Power"), 0) == kCFCompareEqualTo;
    CFRelease(info);
    return onBattery;
#elif defined(Q_OS_WIN)
    SYSTEM_POWER_STATUS sps;
    if (GetSystemPowerStatus(&sps))
        return sps.ACLineStatus == 0;
    return false;
#elif defined(Q_OS_LINUX)
    const QDir supplies(QStringLiteral("/sys/class/power_supply"));
    for (const QString &name : supplies.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        QFile status(supplies.filePath(name + QStringLiteral("/status")));
        QFile scope(supplies.filePath(name + QStringLiteral("/scope")));
        const bool peripheral = scope.open(QIODevice::ReadOnly) && scope.readAll().trimmed() == "Device";
        if (!peripheral && status.open(QIODevice::ReadOnly) && status.readAll().trimmed() == "Discharging")
            return true;
    }
    return false;
#else
    return false;
#endif
}

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>

#include <QCryptographicHash>
#include <QEventLoop>
#include <QProgressDialog>
#include <QSaveFile>
#include <QSettings>
#include <QThreadPool>

static QString extractFirstBalancedJsonObject(const QString &rawIn);
static QString extractFirstBalancedJsonArray(const QString &rawIn);
static QVector<int> parseSemanticRetrieverIdList(const QString &raw);

static QString sfBuildSemanticRetrieverPromptWorker(const QString &userQuery, const QString &idContextLines);
static bool sfSemanticWorkspaceHasAnalyzableFile(const QString &rootPathRaw,
                                               int maxProbeFiles,
                                               const QSet<QString> &intentSuffixes);
static QString sfBuildWorkspaceSemanticIdLines(const QString &root,
                                               const QHash<QString, QString> &summaryByPath,
                                               TagManager *tagMgr,
                                               QMutex *tagMutex,
                                               int maxFiles,
                                               QMap<int, QString> *outIdToPath,
                                               QSet<QString> *outValidPaths,
                                               const QSet<QString> &boostedSuffixes = {});
static SemanticSearchWorkerResult sfRunSemanticSearchWorker(const QString &rootPathRaw,
                                                            int maxFiles,
                                                            const QHash<QString, QString> &summaryByPath,
                                                            TagManager *tagMgr,
                                                            QMutex *tagMutex,
                                                            LlamaEngine *llama,
                                                            const QString &userQuery,
                                                            quint64 workspaceEpochAtSubmit);


enum HeroSearchScopeComboData : int {
    HeroSearchScope_LocalFolder = 0,
    HeroSearchScope_GlobalSemantic = 1,
};

/// Small arc spinner next to status text (matches file-list / folder-tree arc style).
class BusyChip final : public QWidget {
public:
    explicit BusyChip(QWidget *parent = nullptr) : QWidget(parent)
    {
        setAttribute(Qt::WA_TranslucentBackground);
        setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    }

    void setPhase(int phase)
    {
        m_phase = phase & 3;
        update();
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        const QRectF rf = QRectF(rect()).adjusted(2.0, 2.0, -2.0, -2.0);
        QColor accent = palette().link().color();
        if (!isEnabled())
            accent.setAlpha(120);
        QPen pen(accent, 2.2);
        pen.setCapStyle(Qt::RoundCap);
        p.setPen(pen);
        const int span = 90 * 16;
        const int start = -m_phase * 90 * 16;
        p.drawArc(rf, start - span, span);
    }

private:
    int m_phase = 0;
};

class AiTagDropTreeWidget final : public QTreeWidget {
    MainWindow *m_mainWindow = nullptr;

public:
    explicit AiTagDropTreeWidget(MainWindow *mw, QWidget *parent = nullptr) : QTreeWidget(parent), m_mainWindow(mw)
    {
        setColumnCount(1);
        setHeaderHidden(true);
        setRootIsDecorated(true);
        setUniformRowHeights(true);
        setDragEnabled(true);
        setAcceptDrops(true);
        setDropIndicatorShown(true);
        setDragDropMode(QAbstractItemView::InternalMove);
        setDefaultDropAction(Qt::MoveAction);
        setSelectionMode(QAbstractItemView::SingleSelection);
        setContextMenuPolicy(Qt::CustomContextMenu);
    }

protected:
    void dropEvent(QDropEvent *event) override
    {
        QTreeWidget::dropEvent(event);
        if (m_mainWindow)
            QTimer::singleShot(0, m_mainWindow, &MainWindow::syncAiTagHierarchyFromTree);
    }
};

namespace {

const QSet<QString> &dailyTextSuffixes()
{
    static const QSet<QString> k = {QStringLiteral("txt"), QStringLiteral("md"), QStringLiteral("csv")};
    return k;
}

/// Developer / heavy text types — allowed for manual analysis only (not background auto-scan).
const QSet<QString> &devTextSuffixes()
{
    static const QSet<QString> k = {QStringLiteral("sql"),  QStringLiteral("db"),   QStringLiteral("json"),
                                    QStringLiteral("xml"),  QStringLiteral("py"),   QStringLiteral("cpp"),
                                    QStringLiteral("js"),   QStringLiteral("html"), QStringLiteral("htm"),
                                    QStringLiteral("h"),    QStringLiteral("c"),    QStringLiteral("hpp"),
                                    QStringLiteral("log"),  QStringLiteral("yaml"), QStringLiteral("yml"),
                                    QStringLiteral("ts"),   QStringLiteral("ini")};
    return k;
}

/// Union of daily + dev — used for preview and any path that should treat file as plain text.
const QSet<QString> &plainTextFileSuffixes()
{
    static const QSet<QString> k = [] {
        QSet<QString> u = dailyTextSuffixes();
        u.unite(devTextSuffixes());
        return u;
    }();
    return k;
}

static bool sfSummaryAcceptableForStorage(const QString &s)
{
    const QString t = s.trimmed();
    if (t.isEmpty()) return false;
    if (t.startsWith(QStringLiteral("Error:"), Qt::CaseInsensitive)) return false;
    if (t.startsWith(QLatin1Char('{')) || t.startsWith(QLatin1Char('[')))
        return false;
    if (t.contains(QStringLiteral("\"tags\""), Qt::CaseInsensitive))
        return false;
    return true;
}

static QString sfCoerceStorageSummary(QString summary)
{
    summary = summary.trimmed();
    if (summary.isEmpty() || summary == QStringLiteral("..."))
        return LanguageManager::instance().getText(QStringLiteral("analysis_parsed_no_summary"));

    if (summary.startsWith(QLatin1Char('{')) || summary.contains(QStringLiteral("\"summary\""))) {
        QJsonParseError err{};
        const QJsonDocument doc = QJsonDocument::fromJson(summary.toUtf8(), &err);
        if (err.error == QJsonParseError::NoError && doc.isObject()) {
            const QString inner = doc.object().value(QStringLiteral("summary")).toString().trimmed();
            if (!inner.isEmpty())
                summary = inner;
        }
    }

    if (summary.size() > 500)
        summary = summary.left(500).trimmed();
    if (summary.isEmpty() || summary == QStringLiteral("..."))
        return LanguageManager::instance().getText(QStringLiteral("analysis_parsed_no_summary"));
    return summary;
}

static QString sfAiTagDedupKey(QString tag)
{
    tag = tag.trimmed().toLower();
    static const QRegularExpression noiseSuffix(
        QStringLiteral("(檔案|文件|內容|設定檔|設定|變數|配置|資料)+$"));
    tag.remove(noiseSuffix);
    tag.remove(QRegularExpression(QStringLiteral("\\.(txt|json|xml|yaml|yml|ini|cfg|conf)$"),
                                 QRegularExpression::CaseInsensitiveOption));
    return tag.trimmed();
}

static bool sfIsTagOnRejectedList(const QString &tag, const QStringList &rejectedTags)
{
    if (rejectedTags.isEmpty()) return false;
    const QString norm = TagManager::stripAiPrefix(tag).trimmed();
    if (norm.isEmpty()) return false;
    const QString key = sfAiTagDedupKey(norm);
    for (const QString &rejected : rejectedTags) {
        const QString rejNorm = TagManager::stripAiPrefix(rejected).trimmed();
        if (rejNorm.isEmpty()) continue;
        if (norm.compare(rejNorm, Qt::CaseInsensitive) == 0) return true;
        const QString rejKey = sfAiTagDedupKey(rejNorm);
        if (!key.isEmpty() && !rejKey.isEmpty()
            && (key == rejKey || key.contains(rejKey) || rejKey.contains(key))) {
            return true;
        }
    }
    return false;
}

static std::vector<QString> sfFilterAiAnalysisTags(const QStringList &tagsIn,
                                                     const QStringList &rejectedTags = {},
                                                     int maxTags = 3,
                                                     int maxLen = 15)
{
    std::vector<QString> out;
    QSet<QString> seenKeys;
    for (const QString &raw0 : tagsIn) {
        if (out.size() >= static_cast<size_t>(maxTags))
            break;

        QString t = TagManager::stripAiPrefix(raw0.trimmed());
        t.replace(QRegularExpression(QStringLiteral("^[-•\\s]+")), QString());
        t.replace(QRegularExpression(QStringLiteral("^[\"'`]+|[\"'`]+$")), QString());
        t.replace(QRegularExpression(QStringLiteral("\\s+")), QStringLiteral(" "));
        t = t.trimmed();
        if (t.isEmpty() || t.compare(QStringLiteral("ai"), Qt::CaseInsensitive) == 0)
            continue;
        if (sfActiveDrawerCategoryLut().isDrawerName(t))
            continue; // would be stored as the user's own assignment
        if (sfIsTagOnRejectedList(t, rejectedTags))
            continue;
        if (t.size() > maxLen)
            continue;

        const QString key = sfAiTagDedupKey(t);
        if (key.isEmpty() || seenKeys.contains(key))
            continue;

        bool overlaps = false;
        for (const QString &existing : out) {
            const QString existingKey = sfAiTagDedupKey(existing);
            if (existingKey.isEmpty())
                continue;
            if (key == existingKey || key.contains(existingKey) || existingKey.contains(key)) {
                overlaps = true;
                break;
            }
        }
        if (overlaps)
            continue;

        seenKeys.insert(key);
        out.push_back(t);
    }
    if (out.empty())
        out.push_back(LanguageManager::instance().getText(QStringLiteral("analysis_manual_classify_tag")));
    return out;
}

static void sfApplyAiParseFallback(QString &summary, std::vector<QString> &tags)
{
    auto &lm = LanguageManager::instance();
    summary = lm.getText(QStringLiteral("analysis_nonstandard_format_summary"));
    tags = {lm.getText(QStringLiteral("analysis_manual_classify_tag"))};
}

/// When JSON parsing fails, recover a one-line summary from prose ("摘要：…" / `summary:`).
static QString sfExtractSummaryRegexFallback(const QString &raw)
{
    if (raw.trimmed().isEmpty()) return QString();
    static const QRegularExpression reZh(QStringLiteral(R"(摘要\s*[:：]\s*([^\r\n\"]+))"));
    {
        const QRegularExpressionMatch m = reZh.match(raw);
        if (m.hasMatch()) {
            const QString cap = m.captured(1).trimmed();
            if (sfSummaryAcceptableForStorage(cap)) return cap;
        }
    }
    static const QRegularExpression reEn(QStringLiteral(R"((?:^|[\r\n])\s*summary\s*[:：]\s*([^\r\n\"]+))"),
                                          QRegularExpression::CaseInsensitiveOption);
    {
        const QRegularExpressionMatch m = reEn.match(raw);
        if (m.hasMatch()) {
            const QString cap = m.captured(1).trimmed();
            if (sfSummaryAcceptableForStorage(cap)) return cap;
        }
    }
    return QString();
}

/// PDF + Office Open XML / macro / template + OpenDocument + EPUB (ZIP-backed text extraction).
const QSet<QString> &zipOrPdfTextExtractSuffixes()
{
    static const QSet<QString> k = {QStringLiteral("pdf"),
                                    QStringLiteral("docx"),
                                    QStringLiteral("docm"),
                                    QStringLiteral("dotx"),
                                    QStringLiteral("dotm"),
                                    QStringLiteral("xlsx"),
                                    QStringLiteral("xlsm"),
                                    QStringLiteral("xltx"),
                                    QStringLiteral("xltm"),
                                    QStringLiteral("pptx"),
                                    QStringLiteral("pptm"),
                                    QStringLiteral("potx"),
                                    QStringLiteral("potm"),
                                    QStringLiteral("odt"),
                                    QStringLiteral("ods"),
                                    QStringLiteral("odp"),
                                    QStringLiteral("epub")};
    return k;
}

/// Background queue: daily plain text + PDF / Office extractable only (strictly excludes devTextSuffixes).
static bool sfSuffixEligibleForBackgroundAutoAnalysis(const QFileInfo &fi)
{
    const QString sfx = fi.suffix().toLower();
    if (sfx.isEmpty()) return false;
    if (devTextSuffixes().contains(sfx)) return false;
    if (dailyTextSuffixes().contains(sfx)) return true;
    return zipOrPdfTextExtractSuffixes().contains(sfx);
}

/// Manual / semantic keyword fallback: daily + dev + PDF/Office (filename-only hits must pass this).
static bool sfSuffixEligibleForManualOrSemanticTextAnalysis(const QFileInfo &fi)
{
    const QString sfx = fi.suffix().toLower();
    if (sfx.isEmpty()) return false;
    if (dailyTextSuffixes().contains(sfx) || devTextSuffixes().contains(sfx)) return true;
    return zipOrPdfTextExtractSuffixes().contains(sfx);
}

/// True when path extension is in plain-text union ∪ PDF/Office extractable (for summary badge + cache purge).
static bool sfPathHasAnalyzableTextOrDocSuffix(const QString &absPath)
{
    const QString sfx = QFileInfo(absPath).suffix().toLower();
    if (sfx.isEmpty()) return false;
    return plainTextFileSuffixes().contains(sfx) || zipOrPdfTextExtractSuffixes().contains(sfx);
}

static QString sfPanelTitleLabelStyleSheet()
{
    return QStringLiteral(
        "QLabel { border: 1px solid rgba(148, 163, 184, 90); border-radius: 6px; "
        "padding: 4px 10px; font-weight: 600; background-color: rgba(15, 23, 42, 72); }");
}

static void applyPanelTitleLabelStyle(QLabel *label)
{
    if (!label)
        return;
    label->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    label->setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Fixed);
    label->setStyleSheet(sfPanelTitleLabelStyleSheet());
}

static QTextEdit *makePreviewInsightTextView(QWidget *parent)
{
    auto *edit = new QTextEdit(parent);
    edit->setReadOnly(true);
    edit->setAcceptRichText(true);
    edit->setFrameShape(QFrame::NoFrame);
    edit->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    edit->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    edit->setLineWrapMode(QTextEdit::WidgetWidth);
    edit->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    return edit;
}

static QString sfFileListAnalysisStatusStyleSheet()
{
    return QStringLiteral(
        "QLabel {"
        "  border: 2px solid #4A90E2;"
        "  border-radius: 6px;"
        "  padding: 6px;"
        "  background-color: rgba(74, 144, 226, 0.1);"
        "  font-weight: bold;"
        "  color: #f8fafc;"
        "}");
}

static void applyRobotAnalysisStatusLabelStyle(QLabel *label)
{
    if (!label)
        return;
    label->setWordWrap(true);
    label->setMinimumWidth(250);
    label->setSizePolicy(QSizePolicy::MinimumExpanding, QSizePolicy::MinimumExpanding);
    label->setStyleSheet(sfFileListAnalysisStatusStyleSheet());
}

static void refreshRobotAnalysisStatusLabelHeight(QLabel *label)
{
    if (!label || !label->isVisible())
        return;

    label->setMinimumHeight(0);
    label->adjustSize();
    const int width = qMax(label->width(), label->minimumWidth());
    int height = label->heightForWidth(width);
    if (height <= 0)
        height = label->sizeHint().height();
    label->setMinimumHeight(qMax(56, height + 12));
}

/// Strict workspace isolation: absolute path must live under the current workspace root.
static bool sfAbsolutePathUnderWorkspaceRoot(const QString &absPathRaw, const QString &workspaceRootRaw)
{
    return PathUtils::isSameOrUnder(absPathRaw, workspaceRootRaw);
}

static QString sfLoadLastWorkspacePath()
{
    QSettings s;
    return QDir::cleanPath(s.value(QStringLiteral("LastWorkspace")).toString());
}

static void sfPersistLastWorkspacePath(const QString &pathRaw)
{
    const QString path = QDir::cleanPath(pathRaw);
    if (path.isEmpty())
        return;
    QSettings s;
    s.setValue(QStringLiteral("LastWorkspace"), path);
}

static QMap<QString, QSet<QString>> sfFilterRedundancyMapToWorkspace(const QMap<QString, QSet<QString>> &in,
                                                                     const QString &workspaceRootRaw)
{
    QMap<QString, QSet<QString>> out;
    const QString root = QDir::cleanPath(workspaceRootRaw);
    if (root.isEmpty())
        return out;
    for (auto it = in.constBegin(); it != in.constEnd(); ++it) {
        QSet<QString> filtered;
        for (const QString &p : it.value()) {
            if (sfAbsolutePathUnderWorkspaceRoot(p, root))
                filtered.insert(p);
        }
        if (filtered.size() >= 2)
            out.insert(it.key(), filtered);
    }
    return out;
}

const QSet<QString> &officeZipPreviewSuffixes()
{
    static const QSet<QString> k = {QStringLiteral("docx"), QStringLiteral("docm"), QStringLiteral("dotx"),
                                    QStringLiteral("dotm"), QStringLiteral("xlsx"), QStringLiteral("xlsm"),
                                    QStringLiteral("xltx"), QStringLiteral("xltm"), QStringLiteral("pptx"),
                                    QStringLiteral("pptm"), QStringLiteral("potx"), QStringLiteral("potm"),
                                    QStringLiteral("odt"),  QStringLiteral("ods"),  QStringLiteral("odp"),
                                    QStringLiteral("epub")};
    return k;
}

} // namespace

namespace {

static bool sfPathHasQueuedUnder(const QString &dirRaw, const QStringList &queuedFiles)
{
    for (const QString &f : queuedFiles) {
        if (PathUtils::isSameOrUnder(f, dirRaw)) return true;
    }
    return false;
}

/// state: 0 none, 1 hollow, 2 arc (animPhase 0–3), 3 solid
static void sfPaintAnalysisBadge(QPainter *painter, const QRect &r, int state, int animPhase, const QColor &accent)
{
    if (state <= 0) return;
    painter->save();
    painter->setRenderHint(QPainter::Antialiasing, true);
    const QRectF rf = QRectF(r).adjusted(1.0, 1.0, -1.0, -1.0);
    if (state == 3) {
        painter->setPen(Qt::NoPen);
        painter->setBrush(accent);
        painter->drawEllipse(rf);
    } else if (state == 1) {
        QPen pen(accent, 1.8);
        pen.setCapStyle(Qt::RoundCap);
        painter->setPen(pen);
        painter->setBrush(Qt::NoBrush);
        painter->drawEllipse(rf);
    } else if (state == 2) {
        QPen pen(accent, 2.2);
        pen.setCapStyle(Qt::RoundCap);
        painter->setPen(pen);
        painter->setBrush(Qt::NoBrush);
        const int span = 90 * 16;
        const int start = -(animPhase & 3) * 90 * 16;
        painter->drawArc(rf, start - span, span);
    }
    painter->restore();
}

static int sfFolderRowBadgeState(const QString &rowPath, const QTreeView *tv)
{
    if (!tv || rowPath.isEmpty()) return 0;
    const QString browsing = QDir::cleanPath(tv->property("sfBrowsingDir").toString());
    const QString analyzingDir = QDir::cleanPath(tv->property("sfAnalyzingDir").toString());
    const bool batch = tv->property("sfBatchActive").toInt() != 0;
    const bool watcherBusy = tv->property("sfWatcherBusy").toInt() != 0;
    const QStringList pend = tv->property("sfPendingPaths").toStringList();

    if (!analyzingDir.isEmpty() && rowPath == analyzingDir && watcherBusy)
        return 2;
    if (batch && sfPathHasQueuedUnder(rowPath, pend))
        return 1;
    if (batch && rowPath == browsing && !sfPathHasQueuedUnder(rowPath, pend))
        return 3;
    return 0;
}

QString sfDisplayPathStripDrawerEmoji(QString path);

} // namespace

class ScaledPreviewImageLabel : public QLabel {
public:
    explicit ScaledPreviewImageLabel(QWidget *parent = nullptr) : QLabel(parent)
    {
        setAlignment(Qt::AlignCenter);
        setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
        setFixedHeight(200);
    }

    void setSourcePixmap(const QPixmap &pix)
    {
        m_source = pix;
        updateScaledPixmap();
    }

    void clearSourcePixmap()
    {
        m_source = QPixmap();
        clear();
    }

protected:
    void resizeEvent(QResizeEvent *event) override
    {
        QLabel::resizeEvent(event);
        updateScaledPixmap();
    }

private:
    void updateScaledPixmap()
    {
        if (m_source.isNull()) {
            clear();
            return;
        }
        const QSize box = contentsRect().size();
        if (box.width() < 2 || box.height() < 2)
            return;
        setPixmap(m_source.scaled(box, Qt::KeepAspectRatio, Qt::SmoothTransformation));
    }

    QPixmap m_source;
};

static QString localSearchHighlightFromWidget(const QWidget *w)
{
    return w ? w->property("sfSearchHighlight").toString().trimmed().toLower() : QString();
}

static void paintSegmentWithHighlight(QPainter *painter,
                                      QRect &cursor,
                                      const QString &text,
                                      const QString &queryLower,
                                      const QColor &textColor,
                                      const QFont &font)
{
    painter->setFont(font);
    const QFontMetrics fm(font);
    if (queryLower.isEmpty() || text.isEmpty()) {
        painter->setPen(textColor);
        painter->drawText(cursor, Qt::AlignLeft | Qt::AlignVCenter, text);
        cursor.setLeft(cursor.left() + fm.horizontalAdvance(text));
        return;
    }

    const QString lower = text.toLower();
    int pos = 0;
    while (pos < text.size()) {
        const int hit = lower.indexOf(queryLower, pos);
        if (hit < 0) {
            const QString tail = text.mid(pos);
            painter->setPen(textColor);
            painter->drawText(cursor, Qt::AlignLeft | Qt::AlignVCenter, tail);
            cursor.setLeft(cursor.left() + fm.horizontalAdvance(tail));
            break;
        }
        if (hit > pos) {
            const QString pre = text.mid(pos, hit - pos);
            painter->setPen(textColor);
            painter->drawText(cursor, Qt::AlignLeft | Qt::AlignVCenter, pre);
            cursor.setLeft(cursor.left() + fm.horizontalAdvance(pre));
        }
        const QString hl = text.mid(hit, queryLower.size());
        const int hlW = fm.horizontalAdvance(hl);
        QRect hlRect(cursor.left(), cursor.top(), hlW, cursor.height());
        painter->fillRect(hlRect, QColor(255, 235, 59));
        painter->setPen(Qt::black);
        painter->drawText(hlRect, Qt::AlignLeft | Qt::AlignVCenter, hl);
        cursor.setLeft(cursor.left() + hlW);
        pos = hit + queryLower.size();
    }
}

class FileItemDelegate : public QStyledItemDelegate {
public:
    /// 0 none, 1 hollow (pending), 2 analyzing (arc; phase on list sfProgressPhase), 3 solid (done)
    static constexpr int kSpinRole = Qt::UserRole + 16;
    /// Preloaded base badge from pathHasUsableAnalysisSummary (0 none, 3 analyzed); used when kSpinRole unset.
    static constexpr int kAnalysisStateRole = Qt::UserRole + 17;

    explicit FileItemDelegate(QObject *parent = nullptr) : QStyledItemDelegate(parent) {}

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override {
        QStyleOptionViewItem opt = option;
        initStyleOption(&opt, index);

        QWidget *w = const_cast<QWidget *>(opt.widget);
        QStyle *style = w ? w->style() : QApplication::style();

        const QString name = index.data(Qt::DisplayRole).toString();
        const QString path = sfDisplayPathStripDrawerEmoji(index.data(Qt::UserRole + 1).toString());
        const QVariant vSpin = index.data(kSpinRole);
        int prog = (vSpin.isValid() && !vSpin.isNull()) ? vSpin.toInt() : 0;
        if (prog == 0)
            prog = index.data(kAnalysisStateRole).toInt();
        const int animPhase = w ? w->property("sfProgressPhase").toInt() : 0;

        const QColor accent = (opt.state & QStyle::State_Selected) ? opt.palette.highlightedText().color()
                                                                   : opt.palette.link().color();

        opt.text = QString();
        style->drawControl(QStyle::CE_ItemViewItem, &opt, painter, w);

        QRect dec = style->subElementRect(QStyle::SE_ItemViewItemDecoration, &opt, w);
        QRect tr = style->subElementRect(QStyle::SE_ItemViewItemText, &opt, w);
        if (!tr.isValid())
            tr = opt.rect;
        int leftBound = opt.rect.left() + 4;
        if (dec.isValid())
            leftBound = qMax(leftBound, dec.right() + 4);

        const int diam = qMax(10, qMin(14, tr.height() - 2));
        QRect badge(leftBound, tr.center().y() - diam / 2, diam, diam);
        if (prog > 0)
            sfPaintAnalysisBadge(painter, badge, prog, animPhase, accent);

        const int textLeft = prog > 0 ? (badge.right() + 8) : leftBound;
        QRect textArea = tr;
        textArea.setLeft(qMax(tr.left(), textLeft));
        painter->save();

        QFont nameFont = opt.font;
        nameFont.setBold(true);
        painter->setFont(nameFont);
        if (opt.state & QStyle::State_Selected)
            painter->setPen(opt.palette.highlightedText().color());
        else
            painter->setPen(opt.palette.text().color());

        const QFontMetrics fmName(nameFont);
        const QString queryLower = localSearchHighlightFromWidget(w);
        const QString nameElided = fmName.elidedText(name, Qt::ElideRight, textArea.width());
        QRect nameRect = textArea;
        const QColor nameColor =
            (opt.state & QStyle::State_Selected) ? opt.palette.highlightedText().color() : opt.palette.text().color();
        paintSegmentWithHighlight(painter, nameRect, nameElided, queryLower, nameColor, nameFont);

        QRect pathRect = textArea;
        pathRect.setLeft(qMax(textArea.left(), nameRect.left() + 6));

        QFont pathFont = opt.font;
        painter->setFont(pathFont);
        const QColor pathColor = (opt.state & QStyle::State_Selected) ? opt.palette.highlightedText().color() : Qt::gray;
        paintSegmentWithHighlight(painter, pathRect, QStringLiteral("[%1]").arg(path), queryLower, pathColor, pathFont);

        painter->restore();
    }

    QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const override {
        QStyleOptionViewItem opt = option;
        initStyleOption(&opt, index);
        const QString name = index.data(Qt::DisplayRole).toString();
        const QString path = sfDisplayPathStripDrawerEmoji(index.data(Qt::UserRole + 1).toString());
        const QVariant vSpin = index.data(kSpinRole);
        int prog = (vSpin.isValid() && !vSpin.isNull()) ? vSpin.toInt() : 0;
        if (prog == 0)
            prog = index.data(kAnalysisStateRole).toInt();
        QFont nameFont = opt.font;
        nameFont.setBold(true);
        const QFontMetrics fmName(nameFont);
        const QFontMetrics fmPath(opt.font);
        const int badgeW = prog > 0 ? 26 : 0;
        const int textW = fmName.horizontalAdvance(name) + 10 + fmPath.horizontalAdvance(QStringLiteral("[%1]").arg(path)) + 20 + badgeW;
        const int h = qMax(30, qMax(fmName.height(), fmPath.height()) + 8);
        return QSize(qMax(320, textW), h);
    }
};

class FolderTreeSpinDelegate : public QStyledItemDelegate {
public:
    explicit FolderTreeSpinDelegate(QObject *parent = nullptr) : QStyledItemDelegate(parent) {}

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override {
        QStyleOptionViewItem opt = option;
        initStyleOption(&opt, index);

        QWidget *w = const_cast<QWidget *>(opt.widget);
        QStyle *sty = w ? w->style() : QApplication::style();
        const QTreeView *tv = qobject_cast<const QTreeView *>(w);
        if (!tv && w)
            tv = qobject_cast<const QTreeView *>(w->parentWidget());

        QModelIndex src = index;
        if (const auto *px = qobject_cast<const QAbstractProxyModel *>(index.model()))
            src = px->mapToSource(index);
        const auto *fs = qobject_cast<const QFileSystemModel *>(src.model());
        const QString rowPath = fs ? QDir::cleanPath(fs->filePath(src)) : QString();

        const QString savedText = opt.text;
        opt.text = QString();
        sty->drawControl(QStyle::CE_ItemViewItem, &opt, painter, w);

        QRect dec = sty->subElementRect(QStyle::SE_ItemViewItemDecoration, &opt, w);
        QRect tr = sty->subElementRect(QStyle::SE_ItemViewItemText, &opt, w);
        if (!tr.isValid())
            tr = opt.rect;
        int leftBound = opt.rect.left() + 2;
        if (dec.isValid())
            leftBound = qMax(leftBound, dec.right() + 4);

        const int st = sfFolderRowBadgeState(rowPath, tv);
        const int animPhase = tv ? tv->property("sfProgressPhase").toInt() : 0;
        const QColor accent = (opt.state & QStyle::State_Selected) ? opt.palette.highlightedText().color()
                                                                   : opt.palette.link().color();

        const int diam = qMax(10, qMin(14, tr.height() - 2));
        QRect badge(leftBound, tr.center().y() - diam / 2, diam, diam);
        if (st > 0)
            sfPaintAnalysisBadge(painter, badge, st, animPhase, accent);

        const int textLeft = st > 0 ? (badge.right() + 6) : leftBound;
        QRect textDraw = tr;
        textDraw.setLeft(qMax(tr.left(), textLeft));

        painter->save();
        if (opt.state & QStyle::State_Selected)
            painter->setPen(opt.palette.highlightedText().color());
        else
            painter->setPen(opt.palette.text().color());
        painter->setFont(opt.font);
        const QString elided = opt.fontMetrics.elidedText(savedText, Qt::ElideRight, textDraw.width());
        painter->drawText(textDraw, Qt::AlignLeft | Qt::AlignVCenter, elided);
        painter->restore();
    }

    QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const override {
        QStyleOptionViewItem opt = option;
        initStyleOption(&opt, index);
        const QWidget *ow = opt.widget;
        const QTreeView *tv = qobject_cast<const QTreeView *>(ow);
        if (!tv && ow)
            tv = qobject_cast<const QTreeView *>(ow->parentWidget());
        QModelIndex src = index;
        if (const auto *px = qobject_cast<const QAbstractProxyModel *>(index.model()))
            src = px->mapToSource(index);
        const auto *fs = qobject_cast<const QFileSystemModel *>(src.model());
        const QString rowPath = fs ? QDir::cleanPath(fs->filePath(src)) : QString();
        const int st = sfFolderRowBadgeState(rowPath, tv);
        const int extra = st > 0 ? 22 : 0;
        const QSize sh = QStyledItemDelegate::sizeHint(option, index);
        return QSize(sh.width() + extra, sh.height());
    }
};

namespace {

static const QString kTagImage = QStringLiteral("🖼️ 圖片");
static const QString kTagVideo = QStringLiteral("🎬 影片");
static const QString kTagDoc = QStringLiteral("📄 文件");
static const QString kTagAudio = QStringLiteral("🎵 音檔");
static const QString kTagDb = QStringLiteral("🗃️ 資料庫");

static QString normalizeDisplayTag(const QString &t) {
    const QString s = t.trimmed();
    // Merge legacy plain system tags into canonical emoji+zh tags
    if (s == QStringLiteral("圖片")) return kTagImage;
    if (s == QStringLiteral("影片")) return kTagVideo;
    if (s == QStringLiteral("文件")) return kTagDoc;
    if (s == QStringLiteral("音檔") || s == QStringLiteral("音訊")) return kTagAudio;
    if (s == QStringLiteral("資料庫")) return kTagDb;

    if (s == QStringLiteral("🖼️圖片") || s == kTagImage) return kTagImage;
    if (s == QStringLiteral("🎬影片") || s == kTagVideo) return kTagVideo;
    if (s == QStringLiteral("📄文件") || s == kTagDoc) return kTagDoc;
    if (s == QStringLiteral("🎧音訊") || s == QStringLiteral("🎵音檔") || s == kTagAudio) return kTagAudio;
    if (s == QStringLiteral("🗃️資料庫") || s == QStringLiteral("🗄️資料庫") || s == kTagDb) return kTagDb;
    return s;
}

static QString systemTagBaseZh(const QString &canon) {
    if (canon == kTagImage) return QStringLiteral("圖片");
    if (canon == kTagVideo) return QStringLiteral("影片");
    if (canon == kTagDoc) return QStringLiteral("文件");
    if (canon == kTagAudio) return QStringLiteral("音檔");
    if (canon == kTagDb) return QStringLiteral("資料庫");
    if (canon.contains(QStringLiteral("壓縮檔"))) return QStringLiteral("壓縮檔");
    if (canon.contains(QStringLiteral("程式碼"))) return QStringLiteral("程式碼");
    if (canon.contains(QStringLiteral("安裝檔"))) return QStringLiteral("安裝檔");
    if (canon.contains(QStringLiteral("備份檔"))) return QStringLiteral("備份檔");
    if (canon.contains(QStringLiteral("設定"))) return QStringLiteral("設定");
    if (canon.contains(QStringLiteral("設計"))) return QStringLiteral("設計");
    if (canon.contains(QStringLiteral("資料庫"))) return QStringLiteral("資料庫");
    if (canon.contains(QStringLiteral("學校作業"))) return QStringLiteral("學校作業");
    if (canon.contains(QStringLiteral("應用程式"))) return QStringLiteral("應用程式");
    if (canon.contains(QStringLiteral("履歷"))) return QStringLiteral("履歷");
    return QString();
}

static QString systemTagEmojiPrefix(const QString &canon) {
    // Extract a leading emoji-ish prefix even when there's no space.
    // We stop once we hit a letter/number or CJK ideograph.
    QString out;
    for (int i = 0; i < canon.size(); ++i) {
        const QChar c = canon.at(i);
        if (c.isSpace()) {
            if (!out.isEmpty()) break;
            continue;
        }
        const ushort u = c.unicode();
        const bool isCjk = (u >= 0x4E00 && u <= 0x9FFF);
        if (c.isLetterOrNumber() || isCjk) {
            break;
        }
        out.append(c);
        // Safety: don't let it grow unbounded
        if (out.size() >= 6) break;
    }
    return out.trimmed();
}

// Left-panel “AI 標籤” tab already implies AI — hide “[AI] …” in labels only (data keys unchanged).
static QString tagLibraryLabelStripAiBadge(const QString &displayName)
{
    QString d = displayName.trimmed();
    d = TagManager::stripAiPrefix(d).trimmed();
    static const QRegularExpression corruptOpen(QStringLiteral("^\\[\\s+"));
    if (corruptOpen.match(d).hasMatch()) {
        QString u = d;
        u.remove(corruptOpen);
        d = u.trimmed();
    }
    return d.trimmed();
}

static QString tagChipDisplayStripLeadingEmoji(QString text)
{
    text = text.trimmed();
    if (text.isEmpty())
        return text;

    bool hadAi = false;
    if (text.startsWith(QStringLiteral("[AI]"), Qt::CaseInsensitive)) {
        hadAi = true;
        text = text.mid(4).trimmed();
    }

    int i = 0;
    while (i < text.size()) {
        const QChar c = text.at(i);
        if (c.isSpace()) {
            ++i;
            continue;
        }
        if (c.isLetterOrNumber())
            break;
        ++i;
    }
    while (i < text.size() && text.at(i).isSpace())
        ++i;

    QString rest = text.mid(i).trimmed();
    if (hadAi)
        return QStringLiteral("[AI] %1").arg(rest);
    return rest;
}

static QString aiTagLabelForTreeDisplay(const QString &raw)
{
    const QString stripped = tagLibraryLabelStripAiBadge(raw).trimmed();
    auto &lm = LanguageManager::instance();
    const QString drawerLocalized = lm.localizedDrawerLabel(stripped);
    if (drawerLocalized != stripped)
        return drawerLocalized;

    const QString textOnly = tagChipDisplayStripLeadingEmoji(stripped);
    if (textOnly != stripped) {
        const QString translated = lm.getText(textOnly);
        if (translated != textOnly) {
            int i = 0;
            while (i < stripped.size()) {
                const QChar c = stripped.at(i);
                if (c.isSpace()) {
                    ++i;
                    continue;
                }
                if (c.isLetterOrNumber())
                    break;
                ++i;
            }
            const QString emojiPrefix = stripped.left(i).trimmed();
            return emojiPrefix.isEmpty() ? translated : QStringLiteral("%1 %2").arg(emojiPrefix, translated);
        }
    }
    return tagChipDisplayStripLeadingEmoji(stripped);
}

QString sfDisplayPathStripDrawerEmoji(QString path)
{
    path = path.trimmed();
    if (path.isEmpty())
        return path;

    const bool useBackslash = path.contains(QLatin1Char('\\')) && !path.contains(QLatin1Char('/'));
    const QChar sep = useBackslash ? QLatin1Char('\\') : QLatin1Char('/');
    QStringList parts = path.split(sep, Qt::KeepEmptyParts);
    for (QString &part : parts) {
        if (part.isEmpty())
            continue;
        part = tagChipDisplayStripLeadingEmoji(part);
    }
    return parts.join(sep);
}

// Same presentation rules as tag filter / AI list, for merge-target picker (display only).
static QString mergeTargetPickerLabel(const QString &rawTag)
{
    const QString canon = normalizeDisplayTag(rawTag);
    const QString baseZh = systemTagBaseZh(canon);
    const QString emoji = systemTagEmojiPrefix(canon);
    QString displayName = baseZh.isEmpty()
                              ? canon
                              : QStringLiteral("%1 %2").arg(emoji, LanguageManager::instance().getText(baseZh));
    displayName = displayName.trimmed();
    if (TagManager::hasAiPrefix(canon))
        displayName = tagLibraryLabelStripAiBadge(displayName);
    return displayName;
}

static QString emojiForMime(const QMimeType &mt) {
    const QString name = mt.name();
    if (name.startsWith("image/")) return QStringLiteral("🖼️");
    if (name.startsWith("video/")) return QStringLiteral("🎬");
    if (name.startsWith("audio/")) return QStringLiteral("🎧");
    if (name == QStringLiteral("application/pdf")) return QStringLiteral("📄");
    if (name.startsWith("text/")) return QStringLiteral("📝");
    if (name.contains(QStringLiteral("zip")) || name.contains(QStringLiteral("rar")) || name.contains(QStringLiteral("7z")) || name.contains(QStringLiteral("tar")))
        return QStringLiteral("📦");
    if (name.contains(QStringLiteral("json")) || name.contains(QStringLiteral("xml")) || name.contains(QStringLiteral("yaml")))
        return QStringLiteral("🧩");
    return QStringLiteral("📎");
}

static QString mimeDisplay(const QMimeType &mt) {
    const QString comment = mt.comment();
    if (!comment.isEmpty()) return comment;
    return mt.name();
}

static QString baseName(const QString &absPath) {
    return QFileInfo(absPath).fileName();
}

static QString parentDirDisplay(const QString &absPath) {
    return QFileInfo(absPath).absolutePath();
}

static QString resolveModelPath() {
    QSettings s;
    const QString configured = s.value(QStringLiteral("ai/model_path")).toString().trimmed();
    if (!configured.isEmpty() && QFile::exists(configured))
        return QDir::cleanPath(configured);

    const QString installed = PathUtils::findInstalledModel(QStringLiteral("chat_model.gguf"));
    if (!installed.isEmpty())
        return installed;
    return configured.isEmpty() ? QDir(PathUtils::modelDownloadDir()).filePath(QStringLiteral("chat_model.gguf"))
                                : QDir::cleanPath(configured);
}

/// Embedding model path: explicit setting first, then the default install location.
static QString resolveEmbeddingModelPath()
{
    const QString configured =
        QSettings().value(QStringLiteral("ai/embedding_model_path")).toString().trimmed();
    if (!configured.isEmpty() && QFile::exists(configured))
        return QDir::cleanPath(configured);
    return PathUtils::findInstalledModel(QStringLiteral("embedding_model.gguf"));
}

static QStringList sfFixedAiClusterDrawerKeys()
{
    return sfActiveDrawerCategoryLut().drawerKeys();
}


static QString sfAiFolderTagForDrawerCanon(const QString &canonicalDrawerKey)
{
    const QString s = canonicalDrawerKey.trimmed();
    return QStringLiteral("[AI] ") + s;
}

static QString sfNormalizeDrawerJsonKeyToCanon(const QString &raw)
{
    return sfActiveDrawerCategoryLut().normalizeDrawerKey(raw);
}

static QString sfNormalizePersistedDrawerValue(const QString &vIn)
{
    return sfActiveDrawerCategoryLut().normalizeDrawerKey(vIn);
}

static bool sfIsSyntheticAiDrawerFolderTag(const QString &t)
{
    return sfActiveDrawerCategoryLut().isSyntheticDrawerFolderTag(t);
}

static QString sfHeuristicDrawerKeyForAiTag(const QString &rawAiTag)
{
    const QString core = TagManager::stripAiPrefix(rawAiTag).trimmed();
    if (core.isEmpty())
        return QStringLiteral("📦 雜項");
    return sfActiveDrawerCategoryLut().matchText(core);
}

/// The tags that say what a file is about, in the order the model gave them. Leaves out drawer
/// names assigned by hand and the placeholder used when the model returned nothing usable.
static QStringList sfClassifiableTags(const TagManager *tm, const QString &path)
{
    static const QSet<QString> kPlaceholders = {QStringLiteral("需手動分類"),
                                                QStringLiteral("needs manual classification"),
                                                QStringLiteral("通用文件")};
    QStringList tags = tm->aiTagsInModelOrder(path);
    tags.removeIf([](const QString &tag) {
        return kPlaceholders.contains(tag.trimmed().toLower())
               || sfIsSyntheticAiDrawerFolderTag(QStringLiteral("[AI] ") + tag);
    });
    return tags;
}

static QString sfTagSetKey(const QStringList &tags)
{
    return tags.join(QLatin1Char('\n'));
}

/// In three labelled corpora (221 files) the right category came first for 54-83 % of the files
/// and was among the first three for 69-92 %.
constexpr int kSuggestedDrawers = 3;

struct TagClusterJob {
    TagManager *tagManager = nullptr;
    EmbeddingEngine *engine = nullptr;
    QString embeddingModel; ///< empty: keyword table only
    QHash<QString, QString> userAssigned;
    const std::atomic<uint64_t> *liveEpoch = nullptr;
    quint64 epoch = 0;

    bool cancelled() const { return liveEpoch->load(std::memory_order_acquire) != epoch; }
    TagClusterWorkerResult run() const;
    void classifyByMeaning(const std::vector<QString> &paths, TagClusterWorkerResult *out) const;
};

TagClusterWorkerResult TagClusterJob::run() const
{
    TagClusterWorkerResult out;
    out.workspaceEpochAtSubmit = epoch;
    for (const QString &tag : tagManager->getAllTags()) {
        const QString t = tag.trimmed();
        if (TagManager::hasAiPrefix(t) && !sfIsSyntheticAiDrawerFolderTag(t))
            out.newAiTagToDrawerKey.insert(t, sfHeuristicDrawerKeyForAiTag(t));
    }
    if (!embeddingModel.isEmpty())
        classifyByMeaning(tagManager->taggedFilePaths(), &out);
    for (auto it = userAssigned.constBegin(); it != userAssigned.constEnd(); ++it) {
        if (out.newAiTagToDrawerKey.contains(it.key()))
            out.newAiTagToDrawerKey.insert(it.key(), it.value());
    }
    return out;
}

void TagClusterJob::classifyByMeaning(const std::vector<QString> &paths, TagClusterWorkerResult *out) const
{
    if (!engine->isModelLoaded() && !engine->loadModel(embeddingModel.toStdString()))
        return;
    DrawerClassifier classifier(sfActiveDrawerCategoryLut(),
                                [this](const QString &text) { return engine->embedText(text); });

    const QFileInfo model(embeddingModel);
    const QString modelId = QStringLiteral("%1:%2").arg(model.fileName()).arg(model.size());
    const QString cachePath = QDir(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation))
                                  .filePath(QStringLiteral("drawer_prototypes.bin"));
    QFile cached(cachePath);
    if (!cached.open(QIODevice::ReadOnly) || !classifier.restore(cached.readAll(), modelId)) {
        cached.close();
        if (!classifier.build([this] { return cancelled(); }))
            return;
        QDir().mkpath(QFileInfo(cachePath).absolutePath());
        QSaveFile store(cachePath);
        if (store.open(QIODevice::WriteOnly)) {
            store.write(classifier.save(modelId));
            store.commit();
        }
    }

    // A tag belongs where the files that carry it belong, so add up the scores of its files.
    QHash<QString, QVector<float>> scoresOfTagSet;
    QHash<QString, QPair<QVector<float>, int>> sumOfTag;
    for (const QString &path : paths) {
        if (cancelled())
            return;
        const QStringList tags = sfClassifiableTags(tagManager, path);
        const QString key = sfTagSetKey(tags);
        if (key.isEmpty())
            continue;
        auto known = scoresOfTagSet.find(key);
        if (known == scoresOfTagSet.end())
            known = scoresOfTagSet.insert(key, classifier.scores(tags));
        const QVector<float> &scores = known.value();
        if (scores.isEmpty())
            continue;
        out->tagSetToDrawer.insert(key, classifier.bestDrawer(scores));
        out->tagSetToSuggestions.insert(key, classifier.closestDrawers(scores, kSuggestedDrawers));
        for (const QString &tag : tagManager->getTags(path)) {
            if (!out->newAiTagToDrawerKey.contains(tag))
                continue;
            auto &sum = sumOfTag[tag];
            sum.first.resize(scores.size());
            for (qsizetype i = 0; i < scores.size(); ++i)
                sum.first[i] += scores[i];
            ++sum.second;
        }
    }
    for (auto it = sumOfTag.begin(); it != sumOfTag.end(); ++it) {
        for (float &score : it.value().first)
            score /= it.value().second;
        out->newAiTagToDrawerKey.insert(it.key(), classifier.bestDrawer(it.value().first));
    }
}

static QStringList orderedSystemTagWhitelistCanons()
{
    return {kTagImage,
            kTagVideo,
            kTagAudio,
            kTagDoc,
            kTagDb,
            QStringLiteral("📦壓縮檔"),
            QStringLiteral("🧩設定"),
            QStringLiteral("🧩 程式碼"),
            QStringLiteral("💻安裝檔"),
            QStringLiteral("💻應用程式"),
            QStringLiteral("📦備份檔"),
            QStringLiteral("🗓️會議"),
            QStringLiteral("🧑‍💼履歷"),
            QStringLiteral("🎒學校作業"),
            QStringLiteral("💰財務"),
            QStringLiteral("🎨設計")};
}

static QString mapLooseSystemTagToWhitelistCanon(const QString &rawIn)
{
    const QString n0 = normalizeDisplayTag(rawIn.trimmed());
    if (TagManager::hasAiPrefix(n0)) return QString();

    for (const QString &w : orderedSystemTagWhitelistCanons()) {
        if (QString::compare(n0, w, Qt::CaseInsensitive) == 0) return w;
    }

    const QString low = n0.toLower();
    if (low.contains(QStringLiteral("system shortcut")) || low.contains(QStringLiteral("系統捷徑")))
        return QStringLiteral("🧩設定");

    if (n0.contains(QStringLiteral("安裝檔"))) return QStringLiteral("💻安裝檔");

    if (low == QStringLiteral("application") || low == QStringLiteral("applications") || low.contains(QStringLiteral("[應用程式]"))
        || n0.contains(QStringLiteral("應用程式"))) {
        return QStringLiteral("💻應用程式");
    }

    if (low.contains(QStringLiteral("source code")) || low == QStringLiteral("code") || low == QStringLiteral("script")
        || n0.contains(QStringLiteral("程式碼")))
        return QStringLiteral("🧩 程式碼");

    if (n0.contains(QStringLiteral("壓縮檔"))) return QStringLiteral("📦壓縮檔");
    if (n0.contains(QStringLiteral("備份檔"))) return QStringLiteral("📦備份檔");
    if (n0.contains(QStringLiteral("會議"))) return QStringLiteral("🗓️會議");
    if (n0.contains(QStringLiteral("履歷"))) return QStringLiteral("🧑‍💼履歷");
    if (n0.contains(QStringLiteral("學校作業"))) return QStringLiteral("🎒學校作業");
    if (n0.contains(QStringLiteral("財務"))) return QStringLiteral("💰財務");
    if (n0.contains(QStringLiteral("設計"))) return QStringLiteral("🎨設計");
    if (n0.contains(QStringLiteral("設定"))) return QStringLiteral("🧩設定");

    return QString();
}

} // namespace

void MainWindow::prependSingleFileToAnalysisQueueFront(const QString &absPath)
{
    const QString p = QDir::cleanPath(absPath);
    if (p.isEmpty() || !m_isBatchMode) return;

    QFileInfo finfo(p);
    if (!isAnalyzableFile(finfo)) return;
    if (!sfPathHasAnalyzableTextOrDocSuffix(p)) return;
    if (pathHasUsableAnalysisSummary(p)) return;

    if (!m_currentAnalyzingFile.isEmpty() && m_currentAnalyzingFile == p) return;

    QQueue<QString> stripped;
    while (!m_analysisQueue.isEmpty()) {
        const QString x = m_analysisQueue.dequeue();
        if (x != p) stripped.enqueue(x);
    }
    m_analysisQueue = std::move(stripped);

    QQueue<QString> newQueue;
    newQueue.enqueue(p);
    while (!m_analysisQueue.isEmpty()) newQueue.enqueue(m_analysisQueue.dequeue());
    m_analysisQueue = std::move(newQueue);

    const bool inFlight = (watcher && watcher->isRunning());
    m_totalBatchSize = m_batchCompletedCount + m_analysisQueue.size() + (inFlight ? 1 : 0);
    if (batchProgressBar) {
        batchProgressBar->setMaximum(qMax(1, m_totalBatchSize));
        syncBatchProgressBars();
    }
    updateBackgroundStatusLabel();
    m_priorityFolderBannerPath.clear();
    refreshCurrentAnalysisTargetUi();
    m_coldArchiveBypassPaths.insert(p);
}

void MainWindow::enqueuePriorityAnalyzeForFileIfNeeded(const QString &absPath)
{
    const QString p = QDir::cleanPath(absPath);
    if (p.isEmpty()) return;
    QFileInfo fi(p);
    if (!isAnalyzableFile(fi)) return;
    if (!sfPathHasAnalyzableTextOrDocSuffix(p)) return;
    if (pathHasUsableAnalysisSummary(p)) return;

    if (m_isBatchMode) {
        prependSingleFileToAnalysisQueueFront(p);
        return;
    }

    if (watcher && watcher->isRunning()) {
        m_pendingPrioritySingleFile = p;
        m_coldArchiveBypassPaths.insert(p);
        refreshCurrentAnalysisTargetUi();
        return;
    }

    if (!m_llamaEngine || !m_llamaEngine->isModelLoaded()) return;

    if (m_relinkActive) { // onRelinkFinished() comes back here
        m_pendingPrioritySingleFile = p;
        refreshCurrentAnalysisTargetUi();
        return;
    }

    QTimer::singleShot(0, this, [this, p]() { analyzeFileForPath(p); });
}

void MainWindow::prioritizeAnalysisPaths(QStringList &paths, const QString &focusFolderAbs)
{
    const QString focus = QDir::cleanPath(focusFolderAbs);
    if (focus.isEmpty() || paths.isEmpty()) return;
    QStringList under;
    QStringList other;
    under.reserve(paths.size());
    other.reserve(paths.size());
    for (const QString &p : paths) {
        const QString d = QDir::cleanPath(QFileInfo(p).absolutePath());
        if (PathUtils::isSameOrUnder(d, focus)) under << p;
        else other << p;
    }
    paths = under + other;
}

void MainWindow::prependUnanalyzedFromFolderToAnalysisQueue(const QString &folderAbs)
{
    const QString folder = QDir::cleanPath(folderAbs);
    if (folder.isEmpty() || !m_isBatchMode) return;

    const bool recursive = chkRecursive && chkRecursive->isChecked();
    const QDirIterator::IteratorFlags flags =
        recursive ? QDirIterator::Subdirectories : QDirIterator::NoIteratorFlags;

    QStringList found;
    QDirIterator it(folder, QDir::Files | QDir::NoDotAndDotDot, flags);
    while (it.hasNext()) {
        const QString p = QDir::cleanPath(it.next());
        if (PathUtils::isInDotFolder(p, folder)) continue;
        const QFileInfo finfo(p);
        if (!isAnalyzableFile(finfo)) continue;
        if (!sfPathHasAnalyzableTextOrDocSuffix(p)) continue;
        if (pathHasUsableAnalysisSummary(p)) continue;
        found << p;
    }
    if (found.isEmpty()) {
        refreshCurrentAnalysisTargetUi();
        return;
    }
    prioritizeAnalysisPaths(found, folder);

    QSet<QString> existing;
    for (const QString &q : m_analysisQueue) existing.insert(q);
    if (!m_currentAnalyzingFile.isEmpty()) existing.insert(m_currentAnalyzingFile);
    for (auto pit = m_pendingResults.constBegin(); pit != m_pendingResults.constEnd(); ++pit) existing.insert(pit.key());

    QStringList prepend;
    for (const QString &p : found) {
        if (existing.contains(p)) continue;
        prepend << p;
        existing.insert(p);
    }
    if (prepend.isEmpty()) {
        refreshCurrentAnalysisTargetUi();
        return;
    }

    for (const QString &p : prepend)
        m_coldArchiveBypassPaths.insert(p);

    QQueue<QString> newQueue;
    for (const QString &p : prepend) newQueue.enqueue(p);
    while (!m_analysisQueue.isEmpty()) newQueue.enqueue(m_analysisQueue.dequeue());
    m_analysisQueue = std::move(newQueue);

    const bool inFlight = (watcher && watcher->isRunning());
    m_totalBatchSize = m_batchCompletedCount + m_analysisQueue.size() + (inFlight ? 1 : 0);
    if (batchProgressBar) {
        batchProgressBar->setMaximum(qMax(1, m_totalBatchSize));
        syncBatchProgressBars();
    }
    updateBackgroundStatusLabel();
    refreshCurrentAnalysisTargetUi();
}

namespace {

QString shortHashForUi(const QString &hex)
{
    if (hex.size() <= 16) return hex;
    return hex.left(8) + QStringLiteral("…") + hex.right(6);
}

void collectCheckedPathsFromRedundancyGroup(QTreeWidgetItem *grp, QStringList *out)
{
    if (!grp || !out) return;
    QTreeWidget *tw = grp->treeWidget();
    if (!tw) return;
    for (int ci = 0; ci < grp->childCount(); ++ci) {
        QTreeWidgetItem *row = grp->child(ci);
        if (!row) continue;
        auto *cb = qobject_cast<QCheckBox *>(tw->itemWidget(row, 0));
        if (!cb || !cb->isChecked()) continue;
        const QString p = cb->property("absPath").toString();
        if (!p.isEmpty()) *out << p;
    }
}

} // namespace

void MainWindow::openAutoRulesDialog()
{
    if (rootPath.trimmed().isEmpty()) {
        QMessageBox::information(this, QStringLiteral("Smartflie"),
                                 QStringLiteral("請先選擇工作區資料夾。"));
        return;
    }
    RulesDialog dlg(rootPath, this);
    connect(&dlg, &RulesDialog::applyRequested, this,
            [this, &dlg](const QVector<SfAutoRule> &rules) { applyAutoRules(rules, &dlg); });
    dlg.exec();
    scanFiles();
    updateTagList();
}

void MainWindow::applyAutoRules(const QVector<SfAutoRule> &rules, QWidget *dialogParent)
{
    const QString rootClean = QDir::cleanPath(rootPath);
    const QVector<SfAutoRuleEngine::Match> matches = SfAutoRuleEngine::findMatches(rules, rootClean);
    if (matches.isEmpty()) {
        QMessageBox::information(dialogParent, QStringLiteral("Smartflie"),
                                 QStringLiteral("沒有檔案符合目前的規則。"));
        return;
    }

    // Deterministic preview — nothing moves until the user confirms.
    QStringList preview;
    for (const auto &m : matches) {
        if (preview.size() >= 25) {
            preview << QStringLiteral("…（共 %1 筆）").arg(matches.size());
            break;
        }
        const SfAutoRule &r = rules[m.ruleIndex];
        const QString verb = (r.action == SfAutoRule::Action::MoveToFolder)
                                 ? QStringLiteral("→ 搬移至「%1」").arg(r.actionParam)
                                 : QStringLiteral("→ 加標籤「%1」").arg(r.actionParam);
        preview << QStringLiteral("%1 %2").arg(QFileInfo(m.filePath).fileName(), verb);
    }
    const auto answer = QMessageBox::question(
        dialogParent, QStringLiteral("套用自動規則"),
        QStringLiteral("以下 %1 個檔案將被處理：\n\n%2\n\n確定套用？")
            .arg(matches.size())
            .arg(preview.join(QLatin1Char('\n'))),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (answer != QMessageBox::Yes)
        return;

    QList<QPair<QString, QString>> moveBatch;
    QStringList notMoved;
    int tagged = 0;
    int moved = 0;

    for (const auto &m : matches) {
        const SfAutoRule &r = rules[m.ruleIndex];
        if (r.action == SfAutoRule::Action::AddTag) {
            QMutexLocker locker(&tagMutex);
            tagManager.addTag(m.filePath, r.actionParam, false);
            ++tagged;
            continue;
        }
        const QString destDir = QDir(rootClean).absoluteFilePath(r.actionParam.trimmed());
        const QString destPath = QDir(destDir).absoluteFilePath(QFileInfo(m.filePath).fileName());
        if (!moveFileWithJournal(m.filePath, destPath)) {
            notMoved << m.filePath;
            continue;
        }
        moveBatch.push_back(qMakePair(destPath, m.filePath));
        ++moved;
    }

    {
        QMutexLocker locker(&tagMutex);
        tagManager.saveTags();
    }
    clearArchiveJournalFile();
    pushArchiveUndoBatch(moveBatch);

    logToUI(QStringLiteral("Auto rules: tagged %1, moved %2 file(s).").arg(tagged).arg(moved));
    QMessageBox::information(dialogParent, QStringLiteral("Smartflie"),
                             QStringLiteral("規則套用完成：加標籤 %1 個、搬移 %2 個檔案。%3")
                                 .arg(tagged)
                                 .arg(moved)
                                 .arg(moved > 0 ? QStringLiteral("\n（搬移可用「回上一步」復原）")
                                                : QString()));
    reportUnmovedFiles(notMoved);
}

/// Worker: size pre-filter, then SHA-256 only inside same-size groups.
static RedundancyScanResult sfRunStandaloneRedundancyScan(const QString &rootClean, quint64 epoch,
                                                          const std::atomic<uint64_t> *liveEpoch)
{
    RedundancyScanResult out;
    out.workspaceEpochAtSubmit = epoch;
    constexpr qint64 kMaxHashBytes = 512LL * 1024 * 1024;

    QHash<qint64, QStringList> bySize;
    QDirIterator it(rootClean, QDir::Files | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString p = QDir::cleanPath(it.next());
        if (PathUtils::isInDotFolder(p, rootClean) || p.contains(QStringLiteral("_冗餘檔案待處理區")))
            continue;
        const QFileInfo fi(p);
        if (fi.isSymLink())
            continue; // not a second copy: deleting its target would lose the content
        const qint64 sz = fi.size();
        if (sz <= 0 || sz > kMaxHashBytes)
            continue;
        bySize[sz].append(p);
        ++out.scannedFiles;
    }

    QHash<QString, QString> pathToHash;
    for (auto sIt = bySize.constBegin(); sIt != bySize.constEnd(); ++sIt) {
        if (sIt.value().size() < 2)
            continue;
        for (const QString &p : sIt.value()) {
            if (liveEpoch->load(std::memory_order_acquire) != epoch)
                return out;
            const QString hex = SafeFileOps::fileSha256(p);
            if (hex.isEmpty())
                continue;
            pathToHash.insert(p, hex);
            out.hashGroups[hex].insert(p);
            ++out.hashedFiles;
        }
    }
    for (auto hIt = out.hashGroups.begin(); hIt != out.hashGroups.end();) {
        if (hIt.value().size() < 2)
            hIt = out.hashGroups.erase(hIt);
        else
            ++hIt;
    }

    // Same filename but different content (different size or different hash).
    QHash<QString, QSet<QString>> byName;
    for (auto sIt = bySize.constBegin(); sIt != bySize.constEnd(); ++sIt)
        for (const QString &p : sIt.value())
            byName[QFileInfo(p).fileName()].insert(p);
    for (auto nIt = byName.constBegin(); nIt != byName.constEnd(); ++nIt) {
        if (nIt.value().size() < 2)
            continue;
        QSet<QString> distinct;
        for (const QString &p : nIt.value()) {
            const QString hx = pathToHash.value(p);
            distinct.insert(hx.isEmpty() ? QStringLiteral("size:%1").arg(QFileInfo(p).size()) : hx);
        }
        if (distinct.size() >= 2)
            out.nameGroups.insert(nIt.key(), nIt.value());
    }
    return out;
}

void MainWindow::runStandaloneRedundancyScan()
{
    if (rootPath.trimmed().isEmpty()) {
        QMessageBox::information(this, QStringLiteral("Smartflie"),
                                 QStringLiteral("請先選擇工作區資料夾。"));
        return;
    }
    if (m_redundancyScanWatcher && m_redundancyScanWatcher->isRunning())
        return;

    if (!m_redundancyScanWatcher) {
        m_redundancyScanWatcher = new QFutureWatcher<RedundancyScanResult>(this);
        connect(m_redundancyScanWatcher, &QFutureWatcher<RedundancyScanResult>::finished, this, [this]() {
            const RedundancyScanResult r = m_redundancyScanWatcher->result();
            if (m_btnRedundancyScan) {
                m_btnRedundancyScan->setEnabled(true);
                m_btnRedundancyScan->setText(
                    LanguageManager::instance().getText(QStringLiteral("redundancy_scan_btn")));
            }
            if (r.workspaceEpochAtSubmit
                != static_cast<quint64>(m_workspaceEpoch.load(std::memory_order_acquire)))
                return;
            // Standalone scan is authoritative for the whole workspace: replace, not merge.
            m_persistRedundancyHash.clear();
            m_persistRedundancyName.clear();
            mergeTaskCenterRedundancyBatch(0, 0, r.hashGroups, r.nameGroups);
            int dupFiles = 0;
            for (auto it2 = r.hashGroups.constBegin(); it2 != r.hashGroups.constEnd(); ++it2)
                dupFiles += it2.value().size() - 1;
            appendTaskCenterLog(QStringLiteral("🔍 重複檔案掃描完成：掃描 %1 檔、雜湊 %2 檔，"
                                               "找到 %3 組完全重複（可釋放 %4 個多餘檔案）、%5 組同名異內容。")
                                    .arg(r.scannedFiles)
                                    .arg(r.hashedFiles)
                                    .arg(r.hashGroups.size())
                                    .arg(dupFiles)
                                    .arg(r.nameGroups.size()));
        });
    }

    if (m_btnRedundancyScan) {
        m_btnRedundancyScan->setEnabled(false);
        m_btnRedundancyScan->setText(
            LanguageManager::instance().getText(QStringLiteral("redundancy_scan_btn_busy")));
    }
    appendTaskCenterLog(QStringLiteral("🔍 開始獨立重複檔案掃描（不需 AI 分析）…"));
    const QString rootClean = QDir::cleanPath(rootPath);
    const quint64 epoch = static_cast<quint64>(m_workspaceEpoch.load(std::memory_order_acquire));
    m_redundancyScanWatcher->setFuture(
        QtConcurrent::run(sfRunStandaloneRedundancyScan, rootClean, epoch, &m_workspaceEpoch));
}

void MainWindow::mergeTaskCenterRedundancyBatch(int batchFilesAnalyzed,
                                                int batchNewTagAdds,
                                                const QMap<QString, QSet<QString>> &hashGroups,
                                                const QMap<QString, QSet<QString>> &nameGroups)
{
    const QString rootClean = QDir::cleanPath(rootPath);
    const QMap<QString, QSet<QString>> scopedHash = sfFilterRedundancyMapToWorkspace(hashGroups, rootClean);
    const QMap<QString, QSet<QString>> scopedName = sfFilterRedundancyMapToWorkspace(nameGroups, rootClean);
    m_tcAccumFilesAnalyzed += batchFilesAnalyzed;
    m_tcAccumTagAdds += batchNewTagAdds;
    for (auto it = scopedHash.constBegin(); it != scopedHash.constEnd(); ++it) {
        if (it.value().isEmpty()) continue;
        m_persistRedundancyHash[it.key()].unite(it.value());
    }
    for (auto it = scopedName.constBegin(); it != scopedName.constEnd(); ++it) {
        if (it.value().size() < 2) continue;
        m_persistRedundancyName[it.key()].unite(it.value());
    }
    refreshTaskCenterRedundancyTreeUi();
}

void MainWindow::pruneTaskCenterPersistentRedundancy(const QStringList &removedPaths)
{
    QSet<QString> dead;
    for (const QString &p : removedPaths) {
        const QString c = QDir::cleanPath(p);
        if (!c.isEmpty()) dead.insert(c);
    }
    if (dead.isEmpty()) return;

    for (auto it = m_persistRedundancyHash.begin(); it != m_persistRedundancyHash.end();) {
        for (const QString &p : dead) it.value().remove(p);
        if (it.value().size() < 2) it = m_persistRedundancyHash.erase(it);
        else ++it;
    }
    for (auto it = m_persistRedundancyName.begin(); it != m_persistRedundancyName.end();) {
        for (const QString &p : dead) it.value().remove(p);
        if (it.value().size() < 2) it = m_persistRedundancyName.erase(it);
        else ++it;
    }
    if (m_persistRedundancyHash.isEmpty() && m_persistRedundancyName.isEmpty()) {
        m_tcAccumFilesAnalyzed = 0;
        m_tcAccumTagAdds = 0;
    }
    refreshTaskCenterRedundancyTreeUi();
}

void MainWindow::refreshTaskCenterRedundancyTreeUi()
{
    if (!m_taskCenterRedundancyTree) return;
    QScrollBar *vsb = m_taskCenterRedundancyTree->verticalScrollBar();
    const int scrollValue = vsb ? vsb->value() : 0;

    m_taskCenterRedundancyTree->clear();

    const QFontMetrics pathFm(m_taskCenterRedundancyTree->font());
    int maxPathWidthPx = 0;
    auto trackPathWidth = [&](const QString &path) {
        maxPathWidthPx = qMax(maxPathWidthPx, pathFm.horizontalAdvance(path) + 36);
    };
    auto addRedundantPathRow = [&](QTreeWidgetItem *grp, const QString &path) {
        const QString displayPath = sfDisplayPathStripDrawerEmoji(path);
        trackPathWidth(displayPath);
        auto *row = new QTreeWidgetItem(grp, {QString()});
        auto *cb = new QCheckBox(displayPath, m_taskCenterRedundancyTree);
        cb->setProperty("absPath", path);
        cb->setToolTip(path);
        cb->setChecked(false);
        cb->setSizePolicy(QSizePolicy::MinimumExpanding, QSizePolicy::Preferred);
        m_taskCenterRedundancyTree->setItemWidget(row, 0, cb);
        row->setSizeHint(0, QSize(pathFm.horizontalAdvance(displayPath) + 36, row->sizeHint(0).height()));
    };

    const QMap<QString, QSet<QString>> hashToPaths =
        sfFilterRedundancyMapToWorkspace(m_persistRedundancyHash, QDir::cleanPath(rootPath));
    const QMap<QString, QSet<QString>> baseNameToPaths =
        sfFilterRedundancyMapToWorkspace(m_persistRedundancyName, QDir::cleanPath(rootPath));

    int hashDupCount = 0;
    for (auto it = hashToPaths.constBegin(); it != hashToPaths.constEnd(); ++it) {
        hashDupCount += static_cast<int>(it.value().size()) - 1;
    }
    int nameDupCount = 0;
    for (auto it = baseNameToPaths.constBegin(); it != baseNameToPaths.constEnd(); ++it) {
        nameDupCount += static_cast<int>(it.value().size()) - 1;
    }

    auto &lm = LanguageManager::instance();
    auto *head = new QTreeWidgetItem(m_taskCenterRedundancyTree,
                                     {lm.getText(QStringLiteral("redundancy_dialog_body_grouped"))
                                          .arg(m_tcAccumFilesAnalyzed)
                                          .arg(m_tcAccumTagAdds)
                                          .arg(hashDupCount)
                                          .arg(nameDupCount)});
    head->setFlags(head->flags() & ~Qt::ItemIsSelectable);

    if (!hashToPaths.isEmpty()) {
        auto *section = new QTreeWidgetItem(m_taskCenterRedundancyTree,
                                            {lm.getText(QStringLiteral("redundancy_section_hash"))});
        section->setExpanded(true);
        section->setFlags(section->flags() & ~Qt::ItemIsSelectable);
        for (auto it = hashToPaths.constBegin(); it != hashToPaths.constEnd(); ++it) {
            const QString hx = it.key();
            const QSet<QString> paths = it.value();
            if (paths.isEmpty()) continue;
            const QString title = lm.getText(QStringLiteral("redundancy_group_hash_title"))
                                      .arg(shortHashForUi(hx))
                                      .arg(paths.size());
            auto *grp = new QTreeWidgetItem(section, {title});
            grp->setExpanded(true);
            grp->setFlags(grp->flags() & ~Qt::ItemIsSelectable);
            QStringList ordered;
            for (const QString &p : paths) ordered << p;
            std::sort(ordered.begin(), ordered.end(), [](const QString &a, const QString &b) {
                return a.localeAwareCompare(b) < 0;
            });
            for (const QString &path : ordered) {
                addRedundantPathRow(grp, path);
            }
        }
    }

    if (!baseNameToPaths.isEmpty()) {
        auto *section = new QTreeWidgetItem(m_taskCenterRedundancyTree,
                                            {lm.getText(QStringLiteral("redundancy_section_name"))});
        section->setExpanded(true);
        section->setFlags(section->flags() & ~Qt::ItemIsSelectable);
        QStringList keys = baseNameToPaths.keys();
        std::sort(keys.begin(), keys.end(), [](const QString &a, const QString &b) {
            return a.localeAwareCompare(b) < 0;
        });
        for (const QString &base : keys) {
            const QSet<QString> paths = baseNameToPaths.value(base);
            if (paths.size() < 2) continue;
            const QString title =
                lm.getText(QStringLiteral("redundancy_group_name_title")).arg(base).arg(paths.size());
            auto *grp = new QTreeWidgetItem(section, {title});
            grp->setExpanded(true);
            grp->setFlags(grp->flags() & ~Qt::ItemIsSelectable);
            QStringList ordered;
            for (const QString &p : paths) ordered << p;
            std::sort(ordered.begin(), ordered.end(), [](const QString &a, const QString &b) {
                return a.localeAwareCompare(b) < 0;
            });
            for (const QString &path : ordered) {
                addRedundantPathRow(grp, path);
            }
        }
    }

    if (maxPathWidthPx > 0) {
        m_taskCenterRedundancyTree->header()->setSectionResizeMode(0, QHeaderView::Stretch);
        m_taskCenterRedundancyTree->header()->resizeSection(0, qMax(maxPathWidthPx, m_taskCenterRedundancyTree->viewport()->width()));
    }

    if (vsb) {
        const int mx = vsb->maximum();
        vsb->setValue(qBound(0, scrollValue, mx));
    }
}

void MainWindow::onTaskCenterCleanClicked()
{
    if (!m_taskCenterRedundancyTree) return;
    auto &lm = LanguageManager::instance();
    QStringList toDelete;
    for (int si = 0; si < m_taskCenterRedundancyTree->topLevelItemCount(); ++si) {
        QTreeWidgetItem *top = m_taskCenterRedundancyTree->topLevelItem(si);
        if (!top) continue;
        for (int gi = 0; gi < top->childCount(); ++gi) {
            QTreeWidgetItem *grp = top->child(gi);
            if (!grp) continue;
            collectCheckedPathsFromRedundancyGroup(grp, &toDelete);
        }
    }
    if (toDelete.isEmpty()) {
        QMessageBox::warning(this, lm.getText(QStringLiteral("redundancy_dialog_title")),
                             lm.getText(QStringLiteral("redundancy_delete_select_first")));
        return;
    }
    const QStringList removed =
        RedundancyReportDialog::confirmAndMoveToTrash(this, toDelete, m_persistRedundancyHash);
    if (!removed.isEmpty()) {
        {
            QMutexLocker locker(&tagMutex);
            for (const QString &p : removed) tagManager.removeFileMetadata(p, false);
            tagManager.saveTags();
        }
        for (const QString &p : removed) m_aiSummaryByPath.remove(p);
        scanFiles();
        updateTagList();
        if (m_bgAutoAnalyzeEnabled) ensureRecursiveWatchCoversWorkspace();
        pruneTaskCenterPersistentRedundancy(removed);
    }
}

void MainWindow::recordBatchPathForContentHash(const QString &hashHex, const QString &filePath)
{
    if (hashHex.isEmpty() || filePath.isEmpty()) return;
    const QString rootClean = QDir::cleanPath(rootPath);
    if (sfAbsolutePathUnderWorkspaceRoot(filePath, rootClean))
        m_batchHashToPaths[hashHex].insert(filePath);
    QStringList known;
    {
        QMutexLocker locker(&tagMutex);
        known = tagManager.filePathsWithContentHash(hashHex);
    }
    for (const QString &p : known) {
        if (sfAbsolutePathUnderWorkspaceRoot(p, rootClean))
            m_batchHashToPaths[hashHex].insert(p);
    }
}

void MainWindow::noteSameNameDifferentHashConflicts(const QString &filePath, const QString &hashHex)
{
    if (filePath.isEmpty() || hashHex.isEmpty()) return;
    const QString rootClean = QDir::cleanPath(rootPath);
    if (!sfAbsolutePathUnderWorkspaceRoot(filePath, rootClean))
        return;
    const QString base = QFileInfo(filePath).completeBaseName();
    if (base.isEmpty())
        return;

    QStringList candidates;
    {
        QMutexLocker locker(&tagMutex);
        candidates = tagManager.filePathsWithCompleteBaseName(base);
    }
    for (const QString &other : candidates) {
        if (other == filePath) continue;
        if (!sfAbsolutePathUnderWorkspaceRoot(other, rootClean)) continue;
        QString oh;
        {
            QMutexLocker locker(&tagMutex);
            oh = tagManager.fileContentHash(other);
        }
        if (oh.isEmpty()) continue;
        if (oh.compare(hashHex, Qt::CaseInsensitive) == 0) continue;
        m_batchNameConflictPaths[base].insert(filePath);
        m_batchNameConflictPaths[base].insert(other);
    }
}

QString MainWindow::elideStatusLine(const QString &fullText, int pixelBudget) const
{
    if (fullText.isEmpty()) return fullText;
    const int budget = qMax(48, pixelBudget);
    if (!lblBackgroundStatus) return fullText;
    return lblBackgroundStatus->fontMetrics().elidedText(fullText, Qt::ElideRight, budget);
}

void MainWindow::syncBatchAnalyzeButtonLabel()
{
    if (!btnBatchAnalyze) return;
    auto &lm = LanguageManager::instance();
    if (!btnBatchAnalyze->isEnabled() && m_isBatchMode && m_batchTriggeredByBackgroundAuto) {
        btnBatchAnalyze->setText(lm.getText(QStringLiteral("btn_batch_bg_running")));
    } else {
        btnBatchAnalyze->setText(lm.getText(QStringLiteral("資料夾分析")));
    }
}

void MainWindow::refreshFileAndFolderAnalysisIndicators()
{
    const bool inferBusy = watcher && watcher->isRunning();
    const bool spinHot = inferBusy || m_analysisUiWorkActive;
    const QString cur = QDir::cleanPath(m_currentAnalyzingFile);

    QSet<QString> queued;
    for (const QString &p : m_analysisQueue)
        queued.insert(QDir::cleanPath(p));

    if (fileList) {
        fileList->setProperty("sfProgressPhase", m_analysisSpinPhase);
        if (QWidget *vp = fileList->viewport())
            vp->setProperty("sfProgressPhase", m_analysisSpinPhase);
        for (int i = 0; i < fileList->count(); ++i) {
            auto *it = fileList->item(i);
            if (!it) continue;
            const QString path = QDir::cleanPath(it->data(Qt::UserRole).toString());
            if (path.isEmpty()) {
                it->setData(FileItemDelegate::kSpinRole, QVariant());
                it->setData(FileItemDelegate::kAnalysisStateRole, 0);
                continue;
            }

            int st = 0;
            if (!cur.isEmpty() && path == cur && spinHot)
                st = 2;
            else if (m_isBatchMode && queued.contains(path))
                st = 1;
            else if (pathHasUsableAnalysisSummary(path))
                st = 3;

            const int pre = pathHasUsableAnalysisSummary(path) ? 3 : 0;
            it->setData(FileItemDelegate::kAnalysisStateRole, pre);
            it->setData(FileItemDelegate::kSpinRole, st > 0 ? QVariant(st) : QVariant());
        }
        fileList->viewport()->update();
    }

    if (folderTree) {
        QStringList pend;
        pend.reserve(m_analysisQueue.size());
        for (const QString &p : m_analysisQueue)
            pend.append(QDir::cleanPath(p));

        folderTree->setProperty("sfBatchActive", m_isBatchMode ? 1 : 0);
        folderTree->setProperty("sfBrowsingDir", QDir::cleanPath(currentPath));
        folderTree->setProperty("sfPendingPaths", pend);
        const QString ad = cur.isEmpty() ? QString() : QFileInfo(cur).absolutePath();
        folderTree->setProperty("sfAnalyzingDir", QDir::cleanPath(ad));
        folderTree->setProperty("sfWatcherBusy", spinHot ? 1 : 0);
        folderTree->setProperty("sfProgressPhase", m_analysisSpinPhase);
        if (QWidget *tvp = folderTree->viewport())
            tvp->setProperty("sfProgressPhase", m_analysisSpinPhase);
        folderTree->viewport()->update();
    }

    syncPreviewBusySpinner();
}

void MainWindow::ensureAnalysisIndicatorTimer()
{
    const bool inferBusy = watcher && watcher->isRunning();
    const bool spinHot = inferBusy || m_analysisUiWorkActive;
    if (!m_analysisSpinTimer)
        return;
    if (spinHot) {
        if (!m_analysisSpinTimer->isActive())
            m_analysisSpinTimer->start();
    } else {
        m_analysisSpinTimer->stop();
    }
}

bool MainWindow::reselectFileInList(const QString &absPath)
{
    if (!fileList || absPath.isEmpty()) return false;
    const QString fp = QDir::cleanPath(absPath);
    for (int i = 0; i < fileList->count(); ++i) {
        auto *it = fileList->item(i);
        if (!it) continue;
        if (QDir::cleanPath(it->data(Qt::UserRole).toString()) != fp) continue;
        fileList->setCurrentItem(it);
        it->setSelected(true);
        fileList->scrollToItem(it);
        onFileSelected(it);
        return true;
    }
    return false;
}

void MainWindow::snapshotFileListSelectionForListRebuild()
{
    if (!fileList) {
        m_fileListReselectPendingPath.clear();
        return;
    }
    const QList<QListWidgetItem *> sel = fileList->selectedItems();
    if (!sel.isEmpty()) {
        m_fileListReselectPendingPath = QDir::cleanPath(sel.first()->data(Qt::UserRole).toString());
        return;
    }
    if (QListWidgetItem *cur = fileList->currentItem()) {
        m_fileListReselectPendingPath = QDir::cleanPath(cur->data(Qt::UserRole).toString());
        return;
    }
    m_fileListReselectPendingPath.clear();
}

void MainWindow::tryRestoreFileListSelectionAfterBatchPaint(int totalPendingCount)
{
    if (m_fileListReselectPendingPath.isEmpty())
        return;
    if (reselectFileInList(m_fileListReselectPendingPath))
        m_fileListReselectPendingPath.clear();
    else if (totalPendingCount > 0 && m_currentLoadedCount >= totalPendingCount)
        m_fileListReselectPendingPath.clear();
}

void MainWindow::syncPreviewBusySpinner()
{
    const bool inferBusy = watcher && watcher->isRunning();
    const bool show = m_analysisUiWorkActive || inferBusy;
    if (!m_statusBusyChip)
        return;
    m_statusBusyChip->setVisible(show);
    if (show)
        m_statusBusyChip->setPhase(m_analysisSpinPhase);
}

void MainWindow::clearAnalysisWorkFlagsAndSyncUi()
{
    m_analysisUiWorkActive = false;
    refreshFileAndFolderAnalysisIndicators();
    ensureAnalysisIndicatorTimer();
    if (fileList && fileList->viewport())
        fileList->viewport()->update();
    syncFolderNavigationLockState();
}

void MainWindow::onFileSelectionChanged()
{
    if (!fileList || !m_batchSelectionBar) return;
    const QList<QListWidgetItem *> sel = fileList->selectedItems();
    const int n = sel.size();
    const bool show = n >= 2;
    m_batchSelectionBar->setVisible(show);
    if (show) {
        if (m_batchSelectionLabel)
            m_batchSelectionLabel->setText(QStringLiteral("已選取 %1 個檔案").arg(n));
        // Enable archive button only if at least one selected file has tags
        if (m_btnBatchArchiveSelected) {
            bool anyTagged = false;
            for (QListWidgetItem *it : sel) {
                const QString fp = QDir::cleanPath(it->data(Qt::UserRole).toString());
                QMutexLocker locker(&tagMutex);
                if (!tagManager.getTags(fp).empty()) { anyTagged = true; break; }
            }
            m_btnBatchArchiveSelected->setEnabled(anyTagged);
            m_btnBatchArchiveSelected->setToolTip(anyTagged
                ? QStringLiteral("將已標記的檔案依 AI 標籤歸檔")
                : QStringLiteral("選取的檔案尚未分析，請先執行 AI 分析"));
        }
    }
    if (n == 1)
        onFileSelected(sel.first());
}

// executeBatchArchiveForSelectedFiles is defined after ArchiveDialog (see below)

void MainWindow::showEmptyStatePage()
{
    if (m_fileListPageStack && m_emptyStatePage)
        m_fileListPageStack->setCurrentWidget(m_emptyStatePage);
}

void MainWindow::hideEmptyStatePage()
{
    if (m_fileListPageStack && m_fileListPageStack->currentWidget() == m_emptyStatePage)
        m_fileListPageStack->setCurrentIndex(0);
}

void MainWindow::updateNextStepHint()
{
    if (!m_nextStepHint) return;
    const bool hasWorkspace = !rootPath.isEmpty();
    const bool hasFiles = fileList && fileList->count() > 0;
    const bool hasAnalysis = hasFiles && !m_analysisByContentHash.isEmpty();
    const bool modelReady = m_llamaEngine && m_llamaEngine->isModelLoaded();

    QString hint;
    if (!hasWorkspace)
        hint = QStringLiteral("💡 點「選擇工作區」或「📂 開啟資料夾」開始");
    else if (!hasFiles)
        hint = QStringLiteral("💡 目前資料夾沒有可分析的檔案，試試「包含子資料夾」");
    else if (!modelReady)
        hint = QStringLiteral("⏳ AI 模型載入中，完成後可按「開始分析」");
    else if (!hasAnalysis)
        hint = QStringLiteral("💡 檔案已載入！按「⚡ 開始分析」讓 AI 幫每個檔案貼標籤");
    else
        hint = QStringLiteral("✅ 分析完成！輸入關鍵字搜尋，或按「實體歸檔」整理到資料夾");

    m_nextStepHint->setText(hint);
    m_nextStepHint->setVisible(true);
}

void MainWindow::showFirstRunCard()
{
    if (m_firstRunCard) return;
    if (QSettings().value(QStringLiteral("ui/first_run_done"), false).toBool()) return;

    m_firstRunCard = new QWidget(this);
    m_firstRunCard->setObjectName(QStringLiteral("firstRunCard"));
    m_firstRunCard->setStyleSheet(QStringLiteral(
        "#firstRunCard { background: #0f172a; border: 1.5px solid #3b82f6;"
        "  border-radius: 14px; }"));
    m_firstRunCard->setFixedWidth(360);
    auto *cardLay = new QVBoxLayout(m_firstRunCard);
    cardLay->setContentsMargins(20, 18, 20, 18);
    cardLay->setSpacing(10);

    auto *cardTitle = new QLabel(QStringLiteral("👋  歡迎使用 Smart File Organizer"), m_firstRunCard);
    cardTitle->setStyleSheet(QStringLiteral("font-size: 15px; font-weight: 700; color: #f1f5f9; background: transparent;"));
    cardTitle->setWordWrap(true);
    cardLay->addWidget(cardTitle);

    const QStringList tips = {
        QStringLiteral("① 按右上角 <b>💡 簡易模式</b> 降低複雜度"),
        QStringLiteral("② 選好資料夾後按 <b>⚡ 開始分析</b>，AI 自動貼標籤"),
        QStringLiteral("③ 在搜尋框輸入 <b>自然語言</b>，例如「去年的合約」"),
    };
    for (const QString &tip : tips) {
        auto *lbl = new QLabel(tip, m_firstRunCard);
        lbl->setWordWrap(true);
        lbl->setTextFormat(Qt::RichText);
        lbl->setStyleSheet(QStringLiteral("font-size: 12px; color: #94a3b8; background: transparent; padding: 2px 0;"));
        cardLay->addWidget(lbl);
    }

    auto *dismissBtn = new QPushButton(QStringLiteral("我知道了  👍"), m_firstRunCard);
    dismissBtn->setCursor(Qt::PointingHandCursor);
    dismissBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background: #1d4ed8; color: white; border: none; border-radius: 6px;"
        "  padding: 7px 0; font-size: 13px; font-weight: 600; }"
        "QPushButton:hover { background: #2563eb; }"));
    connect(dismissBtn, &QPushButton::clicked, this, [this]() {
        QSettings().setValue(QStringLiteral("ui/first_run_done"), true);
        if (m_firstRunCard) { m_firstRunCard->hide(); m_firstRunCard->deleteLater(); m_firstRunCard = nullptr; }
    });
    cardLay->addWidget(dismissBtn);

    // Position in bottom-right of the main window
    m_firstRunCard->adjustSize();
    const QSize winSz = size();
    m_firstRunCard->move(winSz.width() - m_firstRunCard->width() - 24,
                         winSz.height() - m_firstRunCard->height() - 60);
    m_firstRunCard->raise();
    m_firstRunCard->show();
}

void MainWindow::loadSimpleModeFromSettings()
{
    const bool simple = QSettings().value(QStringLiteral("ui/simple_mode"), false).toBool();
    if (m_btnModeToggle) m_btnModeToggle->setChecked(simple);
    m_simpleModeEnabled = simple;
    applySimpleMode(simple);
}

void MainWindow::applySimpleMode(bool enable)
{
    // Toggle panel visibility
    if (tagsPanel) tagsPanel->setVisible(!enable);
    if (foldersPanel) foldersPanel->setVisible(!enable);
    if (m_simpleModeBar) m_simpleModeBar->setVisible(enable);

    // Hide advanced search mode dropdown in simple mode
    if (m_cmbSearchMode) m_cmbSearchMode->setVisible(!enable);

    // Hide/show tabs
    if (m_mainTabWidget) {
        const int graphIdx = m_mainTabWidget->indexOf(m_graphTab);
        const int taskIdx  = m_mainTabWidget->indexOf(m_taskCenterTab);
        if (graphIdx >= 0) m_mainTabWidget->setTabVisible(graphIdx, !enable);
        if (taskIdx  >= 0) m_mainTabWidget->setTabVisible(taskIdx,  !enable);
        // Switch back to workspace tab if current tab is now hidden
        if (enable) {
            const int wsIdx = m_mainTabWidget->indexOf(m_workspaceTab);
            if (wsIdx >= 0) m_mainTabWidget->setCurrentIndex(wsIdx);
        }
    }

    // Update toggle button label
    if (m_btnModeToggle)
        m_btnModeToggle->setText(enable ? QStringLiteral("🔬 專業模式") : QStringLiteral("💡 簡易模式"));

    // Update omnibox placeholder
    if (m_heroOmnibox)
        m_heroOmnibox->setPlaceholderText(enable
            ? QStringLiteral("輸入關鍵字或問句搜尋檔案…")
            : QStringLiteral("搜尋 / 語意查詢"));

    // Enable simple mode analyze button when workspace is loaded
    if (m_btnSimpleAnalyze)
        m_btnSimpleAnalyze->setEnabled(enable && !rootPath.isEmpty());
}

void MainWindow::lockUI()
{
    if (m_isAnalysisRunning)
        return;
    m_isAnalysisRunning = true;
    syncFolderNavigationLockState();
}

void MainWindow::unlockUI()
{
    if (!m_isAnalysisRunning)
        return;
    m_isAnalysisRunning = false;
    syncFolderNavigationLockState();
    syncNavigationButtons();
}

void MainWindow::syncFolderNavigationLockState()
{
    const bool lockNav = m_isAnalysisRunning || m_isBatchMode || m_analysisUiWorkActive
                         || m_activeAnalysisWorkers > 0 || (watcher && watcher->isRunning());
    if (btnBack)
        btnBack->setEnabled(!lockNav);
    if (btnForward)
        btnForward->setEnabled(!lockNav);
    if (btnHome)
        btnHome->setEnabled(!lockNav);
    if (folderTree)
        folderTree->setEnabled(!lockNav);
    if (m_btnWorkspacePicker)
        m_btnWorkspacePicker->setEnabled(!lockNav);
}

void MainWindow::startAnalysisSpinnerForPath(const QString &absPath)
{
    Q_UNUSED(absPath);
    refreshFileAndFolderAnalysisIndicators();
    ensureAnalysisIndicatorTimer();
}

void MainWindow::stopAnalysisSpinner()
{
    refreshFileAndFolderAnalysisIndicators();
    ensureAnalysisIndicatorTimer();
}

void MainWindow::tickAnalysisSpinner()
{
    m_analysisSpinPhase = (m_analysisSpinPhase + 1) & 3;
    if (fileList) {
        fileList->setProperty("sfProgressPhase", m_analysisSpinPhase);
        if (QWidget *vp = fileList->viewport())
            vp->setProperty("sfProgressPhase", m_analysisSpinPhase);
        fileList->viewport()->update();
    }
    if (folderTree) {
        folderTree->setProperty("sfProgressPhase", m_analysisSpinPhase);
        if (QWidget *tvp = folderTree->viewport())
            tvp->setProperty("sfProgressPhase", m_analysisSpinPhase);
        folderTree->viewport()->update();
    }
    if (m_statusBusyChip && m_statusBusyChip->isVisible())
        m_statusBusyChip->setPhase(m_analysisSpinPhase);
}

void MainWindow::refreshCurrentAnalysisTargetUi()
{
    if (!lblCurrentTarget) return;
    auto &lm = LanguageManager::instance();
    const int budget = qMax(120, lblCurrentTarget->width() - 8);
    const QFontMetrics fm(lblCurrentTarget->font());

    if (fileListMode == FileListMode::SemanticResults) {
        const QString banner =
            QStringLiteral("🔍 跨資料夾全域搜尋結果 (虛擬視圖) — 已脫離實體資料夾範圍");
        lblCurrentTarget->setStyleSheet(QStringLiteral(
            "QLabel { color: palette(windowText); font-size: 13px; padding: 2px 0 6px 0; }"));
        lblCurrentTarget->setText(fm.elidedText(banner, Qt::ElideRight, budget));
        return;
    }

    if (fileListMode == FileListMode::VirtualTag && !activeVirtualTag.isEmpty()) {
        QString tagLabel = activeVirtualTag;
        if (TagManager::hasAiPrefix(tagLabel))
            tagLabel = TagManager::stripAiPrefix(tagLabel);
        const QString banner = QStringLiteral("🏷️ 標籤篩選結果: %1").arg(tagLabel);
        lblCurrentTarget->setStyleSheet(QStringLiteral(
            "QLabel { color: palette(windowText); font-size: 13px; padding: 2px 0 6px 0; }"));
        lblCurrentTarget->setText(fm.elidedText(banner, Qt::ElideRight, budget));
        return;
    }

    const bool inferBusy = watcher && watcher->isRunning();
    const QString cur = m_currentAnalyzingFile;

    QString raw;
    if (inferBusy && m_isBatchMode && !m_analysisQueue.isEmpty()) {
        const QString head = m_analysisQueue.head();
        if (!cur.isEmpty() && head != cur) {
            raw = lm.getText(QStringLiteral("ui_target_lock_file")).arg(QFileInfo(head).fileName());
        }
    }
    if (raw.isEmpty() && !cur.isEmpty() && (inferBusy || m_isBatchMode)) {
        raw = lm.getText(QStringLiteral("ui_target_analyzing")).arg(QFileInfo(cur).fileName());
    }
    if (raw.isEmpty() && m_isBatchMode && !m_analysisQueue.isEmpty()) {
        raw = lm.getText(QStringLiteral("ui_target_lock_file")).arg(QFileInfo(m_analysisQueue.head()).fileName());
    }
    if (raw.isEmpty() && !m_pendingPrioritySingleFile.isEmpty()) {
        raw = lm.getText(QStringLiteral("ui_target_lock_file")).arg(QFileInfo(m_pendingPrioritySingleFile).fileName());
    }
    if (raw.isEmpty() && !m_priorityFolderBannerPath.isEmpty()) {
        raw = lm.getText(QStringLiteral("ui_target_lock_folder")).arg(QFileInfo(m_priorityFolderBannerPath).fileName());
    }

    if (raw.isEmpty()) {
        lblCurrentTarget->setText(QStringLiteral("—"));
        lblCurrentTarget->setStyleSheet(QStringLiteral(
            "QLabel { color: palette(mid); font-size: 13px; padding: 2px 0 6px 0; }"));
        return;
    }
    lblCurrentTarget->setStyleSheet(QStringLiteral(
        "QLabel { color: palette(windowText); font-size: 13px; padding: 2px 0 6px 0; }"));
    lblCurrentTarget->setText(fm.elidedText(raw, Qt::ElideRight, budget));
}

void MainWindow::updateBackgroundStatusLabel()
{
    const int nRemaining = m_isBatchMode ? qMax(0, m_totalBatchSize - m_batchCompletedCount) : 0;

    static const QString kTaskCenterStatusSheet = QStringLiteral(
        "QLabel { background-color: #2563eb; color: white; border-radius: 4px; padding: 4px; "
        "font-weight: bold; }");

    const bool manualBatchActive = m_isBatchMode && !m_batchTriggeredByBackgroundAuto && nRemaining > 0;
    const bool bgBatchActive = m_isBatchMode && m_batchTriggeredByBackgroundAuto && nRemaining > 0;
    const bool bgIdle = !m_isBatchMode && m_bgAutoAnalyzeEnabled && !rootPath.trimmed().isEmpty();

    QString rawText;
    if (manualBatchActive || bgBatchActive) {
        rawText = formatBatchAnalyzingStatusLine();
    } else if (bgIdle) {
        rawText = LanguageManager::instance().getText(QStringLiteral("bg_idle_monitoring"));
    } else {
        rawText.clear();
    }

    if (lblBackgroundStatus) {
        if (manualBatchActive) {
            lblBackgroundStatus->setVisible(true);
            applyRobotAnalysisStatusLabelStyle(lblBackgroundStatus);
            lblBackgroundStatus->setText(rawText);
            refreshRobotAnalysisStatusLabelHeight(lblBackgroundStatus);
        } else {
            lblBackgroundStatus->setVisible(false);
            lblBackgroundStatus->clear();
        }
    }

    if (m_taskCenterStatusLabel) {
        const bool showTc = bgBatchActive || bgIdle;
        m_taskCenterStatusLabel->setVisible(showTc);
        if (!showTc || rawText.isEmpty()) {
            if (!showTc) m_taskCenterStatusLabel->clear();
        } else {
            m_taskCenterStatusLabel->setStyleSheet(kTaskCenterStatusSheet);
            m_taskCenterStatusLabel->setWordWrap(false);
            m_taskCenterStatusLabel->setMinimumHeight(32);
            int tw = 400;
            if (m_taskCenterSplitter) {
                QWidget *w = m_taskCenterSplitter->widget(0);
                if (w && w->width() > 48) tw = qMax(120, w->width() - 24);
            }
            m_taskCenterStatusLabel->setText(
                m_taskCenterStatusLabel->fontMetrics().elidedText(rawText, Qt::ElideRight, tw));
        }
    }

    if (m_btnRestartBackgroundAnalyze) {
        const bool showRestart =
            m_showRestartBackgroundPrompt && m_bgAutoAnalyzeEnabled && !rootPath.trimmed().isEmpty();
        m_btnRestartBackgroundAnalyze->setVisible(showRestart);
    }

    applyDualTrackBatchProgressVisibility();
    updateFloatingQueueMonitor();
}

namespace {
QtMessageHandler g_prevQtMsgHandler = nullptr;
QPointer<MainWindow> g_mainWindowForDemoLog;

void demoQtMessageHandler(QtMsgType type, const QMessageLogContext &context, const QString &msg)
{
    const QString line = qFormatLogMessage(type, context, msg);
    if (g_mainWindowForDemoLog) {
        const int typeInt = static_cast<int>(type);
        QMetaObject::invokeMethod(
            g_mainWindowForDemoLog,
            [line, typeInt]() {
                if (g_mainWindowForDemoLog)
                    g_mainWindowForDemoLog->logToUI(line, typeInt);
            },
            Qt::QueuedConnection);
    }
    if (g_prevQtMsgHandler)
        g_prevQtMsgHandler(type, context, msg);
}
} // namespace

void MainWindow::logToUI(const QString &msg, int msgType)
{
    const QString line =
        QStringLiteral("[%1] %2").arg(QTime::currentTime().toString(QStringLiteral("HH:mm:ss")), msg.trimmed());
    if (m_demoConsoleLog) {
        m_demoConsoleLog->appendPlainText(line);
        if (QScrollBar *sb = m_demoConsoleLog->verticalScrollBar())
            sb->setValue(sb->maximum());
    }

    const auto type = static_cast<QtMsgType>(msgType);
    if (type == QtWarningMsg || type == QtCriticalMsg || type == QtFatalMsg) {
        const bool onSystemLog =
            m_taskCenterInnerTabs && m_systemLogTab && m_taskCenterTab && m_mainTabWidget
            && m_mainTabWidget->currentWidget() == m_taskCenterTab
            && m_taskCenterInnerTabs->currentWidget() == m_systemLogTab;
        if (!onSystemLog) {
            m_logTabNeedsAttention = true;
            updateSystemLogTabTitle();
        }
    }
}

void MainWindow::updateSystemLogTabTitle()
{
    if (!m_taskCenterInnerTabs || !m_systemLogTab)
        return;
    const int idx = m_taskCenterInnerTabs->indexOf(m_systemLogTab);
    if (idx < 0)
        return;
    QString title = LanguageManager::instance().getText(QStringLiteral("tab_system_log"));
    if (m_logTabNeedsAttention)
        title = QStringLiteral("* %1").arg(title);
    m_taskCenterInnerTabs->setTabText(idx, title);
}

void MainWindow::installDemoConsoleLogHandler()
{
    g_mainWindowForDemoLog = this;
    if (!g_prevQtMsgHandler) {
        g_prevQtMsgHandler = qInstallMessageHandler(demoQtMessageHandler);
        logToUI(QStringLiteral("Demo console ready."));
    }
}

QString MainWindow::currentLocalSearchHighlightQuery() const
{
    const bool heroGlobalSemantic =
        m_cmbSearchMode && m_cmbSearchMode->currentData().toInt() == HeroSearchScope_GlobalSemantic;
    if (heroGlobalSemantic || !m_heroOmnibox)
        return QString();
    return m_heroOmnibox->text().trimmed();
}

QString MainWindow::highlightTextAsHtml(const QString &plain, const QString &query) const
{
    if (query.trimmed().isEmpty())
        return plain.toHtmlEscaped().replace(QLatin1Char('\n'), QStringLiteral("<br>"));

    const QString q = query.trimmed();
    const QString lowerPlain = plain.toLower();
    const QString lowerQ = q.toLower();

    QString out;
    out.reserve(plain.size() + 32);
    int i = 0;
    while (i < plain.size()) {
        if (lowerPlain.mid(i).startsWith(lowerQ)) {
            out += QStringLiteral("<span style='background-color:#ffeb3b;color:#000000;'>");
            out += plain.mid(i, q.size()).toHtmlEscaped();
            out += QStringLiteral("</span>");
            i += q.size();
            continue;
        }
        const QChar ch = plain.at(i);
        if (ch == QLatin1Char('\n'))
            out += QStringLiteral("<br>");
        else
            out += QString(ch).toHtmlEscaped();
        ++i;
    }
    return out;
}

void MainWindow::stopSummaryTypewriter()
{
    if (m_summaryTypewriterTimer)
        m_summaryTypewriterTimer->stop();
    m_summaryTypewriterFull.clear();
    m_summaryTypewriterFilePath.clear();
    m_summaryTypewriterIndex = 0;
}

void MainWindow::showAiSummaryForFile(const QString &filePath, const QString &summary, bool typewriter)
{
    if (!m_aiSummaryEdit || QDir::cleanPath(currentFilePath()) != QDir::cleanPath(filePath))
        return;

    QString displaySummary = summary.trimmed();
    if (displaySummary.isEmpty() || displaySummary == QStringLiteral("..."))
        displaySummary = LanguageManager::instance().getText(QStringLiteral("analysis_parsed_no_summary"));
    if (displaySummary.isEmpty()) {
        stopSummaryTypewriter();
        m_aiSummaryEdit->clear();
        return;
    }
    if (m_lowConfidencePaths.contains(QDir::cleanPath(filePath))) {
        displaySummary.prepend(
            LanguageManager::instance().getText(QStringLiteral("summary_low_confidence_prefix")));
    }

    // Typewriter animation is opt-in (demo flair); default is instant display.
    const bool animationEnabled =
        QSettings().value(QStringLiteral("ui/summary_typewriter"), false).toBool();
    if (!typewriter || !animationEnabled) {
        stopSummaryTypewriter();
        m_aiSummaryEdit->setHtml(highlightTextAsHtml(displaySummary, currentLocalSearchHighlightQuery()));
        return;
    }

    stopSummaryTypewriter();
    m_summaryTypewriterFull = displaySummary;
    m_summaryTypewriterFilePath = QDir::cleanPath(filePath);
    m_summaryTypewriterIndex = 0;
    m_aiSummaryEdit->clear();

    if (!m_summaryTypewriterTimer) {
        m_summaryTypewriterTimer = new QTimer(this);
        m_summaryTypewriterTimer->setInterval(30);
        connect(m_summaryTypewriterTimer, &QTimer::timeout, this, [this]() {
            if (!m_aiSummaryEdit || m_summaryTypewriterFull.isEmpty())
                return;
            if (QDir::cleanPath(currentFilePath()) != m_summaryTypewriterFilePath) {
                stopSummaryTypewriter();
                return;
            }
            if (m_summaryTypewriterIndex >= m_summaryTypewriterFull.size()) {
                stopSummaryTypewriter();
                m_aiSummaryEdit->setHtml(
                    highlightTextAsHtml(m_summaryTypewriterFull, currentLocalSearchHighlightQuery()));
                return;
            }
            ++m_summaryTypewriterIndex;
            const QString partial = m_summaryTypewriterFull.left(m_summaryTypewriterIndex);
            m_aiSummaryEdit->setHtml(highlightTextAsHtml(partial, currentLocalSearchHighlightQuery()));
        });
    }
    m_summaryTypewriterTimer->start();
}

void MainWindow::refreshSearchHighlightOnFileList()
{
    if (!fileList)
        return;
    const QString q = currentLocalSearchHighlightQuery();
    fileList->setProperty("sfSearchHighlight", q);
    if (fileList->viewport())
        fileList->viewport()->update();

    if (m_aiSummaryEdit && (!m_summaryTypewriterTimer || !m_summaryTypewriterTimer->isActive())) {
        const QString fp = currentFilePath();
        const QString summary = m_aiSummaryByPath.value(fp).trimmed();
        if (!summary.isEmpty())
            m_aiSummaryEdit->setHtml(highlightTextAsHtml(summary, q));
    }
}

void MainWindow::appendTaskCenterLog(const QString &text)
{
    if (!m_backgroundLogEdit) return;
    QTextCursor c = m_backgroundLogEdit->textCursor();
    c.movePosition(QTextCursor::End);
    m_backgroundLogEdit->setTextCursor(c);
    m_backgroundLogEdit->insertPlainText(text);
    if (!text.endsWith(QLatin1Char('\n')))
        m_backgroundLogEdit->insertPlainText(QStringLiteral("\n"));
    m_backgroundLogEdit->insertPlainText(QStringLiteral("\n"));
    c.movePosition(QTextCursor::End);
    m_backgroundLogEdit->setTextCursor(c);
}

void MainWindow::syncBatchProgressBars()
{
    if (!batchProgressBar || !m_taskCenterBatchProgress) return;
    m_taskCenterBatchProgress->setRange(batchProgressBar->minimum(), batchProgressBar->maximum());
    m_taskCenterBatchProgress->setValue(batchProgressBar->value());
    m_taskCenterBatchProgress->setFormat(batchProgressBar->format());
    applyDualTrackBatchProgressVisibility();
}

void MainWindow::applyDualTrackBatchProgressVisibility()
{
    const bool manualTrack =
        m_isBatchMode && !m_batchTriggeredByBackgroundAuto && m_totalBatchSize > 0 && !m_isSingleFileBatchMode;
    const bool bgTrack = m_isBatchMode && m_batchTriggeredByBackgroundAuto && m_totalBatchSize > 0;

    if (batchProgressBar) batchProgressBar->setVisible(manualTrack);
    if (lblBatchStatus) lblBatchStatus->setVisible(manualTrack);
    if (m_fileListProgressPanel) m_fileListProgressPanel->setVisible(manualTrack);
    if (m_taskCenterBatchProgress) m_taskCenterBatchProgress->setVisible(bgTrack);
}

MainWindow::MainWindow(QWidget *parent) : QMainWindow(parent) {
    m_mainTabWidget = new QTabWidget(this);
    setCentralWidget(m_mainTabWidget);

    m_workspaceTab = new QWidget(this);
    auto *workspaceLayout = new QVBoxLayout(m_workspaceTab);
    workspaceLayout->setContentsMargins(8, 8, 8, 0);

    m_workspaceTopBar = new QWidget(m_workspaceTab);
    auto *heroLay = new QHBoxLayout(m_workspaceTopBar);
    heroLay->setContentsMargins(12, 0, 12, 10);
    m_heroOmnibox = new QLineEdit(m_workspaceTopBar);
    m_heroOmnibox->setFixedHeight(40);
    m_heroOmnibox->setClearButtonEnabled(true);
    {
        QFont hf = m_heroOmnibox->font();
        hf.setPointSize(qMax(hf.pointSize() + 1, 12));
        m_heroOmnibox->setFont(hf);
    }
    m_heroOmnibox->setMinimumWidth(320);
    m_heroOmnibox->setMaximumWidth(920);
    m_heroOmnibox->setStyleSheet(QStringLiteral(
        "QLineEdit {"
        "  border: 1px solid rgba(255,255,255,90);"
        "  border-radius: 12px;"
        "  padding: 6px 14px;"
        "  background: rgba(255,255,255,12);"
        "}"));
    m_heroOmnibox->setPlaceholderText(QStringLiteral(
        "🔍 輸入關鍵字，或使用自然語言進行語意搜尋... (例如：幫我找出去年關於財務的報告)"));

    m_cmbSearchMode = new QComboBox(m_workspaceTopBar);
    m_cmbSearchMode->setFixedHeight(40);
    m_cmbSearchMode->setMinimumWidth(220);
    m_cmbSearchMode->setToolTip(QStringLiteral(
        "關鍵字：依檔名搜尋，速度快\n"
        "AI 語意：輸入自然語言（如「去年的合約」），AI 理解意圖後搜尋，需先完成分析"));
    m_cmbSearchMode->addItem(QStringLiteral("索引: 當前資料夾（關鍵字）"), HeroSearchScope_LocalFolder);
    m_cmbSearchMode->addItem(QStringLiteral("索引: 全域知識庫（AI 語意）"), HeroSearchScope_GlobalSemantic);
    m_cmbSearchMode->setCurrentIndex(0);

    auto *heroField = new QWidget(m_workspaceTopBar);
    auto *heroFieldLay = new QHBoxLayout(heroField);
    heroFieldLay->setContentsMargins(0, 0, 0, 0);
    heroFieldLay->setSpacing(10);
    heroFieldLay->addWidget(m_cmbSearchMode, 0, Qt::AlignVCenter);
    heroFieldLay->addWidget(m_heroOmnibox, 1);

    m_btnSemanticSearch = new QPushButton(QStringLiteral("🔍 搜尋"), m_workspaceTopBar);
    m_btnSemanticSearch->setFixedHeight(40);
    m_btnSemanticSearch->setMinimumWidth(100);
    m_btnSemanticSearch->setCursor(Qt::PointingHandCursor);
    m_btnSemanticSearch->setStyleSheet(QStringLiteral(
        "QPushButton {"
        "  background: #2b6cb0;"
        "  color: #ffffff;"
        "  font-weight: 600;"
        "  border: 1px solid #1a4d8c;"
        "  border-radius: 10px;"
        "  padding: 6px 16px;"
        "}"
        "QPushButton:hover:enabled { background: #3182ce; }"
        "QPushButton:pressed { background: #2c5282; padding-top: 7px; padding-bottom: 5px; }"
        "QPushButton:disabled { background: rgba(43,108,176,0.35); color: rgba(255,255,255,0.7); }"));
    heroFieldLay->addWidget(m_btnSemanticSearch, 0, Qt::AlignVCenter);

    m_heroSearchBusyChip = new BusyChip(m_workspaceTopBar);
    m_heroSearchBusyChip->setFixedSize(22, 22);
    m_heroSearchBusyChip->hide();
    heroFieldLay->addWidget(m_heroSearchBusyChip, 0, Qt::AlignVCenter);

    heroLay->addStretch(1);
    heroLay->addWidget(heroField, 0, Qt::AlignHCenter);
    heroLay->addStretch(1);

    // Simple mode action bar (shown only in simple mode, above the splitter)
    m_simpleModeBar = new QWidget(m_workspaceTab);
    m_simpleModeBar->setVisible(false);
    m_simpleModeBar->setStyleSheet(QStringLiteral(
        "QWidget#simpleModeBar { background: #0f172a; border-bottom: 1px solid #1e3a5f; }"
        "QPushButton { background: #1d4ed8; color: white; border: none; border-radius: 8px;"
        "  padding: 10px 24px; font-size: 14px; font-weight: 600; }"
        "QPushButton:hover { background: #2563eb; }"
        "QPushButton#simpleAnalyzeBtn { background: #059669; }"
        "QPushButton#simpleAnalyzeBtn:hover { background: #10b981; }"
        "QPushButton#simpleAnalyzeBtn:disabled { background: rgba(5,150,105,0.35); }"));
    m_simpleModeBar->setObjectName(QStringLiteral("simpleModeBar"));
    auto *simpleBarLay = new QHBoxLayout(m_simpleModeBar);
    simpleBarLay->setContentsMargins(20, 10, 20, 10);
    simpleBarLay->setSpacing(12);
    m_simpleModeHint = new QLabel(QStringLiteral("📁 選擇資料夾，AI 自動幫你整理和搜尋所有檔案"), m_simpleModeBar);
    m_simpleModeHint->setStyleSheet(QStringLiteral("QLabel { color: #94a3b8; font-size: 13px; background: transparent; }"));
    m_btnSimpleFolderPicker = new QPushButton(QStringLiteral("📂 開啟資料夾"), m_simpleModeBar);
    m_btnSimpleAnalyze = new QPushButton(QStringLiteral("⚡ 一鍵分析"), m_simpleModeBar);
    m_btnSimpleAnalyze->setObjectName(QStringLiteral("simpleAnalyzeBtn"));
    m_btnSimpleAnalyze->setEnabled(false);
    connect(m_btnSimpleFolderPicker, &QPushButton::clicked, this, &MainWindow::openFolder);
    connect(m_btnSimpleAnalyze, &QPushButton::clicked, this, &MainWindow::onStartAnalysisClicked);
    simpleBarLay->addWidget(m_simpleModeHint, 1);
    simpleBarLay->addWidget(m_btnSimpleFolderPicker);
    simpleBarLay->addWidget(m_btnSimpleAnalyze);

    workspaceLayout->addWidget(m_workspaceTopBar);
    workspaceLayout->addWidget(m_simpleModeBar);

    setupFourColumnLayout();
    wirePreviewControlSignals();
    workspaceLayout->addWidget(mainSplitter, 1);

    m_mainTabWidget->addTab(m_workspaceTab, tr("核心工作區"));

    connect(m_heroOmnibox, &QLineEdit::textChanged, this, &MainWindow::onHeroOmniboxTextChanged);
    connect(m_heroOmnibox, &QLineEdit::returnPressed, this, &MainWindow::onHeroOmniboxReturnPressed);
    connect(m_btnSemanticSearch, &QPushButton::clicked, this, &MainWindow::onHeroOmniboxReturnPressed);
    connect(m_cmbSearchMode, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &MainWindow::onHeroSearchModeChanged);

    m_graphTab = new QWidget(this);
    m_graphWidget = new GraphWidget(&tagManager, m_graphTab);
    if (!m_graphTab->layout()) {
        QVBoxLayout *layout = new QVBoxLayout(m_graphTab);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(0);
        layout->addWidget(m_graphWidget);
    }
    m_graphWidget->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    m_mainTabWidget->addTab(m_graphTab, tr("關聯圖譜分析"));

    m_taskCenterTab = new QWidget(this);
    auto *tcLayout = new QVBoxLayout(m_taskCenterTab);
    tcLayout->setContentsMargins(12, 12, 12, 12);

    m_taskCenterInnerTabs = new QTabWidget(m_taskCenterTab);
    auto *tcTasksPage = new QWidget(m_taskCenterInnerTabs);
    auto *tcTasksLayout = new QVBoxLayout(tcTasksPage);
    tcTasksLayout->setContentsMargins(0, 0, 0, 0);

    m_taskCenterSplitter = new QSplitter(Qt::Horizontal, tcTasksPage);
    m_taskCenterSplitter->setChildrenCollapsible(false);

    auto *tcLeftPane = new QWidget(m_taskCenterSplitter);
    auto *tcLeftLayout = new QVBoxLayout(tcLeftPane);
    tcLeftLayout->setContentsMargins(0, 0, 8, 0);

    m_taskCenterStatusLabel = new QLabel(tcLeftPane);
    m_taskCenterStatusLabel->setWordWrap(false);
    m_taskCenterStatusLabel->setMinimumHeight(28);
    m_taskCenterStatusLabel->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    tcLeftLayout->addWidget(m_taskCenterStatusLabel);

    m_taskCenterBatchProgress = new QProgressBar(tcLeftPane);
    m_taskCenterBatchProgress->setFixedHeight(36);
    m_taskCenterBatchProgress->setTextVisible(true);
    m_taskCenterBatchProgress->setVisible(false);
    m_taskCenterBatchProgress->setFormat(QStringLiteral("%p%"));
    m_taskCenterBatchProgress->setAlignment(Qt::AlignCenter);
    m_taskCenterBatchProgress->setStyleSheet(QStringLiteral(
        "QProgressBar {"
        "  border: 1px solid rgba(255,255,255,70);"
        "  border-radius: 8px;"
        "  background: rgba(255,255,255,10);"
        "  padding: 2px;"
        "  color: rgba(255,255,255,230);"
        "  font-weight: 600;"
        "}"
        "QProgressBar::chunk {"
        "  background: #2b6cb0;"
        "  border-radius: 6px;"
        "  margin: 0px;"
        "}"));
    tcLeftLayout->addWidget(m_taskCenterBatchProgress);

    m_backgroundLogEdit = new QTextEdit(tcLeftPane);
    m_backgroundLogEdit->setReadOnly(true);
    m_backgroundLogEdit->setAcceptRichText(false);
    m_backgroundLogEdit->setMinimumHeight(72);
    m_backgroundLogEdit->setMaximumHeight(220);
    tcLeftLayout->addWidget(m_backgroundLogEdit, 0);

    auto *tcRightPane = new QWidget(m_taskCenterSplitter);
    auto *tcRightLayout = new QVBoxLayout(tcRightPane);
    tcRightLayout->setContentsMargins(8, 0, 0, 0);

    m_taskCenterRedundancyTree = new QTreeWidget(tcRightPane);
    m_taskCenterRedundancyTree->setColumnCount(1);
    m_taskCenterRedundancyTree->setHeaderHidden(true);
    m_taskCenterRedundancyTree->setTextElideMode(Qt::ElideNone);
    m_taskCenterRedundancyTree->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    m_taskCenterRedundancyTree->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    m_taskCenterRedundancyTree->header()->setStretchLastSection(false);
    m_taskCenterRedundancyTree->header()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    tcRightLayout->addWidget(m_taskCenterRedundancyTree, 1);

    auto *tcBtnRow = new QHBoxLayout();
    m_btnAutoRules = new QPushButton(
        LanguageManager::instance().getText(QStringLiteral("autorules_btn")), tcRightPane);
    m_btnAutoRules->setToolTip(
        LanguageManager::instance().getText(QStringLiteral("autorules_tooltip")));
    connect(m_btnAutoRules, &QPushButton::clicked, this, &MainWindow::openAutoRulesDialog);
    tcBtnRow->addWidget(m_btnAutoRules);

    m_btnRedundancyScan = new QPushButton(
        LanguageManager::instance().getText(QStringLiteral("redundancy_scan_btn")), tcRightPane);
    m_btnRedundancyScan->setToolTip(
        LanguageManager::instance().getText(QStringLiteral("redundancy_scan_tooltip")));
    connect(m_btnRedundancyScan, &QPushButton::clicked, this, &MainWindow::runStandaloneRedundancyScan);
    tcBtnRow->addWidget(m_btnRedundancyScan);

    m_taskCenterCleanBtn = new QPushButton(QStringLiteral("清理勾選檔案"), tcRightPane);
    connect(m_taskCenterCleanBtn, &QPushButton::clicked, this, &MainWindow::onTaskCenterCleanClicked);
    tcBtnRow->addWidget(m_taskCenterCleanBtn);
    tcRightLayout->addLayout(tcBtnRow);

    m_taskCenterSplitter->addWidget(tcLeftPane);
    m_taskCenterSplitter->addWidget(tcRightPane);
    m_taskCenterSplitter->setStretchFactor(0, 22);
    m_taskCenterSplitter->setStretchFactor(1, 78);

    tcTasksLayout->addWidget(m_taskCenterSplitter, 1);
    m_taskCenterInnerTabs->addTab(tcTasksPage, tr("冗餘檔案分析"));

    m_systemLogTab = new QWidget(m_taskCenterInnerTabs);
    auto *logLayout = new QVBoxLayout(m_systemLogTab);
    logLayout->setContentsMargins(8, 8, 8, 8);
    m_demoConsoleLog = new QPlainTextEdit(m_systemLogTab);
    m_demoConsoleLog->setReadOnly(true);
    m_demoConsoleLog->setMaximumBlockCount(800);
    m_demoConsoleLog->setStyleSheet(QStringLiteral(
        "QPlainTextEdit {"
        "  background-color: #0a0a0a;"
        "  color: #ffffff;"
        "  font-family: Menlo, Monaco, 'Courier New', monospace;"
        "  font-size: 11px;"
        "  border: 1px solid rgba(255,255,255,40);"
        "  border-radius: 6px;"
        "  padding: 6px;"
        "}"));
    logLayout->addWidget(m_demoConsoleLog, 1);
    m_taskCenterInnerTabs->addTab(m_systemLogTab, tr("系統日誌"));

    m_correctionLogTab = new QWidget(m_taskCenterInnerTabs);
    auto *correctionLogLayout = new QVBoxLayout(m_correctionLogTab);
    correctionLogLayout->setContentsMargins(8, 8, 8, 8);
    correctionLogLayout->setSpacing(8);
    auto *correctionLogToolbar = new QHBoxLayout();
    m_btnCorrectionLogSelectAll = new QPushButton(QStringLiteral("全部選取"), m_correctionLogTab);
    m_btnCorrectionLogDeselectAll = new QPushButton(QStringLiteral("取消全選"), m_correctionLogTab);
    connect(m_btnCorrectionLogSelectAll, &QPushButton::clicked, this, &MainWindow::onCorrectionLogSelectAllClicked);
    connect(m_btnCorrectionLogDeselectAll, &QPushButton::clicked, this, &MainWindow::onCorrectionLogDeselectAllClicked);
    correctionLogToolbar->addWidget(m_btnCorrectionLogSelectAll);
    correctionLogToolbar->addWidget(m_btnCorrectionLogDeselectAll);
    correctionLogToolbar->addStretch(1);
    correctionLogLayout->addLayout(correctionLogToolbar);

    m_correctionLogTable = new QTableWidget(m_correctionLogTab);
    m_correctionLogTable->setColumnCount(4);
    m_correctionLogTable->setHorizontalHeaderLabels(
        {QStringLiteral("選取"), QStringLiteral("時間"), QStringLiteral("檔案名稱"), QStringLiteral("誤判標籤")});
    m_correctionLogTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_correctionLogTable->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_correctionLogTable->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_correctionLogTable->setAlternatingRowColors(true);
    m_correctionLogTable->verticalHeader()->setVisible(false);
    m_correctionLogTable->horizontalHeader()->setStretchLastSection(false);
    m_correctionLogTable->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    m_correctionLogTable->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    m_correctionLogTable->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    m_correctionLogTable->horizontalHeader()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
    correctionLogLayout->addWidget(m_correctionLogTable, 1);

    auto *correctionLogActions = new QHBoxLayout();
    m_btnDeleteSelectedCorrectionLogs = new QPushButton(QStringLiteral("🗑️ 刪除選取紀錄"), m_correctionLogTab);
    m_btnClearCorrectionLogs = new QPushButton(QStringLiteral("🗑️ 清空糾錯紀錄"), m_correctionLogTab);
    connect(m_btnDeleteSelectedCorrectionLogs, &QPushButton::clicked, this,
            &MainWindow::onDeleteSelectedCorrectionLogsClicked);
    connect(m_btnClearCorrectionLogs, &QPushButton::clicked, this, &MainWindow::onClearCorrectionLogsClicked);
    correctionLogActions->addWidget(m_btnDeleteSelectedCorrectionLogs);
    correctionLogActions->addWidget(m_btnClearCorrectionLogs);
    correctionLogActions->addStretch(1);
    correctionLogLayout->addLayout(correctionLogActions);
    m_taskCenterInnerTabs->addTab(m_correctionLogTab, tr("AI 糾錯紀錄"));

    tcLayout->addWidget(m_taskCenterInnerTabs, 1);
    m_mainTabWidget->addTab(m_taskCenterTab, tr("任務控制中心"));

    m_settingsTab = new QWidget(this);
    auto *settingsLayout = new QVBoxLayout(m_settingsTab);
    settingsLayout->setContentsMargins(16, 16, 16, 16);
    m_settingsPanel = new SettingsPanel(rootPath, m_settingsTab);
    settingsLayout->addWidget(m_settingsPanel);
    connect(m_settingsPanel, &SettingsPanel::settingsApplied, this, &MainWindow::onSettingsPanelApplied);
    connect(m_settingsPanel, &SettingsPanel::clearAiCacheRequested, this, &MainWindow::onWorkspaceClearAiCache);
    connect(m_settingsPanel, &SettingsPanel::clearHashCacheRequested, this, &MainWindow::onWorkspaceClearHashCache);
    connect(m_settingsPanel, &SettingsPanel::factoryResetRequested, this, &MainWindow::onWorkspaceFactoryReset);
    m_mainTabWidget->insertTab(0, m_settingsTab, tr("⚙️ 設定"));

    connect(m_mainTabWidget, &QTabWidget::currentChanged, this, [this](int) {
        if (!m_mainTabWidget) return;
        if (m_graphWidget && m_graphTab && m_mainTabWidget->currentWidget() == m_graphTab) {
            syncGraphWidgetFilterContext();
            m_graphWidget->buildGraph();
        }
        if (m_taskCenterTab && m_mainTabWidget->currentWidget() == m_taskCenterTab) {
            rebuildTaskCenterRedundancyFromMetadata();
        }
    });
    connect(m_taskCenterInnerTabs, &QTabWidget::currentChanged, this, [this](int) {
        if (!m_taskCenterInnerTabs) return;
        if (m_systemLogTab && m_taskCenterInnerTabs->currentWidget() == m_systemLogTab) {
            m_logTabNeedsAttention = false;
            updateSystemLogTabTitle();
        }
        if (m_correctionLogTab && m_taskCenterInnerTabs->currentWidget() == m_correctionLogTab)
            loadCorrectionLogs();
    });

    setupContextMenus();

    // Mode toggle button in the top-right corner of the main tab widget
    m_btnModeToggle = new QPushButton(QStringLiteral("💡 簡易模式"), this);
    m_btnModeToggle->setFlat(true);
    m_btnModeToggle->setCursor(Qt::PointingHandCursor);
    m_btnModeToggle->setToolTip(QStringLiteral("切換簡易 / 專業模式"));
    m_btnModeToggle->setStyleSheet(QStringLiteral(
        "QPushButton { color: #94a3b8; font-size: 12px; background: transparent;"
        "  border: 1px solid #334155; border-radius: 12px; padding: 2px 10px; }"
        "QPushButton:hover { color: #e2e8f0; border-color: #64748b; }"
        "QPushButton:checked { color: #fbbf24; border-color: #fbbf24; background: rgba(251,191,36,0.1); }"));
    m_btnModeToggle->setCheckable(true);
    {
        // Corner: privacy badge (core claim: 100% local, data never leaves) + mode toggle.
        auto *corner = new QWidget(m_mainTabWidget);
        auto *cornerLayout = new QHBoxLayout(corner);
        cornerLayout->setContentsMargins(0, 0, 4, 0);
        cornerLayout->setSpacing(8);
        auto *privacyBadge = new QLabel(
            LanguageManager::instance().getText(QStringLiteral("privacy_badge_label")), corner);
        privacyBadge->setToolTip(
            LanguageManager::instance().getText(QStringLiteral("privacy_badge_tooltip")));
        privacyBadge->setStyleSheet(QStringLiteral(
            "QLabel { color: #4ade80; font-size: 11px; font-weight: 600;"
            " border: 1px solid rgba(74,222,128,0.45); border-radius: 9px; padding: 2px 8px; }"));
        cornerLayout->addWidget(privacyBadge);
        cornerLayout->addWidget(m_btnModeToggle);
        m_mainTabWidget->setCornerWidget(corner, Qt::TopRightCorner);
    }
    connect(m_btnModeToggle, &QPushButton::toggled, this, [this](bool checked) {
        m_simpleModeEnabled = checked;
        applySimpleMode(checked);
        QSettings().setValue(QStringLiteral("ui/simple_mode"), checked);
    });

    loadSimpleModeFromSettings();

    m_dirWatcher = new QFileSystemWatcher(this);
    connect(m_dirWatcher, &QFileSystemWatcher::directoryChanged, this, &MainWindow::onDirectoryChanged);
    m_dirDebounceTimer = new QTimer(this);
    m_dirDebounceTimer->setSingleShot(true);
    m_dirDebounceTimer->setInterval(1000);
    connect(m_dirDebounceTimer, &QTimer::timeout, this, [this]() {
        // If AI/background scan is running, skip notification to avoid disruption.
        const bool busy = (watcher && watcher->isRunning())
                          || (initialScanWatcher && initialScanWatcher->isRunning())
                          || (modelLoadWatcher && modelLoadWatcher->isRunning())
                          || (m_consolidateWatcher && m_consolidateWatcher->isRunning())
                          || m_isBatchMode;
        if (busy) return;
        if (m_semanticSearchUiApplying) return;
        if (m_semanticSearchWatcher && m_semanticSearchWatcher->isRunning()) return;
        if (rootPath.trimmed().isEmpty()) return;

        relinkOrphanedTagsByContentHash();
        scanFiles();
        updateTagList();
        if (m_bgAutoAnalyzeEnabled) {
            ensureRecursiveWatchCoversWorkspace();
        }
    });

    m_bgAutoAnalyzeDebounce = new QTimer(this);
    m_bgAutoAnalyzeDebounce->setSingleShot(true);
    m_bgAutoAnalyzeDebounce->setInterval(2000);
    connect(m_bgAutoAnalyzeDebounce, &QTimer::timeout, this, &MainWindow::onBackgroundAutoAnalyzeDebounce);

    m_scheduleRetryTimer = new QTimer(this);
    m_scheduleRetryTimer->setSingleShot(true);
    connect(m_scheduleRetryTimer, &QTimer::timeout, this, [this]() {
        if (m_isBatchMode && m_timeScheduleEnabled && !m_analysisQueue.isEmpty())
            processNextInQueue();
    });

    loadBackgroundAutoAnalyzeSetting();
    loadAnalysisPreferencesSettings();

    watcher = new QFutureWatcher<SfAnalysisOutcome>(this);
    connect(watcher, &QFutureWatcher<SfAnalysisOutcome>::finished, this, &MainWindow::onAnalysisFinished);
    connect(this, &MainWindow::fileAnalysisFinished, this, &MainWindow::onFileAnalysisFinished,
            Qt::QueuedConnection);

    m_consolidateWatcher = new QFutureWatcher<TagClusterWorkerResult>(this);
    connect(m_consolidateWatcher, &QFutureWatcher<TagClusterWorkerResult>::finished, this, &MainWindow::onTagFolderClustersFinished);

    m_semanticSearchWatcher = new QFutureWatcher<SemanticSearchWorkerResult>(this);
    connect(m_semanticSearchWatcher, &QFutureWatcher<SemanticSearchWorkerResult>::finished, this, &MainWindow::onSemanticSearchFinished);

    m_heroSemanticSpinTimer = new QTimer(this);
    m_heroSemanticSpinTimer->setInterval(120);
    connect(m_heroSemanticSpinTimer, &QTimer::timeout, this, [this]() {
        if (!m_heroSearchBusyChip || !m_heroSearchBusyChip->isVisible()) return;
        m_heroSemanticSpinPhase = (m_heroSemanticSpinPhase + 1) & 3;
        m_heroSearchBusyChip->setPhase(m_heroSemanticSpinPhase);
    });

    m_analysisSpinTimer = new QTimer(this);
    m_analysisSpinTimer->setInterval(130);
    connect(m_analysisSpinTimer, &QTimer::timeout, this, &MainWindow::tickAnalysisSpinner);

    modelLoadWatcher = new QFutureWatcher<bool>(this);
    connect(modelLoadWatcher, &QFutureWatcher<bool>::finished, this, [this]() {
        const bool ok = modelLoadWatcher->result();
        lblStatus->setText(ok ? LanguageManager::instance().getText(QStringLiteral("模型已自動載入 (Model auto-loaded)"))
                              : LanguageManager::instance().getText(QStringLiteral("模型自動載入失敗 (Auto-load failed)")));
    });

    initialScanWatcher = new QFutureWatcher<void>(this);
    connect(initialScanWatcher, &QFutureWatcher<void>::finished, this, &MainWindow::onBackgroundScanFinished);

    m_fileIoPool.setMaxThreadCount(4);
    m_previewWatcher = new QFutureWatcher<SfPreviewContent>(this);
    connect(m_previewWatcher, &QFutureWatcher<SfPreviewContent>::finished, this, &MainWindow::onPreviewLoaded);
    m_relinkWatcher = new QFutureWatcher<SfRelinkResult>(this);
    connect(m_relinkWatcher, &QFutureWatcher<SfRelinkResult>::finished, this, &MainWindow::onRelinkFinished);
    m_nextInQueueTimer = new QTimer(this);
    m_nextInQueueTimer->setSingleShot(true);
    connect(m_nextInQueueTimer, &QTimer::timeout, this, &MainWindow::processNextInQueue);

    m_llamaEngine = new LlamaEngine(this);
    m_llamaEngine->setCancelFlag(&cancelFlag);

    QString initialWorkspace = sfLoadLastWorkspacePath();
    if (initialWorkspace.isEmpty() || !QFileInfo(initialWorkspace).isDir())
        initialWorkspace = QDir::homePath();
    mapsHomeFixAndSetRoot(initialWorkspace);
    navHistory.clear();
    navIndex = -1;
    pushHistory(currentPath);
    fileListMode = FileListMode::PhysicalFolder;
    activeVirtualTag.clear();
    scanFiles();
    refreshFileAndFolderAnalysisIndicators();
    const QString restoredSelection = currentFilePath();
    if (!restoredSelection.isEmpty()) {
        updateTagDisplayForFile(restoredSelection);
        updatePreviewForFile(restoredSelection);
    }
    syncGraphWidgetFilterContext();
    if (m_graphWidget)
        m_graphWidget->buildGraph();

    // Hardware RAM check
    {
        qint64 ramMb = 0;
#if defined(Q_OS_WIN)
        MEMORYSTATUSEX mem;
        mem.dwLength = sizeof(mem);
        if (GlobalMemoryStatusEx(&mem))
            ramMb = static_cast<qint64>(mem.ullTotalPhys >> 20);
#elif defined(Q_OS_DARWIN)
        int64_t memBytes = 0;
        size_t sz = sizeof(memBytes);
        sysctlbyname("hw.memsize", &memBytes, &sz, nullptr, 0);
        ramMb = memBytes >> 20;
#elif defined(Q_OS_LINUX)
        QFile meminfo(QStringLiteral("/proc/meminfo"));
        if (meminfo.open(QIODevice::ReadOnly)) // first line: "MemTotal:  16318480 kB"
            ramMb = meminfo.readLine().simplified().split(' ').value(1).toLongLong() / 1024;
#endif
        if (ramMb > 0 && ramMb < 4096) {
            QMessageBox::warning(this, QStringLiteral("硬體需求警告"),
                QStringLiteral("偵測到系統記憶體僅 %1 MB（< 4 GB）。\n"
                               "AI 推論需要至少 4 GB RAM，建議 8 GB 以上。\n"
                               "程式仍可啟動，但模型載入或推論可能失敗或極慢。")
                    .arg(ramMb));
        }
    }

    const QString modelPath = resolveModelPath();
    if (!QFile::exists(modelPath)) {
        lblStatus->setText(LanguageManager::instance()
                               .getText(QStringLiteral("❌ 找不到模型: %1（請確認 assets/models/chat_model.gguf）"))
                               .arg(modelPath));
        // First-run path: offer to download the recommended models instead of
        // sending the user to HuggingFace by hand.
        QTimer::singleShot(400, this, [this]() {
            auto &lm = LanguageManager::instance();
            const auto answer = QMessageBox::question(
                this, lm.getText(QStringLiteral("model_dl_title")),
                lm.getText(QStringLiteral("model_dl_offer_body")),
                QMessageBox::Yes | QMessageBox::No, QMessageBox::Yes);
            if (answer != QMessageBox::Yes)
                return;
            ModelDownloadDialog dlg(PathUtils::modelDownloadDir(), this);
            dlg.exec();
            if (dlg.downloadedLlmPath().isEmpty())
                return;
            const QString newModel = dlg.downloadedLlmPath();
            lblStatus->setText(lm.getText(QStringLiteral("正在自動載入模型… %1")).arg(newModel));
            modelLoadWatcher->setFuture(QtConcurrent::run(
                [this, newModel]() { return m_llamaEngine->loadModel(newModel.toStdString()); }));
        });
    } else {
        lblStatus->setText(LanguageManager::instance().getText(QStringLiteral("正在自動載入模型… %1")).arg(modelPath));
        modelLoadWatcher->setFuture(QtConcurrent::run([this, modelPath]() {
            return m_llamaEngine->loadModel(modelPath.toStdString());
        }));
    }

    resize(1400, 900);
    setWindowTitle(QStringLiteral("Smart File Organizer"));

    connect(&LanguageManager::instance(), &LanguageManager::languageChanged, this, [this]() { updateAllTexts(); });
    updateAllTexts();
    installDemoConsoleLogHandler();

    if (btnPhysicalArchive) {
        disconnect(btnPhysicalArchive, nullptr, nullptr, nullptr);
        connect(btnPhysicalArchive, &QPushButton::clicked, this, [this]() { executePhysicalArchive(); });
    }

    // Show empty state if no files loaded, and first-run card on fresh install
    QTimer::singleShot(200, this, [this]() {
        if (!fileList || fileList->count() == 0)
            showEmptyStatePage();
        updateNextStepHint();
        showFirstRunCard();
    });
}

void MainWindow::relinkOrphanedTagsByContentHash()
{
    const quint64 epoch = static_cast<quint64>(m_workspaceEpoch.load(std::memory_order_acquire));
    if (m_relinkActive && m_relinkEpoch == epoch) {
        m_relinkAgain = true; // the folder changed while it was being searched
        return;
    }
    m_relinkActive = false;
    m_relinkAgain = false;
    if (rootPath.trimmed().isEmpty())
        return;

    m_relinkActive = true;
    m_relinkEpoch = epoch;
    const QString rootClean = QDir::cleanPath(rootPath);
    m_relinkWatcher->setFuture(QtConcurrent::run(&m_fileIoPool, [this, epoch, rootClean]() {
        const auto stale = [this, epoch]() {
            return static_cast<quint64>(m_workspaceEpoch.load(std::memory_order_acquire)) != epoch;
        };
        SfRelinkResult out;
        out.workspaceEpochAtSubmit = epoch;

        // Orphans: tagged paths that vanished from disk but have a persisted content hash.
        QHash<QString, QString> orphanHashToPath;
        std::vector<QString> tagged;
        {
            QMutexLocker locker(&tagMutex);
            tagged = tagManager.taggedFilePaths();
        }
        for (const QString &p : tagged) {
            if (stale())
                return out;
            const QString clean = QDir::cleanPath(p);
            if (!sfAbsolutePathUnderWorkspaceRoot(clean, rootClean) || QFile::exists(clean))
                continue;
            QMutexLocker locker(&tagMutex);
            const QString hx = tagManager.fileContentHash(clean);
            if (!hx.isEmpty())
                orphanHashToPath.insert(hx, clean);
        }
        if (orphanHashToPath.isEmpty())
            return out;

        // Newcomers: untagged on-disk files; hash until every orphan is matched.
        const auto hasTags = [this](const QString &path) {
            QMutexLocker locker(&tagMutex);
            return !tagManager.getTags(path).empty();
        };
        out.moves = SafeFileOps::findMovedFiles(rootClean, orphanHashToPath, hasTags, stale);
        return out;
    }));
}

void MainWindow::onRelinkFinished()
{
    m_relinkActive = false;
    const SfRelinkResult res = m_relinkWatcher->result();
    if (res.workspaceEpochAtSubmit != static_cast<quint64>(m_workspaceEpoch.load(std::memory_order_acquire)))
        return;

    int relinked = 0;
    for (const auto &[oldPath, cand] : res.moves) {
        if (QFile::exists(oldPath) || !QFileInfo(cand).isFile())
            continue; // moved again or put back since
        {
            QMutexLocker locker(&tagMutex);
            if (tagManager.fileContentHash(oldPath).isEmpty())
                continue; // the record was cleared or relocated since
            const std::vector<QString> addedMeanwhile = tagManager.getTags(cand);
            tagManager.relocateFilePath(oldPath, cand, false);
            for (const QString &t : addedMeanwhile)
                tagManager.addTag(cand, t, false);
        }
        if (m_aiSummaryByPath.contains(oldPath))
            m_aiSummaryByPath.insert(cand, m_aiSummaryByPath.take(oldPath));
        if (m_lowConfidencePaths.remove(oldPath))
            m_lowConfidencePaths.insert(cand);
        ++relinked;
        qDebug() << "relinkOrphanedTags: re-attached tags" << oldPath << "->" << cand;
    }

    if (relinked > 0) {
        {
            QMutexLocker locker(&tagMutex);
            tagManager.saveTags();
        }
        logToUI(LanguageManager::instance()
                    .getText(QStringLiteral("tags_relinked_notice"))
                    .arg(relinked));
        if (!m_semanticSearchWatcher->isRunning())
            scanFiles();
        updateTagList();
    }

    if (m_relinkAgain)
        relinkOrphanedTagsByContentHash();
    // A file clicked while the search ran (see enqueuePriorityAnalyzeForFileIfNeeded).
    if (!m_relinkActive && !m_isBatchMode && m_activeAnalysisWorkers == 0
        && !m_pendingPrioritySingleFile.isEmpty()) {
        enqueuePriorityAnalyzeForFileIfNeeded(std::exchange(m_pendingPrioritySingleFile, QString()));
        refreshCurrentAnalysisTargetUi();
    }
}

void MainWindow::onDirectoryChanged(const QString &path) {
    const QString clean = QDir::cleanPath(path);
    if (clean.contains(QStringLiteral("/.smartfile")) || clean.contains(QStringLiteral("\\.smartfile"))
        || clean.contains(QStringLiteral("_冗餘檔案待處理區"))) {
        return;
    }
    m_lastDirChangePath = path;
    if (m_dirDebounceTimer) {
        m_dirDebounceTimer->start();
    } else {
        QTimer::singleShot(1000, this, [this]() {
            if (rootPath.trimmed().isEmpty()) return;
            scanFiles();
            updateTagList();
        });
    }

}

void MainWindow::openSettings() {
    if (m_settingsPanel)
        m_settingsPanel->setRootPath(rootPath);
    if (m_mainTabWidget && m_settingsTab)
        m_mainTabWidget->setCurrentWidget(m_settingsTab);
}

void MainWindow::loadAnalysisPreferencesSettings()
{
    QSettings s;
    const int ideal = qMax(1, QThread::idealThreadCount());
    m_aiConcurrencyLimit = qBound(1, s.value(QStringLiteral("ai/concurrency_limit"), 2).toInt(), ideal);
    m_o1CacheBypassEnabled =
        s.value(QStringLiteral("analysis/enable_o1_cache_bypass"), true).toBool();
    m_timeScheduleEnabled = s.value(QStringLiteral("analysis/enable_time_schedule"), false).toBool();
    m_scheduleStartTime = s.value(QStringLiteral("analysis/schedule_start_time"), QTime(2, 0)).toTime();
    m_scheduleEndTime = s.value(QStringLiteral("analysis/schedule_end_time"), QTime(6, 0)).toTime();
    applyAnalysisConcurrencyLimit(m_aiConcurrencyLimit);
}

void MainWindow::applyAnalysisConcurrencyLimit(int limit)
{
    const int ideal = qMax(1, QThread::idealThreadCount());
    m_aiConcurrencyLimit = qBound(1, limit, ideal);
    QThreadPool::globalInstance()->setMaxThreadCount(m_aiConcurrencyLimit);
}

bool MainWindow::isWithinAnalysisSchedule() const
{
    if (!m_timeScheduleEnabled)
        return true;

    const QTime now = QTime::currentTime();
    const QTime start = m_scheduleStartTime;
    const QTime end = m_scheduleEndTime;
    if (start <= end)
        return now >= start && now <= end;
    return now >= start || now <= end;
}

void MainWindow::scheduleBackgroundAnalysisRetry()
{
    if (!m_scheduleRetryTimer)
        return;
    if (m_scheduleRetryTimer->isActive())
        return;
    m_scheduleRetryTimer->start(60 * 1000);
}

void MainWindow::onSettingsPanelApplied() {
    updateAllTexts();
    loadAnalysisPreferencesSettings();
    loadBackgroundAutoAnalyzeSetting();

    if (!m_settingsPanel)
        return;

    const QString newModelPath = m_settingsPanel->modelPath();
    if (newModelPath.isEmpty())
        return;

    if (watcher && watcher->isRunning())
        cancelFlag.store(true);

    lblStatus->setText(LanguageManager::instance().getText(QStringLiteral("正在載入新模型… %1")).arg(newModelPath));
    QFuture<SfAnalysisOutcome> analysis = watcher->future();
    QFuture<bool> previousLoad = modelLoadWatcher->future();
    modelLoadWatcher->setFuture(QtConcurrent::run([this, newModelPath, analysis, previousLoad]() mutable {
        analysis.waitForFinished();
        previousLoad.waitForFinished();
        return m_llamaEngine->loadModel(newModelPath.toStdString());
    }));
}

void MainWindow::onWorkspaceClearAiCache()
{
    if (watcher && watcher->isRunning()) {
        QMessageBox::warning(this,
                             QStringLiteral("Smartflie"),
                             LanguageManager::instance().getText(QStringLiteral("workspace_clear_busy")));
        return;
    }
    {
        QMutexLocker locker(&tagMutex);
        tagManager.clearAiTagsAndSummaries(true);
    }
    m_aiSummaryByPath.clear();
    m_analysisByContentHash.clear();
    if (m_aiSummaryEdit) m_aiSummaryEdit->clear();
    updateTagList();
    scanFiles();
    const QString fp = currentFilePath();
    if (!fp.isEmpty()) {
        updateTagDisplayForFile(fp);
        updatePreviewForFile(fp);
    }
    lblStatus->setText(LanguageManager::instance().getText(QStringLiteral("workspace_clear_ai_done")));
}

void MainWindow::onWorkspaceClearHashCache()
{
    if (watcher && watcher->isRunning()) {
        QMessageBox::warning(this,
                             QStringLiteral("Smartflie"),
                             LanguageManager::instance().getText(QStringLiteral("workspace_clear_busy")));
        return;
    }
    {
        QMutexLocker locker(&tagMutex);
        tagManager.clearHashCaches(true);
    }
    m_analysisByContentHash.clear();
    m_aiSummaryByPath.clear();
    if (m_aiSummaryEdit) m_aiSummaryEdit->clear();
    updateTagList();
    scanFiles();
    const QString fp = currentFilePath();
    if (!fp.isEmpty()) {
        updateTagDisplayForFile(fp);
        updatePreviewForFile(fp);
    }
    lblStatus->setText(LanguageManager::instance().getText(QStringLiteral("workspace_clear_hash_done")));
}

void MainWindow::onWorkspaceFactoryReset()
{
    if (m_isBatchMode) {
        QMessageBox::warning(this,
                             QStringLiteral("Smartflie"),
                             LanguageManager::instance().getText(QStringLiteral("workspace_factory_stop_batch")));
        return;
    }
    if (watcher && watcher->isRunning()) {
        QMessageBox::warning(this,
                             QStringLiteral("Smartflie"),
                             LanguageManager::instance().getText(QStringLiteral("workspace_clear_busy")));
        return;
    }
    if (rootPath.trimmed().isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("Smartflie"), QStringLiteral("尚未開啟工作區。"));
        return;
    }

    tagManager.factoryResetWorkspaceData();
    if (!rootPath.trimmed().isEmpty()) {
        tagManager.loadTags(rootPath.toStdString());
        tagManager.repairMalformedTagKeys();
    }
    loadCorrectionLogs();

    m_aiSummaryByPath.clear();
    m_analysisByContentHash.clear();
    m_pendingResults.clear();
    m_analysisQueue.clear();
    m_batchHashToPaths.clear();
    m_batchNameConflictPaths.clear();
    m_currentAnalyzingFile.clear();

    if (m_aiSummaryEdit) m_aiSummaryEdit->clear();
    activeVirtualTag.clear();
    fileListMode = FileListMode::PhysicalFolder;
    if (cmbTagFilter) cmbTagFilter->setCurrentIndex(0);

    updateTagList();
    scanFiles();
    if (m_mainTabWidget && m_workspaceTab) m_mainTabWidget->setCurrentWidget(m_workspaceTab);
    syncGraphWidgetFilterContext();
    if (m_graphWidget)
        m_graphWidget->buildGraph();
    lblStatus->setText(LanguageManager::instance().getText(QStringLiteral("workspace_factory_done")));
}

void MainWindow::updateAllTexts() {
    auto &lm = LanguageManager::instance();

    if (m_btnRedundancyScan && m_btnRedundancyScan->isEnabled()) {
        m_btnRedundancyScan->setText(lm.getText(QStringLiteral("redundancy_scan_btn")));
        m_btnRedundancyScan->setToolTip(lm.getText(QStringLiteral("redundancy_scan_tooltip")));
    }
    if (m_btnAutoRules) {
        m_btnAutoRules->setText(lm.getText(QStringLiteral("autorules_btn")));
        m_btnAutoRules->setToolTip(lm.getText(QStringLiteral("autorules_tooltip")));
    }
    if (m_btnPauseBatchAnalyze) {
        m_btnPauseBatchAnalyze->setText(lm.getText(
            m_batchPaused ? QStringLiteral("batch_resume_label") : QStringLiteral("batch_pause_label")));
        m_btnPauseBatchAnalyze->setToolTip(lm.getText(QStringLiteral("batch_pause_tooltip")));
    }
    if (m_mainTabWidget && m_workspaceTab) m_mainTabWidget->setTabText(m_mainTabWidget->indexOf(m_workspaceTab), lm.getText(QStringLiteral("tab_workspace")));
    if (m_mainTabWidget && m_graphTab) m_mainTabWidget->setTabText(m_mainTabWidget->indexOf(m_graphTab), lm.getText(QStringLiteral("tab_graph")));
    if (m_mainTabWidget && m_settingsTab) {
        m_mainTabWidget->setTabText(m_mainTabWidget->indexOf(m_settingsTab),
                                    lm.getText(QStringLiteral("toolbar_settings")));
    }

    m_llamaEngine->setOutputLanguage(lm.language() == LanguageManager::Language::EN_US ? QStringLiteral("en_US")
                                                                                   : QStringLiteral("zh_TW"));

    if (m_btnModeToggle)
        m_btnModeToggle->setText(m_simpleModeEnabled ? QStringLiteral("🔬 專業模式") : QStringLiteral("💡 簡易模式"));
    if (m_btnSimpleFolderPicker)
        m_btnSimpleFolderPicker->setText(QStringLiteral("📂 ") + lm.getText(QStringLiteral("open_folder")));
    if (m_btnSimpleAnalyze)
        m_btnSimpleAnalyze->setText(QStringLiteral("⚡ ") + lm.getText(QStringLiteral("btn_start_analysis")));

    if (btnAnalyzeFile) btnAnalyzeFile->setText(lm.getText(QStringLiteral("btn_analyze")));
    if (btnCancelAnalysis) btnCancelAnalysis->setText(lm.getText(QStringLiteral("btn_cancel")));
    if (btnAutoMergeTags) {
        const QString normalText = lm.getText(QStringLiteral("btn_ai_tag_folders"));
        const QString busyText = lm.getText(QStringLiteral("AI 思考中…"));
        btnAutoMergeTags->setText(m_isConsolidatingTags ? busyText : normalText);
        btnAutoMergeTags->setEnabled(!m_isConsolidatingTags);
    }
    if (m_btnAssignForceCategory)
        m_btnAssignForceCategory->setText(lm.getText(QStringLiteral("btn_assign_force_category")));
    if (m_btnAiTagCorrect)
        m_btnAiTagCorrect->setText(lm.getText(QStringLiteral("btn_rlhf_tag_correct")));
    rebuildForceCategoryCombo();
    if (btnPhysicalArchive) btnPhysicalArchive->setText(lm.getText(QStringLiteral("btn_physical_archive")));
    if (btnUndoPhysicalArchive) btnUndoPhysicalArchive->setText(lm.getText(QStringLiteral("btn_undo_archive")));
    if (m_lblPhysicalArchiveWarning) {
        m_lblPhysicalArchiveWarning->setText(
            lm.getText(QStringLiteral("physical_archive_ui_warning")));
    }
    if (lblTagLibraryTitle) lblTagLibraryTitle->setText(QStringLiteral("🏷️ %1").arg(lm.getText(QStringLiteral("標籤庫"))));
    if (chkRecursive) chkRecursive->setText(lm.getText(QStringLiteral("包含子資料夾")));
    if (lblFolderTreeTitle) lblFolderTreeTitle->setText(QStringLiteral("🗂️ %1").arg(lm.getText(QStringLiteral("資料夾樹"))));
    if (lblFileListTitle) lblFileListTitle->setText(QStringLiteral("📂 %1").arg(lm.getText(QStringLiteral("檔案清單"))));
    updateBackgroundStatusLabel();
    if (lblPreviewTitle) lblPreviewTitle->setText(QStringLiteral("👁️ %1").arg(lm.getText(QStringLiteral("預覽與控制"))));
    if (lblPreviewImage) {
        // Only update the default placeholder text
        if (lblPreviewImage->text().contains(QStringLiteral("選擇檔案以預覽"))
            || lblPreviewImage->text().contains(QStringLiteral("Select a file to preview"))) {
            lblPreviewImage->setText(lm.getText(QStringLiteral("選擇檔案以預覽")));
        }
    }
    if (m_previewTabWidget && m_previewTagTab) {
        m_previewTabWidget->setTabText(m_previewTabWidget->indexOf(m_previewTagTab), lm.getText(QStringLiteral("標籤管理")));
    }
    if (m_previewTabWidget && m_previewOpsTab) {
        m_previewTabWidget->setTabText(m_previewTabWidget->indexOf(m_previewOpsTab), lm.getText(QStringLiteral("檔案操作")));
    }
    if (m_mainTabWidget && m_taskCenterTab) {
        m_mainTabWidget->setTabText(m_mainTabWidget->indexOf(m_taskCenterTab),
                                    lm.getText(QStringLiteral("tab_task_center")));
    }
    if (m_taskCenterInnerTabs) {
        const int tasksIdx = 0;
        if (m_taskCenterInnerTabs->count() > tasksIdx)
            m_taskCenterInnerTabs->setTabText(tasksIdx, lm.getText(QStringLiteral("task_center_subtab_batch")));
        updateSystemLogTabTitle();
        if (m_correctionLogTab) {
            const int corrIdx = m_taskCenterInnerTabs->indexOf(m_correctionLogTab);
            if (corrIdx >= 0)
                m_taskCenterInnerTabs->setTabText(corrIdx, lm.getText(QStringLiteral("tab_correction_logs")));
        }
    }
    if (m_correctionLogTable) {
        const QStringList headers = {lm.getText(QStringLiteral("correction_log_col_select")),
                                     lm.getText(QStringLiteral("correction_log_col_timestamp")),
                                     lm.getText(QStringLiteral("correction_log_col_file")),
                                     lm.getText(QStringLiteral("correction_log_col_tag"))};
        m_correctionLogTable->setHorizontalHeaderLabels(headers);
    }
    if (m_btnCorrectionLogSelectAll)
        m_btnCorrectionLogSelectAll->setText(lm.getText(QStringLiteral("btn_correction_log_select_all")));
    if (m_btnCorrectionLogDeselectAll)
        m_btnCorrectionLogDeselectAll->setText(lm.getText(QStringLiteral("btn_correction_log_deselect_all")));
    if (m_btnDeleteSelectedCorrectionLogs)
        m_btnDeleteSelectedCorrectionLogs->setText(lm.getText(QStringLiteral("btn_delete_selected_correction_logs")));
    if (m_btnClearCorrectionLogs)
        m_btnClearCorrectionLogs->setText(lm.getText(QStringLiteral("btn_clear_correction_logs")));
    if (m_backgroundLogEdit) {
        m_backgroundLogEdit->setPlaceholderText(lm.getText(QStringLiteral("bg_log_placeholder")));
    }
    if (m_taskCenterCleanBtn) {
        m_taskCenterCleanBtn->setText(lm.getText(QStringLiteral("task_center_clean_selected")));
    }

    if (cmbSort) {
        const int idx = cmbSort->currentIndex();
        cmbSort->blockSignals(true);
        cmbSort->clear();
        cmbSort->addItem(lm.getText(QStringLiteral("依名稱")));
        cmbSort->addItem(lm.getText(QStringLiteral("依日期")));
        cmbSort->addItem(lm.getText(QStringLiteral("依大小")));
        cmbSort->setCurrentIndex(std::max(0, idx));
        cmbSort->blockSignals(false);
    }
    if (m_cmbSearchMode) {
        const int idx = m_cmbSearchMode->currentIndex();
        m_cmbSearchMode->blockSignals(true);
        m_cmbSearchMode->clear();
        if (lm.language() == LanguageManager::Language::EN_US) {
            m_cmbSearchMode->addItem(QStringLiteral("Scope: Current folder (keyword)"), HeroSearchScope_LocalFolder);
            m_cmbSearchMode->addItem(QStringLiteral("Scope: Workspace (AI semantic)"), HeroSearchScope_GlobalSemantic);
        } else {
            m_cmbSearchMode->addItem(QStringLiteral("索引: 當前資料夾（關鍵字）"), HeroSearchScope_LocalFolder);
            m_cmbSearchMode->addItem(QStringLiteral("索引: 全域知識庫（AI 語意）"), HeroSearchScope_GlobalSemantic);
        }
        m_cmbSearchMode->setCurrentIndex(qBound(0, idx, m_cmbSearchMode->count() - 1));
        m_cmbSearchMode->blockSignals(false);
    }
    if (m_heroOmnibox) {
        const bool global =
            m_cmbSearchMode && m_cmbSearchMode->currentData().toInt() == HeroSearchScope_GlobalSemantic;
        if (lm.language() == LanguageManager::Language::EN_US) {
            if (global) {
                m_heroOmnibox->setPlaceholderText(QStringLiteral(
                    "Describe what to find across the workspace; press Search or Enter to run AI semantic retrieval…"));
            } else {
                m_heroOmnibox->setPlaceholderText(QStringLiteral(
                    "Filter files in the current folder by name, path, or tag text…"));
            }
        } else {
            if (global) {
                m_heroOmnibox->setPlaceholderText(QStringLiteral(
                    "描述要在整個工作區尋找的內容；按「搜尋」或 Enter 觸發 AI 語意檢索…"));
            } else {
                m_heroOmnibox->setPlaceholderText(QStringLiteral(
                    "依檔名、路徑或標籤文字即時篩選「當前資料夾」檔案…"));
            }
        }
    }
    if (m_btnSemanticSearch) {
        m_btnSemanticSearch->setText(lm.language() == LanguageManager::Language::EN_US ? QStringLiteral("🔍 Search")
                                                                                        : QStringLiteral("🔍 搜尋"));
    }

    refreshWorkspacePickerTitle();

    // Re-render tag list display names (system tags need presentation translation)
    if (m_tagTabWidget && m_systemTagListWidget && m_aiTagTreeWidget) {
        m_tagTabWidget->setTabText(m_tagTabWidget->indexOf(m_systemTagListWidget),
                                   lm.getText(QStringLiteral("副檔名分類")));
        m_tagTabWidget->setTabText(m_tagTabWidget->indexOf(m_aiTagTreeWidget),
                                   lm.getText(QStringLiteral("預設標籤分類 (18大類)")));
    }

    auto refreshTagLibraryList = [&](QListWidget *activeList) {
        if (!activeList) return;
        const QString allFilesText = lm.getText(QStringLiteral("All Files"));
        if (activeList->count() > 0) {
            auto *it0 = activeList->item(0);
            if (it0 && it0->data(Qt::UserRole).toString() == QStringLiteral("ALL")) {
                it0->setText(allFilesText);
            }
        }
        for (int i = 0; i < activeList->count(); ++i) {
            auto *it = activeList->item(i);
            if (!it) continue;
            const QString role = it->data(Qt::UserRole).toString();
            if (role == QStringLiteral("ALL")) continue;
            const int n = it->data(Qt::UserRole + 1).toInt();
            const QString canon = normalizeDisplayTag(role);
            const QString baseZh = it->data(Qt::UserRole + 2).toString();
            const QString emoji = systemTagEmojiPrefix(canon);
            QString displayName = baseZh.isEmpty()
                                      ? canon
                                      : QStringLiteral("%1 %2").arg(emoji, lm.getText(baseZh));
            displayName = displayName.trimmed();
            it->setText(QStringLiteral("%1 (%2)").arg(displayName).arg(n));
        }
    };
    auto refreshAiTagTreeLabels = [&](QTreeWidget *tree) {
        if (!tree) return;
        const QString allFilesText = lm.getText(QStringLiteral("All Files"));
        std::function<void(QTreeWidgetItem *)> walk;
        walk = [&](QTreeWidgetItem *node) {
            if (!node) return;
            const QString role = node->data(0, Qt::UserRole).toString();
            if (role == QStringLiteral("ALL")) {
                node->setText(0, allFilesText);
            } else if (node->data(0, Qt::UserRole + 3).toInt() == 1
                       && role.startsWith(QStringLiteral("SF_DRAWER:"))) {
                const QString drawerBracketKey = role.mid(QStringLiteral("SF_DRAWER:").size());
                const int n = node->data(0, Qt::UserRole + 1).toInt();
                node->setText(0, QStringLiteral("(%1) %2").arg(n).arg(aiTagLabelForTreeDisplay(drawerBracketKey)));
            } else if (!role.isEmpty()) {
                const int n = node->data(0, Qt::UserRole + 1).toInt();
                const QString canon = normalizeDisplayTag(role);
                const QString baseZh = node->data(0, Qt::UserRole + 2).toString();
                const QString displayName = aiTagLabelForTreeDisplay(baseZh.isEmpty()
                                                                          ? canon
                                                                          : QStringLiteral("%1 %2")
                                                                                .arg(systemTagEmojiPrefix(canon),
                                                                                     lm.getText(baseZh)));
                node->setText(0, QStringLiteral("(%1) %2").arg(n).arg(displayName));
            }
            for (int i = 0; i < node->childCount(); ++i) walk(node->child(i));
        };
        for (int i = 0; i < tree->topLevelItemCount(); ++i) walk(tree->topLevelItem(i));
    };
    refreshTagLibraryList(m_systemTagListWidget);
    refreshAiTagTreeLabels(m_aiTagTreeWidget);

    if (cmbTagFilter && cmbTagFilter->count() > 0) {
        cmbTagFilter->setItemText(0, lm.getText(QStringLiteral("All Files")));
    }

    if (m_previewInsightTabWidget && m_previewAiSuggestTab && m_previewAiSummaryTab) {
        m_previewInsightTabWidget->setTabText(m_previewInsightTabWidget->indexOf(m_previewAiSummaryTab),
                                              lm.getText(QStringLiteral("摘要")));
        m_previewInsightTabWidget->setTabText(m_previewInsightTabWidget->indexOf(m_previewAiSuggestTab),
                                              lm.getText(QStringLiteral("標籤建議")));
    }
    if (lblStatus) {
        const QString zh = QStringLiteral("狀態: 就緒");
        const QString en = QStringLiteral("Status: Ready");
        if (lblStatus->text() == zh || lblStatus->text() == en) {
            lblStatus->setText(QStringLiteral("%1: %2").arg(lm.getText(QStringLiteral("狀態")), lm.getText(QStringLiteral("就緒"))));
        }
    }


    if (btnLoadMore) {
        btnLoadMore->setText(QStringLiteral("%1 (%2)")
                                 .arg(lm.getText(QStringLiteral("載入更多")))
                                 .arg(BATCH_SIZE));
    }
    if (btnLoadAll) {
        btnLoadAll->setText(lm.getText(QStringLiteral("載入全部")));
    }

    if (btnStopBatchAnalyze) btnStopBatchAnalyze->setText(lm.getText(QStringLiteral("停止")));
    if (m_btnRestartBackgroundAnalyze)
        m_btnRestartBackgroundAnalyze->setText(lm.getText(QStringLiteral("btn_restart_bg_analyze")));

    syncBatchAnalyzeButtonLabel();
    refreshCurrentAnalysisTargetUi();

    if (m_aiSummaryEdit) {
        m_aiSummaryEdit->setPlaceholderText(lm.getText(QStringLiteral("尚未分析")));
    }

    if (m_settingsPanel)
        m_settingsPanel->applyLocalizedTexts();

    updateStartAnalysisButtonUi();
}

MainWindow::~MainWindow()
{
    stopSummaryTypewriter();
    if (g_mainWindowForDemoLog.data() == this)
        g_mainWindowForDemoLog = nullptr;
    if (g_prevQtMsgHandler) {
        qInstallMessageHandler(g_prevQtMsgHandler);
        g_prevQtMsgHandler = nullptr;
    }

    // Workers use this window's members: tell them to stop, then wait before tearing down.
    cancelFlag.store(true, std::memory_order_release);
    m_workspaceEpoch.fetch_add(1, std::memory_order_acq_rel);
    m_previewRequest.fetch_add(1, std::memory_order_acq_rel);
    m_fileIoPool.waitForDone();
    QThreadPool::globalInstance()->waitForDone();
    delete m_llamaEngine;
    m_llamaEngine = nullptr;
    delete m_embeddingEngine;
    m_embeddingEngine = nullptr;
}

void MainWindow::onBackgroundScanProgress() {
    updateTagListCountsOnly();
}

void MainWindow::onBackgroundScanFinished() {
    if (cancelFlag.load(std::memory_order_acquire)) {
        updateStartAnalysisButtonUi();
        return;
    }
    if (static_cast<quint64>(m_workspaceEpoch.load(std::memory_order_acquire)) != m_manualAnalysisPrepEpoch) {
        updateStartAnalysisButtonUi();
        return;
    }

    m_analysisByContentHash.clear();
    {
        QMutexLocker locker(&tagMutex);
        tagManager.exportHashAnalysisCache(&m_analysisByContentHash);
    }

    QStringList paths;
    collectUnanalyzedPathsFromWorkspace(0, &paths);
    updateTagList();
    startWorkspaceAnalysisQueue(paths);
    updateStartAnalysisButtonUi();
}

void MainWindow::haltInFlightAnalysisWork()
{
    const bool wasBusy = m_isAnalysisRunning || m_isBatchMode || (watcher && watcher->isRunning())
                         || (initialScanWatcher && initialScanWatcher->isRunning());
    if (!wasBusy && m_analysisQueue.isEmpty())
        return;

    cancelFlag.store(true, std::memory_order_release);
    m_analysisQueue.clear();
    m_pendingResults.clear();
    m_pendingPrioritySingleFile.clear();
    m_isBatchMode = false;
    m_totalBatchSize = 0;
    m_batchCompletedCount = 0;
    m_batchHashToPaths.clear();
    m_batchNameConflictPaths.clear();
    m_batchTriggeredByBackgroundAuto = false;
    m_currentAnalyzingFile.clear();
    m_backgroundAnalyzeFolderLabel.clear();
    m_showRestartBackgroundPrompt = false;
    if (m_btnRestartBackgroundAnalyze)
        m_btnRestartBackgroundAnalyze->setVisible(false);
    if (m_bgAutoAnalyzeDebounce)
        m_bgAutoAnalyzeDebounce->stop();
    stopAnalysisSpinner();
    setUiBusy(false);
    m_analysisUiWorkActive = false;
    if (m_scheduleRetryTimer)
        m_scheduleRetryTimer->stop();
    if (btnStopBatchAnalyze)
        btnStopBatchAnalyze->setEnabled(false);
        m_batchPaused = false;
        if (m_btnPauseBatchAnalyze) {
            m_btnPauseBatchAnalyze->setEnabled(false);
            m_btnPauseBatchAnalyze->setText(
                LanguageManager::instance().getText(QStringLiteral("batch_pause_label")));
        }
    if (btnBatchAnalyze)
        btnBatchAnalyze->setEnabled(true);
    if (btnAnalyzeFile)
        btnAnalyzeFile->setEnabled(!currentFilePath().isEmpty());
    syncBatchAnalyzeButtonLabel();
    updateBackgroundStatusLabel();
    syncBatchProgressBars();
    clearAnalysisWorkFlagsAndSyncUi();
    unlockUI();
    updateStartAnalysisButtonUi();
}

void MainWindow::updateStartAnalysisButtonUi()
{
    if (!m_btnStartAnalysis)
        return;
    const bool busy = (initialScanWatcher && initialScanWatcher->isRunning()) || m_isBatchMode
                      || (watcher && watcher->isRunning());
    auto &lm = LanguageManager::instance();
    m_btnStartAnalysis->setText(busy ? lm.getText(QStringLiteral("btn_stop_analysis"))
                                   : lm.getText(QStringLiteral("btn_start_ai_analysis")));
    m_btnStartAnalysis->setEnabled(busy || !rootPath.trimmed().isEmpty());
}

void MainWindow::startWorkspaceAnalysisQueue(const QStringList &paths)
{
    if (m_isBatchMode || (watcher && watcher->isRunning()))
        return;
    if (paths.isEmpty()) {
        lblStatus->setText(QStringLiteral("找不到需 AI 分析的檔案"));
        updateStartAnalysisButtonUi();
        return;
    }
    if (!m_llamaEngine || !m_llamaEngine->isModelLoaded()) {
        if (modelLoadWatcher && modelLoadWatcher->isRunning())
            modelLoadWatcher->future().waitForFinished();
        if (!m_llamaEngine || !m_llamaEngine->isModelLoaded()) {
            const QString modelPath = resolveModelPath();
            if (m_llamaEngine && QFile::exists(modelPath))
                m_llamaEngine->loadModel(modelPath.toStdString());
        }
    }
    if (!m_llamaEngine || !m_llamaEngine->isModelLoaded()) {
        lblStatus->setText(
            LanguageManager::instance().getText(QStringLiteral("模型自動載入失敗 (Auto-load failed)")));
        updateStartAnalysisButtonUi();
        return;
    }

    logToUI(QStringLiteral("Global analysis started (%1 file(s)).").arg(paths.size()));
    startAnalysisQueue(paths, false);
}

void MainWindow::onStartAnalysisClicked()
{
    const bool busy = (initialScanWatcher && initialScanWatcher->isRunning()) || m_isBatchMode
                      || (watcher && watcher->isRunning());
    if (busy) {
        haltInFlightAnalysisWork();
        lblStatus->setText(LanguageManager::instance().getText(QStringLiteral("已停止資料夾分析")));
        return;
    }

    if (rootPath.trimmed().isEmpty()) {
        QMessageBox::information(this, QStringLiteral("Smartflie"), QStringLiteral("請先開啟工作區資料夾。"));
        return;
    }
    if (!m_llamaEngine || !m_llamaEngine->isModelLoaded()) {
        QMessageBox::information(this, QStringLiteral("Smartflie"), QStringLiteral("AI 模型尚未載入完成，請稍後再試。"));
        return;
    }
    if (!initialScanWatcher) {
        initialScanWatcher = new QFutureWatcher<void>(this);
        connect(initialScanWatcher, &QFutureWatcher<void>::finished, this, &MainWindow::onBackgroundScanFinished);
    }
    if (initialScanWatcher->isRunning())
        return;

    cancelFlag.store(false, std::memory_order_release);
    m_engineFailedPaths.clear();
    lblStatus->setText(QStringLiteral("正在前置分類與建立分析佇列…"));
    updateStartAnalysisButtonUi();

    const quint64 flightEpoch = static_cast<quint64>(m_workspaceEpoch.load(std::memory_order_acquire));
    m_manualAnalysisPrepEpoch = flightEpoch;
    const QString workspaceRoot = QDir::cleanPath(rootPath);
    const QFuture<SfRelinkResult> relink = m_relinkWatcher->future();
    initialScanWatcher->setFuture(QtConcurrent::run([this, flightEpoch, workspaceRoot, relink]() {
        // The search for moved files skips tagged ones, so it must be over before tags are added.
        while (!relink.isFinished() && !cancelFlag.load(std::memory_order_acquire)
               && flightEpoch == static_cast<quint64>(m_workspaceEpoch.load(std::memory_order_acquire)))
            QThread::msleep(20);
        if (flightEpoch != static_cast<quint64>(m_workspaceEpoch.load(std::memory_order_acquire)))
            return;

        int n = 0;
        QDirIterator it(workspaceRoot, QDir::Files | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            if (flightEpoch != static_cast<quint64>(m_workspaceEpoch.load(std::memory_order_acquire)))
                return;
            if (cancelFlag.load(std::memory_order_acquire))
                return;

            const QString filePath = QDir::cleanPath(it.next());
            if (PathUtils::isInDotFolder(filePath, workspaceRoot))
                continue;

            const QFileInfo fileInfo(filePath);
            if (!fileInfo.exists() || !fileInfo.isFile())
                continue;
            if (fileInfo.isSymLink()) {
                const QString target = fileInfo.symLinkTarget();
                if (!target.isEmpty() && QFileInfo(target).isDir())
                    continue;
            }

            const QStringList fastTags = getFastPathTags(fileInfo.fileName());
            if (!fastTags.isEmpty()) {
                QMutexLocker locker(&tagMutex);
                const auto existingByPath = tagManager.getTags(filePath);
                const auto existingByName = tagManager.getTags(fileInfo.fileName());
                QSet<QString> existingSet;
                for (const auto &t : existingByPath)
                    existingSet.insert(t);
                for (const auto &t : existingByName)
                    existingSet.insert(t);
                for (const QString &t : fastTags) {
                    if (existingSet.contains(t))
                        continue;
                    tagManager.addTag(filePath, t, false);
                    existingSet.insert(t);
                }
            }

            ++n;
            if ((n % 2000) == 0) {
                QMetaObject::invokeMethod(this, [this]() { onBackgroundScanProgress(); }, Qt::QueuedConnection);
            }
        }

        if (flightEpoch != static_cast<quint64>(m_workspaceEpoch.load(std::memory_order_acquire)))
            return;
        if (cancelFlag.load(std::memory_order_acquire))
            return;

        {
            QMutexLocker locker(&tagMutex);
            tagManager.saveTags();
        }
    }));
}

void MainWindow::setupFourColumnLayout() {
    mainSplitter = new QSplitter(Qt::Horizontal, this);

    // --- Column 1: Tags ---
    tagsPanel = new QWidget(this);
    auto *tagsLayout = new QVBoxLayout(tagsPanel);
    auto *tagsHeader = new QHBoxLayout();
    lblTagLibraryTitle = new QLabel(QStringLiteral("🏷️ 標籤庫"), this);
    applyPanelTitleLabelStyle(lblTagLibraryTitle);
    tagsHeader->addWidget(lblTagLibraryTitle);
    tagsHeader->addStretch(1);
    chkRecursive = new QCheckBox(QStringLiteral("包含子資料夾"), this);
    chkRecursive->setChecked(false);
    connect(chkRecursive, &QCheckBox::checkStateChanged, this, [this](Qt::CheckState) {
        if (fileListMode == FileListMode::PhysicalFolder) {
            scanFiles();
            sortFileList();
        }
    });
    tagsHeader->addWidget(chkRecursive);
    tagsLayout->addLayout(tagsHeader);

    m_btnStartAnalysis = new QPushButton(
        LanguageManager::instance().getText(QStringLiteral("btn_start_ai_analysis")), this);
    m_btnStartAnalysis->setToolTip(QStringLiteral(
        "掃描整個工作區，分析所有尚未處理的檔案\n"
        "AI 會在背景持續運行，可邊瀏覽邊等待結果"));
    m_btnStartAnalysis->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    connect(m_btnStartAnalysis, &QPushButton::clicked, this, &MainWindow::onStartAnalysisClicked);
    tagsLayout->addWidget(m_btnStartAnalysis);

    m_tagTabWidget = new QTabWidget(this);
    m_systemTagListWidget = new QListWidget(this);
    m_systemTagListWidget->setContextMenuPolicy(Qt::CustomContextMenu);
    m_systemTagListWidget->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    m_systemTagListWidget->setWrapping(false);
    m_aiTagTreeWidget = new AiTagDropTreeWidget(this, this);
    m_aiTagTreeWidget->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    m_aiTagTreeWidget->setWordWrap(false);
    if (QHeaderView *tagHdr = m_aiTagTreeWidget->header()) {
        tagHdr->setStretchLastSection(false);
        tagHdr->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    }
    connect(m_systemTagListWidget, &QListWidget::itemClicked, this, &MainWindow::onTagSelected);
    connect(m_aiTagTreeWidget, &QTreeWidget::itemClicked, this, &MainWindow::onAiTagTreeItemClicked);
    m_tagTabWidget->addTab(m_systemTagListWidget, LanguageManager::instance().getText(QStringLiteral("副檔名分類")));
    m_tagTabWidget->addTab(m_aiTagTreeWidget, LanguageManager::instance().getText(QStringLiteral("預設標籤分類 (18大類)")));
    tagsLayout->addWidget(m_tagTabWidget);

    mainSplitter->addWidget(tagsPanel);

    // --- Column 2: Folders + nav under title ---
    foldersPanel = new QWidget(this);
    auto *foldersLayout = new QVBoxLayout(foldersPanel);
    lblFolderTreeTitle = new QLabel(QStringLiteral("🗂️ 資料夾樹"), this);
    applyPanelTitleLabelStyle(lblFolderTreeTitle);
    foldersLayout->addWidget(lblFolderTreeTitle);

    auto *navRow = new QHBoxLayout();
    btnBack = new QPushButton(QStringLiteral("⬅️"), this);
    btnBack->setToolTip(QStringLiteral("上一頁"));
    connect(btnBack, &QPushButton::clicked, this, &MainWindow::goBack);
    navRow->addWidget(btnBack);

    btnForward = new QPushButton(QStringLiteral("➡️"), this);
    btnForward->setToolTip(QStringLiteral("下一頁"));
    connect(btnForward, &QPushButton::clicked, this, &MainWindow::goForward);
    navRow->addWidget(btnForward);

    btnHome = new QPushButton(QStringLiteral("🏠"), this);
    btnHome->setToolTip(QStringLiteral("回首頁（家目錄）"));
    connect(btnHome, &QPushButton::clicked, this, &MainWindow::goHome);
    navRow->addWidget(btnHome);

    navRow->addStretch(1);
    foldersLayout->addLayout(navRow);

    m_btnWorkspacePicker = new QPushButton(this);
    m_btnWorkspacePicker->setFlat(true);
    m_btnWorkspacePicker->setCursor(Qt::PointingHandCursor);
    m_btnWorkspacePicker->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    m_btnWorkspacePicker->setStyleSheet(QStringLiteral(
        "QPushButton {"
        "  font-weight: bold;"
        "  font-size: 14pt;"
        "  text-align: left;"
        "  padding: 4px 0 5px 0;"
        "  border: none;"
        "  background: transparent;"
        "  color: palette(windowText);"
        "}"
        "QPushButton:hover {"
        "  background-color: palette(midlight);"
        "  border-radius: 4px;"
        "}"
        "QPushButton:pressed {"
        "  background-color: palette(dark);"
        "  border-radius: 4px;"
        "}"));
    connect(m_btnWorkspacePicker, &QPushButton::clicked, this, &MainWindow::openFolder);
    foldersLayout->addWidget(m_btnWorkspacePicker);

    folderTree = new QTreeView(this);
    folderTree->setMinimumWidth(250);
    folderTree->setHeaderHidden(true);
    folderTree->setAnimated(true);
    folderTree->setIndentation(18);
    folderTree->setExpandsOnDoubleClick(true);
    folderTree->setEditTriggers(QAbstractItemView::NoEditTriggers);
    folderTree->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);

    folderModel = new QFileSystemModel(this);
    folderModel->setFilter(QDir::AllDirs | QDir::NoDotAndDotDot);
    folderModel->setRootPath(QDir::homePath());
    proxyModel = new WorkspaceFilterProxyModel(this);
    proxyModel->setSourceModel(folderModel);
    proxyModel->setWorkspace(QDir::homePath());
    folderTree->setModel(proxyModel);
    for (int col = 1; col < folderModel->columnCount(); ++col) folderTree->hideColumn(col);
    folderTree->header()->setStretchLastSection(false);
    folderTree->header()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    folderTree->setItemDelegateForColumn(0, new FolderTreeSpinDelegate(folderTree));

    foldersLayout->addWidget(folderTree);
    connect(folderTree, &QTreeView::clicked, this, [this](const QModelIndex &idx) {
        if (m_isAnalysisRunning)
            return;
        if (!idx.isValid()) return;
        const QModelIndex srcIdx = proxyModel ? proxyModel->mapToSource(idx) : idx;
        const QString selectedDir = folderModel->filePath(srcIdx);
        if (selectedDir.isEmpty()) return;
        QFileInfo fi(selectedDir);
        if (!fi.exists() || !fi.isDir()) return;
        fileListMode = FileListMode::PhysicalFolder;
        activeVirtualTag.clear();
        m_priorityFolderBannerPath = QDir::cleanPath(fi.absoluteFilePath());
        refreshCurrentAnalysisTargetUi();
        navigateToFolder(fi.absoluteFilePath(), true);
        prependUnanalyzedFromFolderToAnalysisQueue(QDir::cleanPath(fi.absoluteFilePath()));
    });

    mainSplitter->addWidget(foldersPanel);

    // --- Column 3: Files (row1 sort, row2 filter+search) ---
    filesPanel = new QWidget(this);
    auto *filesLayout = new QVBoxLayout(filesPanel);
    auto *fileTitleRow = new QHBoxLayout();
    lblFileListTitle = new QLabel(QStringLiteral("📂 檔案清單"), this);
    applyPanelTitleLabelStyle(lblFileListTitle);
    fileTitleRow->addWidget(lblFileListTitle, 0);
    fileTitleRow->addSpacing(8);
    lblBackgroundStatus = new QLabel(this);
    lblBackgroundStatus->setVisible(false);
    lblBackgroundStatus->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    applyRobotAnalysisStatusLabelStyle(lblBackgroundStatus);
    fileTitleRow->addWidget(lblBackgroundStatus, 1, Qt::AlignLeft | Qt::AlignVCenter);

    m_btnRestartBackgroundAnalyze = new QPushButton(this);
    m_btnRestartBackgroundAnalyze->setVisible(false);
    m_btnRestartBackgroundAnalyze->setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Fixed);
    connect(m_btnRestartBackgroundAnalyze, &QPushButton::clicked, this, [this]() {
        m_showRestartBackgroundPrompt = false;
        if (m_btnRestartBackgroundAnalyze)
            m_btnRestartBackgroundAnalyze->setVisible(false);
        updateBackgroundStatusLabel();
    });
    fileTitleRow->addWidget(m_btnRestartBackgroundAnalyze, 0, Qt::AlignRight | Qt::AlignVCenter);

    filesLayout->addLayout(fileTitleRow);

    m_fileListTargetSlot = new QWidget(this);
    m_fileListTargetSlot->setFixedHeight(28);
    m_fileListTargetSlot->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    auto *targetSlotLayout = new QVBoxLayout(m_fileListTargetSlot);
    targetSlotLayout->setContentsMargins(0, 0, 0, 0);
    targetSlotLayout->setSpacing(0);
    lblCurrentTarget = new QLabel(m_fileListTargetSlot);
    lblCurrentTarget->setWordWrap(false);
    lblCurrentTarget->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    lblCurrentTarget->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    lblCurrentTarget->setText(QStringLiteral("—"));
    lblCurrentTarget->setStyleSheet(QStringLiteral(
        "QLabel { color: palette(mid); font-size: 13px; padding: 2px 0 6px 0; }"));
    targetSlotLayout->addWidget(lblCurrentTarget);
    filesLayout->addWidget(m_fileListTargetSlot);

    m_semanticGlobalBanner = new QLabel(this);
    m_semanticGlobalBanner->setWordWrap(true);
    m_semanticGlobalBanner->setVisible(false);
    m_semanticGlobalBanner->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    m_semanticGlobalBanner->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Minimum);
    m_semanticGlobalBanner->setStyleSheet(QStringLiteral(
        "QLabel { background-color: #fff3cd; color: #856404; border: 1px solid #ffc107; "
        "border-radius: 6px; padding: 8px 10px; font-weight: 600; font-size: 13px; }"));
    m_btnSaveSemanticResultsAsCategory = new QPushButton(QStringLiteral("📦 打包/新增為標籤資料夾"), this);
    m_btnSaveSemanticResultsAsCategory->setVisible(false);
    m_btnSaveSemanticResultsAsCategory->setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Fixed);
    connect(m_btnSaveSemanticResultsAsCategory, &QPushButton::clicked, this,
            &MainWindow::onSaveSemanticResultsAsAiCategory);
    auto *semanticBannerRow = new QHBoxLayout();
    semanticBannerRow->setContentsMargins(0, 0, 0, 0);
    semanticBannerRow->setSpacing(8);
    semanticBannerRow->addWidget(m_semanticGlobalBanner, 1);
    semanticBannerRow->addWidget(m_btnSaveSemanticResultsAsCategory, 0, Qt::AlignTop);
    filesLayout->addLayout(semanticBannerRow);

    auto *fileControlsRow = new QHBoxLayout();
    fileControlsRow->setSpacing(8);

    cmbSort = new QComboBox(this);
    cmbSort->addItem(QStringLiteral("依名稱"));
    cmbSort->addItem(QStringLiteral("依日期"));
    cmbSort->addItem(QStringLiteral("依大小"));
    cmbSort->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    cmbSort->setMaximumWidth(132);
    connect(cmbSort, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &MainWindow::onSortChanged);
    fileControlsRow->addWidget(cmbSort, 0);

    cmbTagFilter = new QComboBox(this);
    cmbTagFilter->addItem(LanguageManager::instance().getText(QStringLiteral("All Files")), QStringLiteral("ALL"));
    cmbTagFilter->setToolTip(QStringLiteral("🏷️ 標籤篩選"));
    cmbTagFilter->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    cmbTagFilter->setMaximumWidth(168);
    fileControlsRow->addWidget(cmbTagFilter, 0);
    fileControlsRow->addStretch(1);

    btnBatchAnalyze = new QPushButton(QStringLiteral("資料夾分析"), this);
    btnBatchAnalyze->setToolTip(QStringLiteral(
        "批次分析目前資料夾內所有尚未分析的檔案\n"
        "AI 會逐一閱讀每個檔案並自動生成中文標籤和摘要"));
    btnBatchAnalyze->setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Fixed);
    connect(btnBatchAnalyze, &QPushButton::clicked, this, [this]() { startBatchAnalysis(); });
    fileControlsRow->addWidget(btnBatchAnalyze, 0);

    btnStopBatchAnalyze = new QPushButton(QStringLiteral("停止"), this);
    btnStopBatchAnalyze->setEnabled(false);
    m_batchPaused = false;
    if (m_btnPauseBatchAnalyze) {
        m_btnPauseBatchAnalyze->setEnabled(false);
        m_btnPauseBatchAnalyze->setText(
            LanguageManager::instance().getText(QStringLiteral("batch_pause_label")));
    }
    btnStopBatchAnalyze->setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Fixed);
    connect(btnStopBatchAnalyze, &QPushButton::clicked, this, [this]() {
        const bool wasBg = m_batchTriggeredByBackgroundAuto;
        cancelFlag.store(true);
        stopAnalysisSpinner();
        m_analysisQueue.clear();
        flushPendingBatchResults();
        m_totalBatchSize = 0;
        m_isBatchMode = false;
        m_batchTriggeredByBackgroundAuto = false;
        m_currentAnalyzingFile.clear();
        m_backgroundAnalyzeFolderLabel.clear();
        m_pendingPrioritySingleFile.clear();
        m_priorityFolderBannerPath.clear();
        m_showRestartBackgroundPrompt = wasBg && m_bgAutoAnalyzeEnabled;
        if (m_btnRestartBackgroundAnalyze)
            m_btnRestartBackgroundAnalyze->setVisible(m_showRestartBackgroundPrompt);
        updateBackgroundStatusLabel();
        syncBatchProgressBars();
        if (btnStopBatchAnalyze) btnStopBatchAnalyze->setEnabled(false);
        m_batchPaused = false;
        if (m_btnPauseBatchAnalyze) {
            m_btnPauseBatchAnalyze->setEnabled(false);
            m_btnPauseBatchAnalyze->setText(
                LanguageManager::instance().getText(QStringLiteral("batch_pause_label")));
        }
        if (btnBatchAnalyze) btnBatchAnalyze->setEnabled(true);
        unlockUI();
        syncFolderNavigationLockState();
        if (btnAnalyzeFile) btnAnalyzeFile->setEnabled(!currentFilePath().isEmpty());
        syncBatchAnalyzeButtonLabel();
        refreshCurrentAnalysisTargetUi();
        updateTagList();
        lblStatus->setText(LanguageManager::instance().getText(QStringLiteral("已停止資料夾分析")));
        scanFiles();
        showFolderAnalysisReport();
        refreshFileAndFolderAnalysisIndicators();
        ensureAnalysisIndicatorTimer();
    });
    fileControlsRow->addWidget(btnStopBatchAnalyze, 0);

    m_btnPauseBatchAnalyze = new QPushButton(QStringLiteral("暫停"), this);
    m_btnPauseBatchAnalyze->setEnabled(false);
    m_btnPauseBatchAnalyze->setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Fixed);
    m_btnPauseBatchAnalyze->setToolTip(
        LanguageManager::instance().getText(QStringLiteral("batch_pause_tooltip")));
    connect(m_btnPauseBatchAnalyze, &QPushButton::clicked, this,
            [this]() { setBatchPaused(!m_batchPaused); });
    fileControlsRow->addWidget(m_btnPauseBatchAnalyze, 0);

    filesLayout->addLayout(fileControlsRow);

    fileList = new QListWidget(this);
    fileList->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    fileList->setContextMenuPolicy(Qt::CustomContextMenu);
    fileList->setSelectionMode(QAbstractItemView::ExtendedSelection);
    fileList->setItemDelegate(new FileItemDelegate(fileList));
    connect(fileList, &QListWidget::itemClicked, this, &MainWindow::onFileSelected);
    connect(fileList, &QListWidget::customContextMenuRequested, this, &MainWindow::showFileContextMenu);
    connect(fileList, &QListWidget::itemSelectionChanged, this, &MainWindow::onFileSelectionChanged);
    connect(fileList, &QListWidget::itemDoubleClicked, this, [](QListWidgetItem *item) {
        if (!item) return;
        const QString absPath = item->data(Qt::UserRole).toString();
        if (absPath.isEmpty()) return;
        QDesktopServices::openUrl(QUrl::fromLocalFile(absPath));
    });
    fileList->installEventFilter(this);
    installEventFilter(this);

    m_bgQueueFloatingMonitor = new QWidget(fileList);
    m_bgQueueFloatingMonitor->setObjectName(QStringLiteral("bgQueueFloatingMonitor"));
    m_bgQueueFloatingMonitor->setAttribute(Qt::WA_TransparentForMouseEvents);
    m_bgQueueFloatingMonitor->setVisible(false);
    m_bgQueueFloatingMonitor->setStyleSheet(QStringLiteral(
        "#bgQueueFloatingMonitor {"
        "  background-color: rgba(15, 23, 42, 210);"
        "  border: 1px solid rgba(148, 163, 184, 120);"
        "  border-radius: 10px;"
        "}"));
    auto *monitorLayout = new QVBoxLayout(m_bgQueueFloatingMonitor);
    monitorLayout->setContentsMargins(12, 10, 12, 10);
    m_bgQueueFloatingMonitorLabel = new QLabel(m_bgQueueFloatingMonitor);
    m_bgQueueFloatingMonitorLabel->setWordWrap(true);
    m_bgQueueFloatingMonitorLabel->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    m_bgQueueFloatingMonitorLabel->setStyleSheet(QStringLiteral(
        "QLabel { color: #f8fafc; font-size: 12px; font-weight: 600; background: transparent; border: none; }"));
    monitorLayout->addWidget(m_bgQueueFloatingMonitorLabel);

    m_fileListPageStack = new QStackedWidget(this);
    m_fileListPageStack->addWidget(fileList);

    QWidget *semanticBusyPage = new QWidget(this);
    auto *busyLay = new QVBoxLayout(semanticBusyPage);
    busyLay->setContentsMargins(16, 16, 16, 16);
    auto *busyLabel = new QLabel(QStringLiteral("⏳ 正在全域知識庫中進行語意推論，請稍候..."), semanticBusyPage);
    busyLabel->setAlignment(Qt::AlignCenter);
    busyLabel->setWordWrap(true);
    busyLay->addStretch(1);
    busyLay->addWidget(busyLabel);
    busyLay->addStretch(1);
    m_fileListPageStack->addWidget(semanticBusyPage);

    // Page 2: empty state guide
    m_emptyStatePage = new QWidget(this);
    m_emptyStatePage->setStyleSheet(QStringLiteral("QWidget { background: transparent; }"));
    auto *emptyLay = new QVBoxLayout(m_emptyStatePage);
    emptyLay->setContentsMargins(24, 32, 24, 32);
    emptyLay->setSpacing(0);
    emptyLay->addStretch(1);

    auto *emptyIcon = new QLabel(QStringLiteral("📁"), m_emptyStatePage);
    emptyIcon->setAlignment(Qt::AlignCenter);
    emptyIcon->setStyleSheet(QStringLiteral("font-size: 52px; background: transparent;"));
    emptyLay->addWidget(emptyIcon);
    emptyLay->addSpacing(16);

    auto *emptyTitle = new QLabel(QStringLiteral("選擇一個資料夾，開始整理你的檔案"), m_emptyStatePage);
    emptyTitle->setAlignment(Qt::AlignCenter);
    emptyTitle->setWordWrap(true);
    emptyTitle->setStyleSheet(QStringLiteral("font-size: 16px; font-weight: 700; color: #e2e8f0; background: transparent;"));
    emptyLay->addWidget(emptyTitle);
    emptyLay->addSpacing(20);

    struct Step { QString num; QString title; QString desc; };
    const QList<Step> steps = {
        { QStringLiteral("①"), QStringLiteral("開啟資料夾"),   QStringLiteral("點左側「選擇工作區」或上方「📂 開啟資料夾」") },
        { QStringLiteral("②"), QStringLiteral("一鍵 AI 分析"), QStringLiteral("按「⚡ 開始分析」，AI 自動為每個檔案貼上繁中標籤") },
        { QStringLiteral("③"), QStringLiteral("搜尋 & 整理"),  QStringLiteral("輸入關鍵字自然語言搜尋，或用「實體歸檔」整理到資料夾") },
    };
    for (const auto &s : steps) {
        auto *row = new QWidget(m_emptyStatePage);
        row->setStyleSheet(QStringLiteral(
            "QWidget { background: rgba(30,58,95,0.45); border: 1px solid rgba(59,130,246,0.3);"
            "  border-radius: 8px; }"));
        auto *rowLay = new QHBoxLayout(row);
        rowLay->setContentsMargins(14, 10, 14, 10);
        auto *numLbl = new QLabel(s.num, row);
        numLbl->setFixedWidth(24);
        numLbl->setStyleSheet(QStringLiteral("font-size: 18px; color: #60a5fa; background: transparent; border: none;"));
        auto *textCol = new QVBoxLayout();
        auto *titleLbl = new QLabel(s.title, row);
        titleLbl->setStyleSheet(QStringLiteral("font-size: 13px; font-weight: 600; color: #e2e8f0; background: transparent; border: none;"));
        auto *descLbl = new QLabel(s.desc, row);
        descLbl->setStyleSheet(QStringLiteral("font-size: 11px; color: #94a3b8; background: transparent; border: none;"));
        textCol->addWidget(titleLbl);
        textCol->addWidget(descLbl);
        rowLay->addWidget(numLbl);
        rowLay->addLayout(textCol, 1);
        emptyLay->addWidget(row);
        emptyLay->addSpacing(8);
    }
    emptyLay->addSpacing(20);

    auto *emptyOpenBtn = new QPushButton(QStringLiteral("📂  開啟資料夾"), m_emptyStatePage);
    emptyOpenBtn->setFixedHeight(44);
    emptyOpenBtn->setCursor(Qt::PointingHandCursor);
    emptyOpenBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background: #1d4ed8; color: white; border: none; border-radius: 8px;"
        "  font-size: 14px; font-weight: 600; padding: 0 32px; }"
        "QPushButton:hover { background: #2563eb; }"));
    connect(emptyOpenBtn, &QPushButton::clicked, this, &MainWindow::openFolder);
    auto *emptyBtnRow = new QHBoxLayout();
    emptyBtnRow->addStretch(1);
    emptyBtnRow->addWidget(emptyOpenBtn);
    emptyBtnRow->addStretch(1);
    emptyLay->addLayout(emptyBtnRow);
    emptyLay->addStretch(1);
    m_fileListPageStack->addWidget(m_emptyStatePage);

    filesLayout->addWidget(m_fileListPageStack, 1);

    // Batch selection action bar (hidden until 2+ files are selected)
    m_batchSelectionBar = new QWidget(this);
    m_batchSelectionBar->setVisible(false);
    m_batchSelectionBar->setStyleSheet(QStringLiteral(
        "QWidget { background-color: #1e3a5f; border-radius: 6px; padding: 2px; }"
        "QPushButton { background: #2563eb; color: white; border: none; border-radius: 4px;"
        "  padding: 4px 10px; font-size: 12px; }"
        "QPushButton:hover { background: #3b82f6; }"
        "QLabel { color: #93c5fd; font-size: 12px; background: transparent; }"));
    auto *batchBarLayout = new QHBoxLayout(m_batchSelectionBar);
    batchBarLayout->setContentsMargins(8, 4, 8, 4);
    batchBarLayout->setSpacing(8);
    m_batchSelectionLabel = new QLabel(QStringLiteral("已選取 0 個檔案"), m_batchSelectionBar);
    m_btnBatchAnalyzeSelected = new QPushButton(QStringLiteral("批次分析"), m_batchSelectionBar);
    m_btnBatchArchiveSelected = new QPushButton(QStringLiteral("批次歸檔"), m_batchSelectionBar);
    batchBarLayout->addWidget(m_batchSelectionLabel);
    batchBarLayout->addStretch(1);
    batchBarLayout->addWidget(m_btnBatchAnalyzeSelected);
    batchBarLayout->addWidget(m_btnBatchArchiveSelected);
    connect(m_btnBatchAnalyzeSelected, &QPushButton::clicked, this, [this]() {
        QStringList paths;
        for (QListWidgetItem *it : fileList->selectedItems())
            paths << it->data(Qt::UserRole).toString();
        if (!paths.isEmpty())
            startAnalysisQueue(paths, false, false);
    });
    connect(m_btnBatchArchiveSelected, &QPushButton::clicked, this,
            &MainWindow::executeBatchArchiveForSelectedFiles);
    filesLayout->addWidget(m_batchSelectionBar);

    // Contextual next-step hint strip
    m_nextStepHint = new QLabel(this);
    m_nextStepHint->setVisible(false);
    m_nextStepHint->setWordWrap(false);
    m_nextStepHint->setAlignment(Qt::AlignCenter);
    m_nextStepHint->setStyleSheet(QStringLiteral(
        "QLabel { background: rgba(15,23,42,0.7); color: #60a5fa; font-size: 11px;"
        "  padding: 4px 8px; border-top: 1px solid rgba(59,130,246,0.2); }"));
    filesLayout->addWidget(m_nextStepHint);

    auto *loadRow = new QHBoxLayout();
    btnLoadMore = new QPushButton(QStringLiteral("載入更多 (%1)").arg(BATCH_SIZE), this);
    btnLoadAll = new QPushButton(QStringLiteral("載入全部"), this);
    loadRow->addWidget(btnLoadMore);
    loadRow->addWidget(btnLoadAll);
    loadRow->addStretch(1);
    filesLayout->addLayout(loadRow);

    m_fileListProgressPanel = new QWidget(this);
    m_fileListProgressPanel->setVisible(false);
    m_fileListProgressPanel->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Minimum);
    m_fileListProgressPanel->setMinimumHeight(56);
    auto *fileProgressLayout = new QVBoxLayout(m_fileListProgressPanel);
    fileProgressLayout->setContentsMargins(0, 4, 0, 0);
    fileProgressLayout->setSpacing(4);

    batchProgressBar = new QProgressBar(m_fileListProgressPanel);
    batchProgressBar->setVisible(false);
    batchProgressBar->setTextVisible(true);
    batchProgressBar->setFixedHeight(24);
    batchProgressBar->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    batchProgressBar->setFormat(QStringLiteral("%p%"));
    batchProgressBar->setAlignment(Qt::AlignCenter);
    batchProgressBar->setStyleSheet(QStringLiteral(
        "QProgressBar {"
        "  border: 1px solid rgba(255,255,255,70);"
        "  border-radius: 8px;"
        "  background: rgba(255,255,255,10);"
        "  padding: 2px;"
        "  color: rgba(255,255,255,230);"
        "  font-weight: 600;"
        "}"
        "QProgressBar::chunk {"
        "  background: #2b6cb0;"
        "  border-radius: 6px;"
        "  margin: 0px;"
        "}"));
    fileProgressLayout->addWidget(batchProgressBar);

    lblBatchStatus = new QLabel(m_fileListProgressPanel);
    lblBatchStatus->setVisible(false);
    lblBatchStatus->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    applyRobotAnalysisStatusLabelStyle(lblBatchStatus);
    fileProgressLayout->addWidget(lblBatchStatus);
    filesLayout->addWidget(m_fileListProgressPanel, 0);

    btnLoadMore->hide();
    btnLoadAll->hide();
    connect(btnLoadMore, &QPushButton::clicked, this, [this]() { renderFileListBatch(BATCH_SIZE); });
    connect(btnLoadAll, &QPushButton::clicked, this, [this]() {
        const int remaining = static_cast<int>(m_pendingFilesToDisplay.size()) - m_currentLoadedCount;
        renderFileListBatch(remaining);
    });

    connect(cmbTagFilter, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int) {
        syncTagListFromTagFilter();
        filterFiles();
    });

    mainSplitter->addWidget(filesPanel);

    // --- Column 4: Preview ---
    previewPanel = new QWidget(this);
    previewPanel->setMinimumWidth(380);
    previewPanel->setMaximumWidth(520);
    previewPanel->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Expanding);
    auto *previewLayout = new QVBoxLayout(previewPanel);
    auto *previewHeaderRow = new QHBoxLayout();
    lblPreviewTitle = new QLabel(QStringLiteral("👁️ 預覽與控制"), this);
    applyPanelTitleLabelStyle(lblPreviewTitle);
    previewHeaderRow->addWidget(lblPreviewTitle, 0);
    m_previewPersonalTagsHeader = makePreviewInsightTextView(previewPanel);
    m_previewPersonalTagsHeader->setFixedHeight(28);
    m_previewPersonalTagsHeader->setMaximumHeight(32);
    m_previewPersonalTagsHeader->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    previewHeaderRow->addWidget(m_previewPersonalTagsHeader, 1);
    previewLayout->addLayout(previewHeaderRow);

    m_previewBodyStack = new QStackedWidget(this);
    m_previewBodyStack->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    m_previewBodyStack->setFixedHeight(200);

    lblPreviewImage = new ScaledPreviewImageLabel(m_previewBodyStack);
    lblPreviewImage->setText(QStringLiteral("選擇檔案以預覽"));
    lblPreviewImage->setStyleSheet(QStringLiteral("border: 1px dashed gray;"));
    m_previewBodyStack->addWidget(lblPreviewImage);

    m_previewTextScroll = new QScrollArea(m_previewBodyStack);
    m_previewTextScroll->setWidgetResizable(true);
    m_previewTextScroll->setFrameShape(QFrame::NoFrame);
    m_previewTextScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    m_previewTextScroll->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    txtPreviewText = new QTextEdit(m_previewTextScroll);
    txtPreviewText->setReadOnly(true);
    txtPreviewText->setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    txtPreviewText->setLineWrapMode(QTextEdit::WidgetWidth);
    m_previewTextScroll->setWidget(txtPreviewText);
    m_previewBodyStack->addWidget(m_previewTextScroll);
    previewLayout->addWidget(m_previewBodyStack, 0);

    m_previewInsightTabWidget = new QTabWidget(this);
    m_previewInsightTabWidget->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    m_previewInsightTabWidget->setFixedHeight(104);

    m_previewAiSummaryTab = new QWidget(this);
    auto *aiSummaryLayout = new QVBoxLayout(m_previewAiSummaryTab);
    aiSummaryLayout->setContentsMargins(6, 6, 6, 6);
    m_aiSummaryEdit = makePreviewInsightTextView(m_previewAiSummaryTab);
    m_aiSummaryEdit->setAcceptRichText(true);
    m_aiSummaryEdit->setPlaceholderText(QStringLiteral("尚未分析"));
    aiSummaryLayout->addWidget(m_aiSummaryEdit);
    m_previewInsightTabWidget->addTab(m_previewAiSummaryTab, QStringLiteral("摘要"));

    m_previewAiSuggestTab = new QWidget(this);
    auto *aiSuggestLayout = new QVBoxLayout(m_previewAiSuggestTab);
    aiSuggestLayout->setContentsMargins(6, 6, 6, 6);
    m_aiSuggestionsView = makePreviewInsightTextView(m_previewAiSuggestTab);
    aiSuggestLayout->addWidget(m_aiSuggestionsView);
    m_previewInsightTabWidget->addTab(m_previewAiSuggestTab, QStringLiteral("標籤建議"));
    m_previewInsightTabWidget->setCurrentIndex(0);
    previewLayout->addWidget(m_previewInsightTabWidget, 0);

    m_statusRow = new QWidget(this);
    m_statusRow->setMinimumHeight(36);
    m_statusRow->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Minimum);
    auto *statusHBox = new QHBoxLayout(m_statusRow);
    statusHBox->setContentsMargins(0, 0, 0, 0);
    statusHBox->setSpacing(8);
    m_statusBusyChip = new BusyChip(m_statusRow);
    m_statusBusyChip->setFixedSize(20, 20);
    m_statusBusyChip->hide();
    statusHBox->addWidget(m_statusBusyChip, 0, Qt::AlignTop);
    lblStatus = new QLabel(QStringLiteral("狀態: 就緒"), m_statusRow);
    lblStatus->setWordWrap(true);
    statusHBox->addWidget(lblStatus, 1);
    previewLayout->addWidget(m_statusRow);

    // ===== Tabbed controls (Tag Management / File Operations) =====
    m_previewTabWidget = new QTabWidget(this);
    m_previewTagTab = new QWidget(this);
    m_previewOpsTab = new QWidget(this);
    m_previewTabWidget->addTab(m_previewTagTab, QStringLiteral("標籤管理"));
    m_previewTabWidget->addTab(m_previewOpsTab, QStringLiteral("檔案操作"));

    auto *tagGroupLayout = new QVBoxLayout(m_previewTagTab);

    auto *forceCategoryRow = new QHBoxLayout();
    m_cmbForceCategory = new QComboBox(this);
    m_cmbForceCategory->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    forceCategoryRow->addWidget(m_cmbForceCategory, 1);
    m_btnAssignForceCategory = new QPushButton(QStringLiteral("✅ 指定分類"), this);
    connect(m_btnAssignForceCategory, &QPushButton::clicked, this, &MainWindow::onAssignForceCategoryClicked);
    forceCategoryRow->addWidget(m_btnAssignForceCategory);
    tagGroupLayout->addLayout(forceCategoryRow);

    m_btnAiTagCorrect = new QPushButton(QStringLiteral("AI 標籤糾錯"), this);
    m_btnAiTagCorrect->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    connect(m_btnAiTagCorrect, &QPushButton::clicked, this, &MainWindow::onAiTagCorrectionClicked);
    tagGroupLayout->addWidget(m_btnAiTagCorrect);

    rebuildForceCategoryCombo();

    btnAutoMergeTags = new QPushButton(QStringLiteral("🤖 AI 智能標籤分類 (Generate Tag Folders)"), this);
    btnAutoMergeTags->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    btnAutoMergeTags->setMinimumHeight(36);
    btnAutoMergeTags->setStyleSheet(QStringLiteral(
        "QPushButton {"
        "  font-weight: 700;"
        "  border-radius: 10px;"
        "  padding: 8px 12px;"
        "}"
        "QPushButton:enabled {"
        "  background: rgba(43,108,176,0.25);"
        "  border: 1px solid rgba(43,108,176,0.55);"
        "}"
        "QPushButton:hover:enabled {"
        "  background: rgba(43,108,176,0.35);"
        "}"
        "QPushButton:disabled {"
        "  background: rgba(255,255,255,0.06);"
        "  border: 1px solid rgba(255,255,255,0.10);"
        "  color: rgba(255,255,255,0.55);"
        "}"));
    connect(btnAutoMergeTags, &QPushButton::clicked, this, &MainWindow::generateTagFoldersWithAI);
    tagGroupLayout->addWidget(btnAutoMergeTags);
    tagGroupLayout->addStretch(1);

    auto *fileGroupLayout = new QVBoxLayout(m_previewOpsTab);

    auto *analysisRow = new QHBoxLayout();
    btnAnalyzeFile = new QPushButton(QStringLiteral("✨ 分析"), this);
    btnAnalyzeFile->setToolTip(QStringLiteral("對目前選取的單一檔案執行 AI 分析，生成摘要與標籤"));
    connect(btnAnalyzeFile, &QPushButton::clicked, this, &MainWindow::executeSingleAnalysis);
    analysisRow->addWidget(btnAnalyzeFile);

    btnCancelAnalysis = new QPushButton(QStringLiteral("⛔ 取消"), this);
    btnCancelAnalysis->setEnabled(false);
    analysisRow->addWidget(btnCancelAnalysis);
    analysisRow->addStretch(1);
    fileGroupLayout->addLayout(analysisRow);

    auto *archiveRow = new QHBoxLayout();
    btnPhysicalArchive = new QPushButton(QStringLiteral("實體歸檔 (依標籤)"), this);
    btnPhysicalArchive->setToolTip(QStringLiteral(
        "將有 AI 標籤的檔案實際搬移到對應的子資料夾\n"
        "例如：標籤「合約」→ 自動建立並移至 archive/合約/ 資料夾\n"
        "操作前會先顯示預覽，可以回上一步復原"));
    connect(btnPhysicalArchive, &QPushButton::clicked, this, &MainWindow::executePhysicalArchive);
    archiveRow->addWidget(btnPhysicalArchive);

    btnUndoPhysicalArchive = new QPushButton(QStringLiteral("回上一步 (復原歸檔)"), this);
    btnUndoPhysicalArchive->setEnabled(false);
    archiveRow->addWidget(btnUndoPhysicalArchive);
    archiveRow->addStretch(1);
    fileGroupLayout->addLayout(archiveRow);

    m_lblPhysicalArchiveWarning = new QLabel(this);
    m_lblPhysicalArchiveWarning->setWordWrap(true);
    m_lblPhysicalArchiveWarning->setTextFormat(Qt::PlainText);
    m_lblPhysicalArchiveWarning->setStyleSheet(QStringLiteral(
        "QLabel { color: #dc2626; font-weight: 700; font-size: 12px; padding: 6px 4px; }"));
    fileGroupLayout->addWidget(m_lblPhysicalArchiveWarning);

    fileGroupLayout->addStretch(1);

    previewLayout->addWidget(m_previewTabWidget);

    previewLayout->addStretch(1);
    mainSplitter->addWidget(previewPanel);

    mainSplitter->setChildrenCollapsible(false);
    mainSplitter->setStretchFactor(0, 1);
    mainSplitter->setStretchFactor(1, 2);
    mainSplitter->setStretchFactor(2, 4);
    mainSplitter->setStretchFactor(3, 3);

    syncNavigationButtons();
    wirePreviewControlSignals();
}

void MainWindow::wirePreviewControlSignals()
{
    if (btnAnalyzeFile) {
        disconnect(btnAnalyzeFile, &QPushButton::clicked, this, nullptr);
        connect(btnAnalyzeFile, &QPushButton::clicked, this, &MainWindow::executeSingleAnalysis);
    }
    if (btnPhysicalArchive) {
        disconnect(btnPhysicalArchive, nullptr, nullptr, nullptr);
        connect(btnPhysicalArchive, &QPushButton::clicked, this, [this]() { executePhysicalArchive(); });
    }
    if (btnUndoPhysicalArchive) {
        disconnect(btnUndoPhysicalArchive, &QPushButton::clicked, this, nullptr);
        connect(btnUndoPhysicalArchive, &QPushButton::clicked, this, &MainWindow::undoLastPhysicalArchive);
    }
    if (btnCancelAnalysis) {
        disconnect(btnCancelAnalysis, &QPushButton::clicked, this, nullptr);
        connect(btnCancelAnalysis, &QPushButton::clicked, this, &MainWindow::cancelAnalysis);
    }
}

void MainWindow::setupContextMenus() {
    auto *systemList = m_systemTagListWidget;
    auto *aiTree = m_aiTagTreeWidget;
    if (!systemList || !aiTree) return;

    auto attachMenu = [this](QListWidget *list) {
        connect(list, &QListWidget::customContextMenuRequested, this, [this, list](const QPoint &pos) {
            QListWidgetItem *it = list->itemAt(pos);
        if (!it) return;
        if (it->data(Qt::UserRole).toString() == QStringLiteral("ALL")) return;

        const QString rawTag = it->data(Qt::UserRole).toString();
        if (rawTag.isEmpty()) return;

        QMenu menu(this);
        auto &lm = LanguageManager::instance();
        QAction *actRename = menu.addAction(lm.getText(QStringLiteral("重新命名")));
        QAction *actDelete = menu.addAction(lm.getText(QStringLiteral("刪除（全域）")));
        QAction *actMerge = menu.addAction(lm.getText(QStringLiteral("合併標籤至...")));
            QAction *chosen = menu.exec(list->mapToGlobal(pos));
        if (!chosen) return;

        if (chosen == actRename) {
            bool ok = false;
            const QString newTag = QInputDialog::getText(this, QStringLiteral("Rename"), QStringLiteral("New name:"), QLineEdit::Normal, rawTag, &ok).trimmed();
            if (!ok || newTag.isEmpty() || newTag == rawTag) return;
            QMutexLocker locker(&tagMutex);
            tagManager.renameTag(rawTag, newTag);
            tagManager.saveTags();
        } else if (chosen == actMerge) {
            // Pick a target tag (exclude current). Show labels without “[AI] ”; map back to real keys for mergeTag.
            std::vector<QString> all;
            {
                QMutexLocker locker(&tagMutex);
                all = tagManager.getAllTags();
            }
            QStringList realCandidates;
            realCandidates.reserve(static_cast<int>(all.size()));
            for (const auto &t : all) {
                if (t == rawTag) continue;
                realCandidates << t;
            }
            realCandidates.removeDuplicates();
            realCandidates.sort(Qt::CaseInsensitive);
            if (realCandidates.isEmpty()) return;

            QStringList displayChoices;
            displayChoices.reserve(realCandidates.size());
            std::vector<QString> realByRow;
            realByRow.reserve(static_cast<size_t>(realCandidates.size()));
            QSet<QString> usedLabels;
            for (const QString &real : realCandidates) {
                const QString baseLabel = mergeTargetPickerLabel(real);
                QString show = baseLabel;
                if (usedLabels.contains(show)) {
                    show = QStringLiteral("%1  <%2>").arg(baseLabel, real);
                }
                usedLabels.insert(show);
                displayChoices << show;
                realByRow.push_back(real);
            }

            bool ok = false;
            const QString picked = QInputDialog::getItem(
                this,
                lm.getText(QStringLiteral("合併標籤至...")),
                lm.getText(QStringLiteral("選擇目標標籤:")),
                displayChoices,
                0,
                false,
                &ok);
            if (!ok || picked.trimmed().isEmpty()) return;

            const int ix = displayChoices.indexOf(picked);
            if (ix < 0 || ix >= static_cast<int>(realByRow.size())) return;
            const QString target = realByRow[static_cast<size_t>(ix)];
            if (target.trimmed().isEmpty() || target == rawTag) return;

            {
                QMutexLocker locker(&tagMutex);
                tagManager.mergeTag(rawTag, target);
                tagManager.saveTags();
            }
        } else if (chosen == actDelete) {
            QMutexLocker locker(&tagMutex);
            tagManager.deleteTag(rawTag);
            tagManager.saveTags();
        }
        fileListMode = FileListMode::PhysicalFolder;
        activeVirtualTag.clear();
        updateTagList();
        scanFiles();
        });
    };

    attachMenu(systemList);

    connect(aiTree, &QTreeWidget::customContextMenuRequested, this, [this, aiTree](const QPoint &pos) {
        QTreeWidgetItem *it = aiTree->itemAt(pos);
        if (!it) return;
        if (it->data(0, Qt::UserRole).toString() == QStringLiteral("ALL")) return;
        const QString rawTag = it->data(0, Qt::UserRole).toString();
        if (rawTag.isEmpty()) return;

        auto isUnderTag = [this](QString walk, const QString &ancestor) -> bool {
            QSet<QString> seen;
            while (!walk.isEmpty()) {
                if (walk == ancestor) return true;
                if (seen.contains(walk)) break;
                seen.insert(walk);
                QString p;
                {
                    QMutexLocker locker(&tagMutex);
                    p = tagManager.tagParent(walk);
                }
                walk = p;
            }
            return false;
        };

        QMenu menu(this);
        auto &lm = LanguageManager::instance();
        QAction *actRename = menu.addAction(lm.getText(QStringLiteral("重新命名")));
        QAction *actGroup = menu.addAction(lm.getText(QStringLiteral("tag_group_under")));
        QAction *actMerge = menu.addAction(lm.getText(QStringLiteral("合併標籤至...")));
        QAction *actDelete = menu.addAction(lm.getText(QStringLiteral("刪除（全域）")));
        QAction *chosen = menu.exec(aiTree->mapToGlobal(pos));
        if (!chosen) return;

        if (chosen == actRename) {
            bool ok = false;
            const QString newTag = QInputDialog::getText(this, QStringLiteral("Rename"), QStringLiteral("New name:"),
                                                         QLineEdit::Normal, rawTag, &ok)
                                     .trimmed();
            if (!ok || newTag.isEmpty() || newTag == rawTag) return;
            QMutexLocker locker(&tagMutex);
            tagManager.renameTag(rawTag, newTag);
            tagManager.saveTags();
        } else if (chosen == actGroup) {
            std::vector<QString> all;
            {
                QMutexLocker locker(&tagMutex);
                all = tagManager.getAllTags();
            }
            QStringList parents;
            for (const QString &t : all) {
                if (!TagManager::hasAiPrefix(t) || t == rawTag) continue;
                if (isUnderTag(t, rawTag)) continue;
                parents << t;
            }
            parents.removeDuplicates();
            if (parents.isEmpty()) {
                QMessageBox::information(this, lm.getText(QStringLiteral("tag_group_under")),
                                         lm.getText(QStringLiteral("tag_group_under_none")));
                return;
            }
            std::sort(parents.begin(), parents.end(), [](const QString &a, const QString &b) {
                return a.localeAwareCompare(b) < 0;
            });
            QStringList labels;
            for (const QString &t : parents) labels << mergeTargetPickerLabel(t);
            bool ok = false;
            const QString picked = QInputDialog::getItem(this, lm.getText(QStringLiteral("tag_group_under")),
                                                         lm.getText(QStringLiteral("tag_pick_parent")), labels, 0,
                                                         false, &ok);
            if (!ok) return;
            const int ix = labels.indexOf(picked);
            if (ix < 0 || ix >= parents.size()) return;
            const QString parentTag = parents.at(ix);
            {
                QMutexLocker locker(&tagMutex);
                if (!tagManager.setAiTagParent(rawTag, parentTag, true)) {
                    QMessageBox::warning(this, lm.getText(QStringLiteral("tag_group_under")),
                                         lm.getText(QStringLiteral("tag_group_under_invalid")));
                }
            }
        } else if (chosen == actMerge) {
            std::vector<QString> all;
            {
                QMutexLocker locker(&tagMutex);
                all = tagManager.getAllTags();
            }
            QStringList realCandidates;
            for (const QString &t : all) {
                if (t == rawTag) continue;
                realCandidates << t;
            }
            realCandidates.removeDuplicates();
            realCandidates.sort(Qt::CaseInsensitive);
            if (realCandidates.isEmpty()) return;
            QStringList displayChoices;
            std::vector<QString> realByRow;
            QSet<QString> usedLabels;
            for (const QString &real : realCandidates) {
                const QString baseLabel = mergeTargetPickerLabel(real);
                QString show = baseLabel;
                if (usedLabels.contains(show)) show = QStringLiteral("%1  <%2>").arg(baseLabel, real);
                usedLabels.insert(show);
                displayChoices << show;
                realByRow.push_back(real);
            }
            bool ok = false;
            const QString picked = QInputDialog::getItem(this, lm.getText(QStringLiteral("合併標籤至...")),
                                                         lm.getText(QStringLiteral("選擇目標標籤:")), displayChoices, 0,
                                                         false, &ok);
            if (!ok || picked.trimmed().isEmpty()) return;
            const int ix = displayChoices.indexOf(picked);
            if (ix < 0 || ix >= static_cast<int>(realByRow.size())) return;
            const QString target = realByRow[static_cast<size_t>(ix)];
            if (target.trimmed().isEmpty() || target == rawTag) return;
            {
                QMutexLocker locker(&tagMutex);
                tagManager.mergeTag(rawTag, target);
                tagManager.saveTags();
            }
        } else if (chosen == actDelete) {
            std::vector<QString> ch;
            {
                QMutexLocker locker(&tagMutex);
                ch = tagManager.directChildTags(rawTag);
            }
            if (!ch.empty()) {
                QMessageBox box(this);
                box.setIcon(QMessageBox::Question);
                box.setWindowTitle(lm.getText(QStringLiteral("刪除（全域）")));
                box.setText(lm.getText(QStringLiteral("tag_delete_parent_has_children")).arg(rawTag));
                QPushButton *bDissolve =
                    box.addButton(lm.getText(QStringLiteral("tag_delete_dissolve")), QMessageBox::AcceptRole);
                QPushButton *bCascade =
                    box.addButton(lm.getText(QStringLiteral("tag_delete_cascade")), QMessageBox::DestructiveRole);
                box.addButton(QMessageBox::Cancel);
                box.setDefaultButton(QMessageBox::Cancel);
                box.exec();
                if (box.clickedButton() == bDissolve) {
                    QMutexLocker locker(&tagMutex);
                    tagManager.deleteTagDissolveChildren(rawTag, true);
                } else if (box.clickedButton() == bCascade) {
                    QMutexLocker locker(&tagMutex);
                    tagManager.deleteTagCascadeAi(rawTag, true);
                } else {
                    return;
                }
            } else {
                QMutexLocker locker(&tagMutex);
                tagManager.deleteTag(rawTag);
                tagManager.saveTags();
            }
        }
        fileListMode = FileListMode::PhysicalFolder;
        activeVirtualTag.clear();
        updateTagList();
        scanFiles();
    });
}

void MainWindow::showFileContextMenu(const QPoint &pos) {
    if (!fileList) return;

    QListWidgetItem *item = fileList->itemAt(pos);
    if (!item) return;

    const QString filePath = item->data(Qt::UserRole).toString();
    if (filePath.isEmpty()) return;

    // Preserve multi-selection: only set current item without clearing selection
    if (!item->isSelected())
        fileList->setCurrentItem(item);

    QMenu menu(this);
    auto &lm = LanguageManager::instance();

    // Show selection count in menu title when multiple files selected
    const int selCount = fileList->selectedItems().size();
    if (selCount > 1) {
        QAction *titleAct = menu.addAction(QStringLiteral("已選取 %1 個檔案").arg(selCount));
        titleAct->setEnabled(false);
        menu.addSeparator();
    }

    QAction *actAnalyze = menu.addAction(lm.getText(QStringLiteral("btn_analyze")));
    QAction *actRename = selCount == 1 ? menu.addAction(lm.getText(QStringLiteral("重新命名"))) : nullptr;
    QAction *actDelete = menu.addAction(lm.getText(QStringLiteral("刪除")));
    menu.addSeparator();
    QAction *actReveal = selCount == 1 ? menu.addAction(lm.getText(QStringLiteral("在資料夾中顯示"))) : nullptr;

    QAction *chosen = menu.exec(fileList->viewport()->mapToGlobal(pos));
    if (!chosen) return;

    // 處理對應的 Action 邏輯
    if (chosen == actAnalyze) {
        clearAnalysisCacheForReanalysis(filePath);
        runSingleFileAnalysisForPath(filePath);
        return;
    }
    if (chosen == actRename) {
        const QFileInfo oldInfo(filePath);
        const QString oldName = oldInfo.fileName();
        bool ok = false;

        const QString newName = QInputDialog::getText(
                                    this,
                                    lm.getText(QStringLiteral("重新命名")),
                                    lm.getText(QStringLiteral("新的檔名：")),
                                    QLineEdit::Normal,
                                    oldName,
                                    &ok)
                                    .trimmed();

        if (!ok || newName.isEmpty() || newName == oldName) return;

        const QString newPath = oldInfo.dir().filePath(newName);

        // On case-insensitive file systems "a.txt" -> "A.txt" finds the file itself.
        const bool caseOnly = newName.compare(oldName, Qt::CaseInsensitive) == 0;
        if (!caseOnly && QFileInfo::exists(newPath)) {
            QMessageBox::warning(this, QStringLiteral("重新命名失敗"), QStringLiteral("目標檔名已存在。"));
            return;
        }

        if (!QFile::rename(filePath, newPath)) {
            QMessageBox::warning(this, QStringLiteral("重新命名失敗"), QStringLiteral("檔案可能被占用或沒有權限。"));
            return;
        }

        {
            QMutexLocker locker(&tagMutex);
            tagManager.relocateFilePath(QDir::cleanPath(filePath), QDir::cleanPath(newPath));
        }
        if (m_aiSummaryByPath.contains(filePath))
            m_aiSummaryByPath.insert(newPath, m_aiSummaryByPath.take(filePath));

        const QFileInfo newInfo(newPath);
        item->setText(newInfo.fileName());
        item->setData(Qt::UserRole, newPath);

        if (fileListMode == FileListMode::VirtualTag || fileListMode == FileListMode::SemanticResults) {
            QString relativePath = QDir(rootPath).relativeFilePath(newInfo.absolutePath());
            if (relativePath == QStringLiteral(".")) relativePath = QStringLiteral("根目錄");
            item->setData(Qt::UserRole + 1, relativePath);
        }
        onFileSelected(item);
        return;
    }

    if (chosen == actDelete) {
        const QList<QListWidgetItem *> toDelete = fileList->selectedItems();
        const QString confirmMsg = toDelete.size() == 1
            ? QStringLiteral("確定要刪除「%1」嗎？").arg(QFileInfo(filePath).fileName())
            : QStringLiteral("確定要刪除選取的 %1 個檔案嗎？").arg(toDelete.size());
        const int ret = QMessageBox::question(this, QStringLiteral("刪除確認"), confirmMsg,
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (ret != QMessageBox::Yes) return;

        QStringList failed;
        for (QListWidgetItem *it : toDelete) {
            const QString fp = it->data(Qt::UserRole).toString();
            if (!QFile::moveToTrash(fp)) {
                failed << QStringLiteral("- ") + QFileInfo(fp).fileName();
                continue;
            }
            {
                QMutexLocker locker(&tagMutex);
                tagManager.removeFileMetadata(QDir::cleanPath(fp), false);
            }
            m_aiSummaryByPath.remove(fp);
            delete fileList->takeItem(fileList->row(it));
        }
        {
            QMutexLocker locker(&tagMutex);
            tagManager.saveTags();
        }
        if (!failed.isEmpty())
            QMessageBox::warning(this, QStringLiteral("Smartflie"),
                                 LanguageManager::instance().getText(QStringLiteral("trash_failed"))
                                     .arg(failed.join(QLatin1Char('\n'))));
        return;
    }

    if (actReveal && chosen == actReveal) {
        QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(filePath).absolutePath()));
    }
}

// File operation buttons (Rename/Delete/Reveal) were removed in favor of the right-click context menu.

static const QString kArchiveAiDefaultMarker = QStringLiteral("[AI_DEFAULT]");
namespace {
QString sanitizeTagFolderName(const QString &tag);
}

struct ArchivePlanEntry {
    QString path;
    QString folder;          ///< where the file goes unless the user changes it
    QStringList suggestions; ///< closest drawers, best first
};

/// Offers the suggested drawers first, then all others.
class ArchiveFolderDelegate : public QStyledItemDelegate
{
public:
    static constexpr int kSuggestionsRole = Qt::UserRole + 1;
    static constexpr int kChosenDrawerRole = Qt::UserRole + 2;

    ArchiveFolderDelegate(const QStringList &drawers, QObject *parent) : QStyledItemDelegate(parent), m_drawers(drawers) {}

    QWidget *createEditor(QWidget *parent, const QStyleOptionViewItem &, const QModelIndex &index) const override
    {
        if (index.column() != 1)
            return nullptr;
        auto *combo = new QComboBox(parent);
        const QStringList suggestions = index.data(kSuggestionsRole).toStringList();
        for (const QString &drawer : suggestions) {
            if (m_drawers.contains(drawer)) // the categories may have been edited since
                combo->addItem(drawer, drawer);
        }
        if (combo->count() > 0)
            combo->insertSeparator(combo->count());
        for (const QString &drawer : m_drawers) {
            if (!suggestions.contains(drawer))
                combo->addItem(drawer, drawer);
        }
        auto *self = const_cast<ArchiveFolderDelegate *>(this);
        connect(combo, &QComboBox::activated, self, [self, combo] {
            emit self->commitData(combo);
            emit self->closeEditor(combo);
        });
        QTimer::singleShot(0, combo, &QComboBox::showPopup);
        return combo;
    }
    void setEditorData(QWidget *editor, const QModelIndex &index) const override
    {
        auto *combo = static_cast<QComboBox *>(editor);
        combo->setCurrentIndex(combo->findText(index.data().toString())); // -1: none of them
    }
    void setModelData(QWidget *editor, QAbstractItemModel *model, const QModelIndex &index) const override
    {
        const QString drawer = static_cast<QComboBox *>(editor)->currentData().toString();
        const QString folder = sanitizeTagFolderName(drawer);
        if (drawer.isEmpty() || folder == index.data().toString())
            return;
        model->setData(index, folder, Qt::DisplayRole);
        model->setData(index, drawer, kChosenDrawerRole);
    }

protected:
    void initStyleOption(QStyleOptionViewItem *option, const QModelIndex &index) const override
    {
        QStyledItemDelegate::initStyleOption(option, index);
        if (index.column() == 1)
            option->text += QStringLiteral(" ▾");
    }

private:
    QStringList m_drawers;
};

/// Shows where every file will go before anything is moved, and lets the user correct it.
class ArchiveDialog : public QDialog
{
public:
    ArchiveDialog(const QList<ArchivePlanEntry> &plan, const QStringList &drawers, const QString &currentWorkspace,
                  QWidget *parent = nullptr)
        : QDialog(parent)
        , m_workspace(QDir::cleanPath(currentWorkspace))
    {
        setWindowTitle(QStringLiteral("實體歸檔規劃"));
        auto &lm = LanguageManager::instance();

        auto *mainLayout = new QVBoxLayout(this);
        auto *hint = new QLabel(lm.getText(QStringLiteral("archive_plan_hint")), this);
        hint->setWordWrap(true);
        mainLayout->addWidget(hint);

        m_files = new QTreeWidget(this);
        m_files->setRootIsDecorated(false);
        m_files->setUniformRowHeights(true);
        m_files->setHeaderLabels({lm.getText(QStringLiteral("archive_column_file")),
                                  lm.getText(QStringLiteral("archive_column_folder"))});
        m_files->setItemDelegate(new ArchiveFolderDelegate(drawers, m_files));
        m_files->setEditTriggers(QAbstractItemView::EditKeyPressed);
        connect(m_files, &QTreeWidget::itemClicked, m_files, [this](QTreeWidgetItem *item, int column) {
            if (column == 1)
                m_files->editItem(item, column);
        });
        QList<QTreeWidgetItem *> items;
        for (const ArchivePlanEntry &entry : plan) {
            auto *item = new QTreeWidgetItem({QFileInfo(entry.path).fileName(), entry.folder});
            item->setFlags(item->flags() | Qt::ItemIsUserCheckable | Qt::ItemIsEditable);
            item->setCheckState(0, Qt::Checked);
            item->setData(0, Qt::UserRole, entry.path);
            item->setData(1, ArchiveFolderDelegate::kSuggestionsRole, entry.suggestions);
            item->setToolTip(0, entry.path);
            items << item;
        }
        m_files->addTopLevelItems(items);
        m_files->header()->setStretchLastSection(false);
        m_files->header()->setSectionResizeMode(0, QHeaderView::Stretch);
        m_files->header()->setSectionResizeMode(1, QHeaderView::Interactive);
        m_files->header()->resizeSection(1, 230);
        mainLayout->addWidget(m_files, 1);

        auto *selectRow = new QHBoxLayout();
        auto *btnSelectAll = new QPushButton(QStringLiteral("全選"), this);
        auto *btnDeselectAll = new QPushButton(QStringLiteral("取消全選"), this);
        connect(btnSelectAll, &QPushButton::clicked, this, [this] { checkAll(Qt::Checked); });
        connect(btnDeselectAll, &QPushButton::clicked, this, [this] { checkAll(Qt::Unchecked); });
        selectRow->addWidget(btnSelectAll);
        selectRow->addWidget(btnDeselectAll);
        selectRow->addStretch(1);
        mainLayout->addLayout(selectRow);

        mainLayout->addWidget(new QLabel(lm.getText(QStringLiteral("archive_select_folder")), this));

        m_folderCombo = new QComboBox(this);
        m_folderCombo->addItem(lm.getText(QStringLiteral("archive_keep_ai_default")), kArchiveAiDefaultMarker);
        const QStringList subDirs =
            QDir(m_workspace).entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
        for (const QString &subDir : subDirs) {
            if (subDir == QStringLiteral(".smartfile"))
                continue;
            m_folderCombo->addItem(subDir, subDir);
        }
        // One folder for everything: the column no longer says where a file goes.
        connect(m_folderCombo, &QComboBox::currentIndexChanged, this,
                [this] { m_files->setColumnHidden(1, getSelectedFolder() != kArchiveAiDefaultMarker); });
        mainLayout->addWidget(m_folderCombo);

        auto *buttonBox = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
        connect(buttonBox, &QDialogButtonBox::accepted, this, &QDialog::accept);
        connect(buttonBox, &QDialogButtonBox::rejected, this, &QDialog::reject);
        if (QPushButton *okBtn = buttonBox->button(QDialogButtonBox::Ok))
            okBtn->setEnabled(m_files->topLevelItemCount() > 0);
        mainLayout->addWidget(buttonBox);
    }

    QString getSelectedFolder() const
    {
        return m_folderCombo->currentData().toString();
    }

    QStringList getCheckedFiles() const
    {
        QStringList out;
        for (int i = 0; i < m_files->topLevelItemCount(); ++i) {
            const QTreeWidgetItem *item = m_files->topLevelItem(i);
            if (item->checkState(0) == Qt::Checked)
                out << item->data(0, Qt::UserRole).toString();
        }
        return out;
    }

    /// Checked files whose folder the user changed, with the chosen drawer.
    QHash<QString, QString> chosenDrawers() const
    {
        QHash<QString, QString> out;
        for (int i = 0; i < m_files->topLevelItemCount(); ++i) {
            const QTreeWidgetItem *item = m_files->topLevelItem(i);
            const QString drawer = item->data(1, ArchiveFolderDelegate::kChosenDrawerRole).toString();
            if (item->checkState(0) == Qt::Checked && !drawer.isEmpty())
                out.insert(item->data(0, Qt::UserRole).toString(), drawer);
        }
        return out;
    }

private:
    void checkAll(Qt::CheckState state)
    {
        for (int i = 0; i < m_files->topLevelItemCount(); ++i)
            m_files->topLevelItem(i)->setCheckState(0, state);
    }

    QString m_workspace;
    QTreeWidget *m_files = nullptr;
    QComboBox *m_folderCombo = nullptr;
};

/// Checkbox picker for packing semantic-search results into a new folder.
/// Mirrors ArchiveDialog, but the destination is a NEW folder named by the user
/// (semantic results are virtual, not tied to an existing subfolder).
class SemanticPackDialog : public QDialog
{
public:
    explicit SemanticPackDialog(const QStringList &resultFiles, QWidget *parent = nullptr)
        : QDialog(parent)
    {
        setWindowTitle(QStringLiteral("打包搜尋結果為資料夾"));
        resize(460, 420);

        auto *mainLayout = new QVBoxLayout(this);
        mainLayout->addWidget(
            new QLabel(QStringLiteral("請勾選要打包的檔案 (取消勾選即不打包)："), this));

        m_fileList = new QListWidget(this);
        m_fileList->setSelectionMode(QAbstractItemView::NoSelection);
        for (const QString &path : resultFiles) {
            const QString clean = QDir::cleanPath(path);
            if (clean.isEmpty())
                continue;
            auto *item = new QListWidgetItem(QFileInfo(clean).fileName(), m_fileList);
            item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
            item->setCheckState(Qt::Checked);
            item->setData(Qt::UserRole, clean);
            item->setToolTip(clean);
        }
        mainLayout->addWidget(m_fileList, 1);

        auto *selectRow = new QHBoxLayout();
        auto *btnSelectAll = new QPushButton(QStringLiteral("全選"), this);
        auto *btnDeselectAll = new QPushButton(QStringLiteral("取消全選"), this);
        connect(btnSelectAll, &QPushButton::clicked, this, [this]() {
            for (int i = 0; i < m_fileList->count(); ++i)
                if (QListWidgetItem *item = m_fileList->item(i))
                    item->setCheckState(Qt::Checked);
        });
        connect(btnDeselectAll, &QPushButton::clicked, this, [this]() {
            for (int i = 0; i < m_fileList->count(); ++i)
                if (QListWidgetItem *item = m_fileList->item(i))
                    item->setCheckState(Qt::Unchecked);
        });
        selectRow->addWidget(btnSelectAll);
        selectRow->addWidget(btnDeselectAll);
        selectRow->addStretch(1);
        mainLayout->addLayout(selectRow);

        mainLayout->addWidget(new QLabel(QStringLiteral("新資料夾名稱："), this));
        m_folderEdit = new QLineEdit(this);
        m_folderEdit->setPlaceholderText(QStringLiteral("例如：財務報告"));
        mainLayout->addWidget(m_folderEdit);

        auto *buttonBox = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
        connect(buttonBox, &QDialogButtonBox::accepted, this, &QDialog::accept);
        connect(buttonBox, &QDialogButtonBox::rejected, this, &QDialog::reject);
        if (QPushButton *okBtn = buttonBox->button(QDialogButtonBox::Ok))
            okBtn->setEnabled(m_fileList->count() > 0);
        mainLayout->addWidget(buttonBox);
    }

    QString getFolderName() const { return m_folderEdit->text().trimmed(); }

    QStringList getCheckedFiles() const
    {
        QStringList out;
        for (int i = 0; i < m_fileList->count(); ++i) {
            QListWidgetItem *item = m_fileList->item(i);
            if (!item || item->checkState() != Qt::Checked)
                continue;
            const QString path = QDir::cleanPath(item->data(Qt::UserRole).toString());
            if (!path.isEmpty())
                out << path;
        }
        return out;
    }

private:
    QListWidget *m_fileList = nullptr;
    QLineEdit *m_folderEdit = nullptr;
};

namespace {
QString sanitizeTagFolderName(const QString &tag) {
    QString s = tag.trimmed();
    if (s.isEmpty()) {
        return QStringLiteral("_未命名標籤");
    }
    const QString invalid = QStringLiteral("<>:\"/\\|?*\r\n");
    for (QChar c : invalid) {
        s.replace(c, QLatin1Char('_'));
    }
    if (s == QLatin1String(".") || s == QLatin1String("..")) {
        s = QLatin1Char('_') + s;
    }
    return s;
}

/// Physical archive destination folder: AI-tagged files use the six drawer roots (from UI map + heuristics).
static QString sfPhysicalArchiveFolderNameForPrimaryTag(const QString &rawTag,
                                                        const QHash<QString, QString> &aiTagToDrawer)
{
    const QString trimmed = rawTag.trimmed();
    if (trimmed.isEmpty())
        return QStringLiteral("_未命名標籤");
    if (TagManager::hasAiPrefix(trimmed)) {
        if (sfIsSyntheticAiDrawerFolderTag(trimmed)) {
            const QString core = TagManager::stripAiPrefix(trimmed).trimmed();
            return sanitizeTagFolderName(sfNormalizePersistedDrawerValue(core));
        }
        auto it = aiTagToDrawer.constFind(trimmed);
        QString drawer = (it != aiTagToDrawer.cend()) ? it.value() : QString();
        if (drawer.isEmpty())
            drawer = sfHeuristicDrawerKeyForAiTag(trimmed);
        drawer = sfNormalizePersistedDrawerValue(drawer);
        return sanitizeTagFolderName(drawer);
    }
    return sanitizeTagFolderName(trimmed);
}

/// Canonical ten-drawer key for one raw file tag (empty if not an AI leaf/synthetic drawer tag line).
static QString sfResolveDrawerKeyForAiTag(const QString &rawTag,
                                          const QHash<QString, QString> &aiTagToDrawer)
{
    const QString trimmed = rawTag.trimmed();
    if (!TagManager::hasAiPrefix(trimmed))
        return QString();
    if (sfIsSyntheticAiDrawerFolderTag(trimmed)) {
        const QString core = TagManager::stripAiPrefix(trimmed).trimmed();
        return sfNormalizePersistedDrawerValue(core);
    }
    auto it = aiTagToDrawer.constFind(trimmed);
    QString drawer = (it != aiTagToDrawer.cend()) ? it.value() : QString();
    if (drawer.isEmpty())
        drawer = sfHeuristicDrawerKeyForAiTag(trimmed);
    return sfNormalizePersistedDrawerValue(drawer);
}

static bool sfIsGenericHeuristicArchiveTag(const QString &rawTag)
{
    const QString t = rawTag.trimmed();
    if (t.isEmpty() || TagManager::hasAiPrefix(t))
        return false;
    static const QSet<QString> kGeneric = {
        kTagDoc,
        kTagImage,
        kTagVideo,
        kTagAudio,
        kTagDb,
        QStringLiteral("⌨️程式碼"),
        QStringLiteral("📦壓縮檔"),
        QStringLiteral("🧩設定"),
        QStringLiteral("🧩 程式碼"),
        QStringLiteral("💻應用程式"),
        QStringLiteral("💻安裝檔"),
        QStringLiteral("📦備份檔"),
    };
    return kGeneric.contains(t);
}

static QString sfSemanticDrawerKeyForArchiveTag(const QString &rawTag)
{
    const QString trimmed = rawTag.trimmed();
    if (trimmed.isEmpty())
        return QString();
    const QString core = TagManager::hasAiPrefix(trimmed) ? TagManager::stripAiPrefix(trimmed).trimmed() : trimmed;
    if (core.isEmpty())
        return QString();
    return sfActiveDrawerCategoryLut().matchText(core);
}

static QString sfPhysicalArchiveFolderNameFromFallbackTags(const std::vector<QString> &fileTags,
                                                           const QHash<QString, QString> &aiTagToDrawer)
{
    for (const QString &raw : fileTags) {
        const QString trimmed = raw.trimmed();
        if (trimmed.isEmpty() || !TagManager::hasAiPrefix(trimmed) || sfIsSyntheticAiDrawerFolderTag(trimmed))
            continue;
        return sfPhysicalArchiveFolderNameForPrimaryTag(trimmed, aiTagToDrawer);
    }

    for (const QString &raw : fileTags) {
        const QString trimmed = raw.trimmed();
        if (trimmed.isEmpty() || sfIsGenericHeuristicArchiveTag(trimmed))
            continue;
        const QString drawer = sfSemanticDrawerKeyForArchiveTag(trimmed);
        if (!drawer.isEmpty() && drawer != QStringLiteral("📦 雜項"))
            return sanitizeTagFolderName(drawer);
        if (!TagManager::hasAiPrefix(trimmed))
            return sanitizeTagFolderName(trimmed);
    }

    for (const QString &raw : fileTags) {
        const QString trimmed = raw.trimmed();
        if (!trimmed.isEmpty())
            return sfPhysicalArchiveFolderNameForPrimaryTag(trimmed, aiTagToDrawer);
    }
    return QStringLiteral("_未命名標籤");
}

static QSet<QString> sfSanitizedAiDrawerFolderNames()
{
    QSet<QString> names;
    for (const QString &k : sfFixedAiClusterDrawerKeys())
        names.insert(sanitizeTagFolderName(k));
    return names;
}

static bool sfIsProtectedWorkspaceDirForArchiveCleanup(const QString &dirPath,
                                                       const QString &workspaceRoot,
                                                       const QSet<QString> &drawerNames)
{
    const QString rel = QDir(workspaceRoot).relativeFilePath(dirPath);
    if (rel.isEmpty() || rel == QLatin1String(".") || rel.startsWith(QLatin1String("..")))
        return true;
    if (rel == QStringLiteral(".smartfile") || rel.startsWith(QStringLiteral(".smartfile/")))
        return true;
    if (!rel.contains(QLatin1Char('/')) && drawerNames.contains(rel))
        return true;
    return false;
}

static void sfPruneEmptyDirectoryTree(const QString &dirRaw,
                                      const QString &workspaceRoot,
                                      const QSet<QString> &drawerNames)
{
    const QString dir = QDir::cleanPath(dirRaw);
    const QString root = QDir::cleanPath(workspaceRoot);
    if (dir.isEmpty() || root.isEmpty() || dir == root)
        return;
    if (!sfAbsolutePathUnderWorkspaceRoot(dir, root))
        return;
    if (sfIsProtectedWorkspaceDirForArchiveCleanup(dir, root, drawerNames))
        return;

    QDir d(dir);
    if (!d.exists())
        return;

    const QFileInfoList subs = d.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QFileInfo &fi : subs) {
        if (fi.isDir())
            sfPruneEmptyDirectoryTree(fi.absoluteFilePath(), workspaceRoot, drawerNames);
    }

    if (!d.exists() || !d.isEmpty() || sfIsProtectedWorkspaceDirForArchiveCleanup(dir, root, drawerNames))
        return;

    d.rmdir(dir);
}

static void sfPruneEmptyDirectoryChain(const QString &dirRaw,
                                       const QString &workspaceRoot,
                                       const QSet<QString> &drawerNames)
{
    QString cur = QDir::cleanPath(dirRaw);
    const QString root = QDir::cleanPath(workspaceRoot);
    while (!cur.isEmpty() && cur != root && sfAbsolutePathUnderWorkspaceRoot(cur, root)) {
        sfPruneEmptyDirectoryTree(cur, workspaceRoot, drawerNames);
        QDir d(cur);
        if (!d.exists() || !d.isEmpty() || sfIsProtectedWorkspaceDirForArchiveCleanup(cur, root, drawerNames))
            break;
        const QString parent = QFileInfo(cur).absolutePath();
        if (!d.rmdir(cur))
            break;
        cur = parent;
    }
}

static void sfCleanupEmptySourceDirsAfterPhysicalArchive(const QSet<QString> &sourceDirs,
                                                         const QString &workspaceRoot)
{
    if (sourceDirs.isEmpty())
        return;
    const QSet<QString> drawerNames = sfSanitizedAiDrawerFolderNames();
    QStringList ordered = sourceDirs.values();
    std::sort(ordered.begin(), ordered.end(), [](const QString &a, const QString &b) {
        return a.size() > b.size();
    });
    for (const QString &dir : std::as_const(ordered))
        sfPruneEmptyDirectoryChain(dir, workspaceRoot, drawerNames);
}

/// After optional misc exclusion: pick one drawer — fixed ten-drawer order when multiple remain.
static QString sfPickPrimaryDrawerFromDrawerSet(const QSet<QString> &drawers)
{
    if (drawers.isEmpty())
        return QString();
    if (drawers.size() == 1)
        return *drawers.constBegin();
    const QString kMisc = QStringLiteral("📦 雜項");
    for (const QString &k : sfFixedAiClusterDrawerKeys()) {
        if (k == kMisc)
            continue;
        if (drawers.contains(k))
            return k;
    }
    return *drawers.constBegin();
}

/// Primary folder for physical archive from all tags on a file (Sprint 11.19: misc excluded when mixed).
static QString sfPhysicalArchiveFolderNameFromAllFileTags(const std::vector<QString> &fileTags,
                                                          const QHash<QString, QString> &aiTagToDrawer)
{
    QSet<QString> drawerSet;
    for (const QString &raw : fileTags) {
        const QString dk = sfResolveDrawerKeyForAiTag(raw, aiTagToDrawer);
        if (!dk.isEmpty())
            drawerSet.insert(dk);
        if (TagManager::hasAiPrefix(raw) || sfIsGenericHeuristicArchiveTag(raw))
            continue;
        const QString semanticDrawer = sfSemanticDrawerKeyForArchiveTag(raw);
        if (!semanticDrawer.isEmpty() && semanticDrawer != QStringLiteral("📦 雜項"))
            drawerSet.insert(semanticDrawer);
    }

    if (!drawerSet.isEmpty()) {
        const QString kMisc = QStringLiteral("📦 雜項");
        if (drawerSet.size() > 1)
            drawerSet.remove(kMisc);
        if (!drawerSet.isEmpty()) {
            const QString primary = sfPickPrimaryDrawerFromDrawerSet(drawerSet);
            if (!primary.isEmpty())
                return sanitizeTagFolderName(primary);
        }
    }

    return sfPhysicalArchiveFolderNameFromFallbackTags(fileTags, aiTagToDrawer);
}

/// After undo moves a file out of a one-level archive drawer, remove the drawer dir if empty.
static void sfTryRemoveEmptyPhysicalArchiveDrawerDir(const QString &drawerDirRaw, const QString &workspaceRootRaw)
{
    const QString drawerDir = QDir::cleanPath(drawerDirRaw);
    const QString workspaceRoot = QDir::cleanPath(workspaceRootRaw);
    if (drawerDir.isEmpty() || workspaceRoot.isEmpty())
        return;
    if (drawerDir == workspaceRoot)
        return;

    const QString rel = QDir(workspaceRoot).relativeFilePath(drawerDir);
    if (rel.isEmpty() || rel.startsWith(QStringLiteral("..")) || rel.contains(QLatin1Char('/')))
        return;

    QDir dir(drawerDir);
    if (!dir.exists() || !dir.isEmpty())
        return;
    dir.rmdir(drawerDir);
}

} // namespace

void MainWindow::executeBatchArchiveForSelectedFiles()
{
    if (!fileList || rootPath.isEmpty()) return;
    const QString rootClean = QDir::cleanPath(rootPath);
    QStringList filesToMove;
    for (QListWidgetItem *it : fileList->selectedItems()) {
        const QString fp = QDir::cleanPath(it->data(Qt::UserRole).toString());
        if (fp.isEmpty()) continue;
        QFileInfo fi(fp);
        if (!fi.exists() || !fi.isFile()) continue;
        if (!sfAbsolutePathUnderWorkspaceRoot(fp, rootClean)) continue;
        std::vector<QString> tags;
        { QMutexLocker locker(&tagMutex); tags = tagManager.getTags(fp); }
        if (!tags.empty() && !filesToMove.contains(fp))
            filesToMove << fp;
    }
    if (filesToMove.isEmpty()) {
        QMessageBox::information(this, QStringLiteral("批次歸檔"),
            QStringLiteral("選取的檔案均無 AI 標籤，請先執行分析。"));
        return;
    }
    archiveFilesWithDialog(filesToMove);
}

QString MainWindow::archiveJournalAbsPath() const
{
    if (rootPath.trimmed().isEmpty())
        return QString();
    return QDir(QDir::cleanPath(rootPath))
        .absoluteFilePath(QStringLiteral(".smartfile/archive_journal.json"));
}

bool MainWindow::moveFileWithJournal(const QString &from, const QString &to)
{
    // Checked before journaling, so recovery never touches a file this run did not move.
    if (QFileInfo::exists(to) || !QFileInfo(from).isFile())
        return false;
    const QString jp = archiveJournalAbsPath();
    if (jp.isEmpty() || !SafeFileOps::appendToJournal(jp, {from, to}))
        return false;
    if (!SafeFileOps::moveFile(from, to))
        return false;
    if (m_aiSummaryByPath.contains(from)) // or the file would look unanalysed until the next start
        m_aiSummaryByPath.insert(to, m_aiSummaryByPath.take(from));
    if (m_lowConfidencePaths.remove(from))
        m_lowConfidencePaths.insert(to);
    QMutexLocker locker(&tagMutex);
    tagManager.relocateFilePath(from, to, false);
    return true;
}

void MainWindow::reportUnmovedFiles(const QStringList &paths)
{
    if (paths.isEmpty())
        return;
    QStringList names;
    for (const QString &p : paths.mid(0, 10))
        names << QStringLiteral("- ") + QFileInfo(p).fileName();
    if (paths.size() > names.size())
        names << QStringLiteral("…");
    QMessageBox::warning(this, QStringLiteral("Smartflie"),
                         LanguageManager::instance().getText(QStringLiteral("files_not_moved"))
                             .arg(paths.size()).arg(names.join(QLatin1Char('\n'))));
}

void MainWindow::clearArchiveJournalFile()
{
    const QString jp = archiveJournalAbsPath();
    if (!jp.isEmpty())
        QFile::remove(jp);
}

void MainWindow::pushArchiveUndoBatch(const QList<QPair<QString, QString>> &batch)
{
    if (batch.isEmpty())
        return;
    m_archiveUndoStack.append(batch);
    while (m_archiveUndoStack.size() > kArchiveUndoDepth)
        m_archiveUndoStack.removeFirst();
    if (btnUndoPhysicalArchive)
        btnUndoPhysicalArchive->setEnabled(true);
}

void MainWindow::recoverPendingArchiveJournal()
{
    const QString jp = archiveJournalAbsPath();
    if (jp.isEmpty() || !QFile::exists(jp))
        return;
    // Only moves that really happened and can be undone: target present, old place free.
    QList<SafeFileOps::Move> moves = SafeFileOps::readJournal(jp);
    moves.removeIf([](const SafeFileOps::Move &m) {
        return !QFileInfo(m.second).isFile() || QFileInfo::exists(m.first);
    });
    if (moves.isEmpty()) {
        QFile::remove(jp);
        return;
    }

    auto &lm = LanguageManager::instance();
    const auto answer = QMessageBox::question(
        this, lm.getText(QStringLiteral("archive_recover_title")),
        lm.getText(QStringLiteral("archive_recover_body")).arg(moves.size()),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::Yes);

    int restored = 0;
    for (auto m = moves.crbegin(); m != moves.crend(); ++m) {
        const bool rolledBack = answer == QMessageBox::Yes && SafeFileOps::moveFile(m->second, m->first);
        restored += rolledBack;
        // Tags may have been saved before or after the move; file them under where the file is now.
        QMutexLocker locker(&tagMutex);
        if (rolledBack)
            tagManager.relocateFilePath(m->second, m->first, false);
        else
            tagManager.relocateFilePath(m->first, m->second, false);
    }
    {
        QMutexLocker locker(&tagMutex);
        tagManager.saveTags();
    }
    QFile::remove(jp);
    logToUI(lm.getText(QStringLiteral("archive_recover_done")).arg(restored));
    scanFiles();
    updateTagList();
}

void MainWindow::executePhysicalArchive() {
    auto &lm = LanguageManager::instance();
    if (rootPath.isEmpty()) {
        QMessageBox::information(this, lm.getText(QStringLiteral("physical_archive_confirm_title")),
                                 lm.getText(QStringLiteral("physical_archive_need_workspace")));
        return;
    }

    const QString rootClean = QDir::cleanPath(rootPath);

    QStringList filesToMove;
    const QString current = QDir::cleanPath(currentFilePath());
    if (!current.isEmpty()) {
        QFileInfo fi(current);
        if (fi.exists() && fi.isFile() && sfAbsolutePathUnderWorkspaceRoot(current, rootClean)) {
            std::vector<QString> tags;
            {
                QMutexLocker locker(&tagMutex);
                tags = tagManager.getTags(current);
            }
            if (!tags.empty())
                filesToMove.append(current);
        }
    }

    if (filesToMove.isEmpty()) {
        std::vector<QString> taggedPaths;
        {
            QMutexLocker locker(&tagMutex);
            taggedPaths = tagManager.taggedFilePaths();
        }
        for (const QString &pathEntry : taggedPaths) {
            const QString srcPath = QDir::cleanPath(pathEntry);
            if (!sfAbsolutePathUnderWorkspaceRoot(srcPath, rootClean))
                continue;
            const QFileInfo fiSrc(srcPath);
            if (!fiSrc.exists() || !fiSrc.isFile())
                continue;
            const QString rel = QDir(rootClean).relativeFilePath(fiSrc.absoluteFilePath());
            if (rel.startsWith(QStringLiteral("..")))
                continue;
            if (rel == QStringLiteral(".smartfile") || rel.startsWith(QStringLiteral(".smartfile/")))
                continue;
            if (!filesToMove.contains(srcPath))
                filesToMove.append(srcPath);
        }
    }

    if (filesToMove.isEmpty()) {
        qDebug() << "executePhysicalArchive: no tagged files to archive";
        QMessageBox::information(this, lm.getText(QStringLiteral("physical_archive_confirm_title")),
                                 lm.getText(QStringLiteral("physical_archive_no_moves")));
        return;
    }

    archiveFilesWithDialog(filesToMove);
}

void MainWindow::archiveFilesWithDialog(const QStringList &filesToMove)
{
    auto &lm = LanguageManager::instance();
    const QString rootClean = QDir::cleanPath(rootPath);

    // The app's own file: once moved, the next start would replace it with the default categories.
    QStringList candidates = filesToMove;
    candidates.removeAll(QDir::cleanPath(categoriesConfigPath()));
    if (candidates.isEmpty()) {
        QMessageBox::information(this, lm.getText(QStringLiteral("physical_archive_confirm_title")),
                                 lm.getText(QStringLiteral("physical_archive_no_moves")));
        return;
    }

    classifyBeforeArchiving(candidates);
    QList<ArchivePlanEntry> plan;
    for (const QString &file : std::as_const(candidates)) {
        const QString path = QDir::cleanPath(file);
        plan.append({path, archiveFolderForFile(path), suggestedDrawersForFile(path)});
    }
    QStringList drawers = m_categoryLut.drawerKeys();
    drawers.removeAll(QStringLiteral("📦 雜項"));
    ArchiveDialog dialog(plan, drawers, rootClean, this);
    dialog.resize(720, 480);
    if (dialog.exec() != QDialog::Accepted)
        return;

    const QString targetFolder = dialog.getSelectedFolder();
    const QStringList confirmedFiles = dialog.getCheckedFiles();
    if (confirmedFiles.isEmpty()) {
        QMessageBox::information(this, lm.getText(QStringLiteral("physical_archive_confirm_title")),
                                 lm.getText(QStringLiteral("physical_archive_no_moves")));
        return;
    }

    if (targetFolder == kArchiveAiDefaultMarker) {
        const QHash<QString, QString> chosen = dialog.chosenDrawers();
        for (auto it = chosen.constBegin(); it != chosen.constEnd(); ++it)
            assignDrawerToFile(it.key(), it.value());
    }

    QList<QPair<QString, QString>> moveBatch;     // (newPath, oldPath) for undo
    QStringList notMoved;

    QSet<QString> sourceDirsForCleanup;
    int movedCount = 0;

    for (const QString &oldPath : confirmedFiles) {
        const QString srcPath = QDir::cleanPath(oldPath);
        const QFileInfo fiSrc(srcPath);
        if (!fiSrc.exists() || !fiSrc.isFile())
            continue;

        QString destFolder;
        if (targetFolder == kArchiveAiDefaultMarker) {
            destFolder = archiveFolderForFile(srcPath);
        } else {
            destFolder = targetFolder.trimmed();
        }

        if (destFolder.isEmpty())
            continue;

        const QString destDir = QDir(rootClean).absoluteFilePath(destFolder);
        const QString destPath = QDir(destDir).absoluteFilePath(fiSrc.fileName());
        if (QDir::cleanPath(fiSrc.absolutePath()) == QDir::cleanPath(destDir))
            continue;

        if (!moveFileWithJournal(srcPath, destPath)) {
            notMoved << srcPath;
            continue;
        }

        ++movedCount;
        moveBatch.push_back(qMakePair(destPath, srcPath));
        sourceDirsForCleanup.insert(fiSrc.absolutePath());
    }

    reportUnmovedFiles(notMoved);
    if (movedCount == 0) {
        clearArchiveJournalFile();
        QMessageBox::information(this, lm.getText(QStringLiteral("physical_archive_confirm_title")),
                                 lm.getText(QStringLiteral("physical_archive_no_moves")));
        return;
    }

    sfCleanupEmptySourceDirsAfterPhysicalArchive(sourceDirsForCleanup, rootClean);

    {
        QMutexLocker locker(&tagMutex);
        tagManager.saveTags();
    }

    clearArchiveJournalFile();
    pushArchiveUndoBatch(moveBatch);

    logToUI(QStringLiteral("Physical archive: moved %1 file(s).").arg(movedCount));

    scanFiles();
    updateTagList();
    const QString fp = currentFilePath();
    if (!fp.isEmpty())
        updateTagDisplayForFile(fp);

    syncGraphWidgetFilterContext();
    if (m_graphWidget) {
        logToUI(QStringLiteral("Graph: rebuilding after archive…"));
        m_graphWidget->buildGraph();
    }

    if (folderModel) {
        folderModel->setRootPath(QString());
        folderModel->setRootPath(rootClean);
        if (proxyModel)
            proxyModel->setWorkspace(rootClean);
        if (proxyModel && folderTree) {
            const QString parentDir = QFileInfo(rootClean).path();
            folderTree->setRootIndex(proxyModel->mapFromSource(folderModel->index(parentDir)));
        }
        const QString treePath = !currentPath.isEmpty() ? QDir::cleanPath(currentPath) : rootClean;
        if (sfAbsolutePathUnderWorkspaceRoot(treePath, rootClean))
            setFolderTreeCurrentPath(treePath);
        else
            setFolderTreeCurrentPath(rootClean);
    }
}

void MainWindow::undoLastPhysicalArchive() {
    if (m_archiveUndoStack.isEmpty()) {
        QMessageBox::information(this, QStringLiteral("回上一步 (復原歸檔)"), QStringLiteral("沒有可復原的歸檔紀錄。"));
        return;
    }

    const int answer = QMessageBox::question(
        this,
        QStringLiteral("回上一步 (復原歸檔)"),
        QStringLiteral("將會把上一輪實體歸檔移動的檔案全部搬回原路徑。是否繼續？"),
        QMessageBox::Yes | QMessageBox::No,
        QMessageBox::No);
    if (answer != QMessageBox::Yes) {
        return;
    }

    const QList<QPair<QString, QString>> batch = m_archiveUndoStack.takeLast();
    QList<QPair<QString, QString>> stillArchived;
    QStringList notMoved;

    bool movedAny = false;
    for (const auto &p : batch) {
        const QString newPath = QDir::cleanPath(p.first);
        const QString oldPath = QDir::cleanPath(p.second);

        if (!QFileInfo(newPath).isFile())
            continue; // deleted or moved on since; nothing left to restore

        if (!sfAbsolutePathUnderWorkspaceRoot(oldPath, rootPath) || !moveFileWithJournal(newPath, oldPath)) {
            stillArchived << p;
            notMoved << newPath;
            continue;
        }

        movedAny = true;
        sfTryRemoveEmptyPhysicalArchiveDrawerDir(QFileInfo(newPath).absolutePath(), rootPath);
    }

    if (movedAny) {
        QMutexLocker locker(&tagMutex);
        tagManager.saveTags();
    }

    clearArchiveJournalFile();
    // Keep what could not be restored so undo can be retried, but never let it block older steps.
    if (movedAny)
        pushArchiveUndoBatch(stillArchived);
    else if (!stillArchived.isEmpty())
        m_archiveUndoStack.prepend(stillArchived);
    if (btnUndoPhysicalArchive) {
        btnUndoPhysicalArchive->setEnabled(!m_archiveUndoStack.isEmpty());
    }
    reportUnmovedFiles(notMoved);

    scanFiles();
    updateTagList();
    const QString fp = currentFilePath();
    if (!fp.isEmpty()) {
        updateTagDisplayForFile(fp);
    }
}

void MainWindow::bumpWorkspaceEpochAndPurgeStaleAsyncWork()
{
    cancelFlag.store(true, std::memory_order_release);

    m_analysisQueue.clear();
    m_pendingResults.clear();
    m_pendingPrioritySingleFile.clear();

    m_isBatchMode = false;
    m_totalBatchSize = 0;
    m_batchCompletedCount = 0;
    m_batchHashToPaths.clear();
    m_batchNameConflictPaths.clear();
    m_batchTriggeredByBackgroundAuto = false;
    m_backgroundAnalyzeFolderLabel.clear();

    if (m_dirDebounceTimer)
        m_dirDebounceTimer->stop();
    if (m_bgAutoAnalyzeDebounce)
        m_bgAutoAnalyzeDebounce->stop();

    if (m_dirWatcher) {
        const QStringList dirs = m_dirWatcher->directories();
        if (!dirs.isEmpty())
            m_dirWatcher->removePaths(dirs);
    }
    m_recursiveWatchPaths.clear();

    setUiBusy(false);
    setHeroSemanticBusy(false);
    m_semanticSearchUiApplying = false;

    // Do NOT call QFuture::cancel() on futures tied to QFutureWatcher::finished handlers that read
    // watcher->result() — cancellation can leave the result store invalid and crash in result() (SIGSEGV).

    m_workspaceEpoch.fetch_add(1, std::memory_order_acq_rel);
    dropPendingPreview();

    m_persistRedundancyHash.clear();
    m_persistRedundancyName.clear();
    m_tcAccumFilesAnalyzed = 0;
    m_tcAccumTagAdds = 0;
    refreshTaskCenterRedundancyTreeUi();

    m_analysisUiWorkActive = false;
    m_activeAnalysisWorkers = 0;
    m_currentAnalyzingFile.clear();
    cancelFlag.store(false, std::memory_order_release);
    m_isConsolidatingTags = false;
    updateStartAnalysisButtonUi();
}

void MainWindow::mapsHomeFixAndSetRoot(const QString &dir) {
    bumpWorkspaceEpochAndPurgeStaleAsyncWork();
    QFileInfo fi(dir);
    const QString abs = fi.exists() ? fi.absoluteFilePath() : QDir::homePath();
    rootPath = abs;
    currentPath = abs;

    if (m_btnSimpleAnalyze)
        m_btnSimpleAnalyze->setEnabled(m_simpleModeEnabled && !rootPath.isEmpty());

    if (m_dirWatcher) {
        const QStringList oldDirs = m_dirWatcher->directories();
        if (!oldDirs.isEmpty()) m_dirWatcher->removePaths(oldDirs);
    }
    m_recursiveWatchPaths.clear();

    folderModel->setRootPath(rootPath);
    if (proxyModel) {
        proxyModel->setWorkspace(rootPath);
        const QString parentDir = QFileInfo(rootPath).path();
        folderTree->setRootIndex(proxyModel->mapFromSource(folderModel->index(parentDir)));
    }
    setFolderTreeCurrentPath(rootPath);

    tagManager.loadTags(rootPath.toStdString());
    tagManager.repairMalformedTagKeys();
    m_archiveUndoStack.clear();
    if (btnUndoPhysicalArchive)
        btnUndoPhysicalArchive->setEnabled(false);
    recoverPendingArchiveJournal();
    relinkOrphanedTagsByContentHash();
    m_embeddingByHash.clear();
    m_embeddingIndexLoaded = false;
    loadCorrectionLogs();
    reloadCategoriesConfigFromWorkspace();
    disableSemanticOverlays();
    if (m_fileListPageStack)
        m_fileListPageStack->setCurrentIndex(0);
    if (fileListMode == FileListMode::SemanticResults)
        fileListMode = FileListMode::PhysicalFolder;
    loadAiUiDrawerAssignments();
    m_analysisByContentHash.clear();
    {
        QMutexLocker locker(&tagMutex);
        tagManager.exportHashAnalysisCache(&m_analysisByContentHash);
    }
    purgeStaleAiCacheAfterMetadataLoad();
    restorePersistedAnalysisUiState();
    applyFilesystemWatchPolicy();
    ensureRecursiveWatchCoversWorkspace();
    updateBackgroundStatusLabel();
    updateStartAnalysisButtonUi();
    refreshWorkspacePickerTitle();
    if (m_settingsPanel)
        m_settingsPanel->setRootPath(rootPath);
    sfPersistLastWorkspacePath(rootPath);
    syncGraphWidgetFilterContext();
}

void MainWindow::syncGraphWidgetFilterContext()
{
    if (!m_graphWidget)
        return;
    m_graphWidget->setFilterContext(rootPath, m_aiTagToDrawerKey);
}

void MainWindow::refreshWorkspacePickerTitle()
{
    if (!m_btnWorkspacePicker)
        return;

    const QString home = QDir::cleanPath(QDir::homePath());
    const QString root = QDir::cleanPath(rootPath);
    QString label;
    if (root.isEmpty() || root == home) {
        label = LanguageManager::instance().getText(QStringLiteral("本機磁碟 (Home)"));
    } else {
        const QString folderName = QFileInfo(root).fileName();
        label = folderName.isEmpty() ? root : folderName;
    }
    m_btnWorkspacePicker->setText(QStringLiteral("📁 %1 ▼").arg(label));
}

void MainWindow::setFolderTreeCurrentPath(const QString &absDir) {
    const QModelIndex srcIdx = folderModel->index(absDir);
    const QModelIndex idx = proxyModel ? proxyModel->mapFromSource(srcIdx) : srcIdx;
    if (idx.isValid()) {
        folderTree->setCurrentIndex(idx);
        folderTree->scrollTo(idx, QAbstractItemView::PositionAtCenter);
        folderTree->expand(idx);
    }
}

void MainWindow::pushHistory(const QString &path) {
    if (path.isEmpty()) return;
    if (navIndex >= 0 && navIndex < navHistory.size() && navHistory[navIndex] == path) {
        syncNavigationButtons();
        return;
    }
    while (navHistory.size() > navIndex + 1) navHistory.removeLast();
    navHistory.push_back(path);
    navIndex = navHistory.size() - 1;
    syncNavigationButtons();
}

void MainWindow::syncNavigationButtons() {
    const bool lockNav = m_isAnalysisRunning || m_isBatchMode || m_analysisUiWorkActive
                         || m_activeAnalysisWorkers > 0 || (watcher && watcher->isRunning());
    if (lockNav)
        return;
    if (btnBack)
        btnBack->setEnabled(navIndex > 0);
    if (btnForward)
        btnForward->setEnabled(navIndex >= 0 && navIndex + 1 < navHistory.size());
}

void MainWindow::navigateToFolder(const QString &path, bool pushToHistory) {
    if (path.isEmpty()) return;
    if (m_isAnalysisRunning)
        return;
    haltInFlightAnalysisWork();
    QFileInfo fi(path);
    if (!fi.exists() || !fi.isDir()) return;
    disableSemanticOverlays();
    if (m_fileListPageStack)
        m_fileListPageStack->setCurrentIndex(0);
    if (fileListMode == FileListMode::SemanticResults)
        fileListMode = FileListMode::PhysicalFolder;
    currentPath = fi.absoluteFilePath();
    if (pushToHistory) pushHistory(currentPath);
    setFolderTreeCurrentPath(currentPath);
    scanFiles();
    sortFileList();
    if (fileList && fileList->viewport())
        fileList->viewport()->update();
}

void MainWindow::goBack() {
    if (m_isAnalysisRunning)
        return;
    if (navIndex <= 0) return;
    haltInFlightAnalysisWork();
    --navIndex;
    const QString path = navHistory[navIndex];
    currentPath = path;
    disableSemanticOverlays();
    fileListMode = FileListMode::PhysicalFolder;
    activeVirtualTag.clear();
    setFolderTreeCurrentPath(currentPath);
    syncNavigationButtons();
    scanFiles();
    sortFileList();
    if (fileList && fileList->viewport())
        fileList->viewport()->update();
}

void MainWindow::goForward() {
    if (m_isAnalysisRunning)
        return;
    if (navIndex + 1 >= navHistory.size()) return;
    haltInFlightAnalysisWork();
    ++navIndex;
    const QString path = navHistory[navIndex];
    currentPath = path;
    disableSemanticOverlays();
    fileListMode = FileListMode::PhysicalFolder;
    activeVirtualTag.clear();
    setFolderTreeCurrentPath(currentPath);
    syncNavigationButtons();
    scanFiles();
    sortFileList();
    if (fileList && fileList->viewport())
        fileList->viewport()->update();
}

void MainWindow::goHome() {
    if (m_isAnalysisRunning)
        return;
    bumpWorkspaceEpochAndPurgeStaleAsyncWork();
    const QString home = QDir::homePath();
    rootPath = home;
    currentPath = home;

    if (m_dirWatcher) {
        const QStringList oldDirs = m_dirWatcher->directories();
        if (!oldDirs.isEmpty()) m_dirWatcher->removePaths(oldDirs);
    }
    m_recursiveWatchPaths.clear();

    folderModel->setRootPath(rootPath);
    refreshWorkspacePickerTitle();
    if (proxyModel) {
        const QString homeParent = QFileInfo(home).path();
        proxyModel->setWorkspace(home);
        folderTree->setRootIndex(proxyModel->mapFromSource(folderModel->index(homeParent)));
    }
    fileListMode = FileListMode::PhysicalFolder;
    activeVirtualTag.clear();
    navHistory.clear();
    navIndex = -1;
    pushHistory(currentPath);
    setFolderTreeCurrentPath(currentPath);

    tagManager.loadTags(rootPath.toStdString());
    tagManager.repairMalformedTagKeys();
    m_archiveUndoStack.clear();
    if (btnUndoPhysicalArchive)
        btnUndoPhysicalArchive->setEnabled(false);
    m_embeddingByHash.clear();
    m_embeddingIndexLoaded = false;
    loadCorrectionLogs();
    loadAiUiDrawerAssignments();
    m_analysisByContentHash.clear();
    {
        QMutexLocker locker(&tagMutex);
        tagManager.exportHashAnalysisCache(&m_analysisByContentHash);
    }
    purgeStaleAiCacheAfterMetadataLoad();
    restorePersistedAnalysisUiState();
    applyFilesystemWatchPolicy();

    scanFiles();
    sortFileList();
    if (fileList && fileList->viewport())
        fileList->viewport()->update();
    sfPersistLastWorkspacePath(home);
}

void MainWindow::onSortChanged(int) {
    sortFileList();
}

void MainWindow::sortFileList() {
    if (!fileList) return;
    const QString sortKeep = !m_fileListReselectPendingPath.isEmpty() ? m_fileListReselectPendingPath
                                                                       : currentFilePath();
    const int mode = cmbSort ? cmbSort->currentIndex() : 0;
    if (mode == 0) {
        QList<QListWidgetItem *> items;
        while (fileList->count() > 0) items.push_back(fileList->takeItem(0));
        std::sort(items.begin(), items.end(), [](QListWidgetItem *a, QListWidgetItem *b) {
            const QString pa = a->data(Qt::UserRole).toString();
            const QString pb = b->data(Qt::UserRole).toString();
            return baseName(pa).localeAwareCompare(baseName(pb)) < 0;
        });
        for (auto *it : items) fileList->addItem(it);
        filterFiles(); // re-adding a row makes it visible again
        if (!sortKeep.isEmpty()) {
            if (reselectFileInList(sortKeep))
                m_fileListReselectPendingPath.clear();
        }
        return;
    }

    QList<QListWidgetItem *> items;
    while (fileList->count() > 0) items.push_back(fileList->takeItem(0));

    std::sort(items.begin(), items.end(), [mode](QListWidgetItem *a, QListWidgetItem *b) {
        const QString pa = a->data(Qt::UserRole).toString();
        const QString pb = b->data(Qt::UserRole).toString();
        const QFileInfo fa(pa);
        const QFileInfo fb(pb);
        if (mode == 1) {
            const auto ta = fa.lastModified();
            const auto tb = fb.lastModified();
            if (ta == tb) return baseName(pa).localeAwareCompare(baseName(pb)) < 0;
            return ta > tb;
        }
        const qint64 sa = fa.size();
        const qint64 sb = fb.size();
        if (sa == sb) return baseName(pa).localeAwareCompare(baseName(pb)) < 0;
        return sa > sb;
    });

    for (auto *it : items) fileList->addItem(it);
    filterFiles();
    if (!sortKeep.isEmpty()) {
        if (reselectFileInList(sortKeep))
            m_fileListReselectPendingPath.clear();
    }
}

void MainWindow::openFolder() {
    const QString dir = QFileDialog::getExistingDirectory(
        this,
        QStringLiteral("選擇資料夾"),
        rootPath.isEmpty() ? QDir::homePath() : rootPath,
        QFileDialog::ShowDirsOnly | QFileDialog::DontResolveSymlinks);
    if (dir.isEmpty()) return;
    mapsHomeFixAndSetRoot(dir);
    if (proxyModel) {
        proxyModel->setWorkspace(dir);
        const QString parentDir = QFileInfo(dir).path();
        folderTree->setRootIndex(proxyModel->mapFromSource(folderModel->index(parentDir)));
    }
    navHistory.clear();
    navIndex = -1;
    pushHistory(currentPath);
    fileListMode = FileListMode::PhysicalFolder;
    activeVirtualTag.clear();
    scanFiles();
    sortFileList();
    if (fileList && fileList->viewport())
        fileList->viewport()->update();
}

QString MainWindow::currentFilePath() const {
    const auto selected = fileList->selectedItems();
    if (selected.isEmpty()) return {};
    return selected.first()->data(Qt::UserRole).toString();
}

namespace {

const QSet<QString> &junkFileSuffixes()
{
    static const QSet<QString> k = [] {
        QSet<QString> s;
        const QStringList parts = QStringLiteral(
                                      "ds_store,ini,cfg,plist,dll,so,dylib,sys,cab,tmp,bak,log,o,obj,class,pyc")
                                      .split(QLatin1Char(','));
        for (const QString &p : parts) s.insert(p.trimmed().toLower());
        return s;
    }();
    return k;
}

bool isJunkFilename(const QString &fileNameLower)
{
    static const QStringList kExact = {QStringLiteral("desktop.ini"), QStringLiteral("thumbs.db"),
                                       QStringLiteral("license"), QStringLiteral("copying")};
    return kExact.contains(fileNameLower);
}

bool sfSemanticWorkerIsAnalyzableFile(const QFileInfo &fi)
{
    if (!fi.exists() || fi.isDir()) return false;
    const QString fnLower = fi.fileName().toLower();
    if (isJunkFilename(fnLower)) return false;
    const QString sfx = fi.suffix().toLower();
    if (!sfx.isEmpty() && junkFileSuffixes().contains(sfx)) return false;
    if (fi.isSymLink()) {
        const QString target = fi.symLinkTarget();
        if (!target.isEmpty() && QFileInfo(target).isDir()) return false;
    }
    return true;
}

} // namespace

bool MainWindow::isAnalyzableFile(const QFileInfo &fi) const {
    if (!fi.exists()) return false;
    if (fi.isDir()) return false;

    const QString fnLower = fi.fileName().toLower();
    if (isJunkFilename(fnLower)) return false;

    const QString sfx = fi.suffix().toLower();
    if (!sfx.isEmpty() && junkFileSuffixes().contains(sfx)) return false;

    if (fi.isSymLink()) {
        const QString target = fi.symLinkTarget();
        if (!target.isEmpty() && QFileInfo(target).isDir()) return false;
    }
    return true;
}

bool MainWindow::pathHasUsableAnalysisSummary(const QString &absPathIn) const
{
    const QString path = QDir::cleanPath(absPathIn);
    if (path.isEmpty()) return false;
    if (!sfPathHasAnalyzableTextOrDocSuffix(path)) return false;
    if (m_aiSummaryByPath.contains(path)) {
        if (sfSummaryAcceptableForStorage(m_aiSummaryByPath.value(path)))
            return true;
    }
    const auto pit = m_pendingResults.constFind(path);
    if (pit != m_pendingResults.cend()) {
        const QString s = pit.value().value(QStringLiteral("summary")).toString();
        if (sfSummaryAcceptableForStorage(s))
            return true;
    }
    return false;
}

void MainWindow::purgeStaleAiCacheAfterMetadataLoad()
{
    QStringList removePaths;
    for (auto it = m_aiSummaryByPath.constBegin(); it != m_aiSummaryByPath.constEnd(); ++it) {
        const QString path = it.key();
        const QString sum = it.value();
        if (!sfSummaryAcceptableForStorage(sum) || !sfPathHasAnalyzableTextOrDocSuffix(path))
            removePaths.append(path);
    }
    for (const QString &p : removePaths)
        m_aiSummaryByPath.remove(p);

    {
        QMutexLocker locker(&tagMutex);
        tagManager.purgeInvalidHashAnalysisCache(false);
    }
    m_analysisByContentHash.clear();
    {
        QMutexLocker locker(&tagMutex);
        tagManager.exportHashAnalysisCache(&m_analysisByContentHash);
    }
}

void MainWindow::restorePersistedAnalysisUiState()
{
    std::vector<QString> paths;
    {
        QMutexLocker locker(&tagMutex);
        paths = tagManager.taggedFilePaths();
    }

    for (const QString &pathRaw : paths) {
        const QString path = QDir::cleanPath(pathRaw);
        if (path.isEmpty())
            continue;

        QString hashHex;
        {
            QMutexLocker locker(&tagMutex);
            hashHex = tagManager.fileContentHash(path);
        }
        if (hashHex.isEmpty())
            continue;

        QJsonObject cache;
        if (m_analysisByContentHash.contains(hashHex)) {
            cache = m_analysisByContentHash.value(hashHex);
        } else {
            QMutexLocker locker(&tagMutex);
            if (!tagManager.tryGetHashAnalysis(hashHex, &cache))
                continue;
        }

        const QString summary = cache.value(QStringLiteral("summary")).toString().trimmed();
        if (!sfSummaryAcceptableForStorage(summary))
            continue;
        m_aiSummaryByPath.insert(path, summary);
        if (cache.value(QStringLiteral("low_confidence")).toBool())
            m_lowConfidencePaths.insert(path);
    }

    updateTagList();
    refreshFileAndFolderAnalysisIndicators();
}

QMap<QString, QSet<QString>> MainWindow::collectSameBaseNameDifferentHashGroups() const
{
    QMap<QString, QSet<QString>> byBase;
    const QString rootClean = QDir::cleanPath(rootPath);

    std::vector<QString> paths;
    {
        QMutexLocker locker(&tagMutex);
        paths = tagManager.taggedFilePaths();
    }

    for (const QString &pathRaw : paths) {
        const QString path = QDir::cleanPath(pathRaw);
        if (path.isEmpty() || !sfAbsolutePathUnderWorkspaceRoot(path, rootClean))
            continue;

        QString hashHex;
        {
            QMutexLocker locker(&tagMutex);
            hashHex = tagManager.fileContentHash(path);
        }
        if (hashHex.isEmpty())
            continue;

        const QString base = QFileInfo(path).completeBaseName();
        if (base.isEmpty())
            continue;
        byBase[base].insert(path);
    }

    QMap<QString, QSet<QString>> conflicts;
    for (auto it = byBase.constBegin(); it != byBase.constEnd(); ++it) {
        if (it.value().size() < 2)
            continue;

        QSet<QString> hashes;
        for (const QString &path : it.value()) {
            QString hashHex;
            {
                QMutexLocker locker(&tagMutex);
                hashHex = tagManager.fileContentHash(path);
            }
            if (!hashHex.isEmpty())
                hashes.insert(hashHex);
        }
        if (hashes.size() > 1)
            conflicts.insert(it.key(), it.value());
    }
    return conflicts;
}

void MainWindow::scanFiles() {
    if (fileListMode == FileListMode::VirtualTag) {
        populateVirtualTagFiles(activeVirtualTag);
    } else if (fileListMode == FileListMode::SemanticResults) {
        populateSemanticResultFiles();
    } else {
        scanPhysicalFolder();
    }

    if (m_mainTabWidget && m_graphWidget && m_graphTab && m_mainTabWidget->currentWidget() == m_graphTab) {
        syncGraphWidgetFilterContext();
        m_graphWidget->buildGraph();
    }
}

void MainWindow::scanPhysicalFolder() {
    snapshotFileListSelectionForListRebuild();
    m_pendingFilesToDisplay.clear();
    m_currentLoadedCount = 0;

    const bool recursive = chkRecursive && chkRecursive->isChecked();
    int count = 0;

    const QDirIterator::IteratorFlags flags =
        recursive ? QDirIterator::Subdirectories : QDirIterator::NoIteratorFlags;

    QDirIterator it(currentPath, QDir::Files | QDir::NoDotAndDotDot, flags);
    while (it.hasNext()) {
        const QString filePath = it.next();
        if (PathUtils::isInDotFolder(filePath, currentPath)) continue;
        const QFileInfo fileInfo(filePath);
        if (!fileInfo.exists()) continue;
        if (!isAnalyzableFile(fileInfo)) continue;
        const QString fileName = fileInfo.fileName();
        m_pendingFilesToDisplay.push_back(filePath);
        ++count;
    }

    updateTagList();

    {
        auto &lm = LanguageManager::instance();
        const QString scope = recursive ? lm.getText(QStringLiteral("遞迴")) : lm.getText(QStringLiteral("僅此層"));
        lblStatus->setText(QStringLiteral("%1: %2 | %3: %4 [%5]")
                               .arg(lm.getText(QStringLiteral("資料夾")))
                               .arg(currentPath)
                               .arg(lm.getText(QStringLiteral("檔案數")))
                               .arg(count)
                               .arg(scope));
    }

    if (fileList)
        fileList->clear();
    renderFileListBatch(BATCH_SIZE);

    if (m_pendingFilesToDisplay.empty())
        showEmptyStatePage();
    else
        hideEmptyStatePage();
    updateNextStepHint();
}

void MainWindow::populateVirtualTagFiles(const QString &tag) {
    snapshotFileListSelectionForListRebuild();
    fileListMode = FileListMode::VirtualTag;
    if (cmbTagFilter) {
        cmbTagFilter->blockSignals(true);
        cmbTagFilter->setCurrentIndex(0);
        cmbTagFilter->blockSignals(false);
    }
    if (fileList)
        fileList->clear();
    m_pendingFilesToDisplay.clear();
    m_currentLoadedCount = 0;
    if (tag.isEmpty()) {
        if (btnLoadMore) btnLoadMore->hide();
        if (btnLoadAll) btnLoadAll->hide();
        m_fileListReselectPendingPath.clear();
        return;
    }

    {
        QMutexLocker locker(&tagMutex);
        const std::vector<QString> raw = tagManager.getFilesByTag(tag);
        m_pendingFilesToDisplay.clear();
        m_pendingFilesToDisplay.reserve(raw.size());
        for (const QString &p : raw) {
            const QFileInfo finfo(p);
            if (!sfAbsolutePathUnderWorkspaceRoot(p, rootPath)) continue;
            if (!isAnalyzableFile(finfo)) continue;
            m_pendingFilesToDisplay.push_back(p);
        }
    }

    auto translateVirtualTagForDisplay = [&](const QString &raw) {
        auto &lm = LanguageManager::instance();
        QString t = raw.trimmed();
        if (t.isEmpty()) return t;

        if (TagManager::hasAiPrefix(t)) {
            t = TagManager::stripAiPrefix(t);
            if (t.isEmpty()) return raw.trimmed();
        }

        // Emoji prefixes can be multiple QChars (surrogates + variation selectors).
        QString prefix;
        int i = 0;
        while (i < t.size()) {
            const QChar c = t.at(i);
            if (c.isSpace()) break;
            if (c.isLetterOrNumber()) break;
            prefix.append(c);
            ++i;
        }
        const QString rest = t.mid(i).trimmed();
        if (!prefix.isEmpty() && !rest.isEmpty()) {
            const QString translatedRest = lm.getText(rest);
            if (translatedRest != rest) return QStringLiteral("%1 %2").arg(prefix, translatedRest).trimmed();
        }
        return lm.getText(t);
    };

    {
        auto &lm = LanguageManager::instance();
        lblStatus->setText(QStringLiteral("%1: %2 | %3: %4")
                               .arg(lm.getText(QStringLiteral("虛擬標籤檢視")))
                               .arg(translateVirtualTagForDisplay(tag))
                               .arg(lm.getText(QStringLiteral("檔案數")))
                               .arg(static_cast<int>(m_pendingFilesToDisplay.size())));
    }

    renderFileListBatch(BATCH_SIZE);
    refreshCurrentAnalysisTargetUi();
}

void MainWindow::renderFileListBatch(int count) {
    if (!fileList) return;
    const int totalPending = static_cast<int>(m_pendingFilesToDisplay.size());
    if (count <= 0) {
        const bool hasMore = m_currentLoadedCount < totalPending;
        if (btnLoadMore) btnLoadMore->setVisible(hasMore);
        if (btnLoadAll) btnLoadAll->setVisible(hasMore);
        tryRestoreFileListSelectionAfterBatchPaint(totalPending);
        if (fileList->viewport())
            fileList->viewport()->update();
        return;
    }

    const int total = totalPending;
    const int remaining = total - m_currentLoadedCount;
    const int take = std::min(count, remaining);
    if (take <= 0) {
        if (btnLoadMore) btnLoadMore->hide();
        if (btnLoadAll) btnLoadAll->hide();
        tryRestoreFileListSelectionAfterBatchPaint(total);
        if (fileList->viewport())
            fileList->viewport()->update();
        return;
    }

    const int start = m_currentLoadedCount;
    const int end = start + take;
    auto stampAnalysisBadge = [this](QListWidgetItem *item, const QString &absPath) {
        if (!item) return;
        const int pre = pathHasUsableAnalysisSummary(QDir::cleanPath(absPath)) ? 3 : 0;
        item->setData(FileItemDelegate::kAnalysisStateRole, pre);
    };
    for (int i = start; i < end; ++i) {
        const QString filePath = m_pendingFilesToDisplay[static_cast<size_t>(i)];
        const QString filePathNorm = QDir::cleanPath(filePath);
        if (fileListMode == FileListMode::SemanticResults) {
            if (!m_semanticVisiblePaths.contains(filePathNorm))
                continue;
        }
        const QFileInfo fi(filePath);
        if (!fi.exists()) continue;
        if (fileListMode != FileListMode::SemanticResults && !isAnalyzableFile(fi)) continue;

        if (fileListMode == FileListMode::SemanticResults) {
            QString relFull;
            if (!rootPath.trimmed().isEmpty()) {
                relFull = QDir(rootPath).relativeFilePath(filePath);
                if (relFull == QLatin1String(".") || relFull.isEmpty())
                    relFull = fi.fileName();
            } else {
                relFull = fi.fileName();
            }

            auto *item = new QListWidgetItem();
            item->setText(fi.fileName());
            item->setData(Qt::UserRole, filePath);
            item->setData(Qt::UserRole + 1, relFull);
            QFileIconProvider ip;
            item->setIcon(ip.icon(fi));
            fileList->addItem(item);
            stampAnalysisBadge(item, filePath);
        } else if (fileListMode == FileListMode::VirtualTag) {
            QString parentPath = fi.absolutePath();
            QDir workspaceDir(rootPath);
            QString relativePath = workspaceDir.relativeFilePath(parentPath);
            if (relativePath == QStringLiteral(".")) {
                relativePath = QStringLiteral("根目錄");
            }

            auto *item = new QListWidgetItem();
            item->setText(fi.fileName());                     // 檔名（DisplayRole）
            item->setData(Qt::UserRole, filePath);            // 絕對路徑（雙擊用）
            item->setData(Qt::UserRole + 1, relativePath);    // 相對工作區路徑（Delegate 用）
            fileList->addItem(item);
            stampAnalysisBadge(item, filePath);
        } else {
            const QString fileName = fi.fileName();
            auto *item = new QListWidgetItem(fileName, fileList);
            item->setData(Qt::UserRole, filePath);
            if (!rootPath.trimmed().isEmpty()) {
                QString rel = QDir(rootPath).relativeFilePath(filePath);
                if (rel == QLatin1String("."))
                    rel = fileName;
                item->setData(Qt::UserRole + 1, rel);
            }
            stampAnalysisBadge(item, filePath);
        }
    }

    m_currentLoadedCount = end;

    const bool hasMore = m_currentLoadedCount < total;
    if (btnLoadMore) btnLoadMore->setVisible(hasMore);
    if (btnLoadAll) btnLoadAll->setVisible(hasMore);

    filterFiles();
    if (fileListMode != FileListMode::SemanticResults)
        sortFileList();
    refreshFileAndFolderAnalysisIndicators();
    ensureAnalysisIndicatorTimer();
    tryRestoreFileListSelectionAfterBatchPaint(total);
    if (fileList && fileList->viewport())
        fileList->viewport()->update();
}

void MainWindow::updateTagListCountsOnly() {
    const QString workspaceRoot = QDir::cleanPath(rootPath);
    auto countTaggedFilesInWorkspace = [&](const QString &tagCanon) -> int {
        std::vector<QString> files;
        {
            QMutexLocker locker(&tagMutex);
            files = tagManager.getFilesByTag(tagCanon);
        }
        int n = 0;
        for (const QString &fp : files) {
            if (sfAbsolutePathUnderWorkspaceRoot(fp, workspaceRoot))
                ++n;
        }
        return n;
    };

    auto updateList = [&countTaggedFilesInWorkspace](QListWidget *list) {
        if (!list) return;
        for (int i = 0; i < list->count(); ++i) {
            QListWidgetItem *it = list->item(i);
            if (!it) continue;
            const QString role = it->data(Qt::UserRole).toString();
            if (role == QStringLiteral("ALL")) continue;
            const QString canon = normalizeDisplayTag(role);
            const int n = countTaggedFilesInWorkspace(canon);
            const QString baseZh = systemTagBaseZh(canon);
            const QString emoji = systemTagEmojiPrefix(canon);
            const QString displayName = baseZh.isEmpty()
                                            ? canon
                                            : QStringLiteral("%1 %2").arg(emoji, LanguageManager::instance().getText(baseZh));
            const QString rowLabel = displayName.trimmed();
            it->setText(QStringLiteral("%1 (%2)").arg(rowLabel).arg(n));
            it->setData(Qt::UserRole, canon);
            it->setData(Qt::UserRole + 1, n);
            it->setData(Qt::UserRole + 2, baseZh);
        }
    };

    auto updateAiTree = [&countTaggedFilesInWorkspace](QTreeWidget *tree) {
        if (!tree) return;
        std::function<void(QTreeWidgetItem *)> walk;
        walk = [&](QTreeWidgetItem *it) {
            if (!it) return;
            const QString role = it->data(0, Qt::UserRole).toString();
            if (role.isEmpty() || role == QStringLiteral("ALL")) {
                for (int i = 0; i < it->childCount(); ++i) walk(it->child(i));
                return;
            }
            const bool isFolder = it->data(0, Qt::UserRole + 3).toInt() == 1;
            if (isFolder && role.startsWith(QStringLiteral("SF_DRAWER:"))) {
                int sum = 0;
                for (int i = 0; i < it->childCount(); ++i) {
                    QTreeWidgetItem *ch = it->child(i);
                    if (ch) sum += ch->data(0, Qt::UserRole + 1).toInt();
                }
                const QString dk = role.mid(QStringLiteral("SF_DRAWER:").size());
                it->setData(0, Qt::UserRole + 1, sum);
                it->setText(0, QStringLiteral("(%1) %2").arg(sum).arg(aiTagLabelForTreeDisplay(dk)));
                for (int i = 0; i < it->childCount(); ++i) walk(it->child(i));
                return;
            }
            const QString canon = normalizeDisplayTag(role);
            const int n = countTaggedFilesInWorkspace(canon);
            const QString baseZh = systemTagBaseZh(canon);
            const QString nice = aiTagLabelForTreeDisplay(baseZh.isEmpty()
                                                              ? canon
                                                              : QStringLiteral("%1 %2")
                                                                    .arg(systemTagEmojiPrefix(canon),
                                                                         LanguageManager::instance().getText(baseZh)));
            it->setData(0, Qt::UserRole + 1, n);
            it->setData(0, Qt::UserRole + 2, baseZh);
            it->setText(0, QStringLiteral("(%1) %2").arg(n).arg(nice));
            for (int i = 0; i < it->childCount(); ++i) walk(it->child(i));
        };
        for (int i = 0; i < tree->topLevelItemCount(); ++i) walk(tree->topLevelItem(i));
    };

    updateList(m_systemTagListWidget);
    updateAiTree(m_aiTagTreeWidget);
    syncTagFilterFromTagList();
}

void MainWindow::updateTagList() {
    QSet<QString> expandedDrawerRoles;
    if (m_aiTagTreeWidget) {
        for (int ti = 0; ti < m_aiTagTreeWidget->topLevelItemCount(); ++ti) {
            QTreeWidgetItem *tl = m_aiTagTreeWidget->topLevelItem(ti);
            if (!tl) continue;
            const QString role = tl->data(0, Qt::UserRole).toString();
            if (role == QStringLiteral("ALL")) continue;
            if (tl->isExpanded())
                expandedDrawerRoles.insert(role);
        }
    }

    if (m_systemTagListWidget) m_systemTagListWidget->clear();
    if (m_aiTagTreeWidget) m_aiTagTreeWidget->clear();

    if (m_systemTagListWidget) {
        auto *allItem = new QListWidgetItem(LanguageManager::instance().getText(QStringLiteral("All Files")), m_systemTagListWidget);
        allItem->setData(Qt::UserRole, QStringLiteral("ALL"));
    }

    if (m_aiTagTreeWidget) {
        auto *allAi = new QTreeWidgetItem(QStringList{LanguageManager::instance().getText(QStringLiteral("All Files"))});
        allAi->setData(0, Qt::UserRole, QStringLiteral("ALL"));
        m_aiTagTreeWidget->addTopLevelItem(allAi);
    }

    std::vector<QString> rawTags;
    {
        QMutexLocker locker(&tagMutex);
        rawTags = tagManager.getAllTags();
    }

    const QString workspaceRoot = QDir::cleanPath(rootPath);

    std::map<QString, QSet<QString>> normToFiles;
    QMap<QString, QSet<QString>> systemWhitelistToFiles;
    for (const QString &t : rawTags) {
        const QString canon = normalizeDisplayTag(t);
        std::vector<QString> files;
        {
            QMutexLocker locker(&tagMutex);
            files = tagManager.getFilesByTag(t);
        }
        for (const QString &fp : files) {
            if (!sfAbsolutePathUnderWorkspaceRoot(fp, workspaceRoot)) continue;
            normToFiles[canon].insert(fp);
            if (!TagManager::hasAiPrefix(canon)) {
                const QString sysCanon = mapLooseSystemTagToWhitelistCanon(canon);
                if (!sysCanon.isEmpty())
                    systemWhitelistToFiles[sysCanon].insert(fp);
            }
        }
    }

    for (const QString &sysCanon : orderedSystemTagWhitelistCanons()) {
        const int n = static_cast<int>(systemWhitelistToFiles.value(sysCanon).size());
        const QString baseZh = systemTagBaseZh(sysCanon);
        const QString emoji = systemTagEmojiPrefix(sysCanon);
        const QString displayName = baseZh.isEmpty()
                                        ? sysCanon
                                        : QStringLiteral("%1 %2").arg(emoji, LanguageManager::instance().getText(baseZh));
        QListWidget *target = m_systemTagListWidget;
        if (!target) continue;
        const QString rowLabel = displayName.trimmed();
        auto *it = new QListWidgetItem(QStringLiteral("%1 (%2)").arg(rowLabel).arg(n), target);
        it->setData(Qt::UserRole, sysCanon);
        it->setData(Qt::UserRole + 1, n);
        it->setData(Qt::UserRole + 2, baseZh);
    }

    if (m_aiTagTreeWidget) {
        const int kKindRole = Qt::UserRole + 3;
        const int kKindFolder = 1;
        const int kKindLeaf = 0;

        auto countFor = [&](const QString &c) -> int {
            if (normToFiles.count(c)) return static_cast<int>(normToFiles.at(c).size());
            std::vector<QString> files;
            {
                QMutexLocker locker(&tagMutex);
                files = tagManager.getFilesByTag(c);
            }
            int n = 0;
            for (const QString &fp : files) {
                if (sfAbsolutePathUnderWorkspaceRoot(fp, workspaceRoot))
                    ++n;
            }
            return n;
        };

        QSet<QString> aiLeaves;
        for (const QString &t : rawTags) {
            const QString tt = t.trimmed();
            if (!TagManager::hasAiPrefix(tt)) continue;
            if (sfIsSyntheticAiDrawerFolderTag(tt)) continue;
            aiLeaves.insert(tt);
        }

        QHash<QString, QVector<QString>> drawerToLeaves;
        for (const QString &dk : sfFixedAiClusterDrawerKeys())
            drawerToLeaves.insert(dk, {});

        for (const QString &leaf : std::as_const(aiLeaves)) {
            QString dk = sfNormalizePersistedDrawerValue(m_aiTagToDrawerKey.value(leaf));
            static const QString kFallbackDrawer = QStringLiteral("📦 雜項");
            if (dk.isEmpty() || !drawerToLeaves.contains(dk))
                dk = kFallbackDrawer;
            drawerToLeaves[dk].append(leaf);
        }

        auto sortLeaves = [&](QVector<QString> &vec) {
            std::sort(vec.begin(), vec.end(), [&](const QString &a, const QString &b) {
                const int na = countFor(a);
                const int nb = countFor(b);
                if (na != nb) return na > nb;
                return a.localeAwareCompare(b) < 0;
            });
        };

        for (auto it = drawerToLeaves.begin(); it != drawerToLeaves.end(); ++it)
            sortLeaves(it.value());

        auto makeDrawerRoot = [&](const QString &drawerKey, const QString &labelText) {
            QTreeWidgetItem *root = new QTreeWidgetItem();
            QFont f = root->font(0);
            f.setBold(true);
            root->setFont(0, f);
            int sumFiles = 0;
            for (const QString &lf : drawerToLeaves.value(drawerKey))
                sumFiles += countFor(lf);
            root->setText(0, QStringLiteral("(%1) %2").arg(sumFiles).arg(aiTagLabelForTreeDisplay(labelText)));
            root->setData(0, Qt::UserRole, QStringLiteral("SF_DRAWER:%1").arg(drawerKey));
            root->setData(0, kKindRole, kKindFolder);
            root->setData(0, Qt::UserRole + 1, sumFiles);
            root->setData(0, Qt::UserRole + 2, QString());

            for (const QString &leaf : drawerToLeaves.value(drawerKey)) {
                const int n = countFor(leaf);
                const QString baseZh = systemTagBaseZh(leaf);
                const QString nice = aiTagLabelForTreeDisplay(baseZh.isEmpty()
                                                                  ? leaf
                                                                  : QStringLiteral("%1 %2")
                                                                        .arg(systemTagEmojiPrefix(leaf),
                                                                             LanguageManager::instance().getText(baseZh)));
                QTreeWidgetItem *ch = new QTreeWidgetItem(root);
                ch->setText(0, QStringLiteral("(%1) %2").arg(n).arg(nice));
                ch->setData(0, Qt::UserRole, leaf);
                ch->setData(0, kKindRole, kKindLeaf);
                ch->setData(0, Qt::UserRole + 1, n);
                ch->setData(0, Qt::UserRole + 2, baseZh);
            }
            m_aiTagTreeWidget->addTopLevelItem(root);
        };

        for (const QString &dk : sfFixedAiClusterDrawerKeys())
            makeDrawerRoot(dk, dk);

        for (int ti = 0; ti < m_aiTagTreeWidget->topLevelItemCount(); ++ti) {
            QTreeWidgetItem *tl = m_aiTagTreeWidget->topLevelItem(ti);
            if (!tl) continue;
            const QString role = tl->data(0, Qt::UserRole).toString();
            if (expandedDrawerRoles.contains(role))
                tl->setExpanded(true);
        }
    }

    syncTagFilterFromTagList();
    syncGraphWidgetFilterContext();
}

void MainWindow::syncTagFilterFromTagList() {
    const QString prevData = cmbTagFilter->currentData().toString();
    cmbTagFilter->blockSignals(true);
    cmbTagFilter->clear();
    cmbTagFilter->addItem(LanguageManager::instance().getText(QStringLiteral("All Files")), QStringLiteral("ALL"));
    auto addFromList = [this](QListWidget *list) {
        if (!list) return;
        for (int i = 0; i < list->count(); ++i) {
            const auto *it = list->item(i);
            if (!it) continue;
            if (it->data(Qt::UserRole).toString() == QStringLiteral("ALL")) continue;
            const QString rawTag = it->data(Qt::UserRole).toString();
            if (rawTag.isEmpty()) continue;
            const QString baseZh = it->data(Qt::UserRole + 2).toString();
            const QString canon = normalizeDisplayTag(rawTag);
            const QString emoji = systemTagEmojiPrefix(canon);
            QString displayName = baseZh.isEmpty()
                                            ? canon
                                            : QStringLiteral("%1 %2").arg(emoji, LanguageManager::instance().getText(baseZh));
            displayName = displayName.trimmed();
            cmbTagFilter->addItem(displayName, rawTag);
        }
    };
    auto addFromAiTree = [this](QTreeWidget *tree) {
        if (!tree) return;
        std::function<void(QTreeWidgetItem *)> walk;
        walk = [&](QTreeWidgetItem *node) {
            if (!node) return;
            const QString rawTag = node->data(0, Qt::UserRole).toString();
            if (rawTag == QStringLiteral("ALL") || rawTag.isEmpty()) {
                for (int i = 0; i < node->childCount(); ++i) walk(node->child(i));
                return;
            }
            if (node->data(0, Qt::UserRole + 3).toInt() == 1) {
                for (int i = 0; i < node->childCount(); ++i) walk(node->child(i));
                return;
            }
            const QString baseZh = node->data(0, Qt::UserRole + 2).toString();
            const QString canon = normalizeDisplayTag(rawTag);
            const QString displayName = aiTagLabelForTreeDisplay(baseZh.isEmpty()
                                                                     ? canon
                                                                     : QStringLiteral("%1 %2")
                                                                           .arg(systemTagEmojiPrefix(canon),
                                                                                LanguageManager::instance().getText(baseZh)));
            cmbTagFilter->addItem(displayName, rawTag);
            for (int i = 0; i < node->childCount(); ++i) walk(node->child(i));
        };
        for (int i = 0; i < tree->topLevelItemCount(); ++i) walk(tree->topLevelItem(i));
    };
    addFromList(m_systemTagListWidget);
    addFromAiTree(m_aiTagTreeWidget);
    const int idx = cmbTagFilter->findData(prevData);
    cmbTagFilter->setCurrentIndex(idx >= 0 ? idx : 0);
    cmbTagFilter->blockSignals(false);
}

void MainWindow::syncTagListFromTagFilter() {
    const QString selected = cmbTagFilter->currentData().toString();
    if (selected == QStringLiteral("ALL") || selected.isEmpty()) {
        if (m_systemTagListWidget) {
            for (int i = 0; i < m_systemTagListWidget->count(); ++i) {
                auto *it = m_systemTagListWidget->item(i);
                if (it && it->data(Qt::UserRole).toString() == QStringLiteral("ALL")) {
                    m_systemTagListWidget->setCurrentItem(it);
                    break;
                }
            }
        }
        return;
    }
    auto selectIn = [&](QListWidget *list) {
        if (!list) return false;
        for (int i = 0; i < list->count(); ++i) {
            auto *it = list->item(i);
            if (it && it->data(Qt::UserRole).toString() == selected) {
                list->setCurrentItem(it);
                return true;
            }
        }
        return false;
    };
    auto selectInTree = [&](QTreeWidget *tree) -> bool {
        if (!tree) return false;
        std::function<bool(QTreeWidgetItem *)> walk;
        walk = [&](QTreeWidgetItem *node) -> bool {
            if (!node) return false;
            if (node->data(0, Qt::UserRole).toString() == selected) {
                tree->setCurrentItem(node);
                tree->scrollToItem(node);
                return true;
            }
            for (int i = 0; i < node->childCount(); ++i) {
                if (walk(node->child(i))) return true;
            }
            return false;
        };
        for (int i = 0; i < tree->topLevelItemCount(); ++i) {
            if (walk(tree->topLevelItem(i))) return true;
        }
        return false;
    };
    if (selectIn(m_systemTagListWidget)) return;
    (void)selectInTree(m_aiTagTreeWidget);
}

void MainWindow::filterFiles() {
    if (!fileList) return;
    if (fileListMode == FileListMode::SemanticResults)
        return;
    const bool heroGlobalSemantic =
        m_cmbSearchMode && m_cmbSearchMode->currentData().toInt() == HeroSearchScope_GlobalSemantic;
    const QString query =
        (!heroGlobalSemantic && m_heroOmnibox) ? m_heroOmnibox->text().trimmed().toLower() : QString();
    QString tagFilter = cmbTagFilter->currentData().toString();
    if (fileListMode == FileListMode::VirtualTag)
        tagFilter = QStringLiteral("ALL");

    const bool useSemanticSubset =
        m_semanticFilterActive && !m_semanticVisiblePaths.isEmpty()
        && fileListMode != FileListMode::SemanticResults;

    std::vector<QString> filesWithTag;
    if (!tagFilter.isEmpty() && tagFilter != QStringLiteral("ALL")) {
        QMutexLocker locker(&tagMutex);
        filesWithTag = tagManager.getFilesByTag(tagFilter);
    }

    for (int i = 0; i < fileList->count(); ++i) {
        auto *it = fileList->item(i);
        if (!it) continue;

        const QString absPath = it->data(Qt::UserRole).toString();
        const QString absNorm = QDir::cleanPath(absPath);
        const QString nameLower = baseName(absPath).toLower();

        bool match = true;
        if (useSemanticSubset) {
            match = m_semanticVisiblePaths.contains(absNorm);
        }

        if (match && !query.isEmpty()) {
            bool qm = nameLower.contains(query) || parentDirDisplay(absPath).toLower().contains(query);
            if (!qm) {
                std::vector<QString> tags;
                {
                    QMutexLocker locker(&tagMutex);
                    tags = tagManager.getTags(absPath);
                }
                for (const auto &t : tags) {
                    if (t.toLower().contains(query)) {
                        qm = true;
                        break;
                    }
                }
            }
            match = qm;
        }

        if (match && !tagFilter.isEmpty() && tagFilter != QStringLiteral("ALL")) {
            bool tagOk = false;
            for (const auto &fp : filesWithTag) {
                if (fp == absPath || baseName(fp) == baseName(absPath)) {
                    tagOk = true;
                    break;
                }
            }
            match = tagOk;
        }

        it->setHidden(!match);
    }

    refreshSearchHighlightOnFileList();
}

void MainWindow::onHeroOmniboxReturnPressed()
{
    const bool heroGlobalSemantic =
        m_cmbSearchMode && m_cmbSearchMode->currentData().toInt() == HeroSearchScope_GlobalSemantic;
    if (!heroGlobalSemantic)
        return;

    QObject *snd = sender();
    if (snd != m_btnSemanticSearch && m_btnSemanticSearch)
        m_btnSemanticSearch->animateClick();
    runHeroSemanticSearchQuery();
}

void MainWindow::onHeroSearchModeChanged()
{
    if (!m_heroOmnibox) return;
    m_heroOmnibox->clear();
    disableSemanticOverlays();
    setHeroSemanticBusy(false);
    activeVirtualTag.clear();
    fileListMode = FileListMode::PhysicalFolder;
    reloadCurrentFileListPanel();
}

void MainWindow::onHeroOmniboxTextChanged(const QString &text)
{
    const bool heroGlobalSemantic =
        m_cmbSearchMode && m_cmbSearchMode->currentData().toInt() == HeroSearchScope_GlobalSemantic;

    if (text.trimmed().isEmpty()) {
        clearSemanticSearchFilter();
        refreshSearchHighlightOnFileList();
        if (!heroGlobalSemantic)
            filterFiles();
        return;
    }

    if (m_semanticFilterActive) {
        const QString a = text.trimmed();
        const QString b = m_semanticLockedQuery.trimmed();
        if (!m_semanticLockedQuery.isEmpty() && a != b)
            clearSemanticSearchFilter();
    }
    if (heroGlobalSemantic)
        return;
    filterFiles();
}

void MainWindow::disableSemanticOverlays()
{
    m_semanticFilterActive = false;
    m_semanticVisiblePaths.clear();
    m_semanticPickedPaths.clear();
    m_semanticLockedQuery.clear();
    m_semanticValidWorkspacePaths.clear();
    m_semanticSearchIdToPath.clear();
    refreshSemanticGlobalBanner();
}

void MainWindow::clearSemanticSearchFilter()
{
    const bool wasSemanticResults = (fileListMode == FileListMode::SemanticResults);
    disableSemanticOverlays();
    setHeroSemanticBusy(false);
    if (wasSemanticResults) {
        fileListMode = FileListMode::PhysicalFolder;
        scanFiles();
    } else {
        filterFiles();
    }
}

QString MainWindow::aiUiDrawerStorePath() const
{
    if (rootPath.trimmed().isEmpty()) return {};
    return QDir(rootPath).filePath(QStringLiteral(".smartfile/ai_ui_drawers.json"));
}

QString MainWindow::categoriesConfigPath() const
{
    if (rootPath.trimmed().isEmpty())
        return QString();
    return QDir(rootPath).filePath(QStringLiteral("categories_config.json"));
}

void MainWindow::reloadCategoriesConfigFromWorkspace()
{
    const QString path = categoriesConfigPath();
    if (path.isEmpty()) {
        m_categoryLut = SfDrawerCategoryLut::builtinDefault();
    } else if (!QFileInfo::exists(path)) {
        SfDrawerCategoryLut::writeDefaultToFile(path);
        m_categoryLut = SfDrawerCategoryLut::loadFromFile(path);
    } else {
        m_categoryLut = SfDrawerCategoryLut::loadFromFile(path);
    }
    sfSetActiveDrawerCategoryLut(m_categoryLut);
    rebuildForceCategoryCombo();
}

void MainWindow::rebuildForceCategoryCombo()
{
    if (!m_cmbForceCategory)
        return;

    const QString prev = m_cmbForceCategory->currentData().toString();
    m_cmbForceCategory->blockSignals(true);
    m_cmbForceCategory->clear();
    auto &lm = LanguageManager::instance();
    for (const QString &drawer : m_categoryLut.drawerKeys()) {
        if (drawer == QStringLiteral("📦 雜項"))
            continue;
        m_cmbForceCategory->addItem(lm.localizedDrawerLabel(drawer), drawer);
    }
    const int idx = m_cmbForceCategory->findData(prev);
    m_cmbForceCategory->setCurrentIndex(idx >= 0 ? idx : 0);
    m_cmbForceCategory->blockSignals(false);
}

void MainWindow::onAssignForceCategoryClicked()
{
    const QString fp = currentFilePath();
    if (fp.isEmpty())
        return;
    if (!m_cmbForceCategory || m_cmbForceCategory->count() <= 0)
        return;

    const QString drawer = m_cmbForceCategory->currentData().toString().trimmed();
    if (drawer.isEmpty())
        return;

    assignDrawerToFile(fp, drawer);
    updateTagDisplayForFile(fp);
    updateTagList();
    reloadCurrentFileListPanel();
}

void MainWindow::assignDrawerToFile(const QString &path, const QString &drawer)
{
    const QString canon = sfNormalizeDrawerJsonKeyToCanon(drawer);
    if (canon.isEmpty())
        return;
    QMutexLocker locker(&tagMutex);
    for (const QString &old : tagManager.getTags(path)) { // one assignment per file
        if (sfIsSyntheticAiDrawerFolderTag(old))
            tagManager.removeTag(path, old);
    }
    tagManager.addTag(path, QStringLiteral("[AI] %1").arg(canon), true);
}

void MainWindow::onAiTagCorrectionClicked()
{
    auto &lm = LanguageManager::instance();
    const QString fp = QDir::cleanPath(currentFilePath());
    if (fp.isEmpty()) {
        QMessageBox::warning(this, lm.getText(QStringLiteral("rlhf_tag_error_title")),
                             lm.getText(QStringLiteral("rlhf_tag_select_file_first")));
        return;
    }

    QStringList currentTags;
    {
        QMutexLocker locker(&tagMutex);
        const std::vector<QString> tags = tagManager.getTags(fp);
        currentTags.reserve(static_cast<int>(tags.size()));
        for (const QString &t : tags)
            currentTags.append(t);
    }
    currentTags.sort(Qt::CaseInsensitive);
    if (currentTags.isEmpty()) {
        QMessageBox::information(this, lm.getText(QStringLiteral("rlhf_tag_info_title")),
                                 lm.getText(QStringLiteral("rlhf_tag_no_tags_on_file")));
        return;
    }

    bool ok = false;
    const QString wrongTag = QInputDialog::getItem(
        this, lm.getText(QStringLiteral("rlhf_tag_dialog_title")),
        lm.getText(QStringLiteral("rlhf_tag_pick_prompt")).arg(QFileInfo(fp).fileName()), currentTags, 0, false, &ok);
    if (!ok || wrongTag.trimmed().isEmpty())
        return;

    {
        QMutexLocker locker(&tagMutex);
        tagManager.addContextualRejectedTag(fp, wrongTag.trimmed(), true);
    }

    updateTagDisplayForFile(fp);
    updateTagList();
    reloadCurrentFileListPanel();

    logToUI(lm.getText(QStringLiteral("rlhf_tag_log_contextual"))
                .arg(QFileInfo(fp).fileName())
                .arg(wrongTag.trimmed()));
    loadCorrectionLogs();
}

namespace {

QVariantMap correctionLogEntryToVariantMap(const TagRejectedLogEntry &entry)
{
    QVariantMap map;
    map.insert(QStringLiteral("file"), entry.filePath);
    map.insert(QStringLiteral("tag"), entry.rejectedTag);
    map.insert(QStringLiteral("timestamp"), entry.timestamp);
    return map;
}

TagRejectedLogEntry correctionLogEntryFromVariantMap(const QVariantMap &map)
{
    TagRejectedLogEntry entry;
    entry.filePath = map.value(QStringLiteral("file")).toString();
    entry.rejectedTag = map.value(QStringLiteral("tag")).toString();
    entry.timestamp = map.value(QStringLiteral("timestamp")).toString();
    return entry;
}

} // namespace

void MainWindow::loadCorrectionLogs()
{
    if (!m_correctionLogTable)
        return;

    std::vector<TagRejectedLogEntry> rows;
    {
        QMutexLocker locker(&tagMutex);
        rows = tagManager.rejectedTagLogEntries();
    }

    m_correctionLogTable->setRowCount(0);
    m_correctionLogTable->setRowCount(static_cast<int>(rows.size()));
    int row = 0;
    for (const TagRejectedLogEntry &entry : rows) {
        QString tsDisplay = entry.timestamp;
        const QDateTime dt = QDateTime::fromString(entry.timestamp, Qt::ISODate);
        if (dt.isValid())
            tsDisplay = dt.toString(QStringLiteral("yyyy-MM-dd hh:mm:ss"));

        const QString filePath = entry.filePath.trimmed();
        const QString fileName =
            filePath.isEmpty() ? QStringLiteral("—") : QFileInfo(filePath).fileName();

        const QVariantMap rowKey = correctionLogEntryToVariantMap(entry);

        auto *checkItem = new QTableWidgetItem();
        checkItem->setFlags(Qt::ItemIsUserCheckable | Qt::ItemIsEnabled);
        checkItem->setCheckState(Qt::Unchecked);
        checkItem->setData(Qt::UserRole, rowKey);
        checkItem->setTextAlignment(Qt::AlignCenter);

        auto *tsItem = new QTableWidgetItem(tsDisplay);
        auto *fileItem = new QTableWidgetItem(fileName);
        auto *tagItem = new QTableWidgetItem(entry.rejectedTag);
        tsItem->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
        fileItem->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
        tagItem->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
        if (!filePath.isEmpty())
            fileItem->setToolTip(filePath);
        tagItem->setToolTip(entry.rejectedTag);

        m_correctionLogTable->setItem(row, 0, checkItem);
        m_correctionLogTable->setItem(row, 1, tsItem);
        m_correctionLogTable->setItem(row, 2, fileItem);
        m_correctionLogTable->setItem(row, 3, tagItem);
        ++row;
    }
    m_correctionLogTable->resizeColumnsToContents();
    if (m_correctionLogTable->horizontalHeader()) {
        m_correctionLogTable->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
        m_correctionLogTable->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    }
}

void MainWindow::setAllCorrectionLogRowsChecked(bool checked)
{
    if (!m_correctionLogTable) return;
    const Qt::CheckState state = checked ? Qt::Checked : Qt::Unchecked;
    for (int row = 0; row < m_correctionLogTable->rowCount(); ++row) {
        if (QTableWidgetItem *item = m_correctionLogTable->item(row, 0))
            item->setCheckState(state);
    }
}

std::vector<TagRejectedLogEntry> MainWindow::selectedCorrectionLogEntries() const
{
    std::vector<TagRejectedLogEntry> selected;
    if (!m_correctionLogTable) return selected;
    for (int row = 0; row < m_correctionLogTable->rowCount(); ++row) {
        const QTableWidgetItem *item = m_correctionLogTable->item(row, 0);
        if (!item || item->checkState() != Qt::Checked) continue;
        selected.push_back(correctionLogEntryFromVariantMap(item->data(Qt::UserRole).toMap()));
    }
    return selected;
}

void MainWindow::onCorrectionLogSelectAllClicked()
{
    setAllCorrectionLogRowsChecked(true);
}

void MainWindow::onCorrectionLogDeselectAllClicked()
{
    setAllCorrectionLogRowsChecked(false);
}

void MainWindow::onDeleteSelectedCorrectionLogsClicked()
{
    auto &lm = LanguageManager::instance();
    if (rootPath.trimmed().isEmpty()) {
        QMessageBox::information(this, lm.getText(QStringLiteral("delete_selected_correction_logs_confirm_title")),
                                 lm.getText(QStringLiteral("physical_archive_need_workspace")));
        return;
    }

    const std::vector<TagRejectedLogEntry> selected = selectedCorrectionLogEntries();
    if (selected.empty()) {
        QMessageBox::information(this, lm.getText(QStringLiteral("delete_selected_correction_logs_confirm_title")),
                                 lm.getText(QStringLiteral("delete_selected_correction_logs_none")));
        return;
    }

    const auto reply =
        QMessageBox::question(this, lm.getText(QStringLiteral("delete_selected_correction_logs_confirm_title")),
                            lm.getText(QStringLiteral("delete_selected_correction_logs_confirm_body"))
                                .arg(static_cast<int>(selected.size())),
                            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (reply != QMessageBox::Yes)
        return;

    {
        QMutexLocker locker(&tagMutex);
        tagManager.removeRejectedTagLogEntries(selected);
    }
    loadCorrectionLogs();
}

void MainWindow::onClearCorrectionLogsClicked()
{
    auto &lm = LanguageManager::instance();
    if (rootPath.trimmed().isEmpty()) {
        QMessageBox::information(this, lm.getText(QStringLiteral("clear_correction_logs_confirm_title")),
                                 lm.getText(QStringLiteral("physical_archive_need_workspace")));
        return;
    }

    const auto reply = QMessageBox::question(this, lm.getText(QStringLiteral("clear_correction_logs_confirm_title")),
                                             lm.getText(QStringLiteral("clear_correction_logs_confirm_body")),
                                             QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (reply != QMessageBox::Yes)
        return;

    {
        QMutexLocker locker(&tagMutex);
        tagManager.clearRejectedTagLog();
    }
    loadCorrectionLogs();
}

void MainWindow::loadAiUiDrawerAssignments()
{
    m_aiTagToDrawerKey.clear();
    m_tagSetToDrawer.clear();
    m_tagSetToSuggestions.clear();
    m_userAssignedTags.clear();
    const QString p = aiUiDrawerStorePath();
    if (p.isEmpty() || !QFile::exists(p)) return;
    QFile f(p);
    if (!f.open(QIODevice::ReadOnly)) return;
    const QJsonDocument d = QJsonDocument::fromJson(f.readAll());
    if (!d.isObject()) return;
    const QJsonObject o = d.object().value(QStringLiteral("tagToDrawer")).toObject();
    for (auto it = o.begin(); it != o.end(); ++it) {
        const QString k = it.key();
        const QString vRaw = it.value().toString();
        const QString v = sfNormalizePersistedDrawerValue(vRaw);
        if (!k.isEmpty() && !v.isEmpty()) m_aiTagToDrawerKey.insert(k, v);
    }

    const QJsonObject sets = d.object().value(QStringLiteral("tagSetToDrawer")).toObject();
    for (auto it = sets.begin(); it != sets.end(); ++it)
        m_tagSetToDrawer.insert(it.key(), it.value().toString());
    const QJsonObject suggestions = d.object().value(QStringLiteral("tagSetToSuggestions")).toObject();
    for (auto it = suggestions.begin(); it != suggestions.end(); ++it)
        m_tagSetToSuggestions.insert(it.key(), it.value().toVariant().toStringList());
    if (d.object().contains(QStringLiteral("userAssigned"))) {
        for (const QJsonValue &v : d.object().value(QStringLiteral("userAssigned")).toArray())
            m_userAssignedTags.insert(v.toString());
    } else {
        // Written by 1.1 or older: whatever the keyword table would not say was moved by hand.
        for (auto it = m_aiTagToDrawerKey.constBegin(); it != m_aiTagToDrawerKey.constEnd(); ++it) {
            if (sfHeuristicDrawerKeyForAiTag(it.key()) != it.value())
                m_userAssignedTags.insert(it.key());
        }
    }
}

void MainWindow::saveAiUiDrawerAssignments() const
{
    const QString p = aiUiDrawerStorePath();
    if (p.isEmpty()) return;
    QDir().mkpath(QFileInfo(p).absolutePath());
    QJsonObject inner;
    for (auto it = m_aiTagToDrawerKey.constBegin(); it != m_aiTagToDrawerKey.constEnd(); ++it)
        inner.insert(it.key(), it.value());
    QJsonObject root;
    root.insert(QStringLiteral("tagToDrawer"), inner);
    QJsonObject sets;
    for (auto it = m_tagSetToDrawer.constBegin(); it != m_tagSetToDrawer.constEnd(); ++it)
        sets.insert(it.key(), it.value());
    root.insert(QStringLiteral("tagSetToDrawer"), sets);
    QJsonObject suggestions;
    for (auto it = m_tagSetToSuggestions.constBegin(); it != m_tagSetToSuggestions.constEnd(); ++it)
        suggestions.insert(it.key(), QJsonArray::fromStringList(it.value()));
    root.insert(QStringLiteral("tagSetToSuggestions"), suggestions);
    root.insert(QStringLiteral("userAssigned"),
                QJsonArray::fromStringList(QStringList(m_userAssignedTags.begin(), m_userAssignedTags.end())));
    QSaveFile f(p);
    if (!f.open(QIODevice::WriteOnly)) return;
    f.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    f.commit();
}

void MainWindow::refreshSemanticGlobalBanner()
{
    const bool showSemantic = m_semanticFilterActive && !m_semanticVisiblePaths.isEmpty()
                              && fileListMode == FileListMode::SemanticResults;
    if (!m_semanticGlobalBanner) return;
    if (!showSemantic) {
        m_semanticGlobalBanner->hide();
        if (m_btnSaveSemanticResultsAsCategory)
            m_btnSaveSemanticResultsAsCategory->hide();
        return;
    }
    const int n = m_semanticVisiblePaths.size();
    m_semanticGlobalBanner->setText(
        QStringLiteral("🔍 跨資料夾全域搜尋結果 (虛擬視圖)　共 %1 筆相關檔案").arg(n));
    m_semanticGlobalBanner->setVisible(true);
    if (m_btnSaveSemanticResultsAsCategory)
        m_btnSaveSemanticResultsAsCategory->setVisible(true);
}

void MainWindow::updateFloatingQueueMonitor()
{
    if (!m_bgQueueFloatingMonitor || !m_bgQueueFloatingMonitorLabel || !fileList)
        return;

    const int remaining = m_analysisQueue.size();
    if (remaining <= 0) {
        m_bgQueueFloatingMonitor->hide();
        return;
    }

    QString currentName;
    if (!m_currentAnalyzingFile.isEmpty()) {
        currentName = QFileInfo(m_currentAnalyzingFile).fileName();
    } else {
        currentName = QFileInfo(m_analysisQueue.head()).fileName();
    }

    m_bgQueueFloatingMonitorLabel->setText(
        QStringLiteral("🤖 AI 正在整理中... 剩餘 %1 筆檔案 (正在處理: %2)")
            .arg(remaining)
            .arg(currentName.isEmpty() ? QStringLiteral("—") : currentName));
    m_bgQueueFloatingMonitor->adjustSize();
    m_bgQueueFloatingMonitor->setVisible(true);
    repositionFloatingQueueMonitor();
}

void MainWindow::repositionFloatingQueueMonitor()
{
    if (!m_bgQueueFloatingMonitor || !fileList || !m_bgQueueFloatingMonitor->isVisible())
        return;

    constexpr int margin = 12;
    const int maxWidth = qMax(220, fileList->width() - margin * 2);
    m_bgQueueFloatingMonitor->setMaximumWidth(maxWidth);
    m_bgQueueFloatingMonitor->adjustSize();

    const int x = qMax(margin, fileList->width() - m_bgQueueFloatingMonitor->width() - margin);
    const int y = qMax(margin, fileList->height() - m_bgQueueFloatingMonitor->height() - margin);
    m_bgQueueFloatingMonitor->move(x, y);
    m_bgQueueFloatingMonitor->raise();
}

bool MainWindow::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == fileList && event->type() == QEvent::Resize) {
        repositionFloatingQueueMonitor();
    }
    if (watched == this && event->type() == QEvent::Resize && m_firstRunCard && m_firstRunCard->isVisible()) {
        const QSize winSz = size();
        m_firstRunCard->move(winSz.width() - m_firstRunCard->width() - 24,
                             winSz.height() - m_firstRunCard->height() - 60);
    }
    return QMainWindow::eventFilter(watched, event);
}

void MainWindow::onSaveSemanticResultsAsAiCategory()
{
    if (m_semanticPickedPaths.isEmpty()) {
        QMessageBox::information(this, QStringLiteral("Smartflie"),
                                 QStringLiteral("目前沒有可打包的搜尋結果。"));
        return;
    }
    if (rootPath.trimmed().isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("Smartflie"), QStringLiteral("請先開啟工作區。"));
        return;
    }

    // Checkbox picker: let the user choose which results to pack (default all).
    SemanticPackDialog dlg(m_semanticPickedPaths, this);
    if (dlg.exec() != QDialog::Accepted)
        return;

    const QStringList chosenFiles = dlg.getCheckedFiles();
    if (chosenFiles.isEmpty()) {
        QMessageBox::information(this, QStringLiteral("Smartflie"),
                                 QStringLiteral("未勾選任何檔案。"));
        return;
    }

    QString folderName = sanitizeTagFolderName(dlg.getFolderName());
    if (folderName.isEmpty() || folderName == QStringLiteral("_未命名標籤")) {
        QMessageBox::warning(this, QStringLiteral("Smartflie"), QStringLiteral("資料夾名稱不可為空。"));
        return;
    }

    const QString rootClean = QDir::cleanPath(rootPath);
    const QString destDir = QDir(rootClean).absoluteFilePath(folderName);
    if (!QDir().mkpath(destDir)) {
        QMessageBox::warning(this, QStringLiteral("Smartflie"), QStringLiteral("無法建立目標資料夾。"));
        return;
    }

    QList<QPair<QString, QString>> moveBatch;     // (newPath, oldPath) for undo
    QStringList notMoved;

    QSet<QString> sourceDirsForCleanup;
    int moved = 0;
    for (const QString &pathRaw : std::as_const(chosenFiles)) {
        const QString srcPath = QDir::cleanPath(pathRaw);
        if (srcPath.isEmpty())
            continue;

        const QFileInfo fiSrc(srcPath);
        if (!fiSrc.exists() || !fiSrc.isFile())
            continue;
        if (!sfAbsolutePathUnderWorkspaceRoot(srcPath, rootClean))
            continue;

        const QString destPath = QDir(destDir).absoluteFilePath(fiSrc.fileName());
        if (QDir::cleanPath(fiSrc.absolutePath()) == QDir::cleanPath(destDir))
            continue;
        if (!moveFileWithJournal(srcPath, destPath)) {
            notMoved << srcPath;
            continue;
        }

        moveBatch.push_back(qMakePair(destPath, srcPath));
        sourceDirsForCleanup.insert(fiSrc.absolutePath());
        ++moved;
    }

    reportUnmovedFiles(notMoved);
    if (moved <= 0) {
        clearArchiveJournalFile();
        QMessageBox::warning(this, QStringLiteral("Smartflie"), QStringLiteral("沒有任何檔案被搬移。"));
        return;
    }

    sfCleanupEmptySourceDirsAfterPhysicalArchive(sourceDirsForCleanup, rootClean);
    {
        QMutexLocker locker(&tagMutex);
        tagManager.saveTags();
    }

    clearArchiveJournalFile();
    pushArchiveUndoBatch(moveBatch);

    scanFiles();
    updateTagList();
    populateSemanticResultFiles();
    if (lblStatus) {
        lblStatus->setText(QStringLiteral("✅ 已將 %1 個檔案打包至「%2」。").arg(moved).arg(folderName));
    }
}

void MainWindow::populateSemanticResultFiles()
{
    if (!fileList) return;
    snapshotFileListSelectionForListRebuild();
    fileList->clear();
    m_pendingFilesToDisplay.clear();
    m_currentLoadedCount = 0;
    if (m_semanticPickedPaths.isEmpty()) {
        if (btnLoadMore) btnLoadMore->hide();
        if (btnLoadAll) btnLoadAll->hide();
        m_fileListReselectPendingPath.clear();
        refreshSemanticGlobalBanner();
        refreshCurrentAnalysisTargetUi();
        return;
    }

    QSet<QString> pickedNorm;
    pickedNorm.reserve(m_semanticPickedPaths.size());
    for (const QString &p0 : std::as_const(m_semanticPickedPaths)) {
        const QString p = QDir::cleanPath(p0);
        if (!p.isEmpty())
            pickedNorm.insert(p);
    }

    for (const QString &p0 : std::as_const(m_semanticPickedPaths)) {
        const QString fp = QDir::cleanPath(p0);
        if (fp.isEmpty() || !pickedNorm.contains(fp))
            continue;
        const QFileInfo fi(fp);
        if (!fi.exists() || !fi.isFile())
            continue;
        m_pendingFilesToDisplay.push_back(fp);
    }

    if (btnLoadMore) btnLoadMore->hide();
    if (btnLoadAll) btnLoadAll->hide();
    const int n = static_cast<int>(m_pendingFilesToDisplay.size());
    if (n > 0)
        renderFileListBatch(n);
    refreshSemanticGlobalBanner();
    refreshCurrentAnalysisTargetUi();
}

void MainWindow::reloadCurrentFileListPanel()
{
    if (fileListMode == FileListMode::PhysicalFolder)
        scanFiles();
    else if (fileListMode == FileListMode::SemanticResults)
        populateSemanticResultFiles();
    else
        populateVirtualTagFiles(activeVirtualTag);
}

void MainWindow::setHeroSemanticBusy(bool busy)
{
    if (m_heroSearchBusyChip) {
        m_heroSearchBusyChip->setVisible(busy);
        if (busy) {
            m_heroSemanticSpinPhase = 0;
            m_heroSearchBusyChip->setPhase(0);
        }
    }
    if (m_btnSemanticSearch)
        m_btnSemanticSearch->setEnabled(!busy);
    if (m_heroOmnibox) {
        m_heroOmnibox->setEnabled(!busy);
        m_heroOmnibox->setReadOnly(busy);
    }
    if (m_cmbSearchMode)
        m_cmbSearchMode->setEnabled(!busy);
    if (m_fileListPageStack)
        m_fileListPageStack->setCurrentIndex(busy ? 1 : 0);
    if (m_heroSemanticSpinTimer) {
        if (busy)
            m_heroSemanticSpinTimer->start();
        else
            m_heroSemanticSpinTimer->stop();
    }
}

static const QByteArray kEmbeddingIndexFormat = QByteArrayLiteral("SFO-embeddings-2");

/// Identifies the model an index was built with.
static QString embeddingModelId()
{
    const QFileInfo fi(resolveEmbeddingModelPath());
    return QStringLiteral("%1:%2").arg(fi.fileName()).arg(fi.size());
}

QString MainWindow::embeddingIndexFilePath() const
{
    if (rootPath.trimmed().isEmpty())
        return QString();
    return QDir(QDir::cleanPath(rootPath))
        .absoluteFilePath(QStringLiteral(".smartfile/embeddings.bin"));
}

void MainWindow::loadEmbeddingIndexFromDisk()
{
    if (m_embeddingIndexLoaded)
        return;
    m_embeddingIndexLoaded = true;
    m_embeddingByHash.clear();
    const QString p = embeddingIndexFilePath();
    if (p.isEmpty() || !QFile::exists(p))
        return;
    QFile f(p);
    if (!f.open(QIODevice::ReadOnly))
        return;
    QDataStream ds(&f);
    ds.setVersion(QDataStream::Qt_6_0);
    QByteArray format;
    QString model;
    ds >> format >> model;
    if (format != kEmbeddingIndexFormat || model != embeddingModelId())
        return; // other format or other model: vectors are not comparable, rebuild
    ds >> m_embeddingByHash;
    if (ds.status() != QDataStream::Ok)
        m_embeddingByHash.clear();
    qDebug() << "[Embedding] index loaded:" << m_embeddingByHash.size() << "vectors";
}

void MainWindow::saveEmbeddingIndexToDisk() const
{
    const QString p = embeddingIndexFilePath();
    if (p.isEmpty())
        return;
    QDir().mkpath(QFileInfo(p).absolutePath());
    QSaveFile f(p);
    if (!f.open(QIODevice::WriteOnly))
        return;
    QDataStream ds(&f);
    ds.setVersion(QDataStream::Qt_6_0);
    ds << kEmbeddingIndexFormat << embeddingModelId() << m_embeddingByHash;
    f.commit();
}

/// Vector semantic search across the whole workspace: embed-on-miss with a
/// per-run cap, then cosine ranking. Replaces the 30-file LLM prompt stuffing.
static SemanticSearchWorkerResult sfRunEmbeddingSemanticSearch(
    const QString &rootClean,
    const QHash<QString, QString> &summaryByPath,
    QHash<QString, QVector<float>> indexSnapshot,
    const QString &userQuery,
    quint64 epoch,
    TagManager *tagMgr,
    QMutex *tagMutexPtr,
    EmbeddingEngine *emb,
    const QString &modelPath,
    const std::atomic<uint64_t> *liveEpoch)
{
    SemanticSearchWorkerResult out;
    out.workspaceEpochAtSubmit = epoch;
    out.usedEmbeddings = true;

    if (!emb->isModelLoaded() && !emb->loadModel(modelPath.toStdString())) {
        out.rawLlmText = QStringLiteral("Error: embedding model load failed");
        out.embeddingModelUnusable = true;
        return out;
    }

    const QVector<float> queryVec = emb->embedText(userQuery);
    if (queryVec.isEmpty()) {
        out.rawLlmText = QStringLiteral("Error: query embedding failed");
        return out;
    }

    constexpr int kMaxNewEmbedsPerRun = 800;
    constexpr int kTopK = 30;
    constexpr float kSimilarityFloor = 0.35f;

    struct Scored {
        QString path;
        float sim;
    };
    std::vector<Scored> scored;

    QDirIterator it(rootClean, QDir::Files | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        if (liveEpoch->load(std::memory_order_acquire) != epoch)
            return out;
        const QString p = QDir::cleanPath(it.next());
        if (PathUtils::isInDotFolder(p, rootClean))
            continue;
        const QFileInfo fi(p);
        if (!sfSemanticWorkerIsAnalyzableFile(fi))
            continue;

        QString tagsJoined;
        {
            QMutexLocker locker(tagMutexPtr);
            QStringList tl;
            for (const QString &t : tagMgr->getTags(p)) {
                const QString tt = TagManager::stripAiPrefix(t).trimmed();
                if (!tt.isEmpty())
                    tl << tt;
            }
            tagsJoined = tl.join(QLatin1Char(' '));
        }
        QString text = fi.fileName();
        if (!tagsJoined.isEmpty())
            text += QLatin1Char(' ') + tagsJoined;
        const QString sum = summaryByPath.value(p).trimmed();
        if (!sum.isEmpty())
            text += QLatin1Char(' ') + sum.left(400);

        // Keyed by the embedded text itself, so renamed or re-tagged files never match a stale vector.
        const QString key = QString::fromLatin1(
            QCryptographicHash::hash(text.toUtf8(), QCryptographicHash::Sha1).toHex());
        out.embeddingKeysInUse.insert(key);

        QVector<float> v = indexSnapshot.value(key);
        if (v.isEmpty())
            v = out.newEmbeddings.value(key);
        if (v.isEmpty()) {
            if (out.newEmbeddings.size() >= kMaxNewEmbedsPerRun)
                continue; // index keeps growing across runs
            v = emb->embedText(text);
            if (v.isEmpty())
                continue;
            out.newEmbeddings.insert(key, v);
        }

        out.validWorkspacePathsSnapshot.insert(p);
        scored.push_back({p, EmbeddingEngine::similarity(queryVec, v)});
    }
    out.searchedFileCount = static_cast<int>(scored.size());

    std::sort(scored.begin(), scored.end(),
              [](const Scored &a, const Scored &b) { return a.sim > b.sim; });

    int id = 0;
    for (const Scored &s : scored) {
        if (id >= kTopK)
            break;
        // Always surface the 3 nearest matches; beyond that require the floor.
        if (id >= 3 && s.sim < kSimilarityFloor)
            break;
        ++id;
        out.pickedAbsolutePaths.append(s.path);
        out.idToPathSnapshot.insert(id, s.path);
    }
    out.rawLlmText = QStringLiteral("embedding-search ok (%1 files)").arg(out.searchedFileCount);
    return out;
}

void MainWindow::runHeroSemanticSearchQuery()
{
    if (!m_heroOmnibox) return;
    const QString t = m_heroOmnibox->text();
    if (t.trimmed().isEmpty()) {
        clearSemanticSearchFilter();
        return;
    }

    // Preferred path: dedicated embedding model → vector search over the whole
    // workspace (no 30-file cap, no LLM needed).
    const QString embeddingModel = m_embeddingModelUnusable ? QString() : resolveEmbeddingModelPath();
    if (!embeddingModel.isEmpty()) {
        if (m_semanticSearchWatcher && m_semanticSearchWatcher->isRunning())
            return;
        const QString rootSnap = QDir::cleanPath(rootPath);
        if (rootSnap.isEmpty()) {
            if (lblStatus)
                lblStatus->setText(QStringLiteral("⚠️ 尚未設定工作區"));
            return;
        }
        if (!m_semanticSearchWatcher)
            return;

        loadEmbeddingIndexFromDisk();
        const QHash<QString, QString> summarySnap = m_aiSummaryByPath;
        const QHash<QString, QVector<float>> indexSnap = m_embeddingByHash;
        const QString userQuery = t.trimmed();
        const quint64 searchEpoch =
            static_cast<quint64>(m_workspaceEpoch.load(std::memory_order_acquire));

        setHeroSemanticBusy(true);
        logToUI(QStringLiteral("Semantic search (embeddings): \"%1\"").arg(userQuery));
        if (lblStatus)
            lblStatus->setText(
                LanguageManager::instance().getText(QStringLiteral("語意搜尋進行中…")));

        TagManager *tm = &tagManager;
        QMutex *mx = &tagMutex;
        if (!m_embeddingEngine)
            m_embeddingEngine = new EmbeddingEngine();
        EmbeddingEngine *emb = m_embeddingEngine;
        const std::atomic<uint64_t> *liveEpoch = &m_workspaceEpoch;
        m_semanticSearchWatcher->setFuture(QtConcurrent::run(
            [rootSnap, summarySnap, indexSnap, userQuery, searchEpoch, tm, mx, emb, embeddingModel,
             liveEpoch]() -> SemanticSearchWorkerResult {
                try {
                    return sfRunEmbeddingSemanticSearch(rootSnap, summarySnap, indexSnap,
                                                        userQuery, searchEpoch, tm, mx, emb,
                                                        embeddingModel, liveEpoch);
                } catch (const std::exception &e) {
                    SemanticSearchWorkerResult errOut;
                    errOut.workspaceEpochAtSubmit = searchEpoch;
                    errOut.rawLlmText =
                        QStringLiteral("Error: %1").arg(QString::fromUtf8(e.what()));
                    return errOut;
                } catch (...) {
                    SemanticSearchWorkerResult errOut;
                    errOut.workspaceEpochAtSubmit = searchEpoch;
                    errOut.rawLlmText = QStringLiteral("Error: embedding search failed");
                    return errOut;
                }
            }));
        return;
    }

    if (watcher && watcher->isRunning()) {
        QMessageBox::information(this, QStringLiteral("Smartflie"),
                                 LanguageManager::instance().getText(QStringLiteral("分析進行中，請稍後再試語意搜尋。")));
        return;
    }
    if (m_semanticSearchWatcher && m_semanticSearchWatcher->isRunning())
        return;

    const QString rootSnap = QDir::cleanPath(rootPath);
    if (rootSnap.isEmpty()) {
        if (lblStatus)
            lblStatus->setText(QStringLiteral("⚠️ 尚未設定工作區"));
        return;
    }

    if (!m_semanticSearchWatcher) {
        QMessageBox::warning(this, QStringLiteral("Smartflie"), QStringLiteral("內部錯誤：語意搜尋尚未初始化。"));
        return;
    }

    const QHash<QString, QString> summarySnap = m_aiSummaryByPath;
    const QString userQuery = t.trimmed();

    setHeroSemanticBusy(true);
    logToUI(QStringLiteral("Semantic search: \"%1\"").arg(userQuery));
    if (lblStatus)
        lblStatus->setText(LanguageManager::instance().getText(QStringLiteral("語意搜尋進行中…")));

    const quint64 searchEpoch = static_cast<quint64>(m_workspaceEpoch.load(std::memory_order_acquire));
    const QString modelPath = resolveModelPath();
    QFuture<bool> modelLoad = modelLoadWatcher->future();
    m_semanticSearchWatcher->setFuture(QtConcurrent::run(
        [rootSnap, summarySnap, userQuery, searchEpoch, modelPath, modelLoad](
            TagManager *tm, QMutex *mx, LlamaEngine *eng) mutable -> SemanticSearchWorkerResult {
            constexpr int maxFiles = 30;
            try {
                if (!eng->isModelLoaded()) {
                    modelLoad.waitForFinished();
                    if (!eng->isModelLoaded() && !eng->loadModel(modelPath.toStdString())) {
                        SemanticSearchWorkerResult errOut;
                        errOut.workspaceEpochAtSubmit = searchEpoch;
                        errOut.chatModelUnusable = true;
                        return errOut;
                    }
                }
                return sfRunSemanticSearchWorker(rootSnap, maxFiles, summarySnap, tm, mx, eng, userQuery, searchEpoch);
            } catch (const std::exception &e) {
                SemanticSearchWorkerResult errOut;
                errOut.workspaceEpochAtSubmit = searchEpoch;
                errOut.rawLlmText = QStringLiteral("Error: %1").arg(QString::fromUtf8(e.what()));
                return errOut;
            } catch (...) {
                SemanticSearchWorkerResult errOut;
                errOut.workspaceEpochAtSubmit = searchEpoch;
                errOut.rawLlmText = QStringLiteral("Error: semantic search worker failed (unknown exception)");
                return errOut;
            }
        },
        &tagManager, &tagMutex, m_llamaEngine));
}

void MainWindow::onSemanticSearchFinished()
{
    const QScopeGuard busyReset([this]() { setHeroSemanticBusy(false); });
    restartEmbeddingIdleTimer();

    if (!m_semanticSearchWatcher)
        return;
    if (m_semanticSearchWatcher->isCanceled())
        return;

    SemanticSearchWorkerResult res;
    try {
        res = m_semanticSearchWatcher->result();
    } catch (const std::exception &e) {
        qWarning() << "[semantic-search] failed to read worker result:" << e.what();
        return;
    } catch (...) {
        qWarning() << "[semantic-search] failed to read worker result (unknown exception)";
        return;
    }

    if (res.workspaceEpochAtSubmit != static_cast<quint64>(m_workspaceEpoch.load(std::memory_order_acquire)))
        return;

    if (res.rawLlmText.trimmed().startsWith(QStringLiteral("Error:"), Qt::CaseInsensitive))
        qWarning() << "[semantic-search] LLM reported error (fallback may have been used):" << res.rawLlmText;

    if (res.chatModelUnusable) {
        setHeroSemanticBusy(false);
        QMessageBox::warning(this,
                             QStringLiteral("Smartflie"),
                             LanguageManager::instance().getText(QStringLiteral("模型自動載入失敗 (Auto-load failed)")));
        return;
    }

    if (res.embeddingModelUnusable) {
        m_embeddingModelUnusable = true; // fall back to the chat model for this session
        QTimer::singleShot(0, this, &MainWindow::runHeroSemanticSearchQuery);
        return;
    }

    // Persist vectors computed during this run so later searches start warm.
    if (res.usedEmbeddings && !res.newEmbeddings.isEmpty()) {
        m_embeddingByHash.removeIf([&res](const auto &entry) { return !res.embeddingKeysInUse.contains(entry.key()); });
        for (auto nIt = res.newEmbeddings.constBegin(); nIt != res.newEmbeddings.constEnd(); ++nIt)
            m_embeddingByHash.insert(nIt.key(), nIt.value());
        saveEmbeddingIndexToDisk();
        logToUI(QStringLiteral("Embedding index: +%1 vectors (total %2)")
                    .arg(res.newEmbeddings.size())
                    .arg(m_embeddingByHash.size()));
    }

    QSet<QString> picked;
    QStringList pickedOrdered;
    pickedOrdered.reserve(res.pickedAbsolutePaths.size());
    for (const QString &p : std::as_const(res.pickedAbsolutePaths)) {
        if (p.isEmpty()) continue;
        const QString c = QDir::cleanPath(p);
        if (c.isEmpty() || picked.contains(c)) continue;
        picked.insert(c);
        pickedOrdered.append(c);
    }

    if (picked.isEmpty()) {
        qWarning() << "[semantic-search] no paths after worker (unexpected empty workspace?)";
        if (lblStatus) {
            if (res.validWorkspacePathsSnapshot.isEmpty())
                lblStatus->setText(QStringLiteral("⚠️ 目前清單無檔案可供語意搜尋"));
            else
                lblStatus->setText(QStringLiteral("⚠️ 語意搜尋沒有可顯示的檔案（工作區可能為空）。"));
        }
        return;
    }

    const QScopeGuard semanticUiReset([this]() { m_semanticSearchUiApplying = false; });
    m_semanticSearchUiApplying = true;

    if (cmbTagFilter) {
        cmbTagFilter->blockSignals(true);
        cmbTagFilter->setCurrentIndex(0);
        cmbTagFilter->blockSignals(false);
    }

    m_semanticPickedPaths = std::move(pickedOrdered);
    m_semanticVisiblePaths = picked;
    m_semanticSearchIdToPath = res.idToPathSnapshot;
    m_semanticValidWorkspacePaths = res.validWorkspacePathsSnapshot;
    m_semanticFilterActive = true;
    m_semanticLockedQuery = m_heroOmnibox ? m_heroOmnibox->text().trimmed() : QString();
    fileListMode = FileListMode::SemanticResults;
    populateSemanticResultFiles();
    refreshSemanticGlobalBanner();
    refreshCurrentAnalysisTargetUi();

    if (lblStatus) {
        if (res.usedEmbeddings) {
            lblStatus->setText(QStringLiteral("✅ 語意搜尋完成（向量索引）：已搜尋 %1 個檔案，找到 %2 筆相關結果。")
                                   .arg(res.searchedFileCount)
                                   .arg(m_semanticPickedPaths.size()));
        } else {
            lblStatus->setText(QStringLiteral("✅ 語意搜尋完成，已為您找到最相關的資料。"));
        }
    }
}

void MainWindow::syncAiTagHierarchyFromTree()
{
    if (!m_aiTagTreeWidget) return;

    QHash<QString, QString> rebuilt;

    std::function<void(QTreeWidgetItem *)> walk;
    walk = [&](QTreeWidgetItem *it) {
        if (!it) return;
        const QString role = it->data(0, Qt::UserRole).toString();
        if (role == QStringLiteral("ALL")) {
            for (int i = 0; i < it->childCount(); ++i) walk(it->child(i));
            return;
        }
        if (role.startsWith(QStringLiteral("SF_DRAWER:"))) {
            const QString dkey = role.mid(QStringLiteral("SF_DRAWER:").size());
            for (int i = 0; i < it->childCount(); ++i) {
                QTreeWidgetItem *ch = it->child(i);
                const QString ttag = ch->data(0, Qt::UserRole).toString();
                if (!ttag.isEmpty() && TagManager::hasAiPrefix(ttag)) rebuilt.insert(ttag, dkey);
                walk(ch);
            }
            return;
        }
        for (int i = 0; i < it->childCount(); ++i) walk(it->child(i));
    };

    for (int ti = 0; ti < m_aiTagTreeWidget->topLevelItemCount(); ++ti)
        walk(m_aiTagTreeWidget->topLevelItem(ti));

    for (auto it = rebuilt.constBegin(); it != rebuilt.constEnd(); ++it) {
        if (m_aiTagToDrawerKey.value(it.key(), QStringLiteral("📦 雜項")) != it.value())
            m_userAssignedTags.insert(it.key()); // moved by hand: automatic runs must keep it
    }
    m_aiTagToDrawerKey = std::move(rebuilt);
    saveAiUiDrawerAssignments();
    updateTagList();
}

void MainWindow::onFileSelected(QListWidgetItem *item) {
    if (!item) return;
    const QString absPath = item->data(Qt::UserRole).toString();
    if (absPath.isEmpty()) return;

    QFileInfo fi(absPath);
    btnAnalyzeFile->setEnabled(isAnalyzableFile(fi));

    enqueuePriorityAnalyzeForFileIfNeeded(absPath);

    updatePreviewForFile(absPath);
    updateTagDisplayForFile(absPath);
}

void MainWindow::onTagSelected(QListWidgetItem *item) {
    if (!item) return;
    applyTagSelectionData(item->data(Qt::UserRole).toString());
}

void MainWindow::onAiTagTreeItemClicked(QTreeWidgetItem *item, int) {
    if (!item) return;
    const int kKindRole = Qt::UserRole + 3;
    if (item->data(0, kKindRole).toInt() == 1) {
        item->setExpanded(!item->isExpanded());
        return;
    }
    applyTagSelectionData(item->data(0, Qt::UserRole).toString());
}

void MainWindow::applyTagSelectionData(const QString &data) {
    disableSemanticOverlays();
    if (data == QStringLiteral("ALL")) {
        fileListMode = FileListMode::PhysicalFolder;
        activeVirtualTag.clear();
        cmbTagFilter->setCurrentIndex(0);
        scanFiles();
        sortFileList();
        return;
    }

    const QString tag = normalizeDisplayTag(data);
    fileListMode = FileListMode::VirtualTag;
    activeVirtualTag = tag;
    if (cmbTagFilter) {
        cmbTagFilter->blockSignals(true);
        cmbTagFilter->setCurrentIndex(0);
        cmbTagFilter->blockSignals(false);
    }
    populateVirtualTagFiles(tag);
}

static QString sfPreviewTypeLine(const QMimeType &mt)
{
    return QStringLiteral("[ %1 %2 ]").arg(emojiForMime(mt), mimeDisplay(mt));
}

/// Worker: the slow part of a preview. An image that is much larger than the panel is scaled
/// down here, so that showing and resizing it stays cheap on the GUI thread.
static SfPreviewContent sfLoadPreview(const QString &absPath, bool isImage)
{
    SfPreviewContent out;
    if (isImage) {
        constexpr QSize kMaxSize(4096, 800);
        out.image = QImage(absPath);
        if (out.image.width() > kMaxSize.width() || out.image.height() > kMaxSize.height())
            out.image = out.image.scaled(kMaxSize, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        return out;
    }
    out.text = DocumentParser::extractTextQString(absPath);
    if (out.text.size() > 2500)
        out.text = out.text.left(2500) + QStringLiteral("...");
    return out;
}

void MainWindow::updatePreviewForFile(const QString &absPath) {
    QFileInfo fi(absPath);
    QMimeDatabase db;
    const QMimeType mt = db.mimeTypeForFile(fi);
    const QString typeLine = sfPreviewTypeLine(mt);
    const bool alreadyShown = m_previewLoaded && m_previewPath == absPath;
    const quint64 request = m_previewRequest.fetch_add(1, std::memory_order_acq_rel) + 1;
    m_previewPath = absPath;
    m_previewLoaded = true;

    if (m_aiSummaryEdit) {
        const QString s = m_aiSummaryByPath.value(absPath).trimmed();
        if (!sfSummaryAcceptableForStorage(s) || !sfPathHasAnalyzableTextOrDocSuffix(absPath)) {
            m_aiSummaryEdit->clear();
        } else {
            showAiSummaryForFile(absPath, s, false);
        }
    }

    const QString suffix = fi.suffix().toLower();
    const bool isImage = mt.name().startsWith(QStringLiteral("image/"));
    if (fi.exists() && (isImage || suffix == QStringLiteral("pdf") || officeZipPreviewSuffixes().contains(suffix))) {
        // Keep showing the same file while it is read again, e.g. after the list was rebuilt.
        if (!alreadyShown) {
            m_previewLoaded = false;
            showPreviewText(typeLine + QLatin1Char('\n')
                            + LanguageManager::instance().getText(QStringLiteral("preview_loading")));
        }
        m_previewWatcher->setFuture(QtConcurrent::run(&m_fileIoPool, [this, absPath, isImage, request]() {
            SfPreviewContent out;
            if (m_previewRequest.load(std::memory_order_acquire) == request) // else another file was selected
                out = sfLoadPreview(absPath, isImage);
            out.request = request;
            return out;
        }));
        return;
    }

    if (!fi.exists()) {
        showPreviewText(typeLine + QStringLiteral("\n(檔案不存在)"));
    } else if (mt.name().startsWith(QStringLiteral("text/")) || plainTextFileSuffixes().contains(suffix)) {
        const QString head = DocumentParser::readPlainTextHead(absPath, 4096);
        showPreviewText(typeLine + QLatin1Char('\n')
                        + (head.isEmpty() && fi.size() > 0 ? QStringLiteral("(無法讀取)") : head));
    } else {
        showPreviewText(typeLine + QStringLiteral("\n(%1)")
                                       .arg(LanguageManager::instance().getText(QStringLiteral("二進位檔：不顯示內容"))));
    }
}

void MainWindow::showPreviewText(const QString &text)
{
    if (auto *previewImg = dynamic_cast<ScaledPreviewImageLabel *>(lblPreviewImage))
        previewImg->clearSourcePixmap();
    if (m_previewBodyStack && m_previewTextScroll)
        m_previewBodyStack->setCurrentWidget(m_previewTextScroll);
    txtPreviewText->setPlainText(text);
}

void MainWindow::onPreviewLoaded()
{
    const SfPreviewContent res = m_previewWatcher->result();
    if (res.request != m_previewRequest.load(std::memory_order_acquire))
        return;
    m_previewLoaded = true;

    const QFileInfo fi(m_previewPath);
    const QMimeType mt = QMimeDatabase().mimeTypeForFile(fi);
    const QString typeLine = sfPreviewTypeLine(mt);
    if (!fi.exists()) {
        showPreviewText(typeLine + QStringLiteral("\n(檔案不存在)"));
        return;
    }
    if (!mt.name().startsWith(QStringLiteral("image/"))) {
        const QString content = !res.text.trimmed().isEmpty()
                                    ? res.text
                                    : QStringLiteral("[%1]").arg(LanguageManager::instance().getText(
                                          QStringLiteral("無法提取文字內容（可能為掃描檔或加密）")));
        showPreviewText(typeLine + QStringLiteral("\n") + content);
        return;
    }
    auto *previewImg = dynamic_cast<ScaledPreviewImageLabel *>(lblPreviewImage);
    if (res.image.isNull() || !previewImg) {
        showPreviewText(typeLine + QStringLiteral("\n(無法載入圖片)"));
        return;
    }
    if (m_previewBodyStack)
        m_previewBodyStack->setCurrentWidget(previewImg);
    previewImg->setSourcePixmap(QPixmap::fromImage(res.image));
}

void MainWindow::dropPendingPreview()
{
    m_previewRequest.fetch_add(1, std::memory_order_acq_rel);
    if (!m_previewLoaded && !m_previewPath.isEmpty())
        showPreviewText(QString());
    m_previewPath.clear();
    m_previewLoaded = false;
}

void MainWindow::updateTagDisplayForFile(const QString &absPath) {
    std::vector<QString> tags;
    {
        QMutexLocker locker(&tagMutex);
        tags = tagManager.getTags(absPath);
    }

    auto isAiTag = [](const QString &t) { return TagManager::hasAiPrefix(t); };
    auto normBase = [&](const QString &t) {
        return TagManager::stripAiPrefix(t).trimmed().toLower();
    };

    QSet<QString> manualBases;
    QStringList manualTags;
    QStringList aiTags;
    for (const auto &t : tags) {
        const QString base = normBase(t);
        if (base.isEmpty()) continue;
        if (isAiTag(t)) {
            aiTags << base;
        } else {
            manualBases.insert(base);
            manualTags << base;
        }
    }

    // Dedup: manual wins over AI.
    QStringList aiShown;
    for (const QString &b : aiTags) {
        if (manualBases.contains(b)) continue;
        aiShown << b;
    }

    manualTags.removeDuplicates();
    aiShown.removeDuplicates();
    manualTags.sort(Qt::CaseInsensitive);
    aiShown.sort(Qt::CaseInsensitive);

    auto &lm = LanguageManager::instance();
    auto displayTag = [&](const QString &rawTag) {
        // Presentation-only translation: keep emoji/prefix (can be multi-QChar), translate base part if known.
        QString t = rawTag.trimmed();
        if (t.isEmpty()) return t;

        QString prefix;
        int i = 0;
        while (i < t.size()) {
            const QChar c = t.at(i);
            if (c.isSpace()) break;
            if (c.isLetterOrNumber()) break;
            prefix.append(c);
            ++i;
        }
        const QString rest = t.mid(i).trimmed();
        if (!prefix.isEmpty() && !rest.isEmpty()) {
            const QString translatedRest = lm.getText(rest);
            if (translatedRest != rest) return QStringLiteral("%1 %2").arg(prefix, translatedRest).trimmed();
        }

        return lm.getText(t);
    };

    QString personalHtml;
    if (manualTags.isEmpty()) {
        personalHtml = QStringLiteral("<span style='color:#888'>(%1)</span>")
                           .arg(displayTag(QStringLiteral("無")).toHtmlEscaped());
    } else {
        for (const QString &t : manualTags) {
            personalHtml += QStringLiteral("<span style='background:#444; color:#fff; padding:2px 6px; border-radius:8px; margin-right:6px;'>%1</span>")
                                .arg(displayTag(t).toHtmlEscaped());
        }
    }

    QString aiHtml;
    if (aiShown.isEmpty()) {
        aiHtml = QStringLiteral("<span style='color:#888'>(%1)</span>")
                     .arg(displayTag(QStringLiteral("無")).toHtmlEscaped());
    } else {
        for (const QString &t : aiShown) {
            const QString chip = tagChipDisplayStripLeadingEmoji(
                QStringLiteral("[AI] %1").arg(displayTag(t)));
            aiHtml += QStringLiteral("<span style='background:#2b6cb0; color:#fff; padding:2px 6px; border-radius:8px; margin-right:6px;'>%1</span>")
                          .arg(chip.toHtmlEscaped());
        }
    }

    if (m_previewPersonalTagsHeader)
        m_previewPersonalTagsHeader->setHtml(personalHtml);
    if (m_aiSuggestionsView)
        m_aiSuggestionsView->setHtml(aiHtml);
}

QString MainWindow::historicalTagsString() const {
    std::vector<QString> tags;
    {
        QMutexLocker locker(&tagMutex);
        tags = tagManager.getAllTags();
    }
    QStringList parts;
    for (const auto &t : tags) parts << t;
    return parts.join(QStringLiteral(", "));
}

std::vector<QString> MainWindow::sanitizeAiTags(const QString &raw) const {
    QString cleaned = raw;
    cleaned.replace(QRegularExpression(QStringLiteral("System:|Assistant:|User:|輸出:|標籤:|標签:"), QRegularExpression::CaseInsensitiveOption), QString());
    cleaned.replace(QStringLiteral("\n"), QStringLiteral(" ")).replace(QStringLiteral("\r"), QStringLiteral(" "));

    QStringList parts = cleaned.split(QRegularExpression(QStringLiteral("[,，、]")), Qt::SkipEmptyParts);
    return sfFilterAiAnalysisTags(parts);
}

void MainWindow::setUiBusy(bool busy) {
    // In batch mode we keep UI interactive (non-blocking UX).
    if (m_isBatchMode) {
        if (btnAnalyzeFile) btnAnalyzeFile->setEnabled(false); // avoid concurrent single-file analyze
        if (btnCancelAnalysis) btnCancelAnalysis->setEnabled(busy);
        if (btnBatchAnalyze) btnBatchAnalyze->setEnabled(false);
        syncBatchAnalyzeButtonLabel();
        return;
    }

    btnAnalyzeFile->setEnabled(!busy && !currentFilePath().isEmpty());
    btnCancelAnalysis->setEnabled(busy);
    if (!busy)
        syncNavigationButtons();
    syncBatchAnalyzeButtonLabel();
    refreshCurrentAnalysisTargetUi();
}

void MainWindow::clearAnalysisCacheForReanalysis(const QString &absPath)
{
    const QString fp = QDir::cleanPath(absPath);
    if (fp.isEmpty())
        return;

    m_aiSummaryByPath.remove(fp);
    m_pendingResults.remove(fp);
    m_forceReanalyzePaths.insert(fp);
    m_coldArchiveBypassPaths.insert(fp);

    QString hashHex;
    {
        QMutexLocker locker(&tagMutex);
        hashHex = tagManager.fileContentHash(fp);
        tagManager.clearAnalysisCacheForPath(fp, true);
    }
    if (!hashHex.isEmpty())
        m_analysisByContentHash.remove(hashHex);

    if (m_aiSummaryEdit && QDir::cleanPath(currentFilePath()) == fp)
        m_aiSummaryEdit->clear();
}

void MainWindow::runSingleFileAnalysisForPath(const QString &absPath)
{
    const QString fp = QDir::cleanPath(absPath);
    logToUI(QStringLiteral("Analyze: %1").arg(fp.isEmpty() ? QStringLiteral("(no file)") : QFileInfo(fp).fileName()));
    if (fp.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("Warning"), QStringLiteral("請先選擇檔案"));
        return;
    }

    QFileInfo fi(fp);
    // Single-file analysis accepts ANY analyzable file: text/doc files use their
    // extracted content; images/binaries/unknown types fall back to metadata-based
    // classification (see analyzeFileForPath). Batch analysis keeps the text/doc
    // filter to avoid flooding the queue with low-signal media files.
    if (!isAnalyzableFile(fi)) {
        lblStatus->setText(LanguageManager::instance().getText(QStringLiteral("此項目不可分析")));
        return;
    }

    clearAnalysisCacheForReanalysis(fp);

    if (m_isBatchMode) {
        prependSingleFileToAnalysisQueueFront(fp);
        return;
    }

    startBatchAnalysis(QStringList{fp});
}

void MainWindow::executeSingleAnalysis() {
    runSingleFileAnalysisForPath(currentFilePath());
}

void MainWindow::startAnalysisQueue(const QStringList &pathsIn, bool backgroundAuto, bool singleFileMode)
{
    if (m_isBatchMode)
        return;

    QStringList paths;
    paths.reserve(pathsIn.size());
    for (const QString &raw : pathsIn) {
        const QString p = QDir::cleanPath(raw);
        if (p.isEmpty())
            continue;
        QFileInfo fi(p);
        if (!fi.exists() || !fi.isFile())
            continue;
        if (!isAnalyzableFile(fi))
            continue;
        if (!sfPathHasAnalyzableTextOrDocSuffix(p))
            continue;
        paths << p;
    }
    if (paths.isEmpty())
        return;

    const QString focus =
        (fileListMode == FileListMode::PhysicalFolder) ? QDir::cleanPath(currentPath) : QString();
    prioritizeAnalysisPaths(paths, focus);

    cancelFlag.store(false, std::memory_order_release);
    m_pendingResults.clear();
    m_analysisQueue.clear();
    for (const QString &p : paths)
        m_analysisQueue.enqueue(p);

    m_totalBatchSize = m_analysisQueue.size();
    if (m_totalBatchSize <= 0)
        return;

    m_batchTriggeredByBackgroundAuto = backgroundAuto;
    m_isSingleFileBatchMode = singleFileMode;
    m_batchHashToPaths.clear();
    m_batchNameConflictPaths.clear();
    m_batchCompletedCount = 0;
    m_folderReportAiTagAdds = 0;
    m_isBatchMode = true;
    lockUI();
    beginBatchAnalysisUi();
    processNextInQueue();
    updateBackgroundStatusLabel();
    updateStartAnalysisButtonUi();
}

bool MainWindow::tryO1AnalysisCacheBypass(const QString &absPath)
{
    if (!m_o1CacheBypassEnabled)
        return false;

    const QString fp = QDir::cleanPath(absPath);
    if (fp.isEmpty())
        return false;

    if (m_forceReanalyzePaths.contains(fp))
        return false;

    if (pathHasUsableAnalysisSummary(fp)) {
        emit fileAnalysisFinished(fp);
        return true;
    }

    QString storedHash;
    {
        QMutexLocker locker(&tagMutex);
        storedHash = tagManager.fileContentHash(fp);
    }
    if (storedHash.isEmpty())
        return false;

    primeAnalysisCacheFromDisk(storedHash);

    QJsonObject cached;
    if (m_analysisByContentHash.contains(storedHash)) {
        cached = m_analysisByContentHash.value(storedHash);
    } else {
        QMutexLocker locker(&tagMutex);
        if (!tagManager.tryGetHashAnalysis(storedHash, &cached))
            return false;
        m_analysisByContentHash.insert(storedHash, cached);
    }

    const QString summary = cached.value(QStringLiteral("summary")).toString().trimmed();
    if (!sfSummaryAcceptableForStorage(summary))
        return false;

    if (m_isBatchMode) {
        persistAnalysisResultForFile(fp, cached, storedHash);
    } else {
        applyCachedAnalysisForHashHit(fp, cached, storedHash);
    }
    return true;
}

void MainWindow::advanceBatchAfterInstantCacheResult(const QString &absPath)
{
    Q_UNUSED(absPath);
    if (!m_isBatchMode)
        return;

    ++m_batchCompletedCount;
    setUiBusy(false);
    if (batchProgressBar && m_totalBatchSize > 0) {
        batchProgressBar->setValue(qMin(m_totalBatchSize, m_batchCompletedCount));
    }
    syncBatchProgressBars();
    lblStatus->setText(LanguageManager::instance().getText(QStringLiteral("分析完成（重複內容：已套用快取）")));
    updateBackgroundStatusLabel();
    scheduleNextInQueue(0);
    refreshCurrentAnalysisTargetUi();
}

void MainWindow::rebuildTaskCenterRedundancyFromMetadata()
{
    const QString rootClean = QDir::cleanPath(rootPath);
    if (rootClean.isEmpty()) {
        m_persistRedundancyHash.clear();
        m_persistRedundancyName.clear();
        refreshTaskCenterRedundancyTreeUi();
        return;
    }

    QMap<QString, QSet<QString>> hashToPaths;
    std::vector<QString> paths;
    {
        QMutexLocker locker(&tagMutex);
        paths = tagManager.taggedFilePaths();
    }
    for (const QString &pathRaw : paths) {
        const QString path = QDir::cleanPath(pathRaw);
        if (!sfAbsolutePathUnderWorkspaceRoot(path, rootClean))
            continue;

        QString hashHex;
        {
            QMutexLocker locker(&tagMutex);
            hashHex = tagManager.fileContentHash(path);
        }
        if (hashHex.isEmpty())
            continue;
        hashToPaths[hashHex].insert(path);
    }

    m_persistRedundancyHash.clear();
    for (auto it = hashToPaths.constBegin(); it != hashToPaths.constEnd(); ++it) {
        if (it.value().size() >= 2)
            m_persistRedundancyHash.insert(it.key(), it.value());
    }

    const QMap<QString, QSet<QString>> scopedName =
        sfFilterRedundancyMapToWorkspace(collectSameBaseNameDifferentHashGroups(), rootClean);
    m_persistRedundancyName = scopedName;
    refreshTaskCenterRedundancyTreeUi();
}

void MainWindow::analyzeFileForPath(const QString &absPath, bool forceColdArchiveBypass, bool forceReanalyze) {
    const QString fp = QDir::cleanPath(absPath);
    if (fp.isEmpty()) return;

    QFileInfo fi(fp);
    if (!isAnalyzableFile(fi) || !sfPathHasAnalyzableTextOrDocSuffix(fp)) {
        lblStatus->setText(LanguageManager::instance().getText(QStringLiteral("此項目不可分析")));
        if (m_isBatchMode) { // e.g. moved or deleted while it was queued
            ++m_batchCompletedCount;
            syncBatchProgressBars();
            scheduleNextInQueue(0);
        }
        return;
    }

    const bool force = forceReanalyze || m_forceReanalyzePaths.contains(fp);

    QString bypassSummary;
    QStringList bypassTags;
    if (!force && trySystemBypassPreset(fi, &bypassSummary, &bypassTags)) {
        m_currentAnalyzingFile = fp;
        applyPresetBypassAnalysis(fp, bypassSummary, bypassTags);
        return;
    }

    bool fromBypassSet = false;
    if (m_coldArchiveBypassPaths.contains(fp)) {
        m_coldArchiveBypassPaths.remove(fp);
        fromBypassSet = true;
    }
    const bool forceLlmCold = force || forceColdArchiveBypass || fromBypassSet || !m_isBatchMode
                              || (m_isBatchMode && !m_batchTriggeredByBackgroundAuto);

    QString coldSummary;
    QStringList coldTags;
    if (!force && tryColdArchiveBypass(fi, forceLlmCold, &coldSummary, &coldTags)) {
        m_currentAnalyzingFile = fp;
        applyColdArchiveAnalysis(fp, coldSummary, coldTags);
        return;
    }

    if (!force && tryO1AnalysisCacheBypass(fp)) {
        m_currentAnalyzingFile = fp;
        if (m_isBatchMode) {
            advanceBatchAfterInstantCacheResult(fp);
        } else {
            lblStatus->setText(LanguageManager::instance().getText(QStringLiteral("分析完成")));
            m_currentAnalyzingFile.clear();
            refreshCurrentAnalysisTargetUi();
        }
        return;
    }

    QString contentHash;
    {
        QMutexLocker locker(&tagMutex);
        contentHash = tagManager.fileContentHash(fp);
    }
    if (!contentHash.isEmpty()) {
        analyzeHashedFile(fp, contentHash, force);
        return;
    }

    // Large files take seconds to hash; onAnalysisFinished() continues with analyzeHashedFile().
    cancelFlag.store(false);
    showAnalysisWorkStarted(fp);
    const quint64 flightEpoch = static_cast<quint64>(m_workspaceEpoch.load(std::memory_order_acquire));
    m_activeAnalysisWorkers = 1;
    watcher->setFuture(QtConcurrent::run(&m_fileIoPool, [this, fp, force, flightEpoch]() {
        SfAnalysisOutcome out;
        out.workspaceEpochAtSubmit = flightEpoch;
        out.filePath = fp;
        out.hashOnly = true;
        out.forceReanalyze = force;
        out.contentHash = SafeFileOps::fileSha256(fp, [this, flightEpoch, &out]() {
            out.cancelled = analysisAborted(flightEpoch);
            return out.cancelled;
        });
        return out;
    }));
    refreshFileAndFolderAnalysisIndicators();
    ensureAnalysisIndicatorTimer();
}

bool MainWindow::analysisAborted(quint64 flightEpoch) const
{
    return cancelFlag.load(std::memory_order_acquire)
           || flightEpoch != static_cast<quint64>(m_workspaceEpoch.load(std::memory_order_acquire));
}

void MainWindow::showAnalysisWorkStarted(const QString &fp)
{
    setUiBusy(true);
    lblStatus->setText(tr("Preparing…"));
    m_currentAnalyzingFile = fp;
    m_analysisUiWorkActive = true;
    updateBackgroundStatusLabel();
    refreshCurrentAnalysisTargetUi();
    syncFolderNavigationLockState();
    startAnalysisSpinnerForPath(fp);
}

/// Worker: text for the model. Sets \a metadataOnly when there is no readable content, and
/// \a lowConfidence when the classification can only be a guess.
static QString sfBuildAnalysisContent(const QString &fp, bool *metadataOnly, bool *lowConfidence)
{
    const QFileInfo fi(fp);
    const QString suffix = fi.suffix().toLower();
    const QSet<QString> zipXmlExtractable = zipOrPdfTextExtractSuffixes();
    const QSet<QString> legacyBinaryBlocked = {QStringLiteral("doc"), QStringLiteral("xls"), QStringLiteral("ppt")};
    const bool isTextExt =
        (plainTextFileSuffixes().contains(suffix) || zipXmlExtractable.contains(suffix))
        && !legacyBinaryBlocked.contains(suffix);
    QString contentQ;
    if (isTextExt) {
        if (suffix == QStringLiteral("pdf") || zipXmlExtractable.contains(suffix)) {
            contentQ = DocumentParser::extractTextForAi(fp, metadataOnly);
        } else {
            contentQ = DocumentParser::truncateForAi(DocumentParser::readPlainTextHead(fp, 8000));
        }
    }

    if (zipXmlExtractable.contains(suffix) && suffix != QStringLiteral("pdf")
        && contentQ.trimmed().isEmpty() && !*metadataOnly) {
        qDebug() << "MainWindow: extract empty for Office; using filename stub" << suffix << fp;
        contentQ = QStringLiteral("[Text extraction empty — filename: %1]").arg(fi.fileName());
    }

    if (*metadataOnly && contentQ.trimmed().isEmpty()) {
        contentQ = QStringLiteral("[Metadata-only classification — filename: %1]").arg(fi.fileName());
    }

    // Unreadable files (images, binaries such as SQLite .db, unknown types): no text layer
    // exists, so classify from rich metadata (filename + MIME + size + date +
    // image dimensions) rather than skipping the file entirely.
    if (contentQ.trimmed().isEmpty()) {
        const QString meta = DocumentParser::extractMetadataContext(fp);
        if (!meta.trimmed().isEmpty()) {
            contentQ = meta;
            *metadataOnly = true; // reuse the metadata-only path (low-confidence, no hallucination)
            *lowConfidence = true;
        }
    }

    // Enrich sparse content with parent folder context so LLM has more signal
    if (!*metadataOnly && contentQ.trimmed().size() < 50) {
        *lowConfidence = true;
        const QString parentFolder = fi.dir().dirName();
        if (!parentFolder.isEmpty() && parentFolder != QStringLiteral("."))
            contentQ.prepend(QStringLiteral("[Parent folder: %1]\n").arg(parentFolder));
        const qint64 fileSizeKb = fi.size() / 1024;
        contentQ += QStringLiteral("\n[Size: %1 KB, Modified: %2]")
            .arg(fileSizeKb)
            .arg(fi.lastModified().toString(QStringLiteral("yyyy-MM-dd")));
    }
    return contentQ;
}

void MainWindow::analyzeHashedFile(const QString &fp, const QString &contentHash, bool force)
{
    const QFileInfo fi(fp);
    primeAnalysisCacheFromDisk(contentHash);
    if (m_o1CacheBypassEnabled && !force && !contentHash.isEmpty()
        && m_analysisByContentHash.contains(contentHash)) {
        const QJsonObject cached = m_analysisByContentHash.value(contentHash);
        m_currentAnalyzingFile = fp;
        applyCachedAnalysisForHashHit(fp, cached, contentHash);
        if (m_isBatchMode) {
            advanceBatchAfterInstantCacheResult(fp);
        } else {
            lblStatus->setText(LanguageManager::instance().getText(QStringLiteral("分析完成")));
            m_currentAnalyzingFile.clear();
            refreshCurrentAnalysisTargetUi();
        }
        return;
    }


    if (!m_llamaEngine || !m_llamaEngine->isModelLoaded()) {
        // If we're auto-loading in background, wait (blocking) to avoid "Model not loaded" race.
        if (modelLoadWatcher && modelLoadWatcher->isRunning()) {
            lblStatus->setText(LanguageManager::instance().getText(QStringLiteral("等待模型載入完成…")));
            modelLoadWatcher->future().waitForFinished();
        }
        if (!m_llamaEngine || !m_llamaEngine->isModelLoaded()) {
            if (m_isBatchMode)
                haltInFlightAnalysisWork();
            QMessageBox::warning(this, QStringLiteral("Model"), QStringLiteral("模型尚未載入"));
            return;
        }
    }

    if (m_isBatchMode
        && m_semanticSearchWatcher && m_semanticSearchWatcher->isRunning()) {
        m_analysisQueue.prepend(fp);
        scheduleNextInQueue(1000);
        return;
    }
    if (m_semanticSearchWatcher && m_semanticSearchWatcher->isRunning()) {
        QMessageBox::information(this, QStringLiteral("Smartflie"),
                                 QStringLiteral("語意搜尋進行中，請稍後再試分析。"));
        m_currentAnalyzingFile.clear();
        refreshCurrentAnalysisTargetUi();
        lblStatus->setText(LanguageManager::instance().getText(QStringLiteral("已取消")));
        return;
    }

    m_forceReanalyzePaths.remove(fp);
    cancelFlag.store(false);
    showAnalysisWorkStarted(fp);
    const QString filename = fi.fileName();
    // IMPORTANT: Do NOT feed full historical tags into the prompt.
    // It causes "prompt contamination" where prior institution names get repeated.
    const QString existingTags; // keep empty on purpose
    const QString rejectedTagsCsv = [this, fp]() {
        if (m_isBatchMode && !m_isSingleFileBatchMode)
            return QString();
        QMutexLocker locker(&tagMutex);
        return tagManager.getRejectedTagsForFile(fp).join(QStringLiteral(", "));
    }();

    // Few-shot correction feedback: corrections the user made on SIMILAR files
    // (same suffix or same folder) become soft guidance in the prompt.
    const QString correctionExamples = [this, &fi, fp]() {
        std::vector<TagRejectedLogEntry> entries;
        {
            QMutexLocker locker(&tagMutex);
            entries = tagManager.rejectedTagLogEntries();
        }
        if (entries.empty())
            return QString();
        const QString suffix = fi.suffix().toLower();
        const QString parentDir = QDir::cleanPath(fi.absolutePath());
        QStringList lines;
        QSet<QString> seen;
        for (auto it = entries.rbegin(); it != entries.rend() && lines.size() < 3; ++it) {
            const QString entryPath = QDir::cleanPath(it->filePath);
            if (entryPath.isEmpty() || entryPath == fp)
                continue; // own-file rejections are already hard-excluded
            const QFileInfo efi(entryPath);
            const bool similar = (efi.suffix().toLower() == suffix)
                                 || (QDir::cleanPath(efi.absolutePath()) == parentDir);
            if (!similar)
                continue;
            const QString key = efi.fileName() + QLatin1Char('|') + it->rejectedTag;
            if (seen.contains(key))
                continue;
            seen.insert(key);
            lines << QStringLiteral("- 「%1」曾被誤標為「%2」（使用者已拒絕）")
                         .arg(SfPrompt::oneLine(efi.fileName(), 40), it->rejectedTag);
        }
        return lines.join(QLatin1Char('\n'));
    }();

    const QString suffix = fi.suffix().toLower();
    lblStatus->setText(LanguageManager::instance().getText(QStringLiteral("分析中…")));

    const quint64 flightEpoch = static_cast<quint64>(m_workspaceEpoch.load(std::memory_order_acquire));
    QFuture<SfAnalysisOutcome> future = QtConcurrent::run(
        [this, flightEpoch, fp, filename, rejectedTagsCsv, existingTags, suffix, correctionExamples]() {
            SfAnalysisOutcome out;
            out.workspaceEpochAtSubmit = flightEpoch;
            out.filePath = fp;
            bool metadataOnly = false;
            const QString content = sfBuildAnalysisContent(fp, &metadataOnly, &out.lowConfidence);
            const bool contentReadable = metadataOnly || !content.trimmed().isEmpty();
            out.cancelled = analysisAborted(flightEpoch);
            if (out.cancelled)
                return out;
            out.raw = m_llamaEngine->suggestTags(filename.toStdString(),
                                                 content.toStdString(),
                                                 rejectedTagsCsv.toStdString(),
                                                 existingTags.toStdString(),
                                                 contentReadable,
                                                 suffix.toStdString(),
                                                 metadataOnly,
                                                 correctionExamples.toStdString());
            if (out.raw.rfind("Error:", 0) != 0) {
                out.contentHash = SafeFileOps::fileSha256(fp, [this, flightEpoch, &out]() {
                    out.cancelled = analysisAborted(flightEpoch);
                    return out.cancelled;
                });
            }
            return out;
        });
    m_activeAnalysisWorkers = 1;
    watcher->setFuture(future);
    refreshFileAndFolderAnalysisIndicators();
    ensureAnalysisIndicatorTimer();
}

void MainWindow::cancelAnalysis() {
    cancelFlag.store(true, std::memory_order_release);
    m_pendingPrioritySingleFile.clear();
    m_analysisUiWorkActive = false;
    if (m_activeAnalysisWorkers > 0)
        m_activeAnalysisWorkers = 0;
    if (m_isBatchMode) {
        m_analysisQueue.clear();
        m_isBatchMode = false;
        m_isSingleFileBatchMode = false;
        m_batchTriggeredByBackgroundAuto = false;
        m_currentAnalyzingFile.clear();
        m_backgroundAnalyzeFolderLabel.clear();
        if (btnStopBatchAnalyze) btnStopBatchAnalyze->setEnabled(false);
        m_batchPaused = false;
        if (m_btnPauseBatchAnalyze) {
            m_btnPauseBatchAnalyze->setEnabled(false);
            m_btnPauseBatchAnalyze->setText(
                LanguageManager::instance().getText(QStringLiteral("batch_pause_label")));
        }
        if (btnBatchAnalyze) btnBatchAnalyze->setEnabled(true);
        syncBatchAnalyzeButtonLabel();
        updateBackgroundStatusLabel();
    }
    stopAnalysisSpinner();
    lblStatus->setText(LanguageManager::instance().getText(QStringLiteral("取消中…")));
    if (m_scheduleRetryTimer)
        m_scheduleRetryTimer->stop();
    updateStartAnalysisButtonUi();
    unlockUI();
    syncFolderNavigationLockState();
}

void MainWindow::ensureBatteryCheckTimer()
{
    if (m_batteryCheckTimer)
        return;
    m_batteryCheckTimer = new QTimer(this);
    m_batteryCheckTimer->setInterval(60 * 1000);
    connect(m_batteryCheckTimer, &QTimer::timeout, this, [this]() {
        if (!m_isBatchMode) {
            m_batteryCheckTimer->stop();
            return;
        }
        if (m_batchPaused || m_batteryPauseFiredThisBatch)
            return;
        if (!QSettings().value(QStringLiteral("analysis/pause_on_battery"), false).toBool())
            return;
        if (!sfRunningOnBattery())
            return;
        m_batteryPauseFiredThisBatch = true;
        logToUI(LanguageManager::instance().getText(QStringLiteral("batch_battery_pause_notice")), 1);
        setBatchPaused(true);
    });
}

void MainWindow::setBatchPaused(bool paused)
{
    if (m_batchPaused == paused)
        return;
    m_batchPaused = paused;
    auto &lm = LanguageManager::instance();
    if (m_btnPauseBatchAnalyze) {
        m_btnPauseBatchAnalyze->setText(lm.getText(
            paused ? QStringLiteral("batch_resume_label") : QStringLiteral("batch_pause_label")));
    }
    if (paused) {
        logToUI(lm.getText(QStringLiteral("batch_paused_notice")));
        updateBackgroundStatusLabel();
    } else {
        logToUI(lm.getText(QStringLiteral("batch_resumed_notice")));
        // While a file is in flight, its completion continues the queue.
        if (m_isBatchMode && m_activeAnalysisWorkers == 0)
            processNextInQueue();
    }
}

void MainWindow::scheduleNextInQueue(int delayMs)
{
    m_nextInQueueTimer->start(delayMs);
}

void MainWindow::startBatchAnalysis() {
    if (m_isBatchMode || !fileList) return;

    QStringList batchPaths;
    for (int i = 0; i < fileList->count(); ++i) {
        auto *it = fileList->item(i);
        if (!it) continue;
        const QString absPath = it->data(Qt::UserRole).toString();
        if (absPath.isEmpty()) continue;
        QFileInfo fi(absPath);
        if (!fi.exists() || !fi.isFile()) continue;
        if (!isAnalyzableFile(fi)) continue;
        if (!sfPathHasAnalyzableTextOrDocSuffix(absPath)) continue;
        batchPaths << QDir::cleanPath(absPath);
    }
    startAnalysisQueue(batchPaths, false, false);
}

void MainWindow::startBatchAnalysis(const QStringList &explicitPaths) {
    if (m_isBatchMode)
        return;
    startAnalysisQueue(explicitPaths, false, explicitPaths.size() <= 1);
}

void MainWindow::processNextInQueue() {
    m_nextInQueueTimer->stop();
    if (!m_isBatchMode) return;

    if (cancelFlag.load(std::memory_order_acquire)) {
        m_analysisQueue.clear();
        m_isBatchMode = false;
        m_batchTriggeredByBackgroundAuto = false;
        m_currentAnalyzingFile.clear();
        m_backgroundAnalyzeFolderLabel.clear();
        stopAnalysisSpinner();
        if (btnBatchAnalyze) btnBatchAnalyze->setEnabled(true);
        if (btnStopBatchAnalyze) btnStopBatchAnalyze->setEnabled(false);
        m_batchPaused = false;
        if (m_btnPauseBatchAnalyze) {
            m_btnPauseBatchAnalyze->setEnabled(false);
            m_btnPauseBatchAnalyze->setText(
                LanguageManager::instance().getText(QStringLiteral("batch_pause_label")));
        }
        if (btnAnalyzeFile) btnAnalyzeFile->setEnabled(!currentFilePath().isEmpty());
        syncBatchAnalyzeButtonLabel();
        updateBackgroundStatusLabel();
        refreshCurrentAnalysisTargetUi();
        if (m_scheduleRetryTimer)
            m_scheduleRetryTimer->stop();
        unlockUI();
        syncFolderNavigationLockState();
        return;
    }

    if (m_analysisQueue.isEmpty()) {
        tryFinalizeBatchAnalysis();
        return;
    }

    if (m_batchPaused) {
        m_currentAnalyzingFile.clear();
        stopAnalysisSpinner();
        if (lblBatchStatus) {
            lblBatchStatus->setText(
                LanguageManager::instance().getText(QStringLiteral("batch_paused_notice")));
            refreshRobotAnalysisStatusLabelHeight(lblBatchStatus);
        }
        updateBackgroundStatusLabel();
        return;
    }

    if (m_timeScheduleEnabled && !isWithinAnalysisSchedule()) {
        qDebug() << "目前非排定分析時段，暫停背景佇列處理。";
        if (lblBatchStatus) {
            lblBatchStatus->setText(QStringLiteral("⏸️ 非排定分析時段，背景佇列已暫停"));
            refreshRobotAnalysisStatusLabelHeight(lblBatchStatus);
        }
        updateBackgroundStatusLabel();
        scheduleBackgroundAnalysisRetry();
        return;
    }

    if (m_scheduleRetryTimer)
        m_scheduleRetryTimer->stop();

    while (!m_analysisQueue.isEmpty()) {
        const QString head = m_analysisQueue.head();
        m_currentAnalyzingFile = head;
        if (!tryO1AnalysisCacheBypass(head))
            break;

        m_analysisQueue.dequeue();
        ++m_batchCompletedCount;
        setUiBusy(false);
        if (batchProgressBar && m_totalBatchSize > 0) {
            batchProgressBar->setValue(qMin(m_totalBatchSize, m_batchCompletedCount));
        }
        syncBatchProgressBars();
        lblStatus->setText(
            LanguageManager::instance().getText(QStringLiteral("分析完成（重複內容：已套用快取）")));
        updateBackgroundStatusLabel();
    }

    if (m_analysisQueue.isEmpty()) {
        m_currentAnalyzingFile.clear();
        tryFinalizeBatchAnalysis();
        return;
    }

    // Wait without blocking: for the model, for a search that uses it, or for the tags of moved files.
    const bool modelLoading = modelLoadWatcher && modelLoadWatcher->isRunning();
    if (modelLoading || m_relinkActive || (m_semanticSearchWatcher && m_semanticSearchWatcher->isRunning())) {
        if (modelLoading)
            lblStatus->setText(LanguageManager::instance().getText(QStringLiteral("等待模型載入完成…")));
        updateBackgroundStatusLabel();
        scheduleNextInQueue(250);
        return;
    }

    const QString nextFile = m_analysisQueue.dequeue();
    m_currentAnalyzingFile = nextFile;
    {
        const QFileInfo nfi(nextFile);
        QString dname = nfi.dir().dirName();
        if (dname.isEmpty())
            dname = QFileInfo(nfi.absolutePath()).fileName();
        if (dname.isEmpty() || dname == QLatin1String(".") || dname == QLatin1String("/"))
            dname = nfi.absolutePath();
        m_backgroundAnalyzeFolderLabel = dname;
    }
    updateBackgroundStatusLabel();
    if (lblBatchStatus) {
        lblBatchStatus->setText(formatBatchAnalyzingStatusLine());
        refreshRobotAnalysisStatusLabelHeight(lblBatchStatus);
    }

    analyzeFileForPath(nextFile);
    refreshCurrentAnalysisTargetUi();
}

void MainWindow::collectUnanalyzedPathsFromWorkspace(int maxFiles, QStringList *out)
{
    if (!out || rootPath.trimmed().isEmpty()) return;

    QStringList roots;
    if (!m_recursiveWatchPaths.isEmpty()) {
        for (const QString &d : m_recursiveWatchPaths) {
            const QString c = QDir::cleanPath(d);
            if (!c.isEmpty()) roots << c;
        }
        std::sort(roots.begin(), roots.end(), [](const QString &a, const QString &b) {
            return a.localeAwareCompare(b) < 0;
        });
        roots.erase(std::unique(roots.begin(), roots.end()), roots.end());
    } else {
        roots << QDir::cleanPath(rootPath);
    }

    const bool recursive = chkRecursive && chkRecursive->isChecked();
    const QDirIterator::IteratorFlags flags =
        recursive ? QDirIterator::Subdirectories : QDirIterator::NoIteratorFlags;

    QSet<QString> seen;
    for (const QString &rootDir : roots) {
        if (rootDir.isEmpty()) continue;
        QDirIterator it(rootDir, QDir::Files | QDir::NoDotAndDotDot, flags);
        while (it.hasNext()) {
            const QString p = QDir::cleanPath(it.next());
            if (PathUtils::isInDotFolder(p, rootDir) || m_engineFailedPaths.contains(p)) continue;
            if (seen.contains(p)) continue;
            seen.insert(p);
            const QFileInfo finfo(p);
            if (!isAnalyzableFile(finfo)) continue;
            if (!sfPathHasAnalyzableTextOrDocSuffix(p)) continue;
            if (!sfSuffixEligibleForBackgroundAutoAnalysis(finfo)) continue;
            if (pathHasUsableAnalysisSummary(p)) continue;
            *out << p;
            if (maxFiles > 0 && out->size() >= maxFiles) return;
        }
    }
}

bool MainWindow::trySystemBypassPreset(const QFileInfo &fi, QString *summaryOut, QStringList *tagsOut) const
{
    if (!m_systemFileBypassEnabled || !summaryOut || !tagsOut) return false;
    summaryOut->clear();
    tagsOut->clear();

    const QString name = fi.fileName();
    const QString sfx = fi.suffix().toLower();
    auto &lm = LanguageManager::instance();

    QString absNorm = QDir::cleanPath(fi.absoluteFilePath());
    absNorm.replace(QLatin1Char('\\'), QLatin1Char('/'));
    const QString lp = absNorm.toLower();

    auto pathHitsDevHeuristic = [&lp]() -> bool {
        static const QStringList markers = {QStringLiteral("/node_modules/"), QStringLiteral("/.git/"),
                                              QStringLiteral("/venv/"),      QStringLiteral("/build/"),
                                              QStringLiteral("/.idea/")};
        for (const QString &m : markers) {
            if (lp.contains(m, Qt::CaseInsensitive)) return true;
        }
        if (lp.contains(QStringLiteral("/appdata"), Qt::CaseInsensitive)) return true;
        return false;
    };

    const bool inDevPath = pathHitsDevHeuristic();
    if (inDevPath) {
        *summaryOut = lm.getText(QStringLiteral("bypass_summary_dev_dependency"));
        *tagsOut << lm.getText(QStringLiteral("bypass_tag_dev_system_file"));
        return true;
    }

    if (name.contains(QStringLiteral("替身")) || sfx == QStringLiteral("lnk") || sfx == QStringLiteral("alias")) {
        *summaryOut = lm.getText(QStringLiteral("bypass_summary_shortcut"));
        *tagsOut << lm.getText(QStringLiteral("bypass_tag_shortcut"));
        return true;
    }
    if (sfx == QStringLiteral("app") || sfx == QStringLiteral("exe") || sfx == QStringLiteral("bat")) {
        *summaryOut = lm.getText(QStringLiteral("bypass_summary_app"));
        *tagsOut << lm.getText(QStringLiteral("bypass_tag_app"));
        return true;
    }
    if (sfx == QStringLiteral("zip") || sfx == QStringLiteral("rar") || sfx == QStringLiteral("7z")) {
        *summaryOut = lm.getText(QStringLiteral("bypass_summary_archive"));
        *tagsOut << lm.getText(QStringLiteral("bypass_tag_archive"));
        return true;
    }
    return false;
}

void MainWindow::applyPresetBypassAnalysis(const QString &fp, const QString &summary, const QStringList &tags)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("summary"), summary);
    QJsonArray arr;
    for (const QString &t : tags) {
        const QString u = t.trimmed();
        if (!u.isEmpty()) arr.append(u);
    }
    obj.insert(QStringLiteral("tags"), arr);
    obj.insert(QStringLiteral("tags_are_manual"), true);
    obj.insert(QStringLiteral("skip_content_hash"), true);

    if (m_isBatchMode) {
        persistAnalysisResultForFile(fp, obj);
        ++m_batchCompletedCount;
        setUiBusy(false);
        if (batchProgressBar && m_totalBatchSize > 0) {
            batchProgressBar->setValue(qMin(m_totalBatchSize, m_batchCompletedCount));
        }
        syncBatchProgressBars();
        lblStatus->setText(LanguageManager::instance().getText(QStringLiteral("分析完成")));
        updateBackgroundStatusLabel();
        scheduleNextInQueue(0);
        refreshCurrentAnalysisTargetUi();
        return;
    }

    if (!summary.isEmpty()) m_aiSummaryByPath.insert(fp, summary);
    {
        QMutexLocker locker(&tagMutex);
        for (const QString &t : tags) {
            const QString u = t.trimmed();
            if (!u.isEmpty()) tagManager.addTag(fp, u, false);
        }
        tagManager.saveTags();
    }
    if (m_aiSummaryEdit && currentFilePath() == fp)
        showAiSummaryForFile(fp, summary, true);
    logToUI(QStringLiteral("Analysis complete: %1").arg(QFileInfo(fp).fileName()));
    updateTagDisplayForFile(fp);
    updateTagList();
    reloadCurrentFileListPanel();
    reselectFileInList(fp);
    lblStatus->setText(LanguageManager::instance().getText(QStringLiteral("分析完成")));
    m_currentAnalyzingFile.clear();
    refreshCurrentAnalysisTargetUi();
    refreshFileAndFolderAnalysisIndicators();
    ensureAnalysisIndicatorTimer();
}

void MainWindow::applyColdArchiveAnalysis(const QString &fp, const QString &summary, const QStringList &tags)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("summary"), summary);
    QJsonArray arr;
    for (const QString &t : tags) {
        const QString u = t.trimmed();
        if (!u.isEmpty()) arr.append(u);
    }
    obj.insert(QStringLiteral("tags"), arr);
    obj.insert(QStringLiteral("tags_are_manual"), true);
    obj.insert(QStringLiteral("skip_content_hash"), true);

    if (m_isBatchMode) {
        persistAnalysisResultForFile(fp, obj);
        ++m_batchCompletedCount;
        setUiBusy(false);
        if (batchProgressBar && m_totalBatchSize > 0) {
            batchProgressBar->setValue(qMin(m_totalBatchSize, m_batchCompletedCount));
        }
        syncBatchProgressBars();
        lblStatus->setText(LanguageManager::instance().getText(QStringLiteral("分析完成")));
        updateBackgroundStatusLabel();
        scheduleNextInQueue(0);
        refreshCurrentAnalysisTargetUi();
        return;
    }

    if (!summary.isEmpty()) m_aiSummaryByPath.insert(fp, summary);
    {
        QMutexLocker locker(&tagMutex);
        for (const QString &t : tags) {
            const QString u = t.trimmed();
            if (!u.isEmpty()) tagManager.addTag(fp, u, false);
        }
        tagManager.saveTags();
    }
    if (m_aiSummaryEdit && currentFilePath() == fp)
        showAiSummaryForFile(fp, summary, true);
    updateTagDisplayForFile(fp);
    updateTagList();
    reloadCurrentFileListPanel();
    reselectFileInList(fp);
    lblStatus->setText(LanguageManager::instance().getText(QStringLiteral("分析完成")));
    m_currentAnalyzingFile.clear();
    refreshCurrentAnalysisTargetUi();
    refreshFileAndFolderAnalysisIndicators();
    ensureAnalysisIndicatorTimer();
}

bool MainWindow::tryColdArchiveBypass(const QFileInfo &fi, bool forceLlm, QString *summaryOut, QStringList *tagsOut) const
{
    if (!summaryOut || !tagsOut) return false;
    summaryOut->clear();
    tagsOut->clear();
    if (m_coldArchiveYears <= 0 || forceLlm) return false;

    const QDateTime cutoff = QDateTime::currentDateTime().addYears(-m_coldArchiveYears);
    if (fi.lastModified() >= cutoff) return false;

    *summaryOut = QStringLiteral("因長時間未修改，系統已將其自動封存以節省分析算力。");
    *tagsOut << QStringLiteral("[AI] 封存冷資料");
    return true;
}

void MainWindow::loadBackgroundAutoAnalyzeSetting()
{
    QSettings s;
    m_bgAutoAnalyzeEnabled = s.value(QStringLiteral("workspace/background_auto_analysis"), false).toBool();
    m_systemFileBypassEnabled = s.value(QStringLiteral("workspace/system_file_bypass_filter"), true).toBool();
    applyFilesystemWatchPolicy();
    ensureRecursiveWatchCoversWorkspace();
    updateBackgroundStatusLabel();

    loadColdArchiveYearsSetting();
}

void MainWindow::loadColdArchiveYearsSetting()
{
    QSettings s;
    m_coldArchiveYears = s.value(QStringLiteral("workspace/cold_archive_years"), 0).toInt();
}

void MainWindow::watchDirectoryRecursively(const QString &rootPathParam)
{
    if (!m_dirWatcher || rootPathParam.trimmed().isEmpty()) return;

    const QString clean = QDir::cleanPath(rootPathParam);
    QStringList toAdd;
    if (!m_recursiveWatchPaths.contains(clean)) {
        m_recursiveWatchPaths.insert(clean);
        toAdd << clean;
    }

    QDirIterator it(clean, QDir::Dirs | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString d = QDir::cleanPath(it.next());
        if (PathUtils::isInDotFolder(d, clean)) continue;
        if (!m_recursiveWatchPaths.contains(d)) {
            m_recursiveWatchPaths.insert(d);
            toAdd << d;
        }
    }

    int failed = 0;
    for (const QString &p : toAdd) {
        if (!m_dirWatcher->addPath(p)) {
            qWarning() << "QFileSystemWatcher addPath failed:" << p;
            ++failed;
        }
    }
    notifyWatchDegradedOnce(failed);
}

void MainWindow::notifyWatchDegradedOnce(int failedCount)
{
    if (m_watchDegradedNotified || failedCount <= 0)
        return;
    m_watchDegradedNotified = true;
    const QString msg = LanguageManager::instance()
                            .getText(QStringLiteral("watch_degraded_notice"))
                            .arg(failedCount);
    logToUI(msg, 1);
    if (lblStatus)
        lblStatus->setText(msg);
}

void MainWindow::applyFilesystemWatchPolicy()
{
    if (!m_dirWatcher) return;
    const QStringList oldDirs = m_dirWatcher->directories();
    if (!oldDirs.isEmpty()) m_dirWatcher->removePaths(oldDirs);
    m_recursiveWatchPaths.clear();
    m_watchDegradedNotified = false;

    if (rootPath.trimmed().isEmpty()) return;

    if (m_bgAutoAnalyzeEnabled) {
        watchDirectoryRecursively(rootPath);
    } else {
        const QString clean = QDir::cleanPath(rootPath);
        if (m_dirWatcher->addPath(clean))
            m_recursiveWatchPaths.insert(clean);
        else
            qWarning() << "QFileSystemWatcher addPath failed:" << clean;
    }
}

void MainWindow::ensureRecursiveWatchCoversWorkspace()
{
    if (!m_bgAutoAnalyzeEnabled || !m_dirWatcher || rootPath.trimmed().isEmpty()) return;

    const QString clean = QDir::cleanPath(rootPath);
    QStringList toAdd;
    if (!m_recursiveWatchPaths.contains(clean)) {
        m_recursiveWatchPaths.insert(clean);
        toAdd << clean;
    }

    QDirIterator it(clean, QDir::Dirs | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString d = QDir::cleanPath(it.next());
        if (PathUtils::isInDotFolder(d, clean)) continue;
        if (!m_recursiveWatchPaths.contains(d)) {
            m_recursiveWatchPaths.insert(d);
            toAdd << d;
        }
    }

    const QStringList watched = m_dirWatcher->directories();
    int failed = 0;
    for (const QString &p : toAdd) {
        if (watched.contains(p)) continue;
        if (!m_dirWatcher->addPath(p)) {
            qWarning() << "QFileSystemWatcher addPath failed (dynamic):" << p;
            ++failed;
        }
    }
    notifyWatchDegradedOnce(failed);
}

void MainWindow::primeAnalysisCacheFromDisk(const QString &sha256Hex)
{
    if (sha256Hex.isEmpty() || m_analysisByContentHash.contains(sha256Hex)) return;
    QJsonObject obj;
    {
        QMutexLocker locker(&tagMutex);
        if (tagManager.tryGetHashAnalysis(sha256Hex, &obj))
            m_analysisByContentHash.insert(sha256Hex, obj);
    }
}

void MainWindow::onBackgroundAutoAnalyzeDebounce()
{
    Q_UNUSED(m_bgAutoAnalyzeEnabled);
    m_bgAnalyzeQueueRetries = 0;
    return;
}

void MainWindow::beginBatchAnalysisUi()
{
    m_batchFlushWorkspaceEpoch = static_cast<quint64>(m_workspaceEpoch.load(std::memory_order_acquire));
    m_showRestartBackgroundPrompt = false;
    if (m_btnRestartBackgroundAnalyze)
        m_btnRestartBackgroundAnalyze->setVisible(false);

    if (batchProgressBar) {
        batchProgressBar->setRange(0, m_totalBatchSize);
        batchProgressBar->setValue(0);
        batchProgressBar->setFormat(QStringLiteral("%p%"));
        batchProgressBar->update();
        batchProgressBar->repaint();
        QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
    }
    if (lblBatchStatus) {
        lblBatchStatus->setText(formatBatchAnalyzingStatusLine());
        refreshRobotAnalysisStatusLabelHeight(lblBatchStatus);
    }
    if (btnAnalyzeFile) btnAnalyzeFile->setEnabled(false);
    if (btnBatchAnalyze) btnBatchAnalyze->setEnabled(false);
    if (btnStopBatchAnalyze) btnStopBatchAnalyze->setEnabled(true);
    m_batchPaused = false;
    m_batchEtaTimer.restart();
    m_batteryPauseFiredThisBatch = false;
    ensureBatteryCheckTimer();
    if (m_batteryCheckTimer)
        m_batteryCheckTimer->start();
    if (m_btnPauseBatchAnalyze) {
        m_btnPauseBatchAnalyze->setEnabled(true);
        m_btnPauseBatchAnalyze->setText(
            LanguageManager::instance().getText(QStringLiteral("batch_pause_label")));
    }
    updateBackgroundStatusLabel();
    syncBatchProgressBars();
    syncBatchAnalyzeButtonLabel();
    refreshFileAndFolderAnalysisIndicators();
    ensureAnalysisIndicatorTimer();
    updateStartAnalysisButtonUi();
    syncFolderNavigationLockState();
}

void MainWindow::applyCachedAnalysisForHashHit(const QString &fp, const QJsonObject &cached, const QString &contentHashHex)
{
    const QJsonObject copy = QJsonDocument::fromJson(QJsonDocument(cached).toJson()).object();
    const QString summary = copy.value(QStringLiteral("summary")).toString().trimmed();
    if (!sfSummaryAcceptableForStorage(summary)) {
        qWarning() << "[analyze-cache] skip apply (invalid summary) for" << fp;
        if (m_isBatchMode && !contentHashHex.isEmpty())
            recordBatchPathForContentHash(contentHashHex, fp);
        return;
    }

    if (copy.value(QStringLiteral("low_confidence")).toBool())
        m_lowConfidencePaths.insert(QDir::cleanPath(fp));

    if (m_isBatchMode) {
        persistAnalysisResultForFile(fp, copy, contentHashHex);
        return;
    }

    m_aiSummaryByPath.insert(fp, summary);

    {
        QMutexLocker locker(&tagMutex);
        const QJsonValue tagsV = copy.value(QStringLiteral("tags"));
        if (tagsV.isArray()) {
            const QJsonArray arr = tagsV.toArray();
            for (const auto &v : arr) {
                const QString t = v.toString().trimmed();
                if (t.isEmpty()) continue;
                tagManager.addTag(fp, QStringLiteral("[AI] ") + t, false);
            }
        }
        tagManager.saveTags();
    }

    if (m_aiSummaryEdit && currentFilePath() == fp)
        showAiSummaryForFile(fp, summary, true);
    updateTagDisplayForFile(fp);
    updateTagList();
    reloadCurrentFileListPanel();
    reselectFileInList(fp);
    m_currentAnalyzingFile.clear();
    refreshCurrentAnalysisTargetUi();
    refreshFileAndFolderAnalysisIndicators();
    ensureAnalysisIndicatorTimer();
}

QString MainWindow::formatBatchAnalyzingStatusLine() const
{
    if (!m_isBatchMode || m_totalBatchSize <= 0)
        return QString();

    const int idx = qBound(1, m_totalBatchSize - m_analysisQueue.size(), m_totalBatchSize);
    QString fname;
    if (!m_currentAnalyzingFile.isEmpty()) {
        fname = QFileInfo(m_currentAnalyzingFile).fileName();
    } else if (!m_analysisQueue.isEmpty()) {
        fname = QFileInfo(m_analysisQueue.head()).fileName();
    }
    if (fname.isEmpty())
        fname = QStringLiteral("—");

    QString etaPart;
    if (m_batchCompletedCount >= 2 && m_batchEtaTimer.isValid()) {
        const double elapsedSec = m_batchEtaTimer.elapsed() / 1000.0;
        const int remaining = qMax(0, m_totalBatchSize - m_batchCompletedCount);
        const int etaSec = static_cast<int>(elapsedSec / m_batchCompletedCount * remaining);
        if (etaSec >= 60)
            etaPart = LanguageManager::instance()
                          .getText(QStringLiteral("batch_eta_min_sec"))
                          .arg(etaSec / 60)
                          .arg(etaSec % 60);
        else
            etaPart = LanguageManager::instance()
                          .getText(QStringLiteral("batch_eta_sec"))
                          .arg(etaSec);
    }
    return QStringLiteral("🤖 正在分析 (%1/%2): %3%4").arg(idx).arg(m_totalBatchSize).arg(fname, etaPart);
}

void MainWindow::persistAnalysisResultForFile(const QString &filePath,
                                              const QJsonObject &obj,
                                              const QString &contentHashHex)
{
    const QString fp = QDir::cleanPath(filePath);
    if (fp.isEmpty())
        return;
    if (m_isBatchMode
        && m_batchFlushWorkspaceEpoch
               != static_cast<quint64>(m_workspaceEpoch.load(std::memory_order_acquire))) {
        return;
    }

    QString summary = obj.value(QStringLiteral("summary")).toString().trimmed();
    if (summary.isEmpty() || summary == QStringLiteral("..."))
        summary = LanguageManager::instance().getText(QStringLiteral("analysis_parsed_no_summary"));
    summary = sfCoerceStorageSummary(summary);
    if (!sfSummaryAcceptableForStorage(summary))
        return;

    QJsonObject persistObj = obj;
    persistObj.insert(QStringLiteral("summary"), summary);
    if (m_lowConfidencePaths.contains(fp))
        persistObj.insert(QStringLiteral("low_confidence"), true);
    QJsonArray tagsForPersist = persistObj.value(QStringLiteral("tags")).toArray();
    bool hasNonemptyTag = false;
    for (const QJsonValue &v : tagsForPersist) {
        if (!v.toString().trimmed().isEmpty()) {
            hasNonemptyTag = true;
            break;
        }
    }
    if (!hasNonemptyTag) {
        tagsForPersist = QJsonArray();
        tagsForPersist.append(
            LanguageManager::instance().getText(QStringLiteral("analysis_manual_classify_tag")));
        persistObj.insert(QStringLiteral("tags"), tagsForPersist);
    }

    int tagAddCount = 0;
    const QString persistedHash = contentHashHex; // empty if the file could not be read
    {
        QMutexLocker locker(&tagMutex);
        if (!persistObj.value(QStringLiteral("skip_content_hash")).toBool()) {
            if (!persistedHash.isEmpty()) {
                tagManager.recordHashAnalysis(persistedHash, persistObj, false);
                tagManager.setFileContentHash(fp, persistedHash, false);
            }
        }

        const bool manualTags = persistObj.value(QStringLiteral("tags_are_manual")).toBool(false);
        const QJsonValue tagsV = persistObj.value(QStringLiteral("tags"));
        if (tagsV.isArray()) {
            QSet<QString> seenLower;
            const QJsonArray arr = tagsV.toArray();
            for (const auto &v : arr) {
                const QString t = v.toString().trimmed();
                if (t.isEmpty())
                    continue;
                const QString k = t.toLower();
                if (seenLower.contains(k))
                    continue;
                seenLower.insert(k);
                tagManager.addTag(fp, manualTags ? t : (QStringLiteral("[AI] ") + t), false);
                ++tagAddCount;
            }
        }
        tagManager.saveTags();
    }

    m_aiSummaryByPath.insert(fp, summary);
    m_folderReportAiTagAdds += tagAddCount;

    if (!persistObj.value(QStringLiteral("skip_content_hash")).toBool() && !persistedHash.isEmpty()) {
        m_analysisByContentHash.insert(persistedHash, persistObj);
        if (m_isBatchMode) {
            recordBatchPathForContentHash(persistedHash, fp);
            noteSameNameDifferentHashConflicts(fp, persistedHash);
        }
    }

    emit fileAnalysisFinished(fp);
}

void MainWindow::refreshFileListRowForPath(const QString &filePath)
{
    if (!fileList)
        return;

    const QString fp = QDir::cleanPath(filePath);
    if (fp.isEmpty())
        return;

    for (int i = 0; i < fileList->count(); ++i) {
        auto *it = fileList->item(i);
        if (!it)
            continue;
        if (QDir::cleanPath(it->data(Qt::UserRole).toString()) != fp)
            continue;

        const int pre = pathHasUsableAnalysisSummary(fp) ? 3 : 0;
        it->setData(FileItemDelegate::kAnalysisStateRole, pre);
        const bool spinHot = (watcher && watcher->isRunning()) || m_analysisUiWorkActive;
        const QString cur = QDir::cleanPath(m_currentAnalyzingFile);
        int st = 0;
        if (!cur.isEmpty() && fp == cur && spinHot)
            st = 2;
        else if (pre == 3)
            st = 3;
        it->setData(FileItemDelegate::kSpinRole, st > 0 ? QVariant(st) : QVariant());
        fileList->viewport()->update(fileList->visualItemRect(it));
        break;
    }
}

void MainWindow::onFileAnalysisFinished(const QString &filePath)
{
    const QString fp = QDir::cleanPath(filePath);
    if (fp.isEmpty())
        return;

    refreshFileListRowForPath(fp);
    updateTagList();
    if (currentFilePath() == fp) {
        updateTagDisplayForFile(fp);
        const QString summary = m_aiSummaryByPath.value(fp);
        if (m_aiSummaryEdit && !summary.isEmpty())
            showAiSummaryForFile(fp, summary, false);
    }
    refreshFileAndFolderAnalysisIndicators();
    ensureAnalysisIndicatorTimer();
}

void MainWindow::tryFinalizeBatchAnalysis()
{
    if (!m_isBatchMode)
        return;
    if (!m_analysisQueue.isEmpty())
        return;
    if (m_activeAnalysisWorkers > 0)
        return;
    if (watcher && watcher->isRunning())
        return;
    if (m_analysisUiWorkActive)
        return;

    const bool silentSingle = m_isSingleFileBatchMode;
    m_isBatchMode = false;
    m_isSingleFileBatchMode = false;
    m_currentAnalyzingFile.clear();
    m_backgroundAnalyzeFolderLabel.clear();
    m_priorityFolderBannerPath.clear();
    if (m_scheduleRetryTimer)
        m_scheduleRetryTimer->stop();
    m_showRestartBackgroundPrompt = false;
    if (m_btnRestartBackgroundAnalyze)
        m_btnRestartBackgroundAnalyze->setVisible(false);
    updateBackgroundStatusLabel();
    flushPendingBatchResults();
    syncBatchProgressBars();

    if (btnBatchAnalyze)
        btnBatchAnalyze->setEnabled(true);
    if (btnStopBatchAnalyze)
        btnStopBatchAnalyze->setEnabled(false);
        m_batchPaused = false;
        if (m_btnPauseBatchAnalyze) {
            m_btnPauseBatchAnalyze->setEnabled(false);
            m_btnPauseBatchAnalyze->setText(
                LanguageManager::instance().getText(QStringLiteral("batch_pause_label")));
        }
    if (btnAnalyzeFile)
        btnAnalyzeFile->setEnabled(!currentFilePath().isEmpty());
    syncBatchAnalyzeButtonLabel();
    refreshCurrentAnalysisTargetUi();

    updateTagList();
    reloadCurrentFileListPanel();
    if (!silentSingle)
        showFolderAnalysisReport();
    refreshFileAndFolderAnalysisIndicators();
    ensureAnalysisIndicatorTimer();
    updateStartAnalysisButtonUi();
    unlockUI();
    syncFolderNavigationLockState();
}

void MainWindow::showFolderAnalysisReport()
{
    auto &lm = LanguageManager::instance();
    const int n = m_batchCompletedCount;
    const int x = m_folderReportAiTagAdds;

    auto filterMultiPath = [](const QMap<QString, QSet<QString>> &in) {
        QMap<QString, QSet<QString>> out;
        for (auto it = in.constBegin(); it != in.constEnd(); ++it) {
            if (it.value().size() >= 2) out.insert(it.key(), it.value());
        }
        return out;
    };

    const QMap<QString, QSet<QString>> hashGroups =
        sfFilterRedundancyMapToWorkspace(filterMultiPath(m_batchHashToPaths), QDir::cleanPath(rootPath));
    QMap<QString, QSet<QString>> mergedNameGroups = collectSameBaseNameDifferentHashGroups();
    for (auto it = m_batchNameConflictPaths.constBegin(); it != m_batchNameConflictPaths.constEnd(); ++it)
        mergedNameGroups[it.key()].unite(it.value());
    const QMap<QString, QSet<QString>> nameGroups =
        sfFilterRedundancyMapToWorkspace(filterMultiPath(mergedNameGroups), QDir::cleanPath(rootPath));

    int hashDupCount = 0;
    for (auto it = hashGroups.constBegin(); it != hashGroups.constEnd(); ++it) {
        hashDupCount += static_cast<int>(it.value().size()) - 1;
    }
    int nameDupCount = 0;
    for (auto it = nameGroups.constBegin(); it != nameGroups.constEnd(); ++it) {
        nameDupCount += static_cast<int>(it.value().size()) - 1;
    }

    const bool showTree = !hashGroups.isEmpty() || !nameGroups.isEmpty();
    const int yTotal = hashDupCount + nameDupCount;

    const bool silentBackground = m_batchTriggeredByBackgroundAuto;

    if (n <= 0 && x <= 0 && yTotal <= 0 && !showTree) {
        m_batchHashToPaths.clear();
        m_batchNameConflictPaths.clear();
        m_batchCompletedCount = 0;
        m_folderReportAiTagAdds = 0;
        m_batchTriggeredByBackgroundAuto = false;
        return;
    }

    if (silentBackground) {
        QStringList block;
        const QString ts = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
        block << lm.getText(QStringLiteral("bg_log_completion")).arg(ts).arg(x).arg(yTotal);
        if (yTotal > 0) {
            QSet<QString> pathsOut;
            for (auto it = hashGroups.constBegin(); it != hashGroups.constEnd(); ++it) {
                for (const QString &p : it.value()) pathsOut.insert(p);
            }
            for (auto it = nameGroups.constBegin(); it != nameGroups.constEnd(); ++it) {
                for (const QString &p : it.value()) pathsOut.insert(p);
            }
            QStringList sorted;
            sorted.reserve(static_cast<int>(pathsOut.size()));
            for (const QString &p : pathsOut) sorted.append(p);
            std::sort(sorted.begin(), sorted.end(), [](const QString &a, const QString &b) {
                return a.localeAwareCompare(b) < 0;
            });
            for (const QString &p : sorted) block << p;
        }
        appendTaskCenterLog(block.join(QStringLiteral("\n")));
        mergeTaskCenterRedundancyBatch(n, x, showTree ? hashGroups : QMap<QString, QSet<QString>>(),
                                       showTree ? nameGroups : QMap<QString, QSet<QString>>());

        m_batchHashToPaths.clear();
        m_batchNameConflictPaths.clear();
        m_batchCompletedCount = 0;
        m_folderReportAiTagAdds = 0;
        m_batchTriggeredByBackgroundAuto = false;
        return;
    }

    if (showTree) {
        mergeTaskCenterRedundancyBatch(n, x, hashGroups, nameGroups);
        RedundancyReportDialog dlg(this, n, x, hashDupCount, nameDupCount, hashGroups, nameGroups);
        connect(&dlg, &RedundancyReportDialog::redundantFilesRemoved, this, [this](const QStringList &paths) {
            {
                QMutexLocker locker(&tagMutex);
                for (const QString &p : paths) tagManager.removeFileMetadata(p, false);
                tagManager.saveTags();
            }
            for (const QString &p : paths) m_aiSummaryByPath.remove(p);
            scanFiles();
            updateTagList();
            if (m_bgAutoAnalyzeEnabled) ensureRecursiveWatchCoversWorkspace();
            pruneTaskCenterPersistentRedundancy(paths);
        });
        dlg.exec();
    } else {
        mergeTaskCenterRedundancyBatch(n, x, QMap<QString, QSet<QString>>(), QMap<QString, QSet<QString>>());
        const QString body = lm.getText(QStringLiteral("folder_report_body")).arg(n).arg(x).arg(yTotal);
        QMessageBox::information(this, lm.getText(QStringLiteral("folder_report_title")), body);
    }

    m_batchHashToPaths.clear();
    m_batchNameConflictPaths.clear();
    m_batchCompletedCount = 0;
    m_folderReportAiTagAdds = 0;
    m_batchTriggeredByBackgroundAuto = false;
}

void MainWindow::flushPendingBatchResults() {
    if (m_pendingResults.isEmpty()) return;
    if (m_batchFlushWorkspaceEpoch != static_cast<quint64>(m_workspaceEpoch.load(std::memory_order_acquire))) {
        m_pendingResults.clear();
        return;
    }

    int tagAddBatch = 0;
    for (auto it = m_pendingResults.constBegin(); it != m_pendingResults.constEnd(); ++it) {
        const QJsonValue tagsV = it.value().value(QStringLiteral("tags"));
        if (!tagsV.isArray()) continue;
        const QJsonArray arr = tagsV.toArray();
        for (const auto &v : arr) {
            if (!v.toString().trimmed().isEmpty()) ++tagAddBatch;
        }
    }
    m_folderReportAiTagAdds += tagAddBatch;

    QMutexLocker locker(&tagMutex);
    for (auto it = m_pendingResults.constBegin(); it != m_pendingResults.constEnd(); ++it) {
        const QString fp = it.key();
        const QJsonObject obj = it.value();
        if (obj.value(QStringLiteral("skip_content_hash")).toBool())
            continue;
        const QString sum = obj.value(QStringLiteral("summary")).toString().trimmed();
        if (!sfSummaryAcceptableForStorage(sum))
            continue;
        const QString hx = SafeFileOps::fileSha256(fp);
        if (!hx.isEmpty()) {
            tagManager.recordHashAnalysis(hx, obj, false);
            tagManager.setFileContentHash(fp, hx, false);
        }
    }

    for (auto it = m_pendingResults.constBegin(); it != m_pendingResults.constEnd(); ++it) {
        const QString fp = it.key();
        const QJsonObject obj = it.value();

        const QString summary = obj.value(QStringLiteral("summary")).toString().trimmed();
        if (!sfSummaryAcceptableForStorage(summary))
            continue;
        m_aiSummaryByPath.insert(fp, summary);

        const bool manualTags = obj.value(QStringLiteral("tags_are_manual")).toBool(false);
        const QJsonValue tagsV = obj.value(QStringLiteral("tags"));
        if (tagsV.isArray()) {
            const QJsonArray arr = tagsV.toArray();
            QStringList rawList;
            for (const auto &v : arr) {
                const QString t = v.toString().trimmed();
                if (t.isEmpty()) continue;
                rawList.append(t);
            }
            QStringList uniqueList;
            QSet<QString> seenLower;
            for (const QString &t : rawList) {
                const QString k = t.toLower();
                if (seenLower.contains(k)) continue;
                seenLower.insert(k);
                uniqueList.append(t);
            }
            for (const QString &t : uniqueList) {
                tagManager.addTag(fp, manualTags ? t : (QStringLiteral("[AI] ") + t), false);
            }
        }
    }
    tagManager.saveTags();
    m_pendingResults.clear();
}

void MainWindow::onAnalysisFinished() {
    if (!watcher)
        return;
    const auto finishWorker = [this]() {
        if (m_activeAnalysisWorkers > 0)
            --m_activeAnalysisWorkers;
    };
    if (watcher->isCanceled()) {
        setUiBusy(false);
        m_analysisUiWorkActive = false;
        m_currentAnalyzingFile.clear();
        cancelFlag.store(false);
        finishWorker();
        clearAnalysisWorkFlagsAndSyncUi();
        tryFinalizeBatchAnalysis();
        return;
    }

    SfAnalysisOutcome outcome;
    bool usedAiParseFallback = false;
    try {
        outcome = watcher->result();
    } catch (...) {
        qWarning() << "[analyze] watcher result exception; applying AI parse fallback";
        outcome.raw.clear();
        usedAiParseFallback = true;
    }

    if (outcome.workspaceEpochAtSubmit != static_cast<quint64>(m_workspaceEpoch.load(std::memory_order_acquire))) {
        setUiBusy(false);
        m_analysisUiWorkActive = false;
        m_currentAnalyzingFile.clear();
        stopAnalysisSpinner();
        finishWorker();
        clearAnalysisWorkFlagsAndSyncUi();
        return;
    }

    setUiBusy(false);

    QString fp = outcome.filePath;
    if (fp.isEmpty())
        fp = m_currentAnalyzingFile.isEmpty() ? currentFilePath() : m_currentAnalyzingFile;
    if (outcome.lowConfidence)
        m_lowConfidencePaths.insert(fp);
    QStringList rejectedTagsForFile;
    {
        QMutexLocker locker(&tagMutex);
        rejectedTagsForFile = tagManager.getRejectedTagsForFile(fp);
    }
    const std::string &raw = outcome.raw;
    const QString qRaw = QString::fromStdString(raw);

    // Every way out of this handler must move on, or the batch (or the file the user
    // clicked meanwhile) would wait forever. processNextInQueue() also ends cancelled batches.
    const auto continueQueue = [this, fp]() {
        if (m_isBatchMode) {
            scheduleNextInQueue(100);
        } else if (!m_pendingPrioritySingleFile.isEmpty()) {
            const QString nextP = QDir::cleanPath(m_pendingPrioritySingleFile);
            m_pendingPrioritySingleFile.clear();
            if (nextP != fp)
                QTimer::singleShot(0, this, [this, nextP]() { analyzeFileForPath(nextP, true); });
        }
    };

    if (outcome.hashOnly && !outcome.cancelled && !cancelFlag.load(std::memory_order_acquire)
        && QFileInfo(fp).isFile()) {
        finishWorker();
        clearAnalysisWorkFlagsAndSyncUi();
        analyzeHashedFile(fp, outcome.contentHash, outcome.forceReanalyze);
        if (!m_isBatchMode && m_activeAnalysisWorkers == 0)
            continueQueue(); // answered from the cache; another file may have been clicked meanwhile
        return;
    }

    if (raw.rfind("Error:", 0) == 0) {
        const bool cancelled = raw.rfind("Error: Cancelled", 0) == 0
                               || cancelFlag.load(std::memory_order_acquire);
        if (cancelled) {
            lblStatus->setText(LanguageManager::instance().getText(QStringLiteral("已取消")));
            m_currentAnalyzingFile.clear();
            refreshCurrentAnalysisTargetUi();
            finishWorker();
            clearAnalysisWorkFlagsAndSyncUi();
            continueQueue();
            return;
        }
        // Not a result: leave the file unanalysed instead of caching a placeholder for it.
        qWarning() << "[analyze] model error for" << fp << qRaw;
        m_engineFailedPaths.insert(QDir::cleanPath(fp));
        lblStatus->setText(LanguageManager::instance().getText(QStringLiteral("analysis_engine_error")));
        if (m_isBatchMode)
            ++m_batchCompletedCount;
        updateBackgroundStatusLabel();
        m_currentAnalyzingFile.clear();
        refreshCurrentAnalysisTargetUi();
        finishWorker();
        clearAnalysisWorkFlagsAndSyncUi();
        continueQueue();
        return;
    }

    if (outcome.cancelled || cancelFlag.load(std::memory_order_acquire)) {
        lblStatus->setText(LanguageManager::instance().getText(QStringLiteral("已取消")));
        m_currentAnalyzingFile.clear();
        refreshCurrentAnalysisTargetUi();
        finishWorker();
        clearAnalysisWorkFlagsAndSyncUi();
        continueQueue();
        return;
    }

    if (!fp.isEmpty() && !QFileInfo(fp).isFile()) { // moved or deleted while it was analysed
        lblStatus->setText(LanguageManager::instance().getText(QStringLiteral("此項目不可分析")));
        if (m_isBatchMode)
            ++m_batchCompletedCount;
        updateBackgroundStatusLabel();
        m_currentAnalyzingFile.clear();
        refreshCurrentAnalysisTargetUi();
        finishWorker();
        clearAnalysisWorkFlagsAndSyncUi();
        continueQueue();
        return;
    }

    auto stripMarkdownFences = [](QString t) -> QString {
        t = t.trimmed();
        t.remove(QRegularExpression(QStringLiteral("^```\\s*json\\s*"), QRegularExpression::CaseInsensitiveOption));
        t.remove(QRegularExpression(QStringLiteral("^```\\s*"), QRegularExpression::CaseInsensitiveOption));
        t.remove(QRegularExpression(QStringLiteral("```\\s*$")));
        return t.trimmed();
    };

    auto repairCommonJsonGlitches = [](QString jsonText) -> QString {
        // Repair common model glitch: stray empty string field like:  {"summary":"...","","tags":[...]}
        jsonText.replace(QRegularExpression(QStringLiteral(",\\s*\"\"\\s*")), QString());
        jsonText.replace(QRegularExpression(QStringLiteral("\"\"\\s*,")), QString());
        jsonText.replace(QRegularExpression(QStringLiteral(",\\s*,+")), QStringLiteral(","));
        jsonText.replace(QRegularExpression(QStringLiteral("\\{\\s*,")), QStringLiteral("{"));
        jsonText.replace(QRegularExpression(QStringLiteral(",\\s*\\}")), QStringLiteral("}"));
        return jsonText.trimmed();
    };

    auto extractJsonObjectCandidates = [&](const QString &s) -> QStringList {
        // Model sometimes outputs multiple JSON objects back-to-back.
        // Extract all minimal "{...}" blocks and let the parser decide.
        const QString t = stripMarkdownFences(s);
        QStringList out;
        const int startIndex = t.indexOf(QLatin1Char('{'));
        const int endIndex = t.lastIndexOf(QLatin1Char('}'));
        if (startIndex != -1 && endIndex != -1 && endIndex >= startIndex) {
            const QString outer = t.mid(startIndex, endIndex - startIndex + 1);
            if (!outer.isEmpty())
                out << outer;
        }
        QRegularExpression re(QStringLiteral("\\{.*?\\}"));
        re.setPatternOptions(QRegularExpression::DotMatchesEverythingOption);
        auto it = re.globalMatch(t);
        while (it.hasNext()) {
            const auto m = it.next();
            if (!m.hasMatch()) continue;
            const QString cand = m.captured(0).trimmed();
            if (!cand.isEmpty()) out << cand;
        }
        return out;
    };

    QString summary;
    std::vector<QString> tags;

    if (!usedAiParseFallback) {
        try {
        const QStringList candidates = extractJsonObjectCandidates(qRaw);
        QStringList tagsList;

        for (const QString &cand0 : candidates) {
            const QString cand = repairCommonJsonGlitches(cand0);
            if (cand.isEmpty()) continue;

            QJsonParseError err{};
            const QJsonDocument doc = QJsonDocument::fromJson(cand.toUtf8(), &err);
            if (err.error != QJsonParseError::NoError || !doc.isObject()) continue;

            const QJsonObject obj = doc.object();

            const QString s = sfCoerceStorageSummary(obj.value(QStringLiteral("summary")).toString().trimmed());
            if (summary.isEmpty() && sfSummaryAcceptableForStorage(s)) summary = s;

            const QJsonValue tagsV = obj.value(QStringLiteral("tags"));
            if (tagsV.isArray()) {
                const QJsonArray arr = tagsV.toArray();
                for (const auto &v : arr) {
                    if (tagsList.size() >= 32) break;
                    const QString t = v.toString().trimmed();
                    if (t.isEmpty()) continue;
                    tagsList << t;
                }
            }

            if (sfSummaryAcceptableForStorage(summary) && tagsList.size() >= 3) break;
        }

        if (!tagsList.isEmpty())
            tags = sfFilterAiAnalysisTags(tagsList, rejectedTagsForFile);
        } catch (...) {
            qWarning() << "[analyze] JSON parse exception; applying AI parse fallback for" << fp;
            usedAiParseFallback = true;
        }
    }

    if (!usedAiParseFallback) {
        summary = sfCoerceStorageSummary(summary);
        if (!sfSummaryAcceptableForStorage(summary)) {
            const QString rx = sfExtractSummaryRegexFallback(qRaw);
            if (!rx.isEmpty()) summary = sfCoerceStorageSummary(rx);
        }

        if (tags.empty() && sfSummaryAcceptableForStorage(summary)) {
            QStringList rawTagList;
            for (const QString &t : sanitizeAiTags(qRaw))
                rawTagList << t;
            tags = sfFilterAiAnalysisTags(rawTagList, rejectedTagsForFile);
        }

        if (!tags.empty()) {
            QStringList tagList;
            for (const QString &t : tags)
                tagList << t;
            tags = sfFilterAiAnalysisTags(tagList, rejectedTagsForFile);
        }

        if (!sfSummaryAcceptableForStorage(summary) || tags.empty()) {
            usedAiParseFallback = true;
        }
    }

    if (usedAiParseFallback) {
        sfApplyAiParseFallback(summary, tags);
    }

    summary = sfCoerceStorageSummary(summary);
    if (tags.empty())
        tags.push_back(LanguageManager::instance().getText(QStringLiteral("analysis_manual_classify_tag")));

    if (fp.isEmpty()) {
        lblStatus->setText(LanguageManager::instance().getText(QStringLiteral("分析完成（無選取檔案）")));
        if (m_isBatchMode) {
            ++m_batchCompletedCount;
            scheduleNextInQueue(100);
        }
        updateBackgroundStatusLabel();
        m_currentAnalyzingFile.clear();
        refreshCurrentAnalysisTargetUi();
        finishWorker();
        clearAnalysisWorkFlagsAndSyncUi();
        return;
    }

    if (!sfSummaryAcceptableForStorage(summary) || tags.empty()) {
        sfApplyAiParseFallback(summary, tags);
    }

    QString persistedHash;
    QJsonObject persistedCache;
    {
        const QString &hx = outcome.contentHash;
        if (!hx.isEmpty() && sfSummaryAcceptableForStorage(summary)) {
            QJsonObject cache;
            cache.insert(QStringLiteral("summary"), summary);
            QJsonArray a;
            for (const auto &t : tags) a.append(t);
            cache.insert(QStringLiteral("tags"), a);
            m_analysisByContentHash.insert(hx, cache);
            persistedHash = hx;
            persistedCache = cache;
        }
    }

    if (m_isBatchMode) {
        ++m_batchCompletedCount;
    }
    updateBackgroundStatusLabel();

    // Smooth progress update (on completion)
    if (m_isBatchMode && batchProgressBar) {
        const int completed = m_batchCompletedCount;
        if (!m_batchProgressAnim) {
            m_batchProgressAnim = new QPropertyAnimation(batchProgressBar, "value", this);
            m_batchProgressAnim->setDuration(500);
            connect(m_batchProgressAnim, &QAbstractAnimation::finished, this, &MainWindow::syncBatchProgressBars);
            connect(m_batchProgressAnim, &QVariantAnimation::valueChanged, this, [this](const QVariant &v) {
                if (m_taskCenterBatchProgress && m_isBatchMode && m_batchTriggeredByBackgroundAuto)
                    m_taskCenterBatchProgress->setValue(v.toInt());
            });
        }
        m_batchProgressAnim->stop();
        m_batchProgressAnim->setStartValue(batchProgressBar->value());
        m_batchProgressAnim->setEndValue(completed);
        m_batchProgressAnim->start();
    }

    if (m_isBatchMode) {
        QJsonObject obj;
        obj.insert(QStringLiteral("summary"), summary);
        QJsonArray arr;
        for (const auto &t : tags) arr.append(t);
        obj.insert(QStringLiteral("tags"), arr);
        persistAnalysisResultForFile(fp, obj, persistedHash);
    } else {
        {
            QMutexLocker locker(&tagMutex);
            for (const auto &t : tags) tagManager.addTag(fp, QStringLiteral("[AI] ") + t, false);
            if (!persistedHash.isEmpty()) {
                tagManager.recordHashAnalysis(persistedHash, persistedCache, false);
                tagManager.setFileContentHash(fp, persistedHash, false);
            }
            tagManager.saveTags();
        }

        m_aiSummaryByPath.insert(fp, summary);
        if (m_aiSummaryEdit && currentFilePath() == fp)
            showAiSummaryForFile(fp, summary, true);
        logToUI(QStringLiteral("Analysis complete: %1").arg(QFileInfo(fp).fileName()));

        updateTagDisplayForFile(fp);
        updateTagList();
        reloadCurrentFileListPanel();
        reselectFileInList(fp);
    }

    lblStatus->setText(LanguageManager::instance().getText(QStringLiteral("分析完成")));

    continueQueue();
    scheduleDrawerClassification();

    m_currentAnalyzingFile.clear();
    refreshCurrentAnalysisTargetUi();
    finishWorker();
    clearAnalysisWorkFlagsAndSyncUi();
    updateStartAnalysisButtonUi();
}

void MainWindow::generateTagFoldersWithAI()
{
    startTagClusterJob(/*silent=*/false);
}

void MainWindow::startTagClusterJob(bool silent)
{
    if (m_isConsolidatingTags) {
        if (!silent) { // adopt the automatic run that is already in progress
            m_tagClusterSilent = false;
            updateAllTexts();
        }
        return;
    }
    if (!m_consolidateWatcher || rootPath.trimmed().isEmpty())
        return;

    TagClusterJob job;
    job.tagManager = &tagManager;
    job.embeddingModel = m_embeddingModelUnusable ? QString() : resolveEmbeddingModelPath();
    if (!job.embeddingModel.isEmpty() && !m_embeddingEngine)
        m_embeddingEngine = new EmbeddingEngine();
    job.engine = m_embeddingEngine;
    for (const QString &tag : std::as_const(m_userAssignedTags))
        job.userAssigned.insert(tag, m_aiTagToDrawerKey.value(tag));
    job.liveEpoch = &m_workspaceEpoch;
    job.epoch = static_cast<quint64>(m_workspaceEpoch.load(std::memory_order_acquire));

    m_isConsolidatingTags = true;
    m_tagClusterSilent = silent;
    if (!silent)
        updateAllTexts();
    m_consolidateWatcher->setFuture(QtConcurrent::run([job]() { return job.run(); }));
}

void MainWindow::restartEmbeddingIdleTimer()
{
    if (!m_embeddingIdleTimer) {
        m_embeddingIdleTimer = new QTimer(this);
        m_embeddingIdleTimer->setSingleShot(true);
        m_embeddingIdleTimer->setInterval(3 * 60 * 1000);
        connect(m_embeddingIdleTimer, &QTimer::timeout, this, [this]() {
            if (m_isConsolidatingTags || (m_semanticSearchWatcher && m_semanticSearchWatcher->isRunning()))
                m_embeddingIdleTimer->start();
            else if (m_embeddingEngine)
                m_embeddingEngine->unload(); // the next search or classification reloads it
        });
    }
    m_embeddingIdleTimer->start();
}

void MainWindow::scheduleDrawerClassification()
{
    if (!m_drawerClassifyTimer) {
        m_drawerClassifyTimer = new QTimer(this);
        m_drawerClassifyTimer->setSingleShot(true);
        connect(m_drawerClassifyTimer, &QTimer::timeout, this, [this]() {
            if (m_isBatchMode || m_isConsolidatingTags || (watcher && watcher->isRunning()))
                m_drawerClassifyTimer->start(5000); // once, after the whole batch
            else
                startTagClusterJob(/*silent=*/true);
        });
    }
    m_drawerClassifyTimer->start(1500);
}

void MainWindow::classifyBeforeArchiving(const QStringList &files)
{
    if (!m_consolidateWatcher || m_embeddingModelUnusable || resolveEmbeddingModelPath().isEmpty())
        return;
    const bool missing = std::any_of(files.begin(), files.end(), [this](const QString &file) {
        const QString key = sfTagSetKey(sfClassifiableTags(&tagManager, QDir::cleanPath(file)));
        // No suggestions: new, or classified by 1.2.0, whose choice depended too much on one tag.
        return !key.isEmpty() && !m_tagSetToSuggestions.contains(key);
    });
    if (!missing)
        return;

    QProgressDialog progress(LanguageManager::instance().getText(QStringLiteral("classifying_files")), QString(), 0, 0,
                             this);
    progress.setWindowModality(Qt::WindowModal);
    progress.show();
    QEventLoop loop;
    connect(m_consolidateWatcher, &QFutureWatcher<TagClusterWorkerResult>::finished, &loop, &QEventLoop::quit);
    if (!m_isConsolidatingTags)
        startTagClusterJob(/*silent=*/true);
    if (m_isConsolidatingTags)
        loop.exec();
}

QString MainWindow::archiveFolderForFile(const QString &path) const
{
    std::vector<QString> tags;
    QString key;
    {
        QMutexLocker locker(&tagMutex);
        tags = tagManager.getTags(path);
        key = sfTagSetKey(sfClassifiableTags(&tagManager, path));
    }
    // What the user decided comes first: a drawer assigned to this file, then a tag they
    // dragged into a drawer. After that the meaning of all tags, then the keyword table.
    for (const QString &tag : tags) {
        if (sfIsSyntheticAiDrawerFolderTag(tag))
            return sfPhysicalArchiveFolderNameForPrimaryTag(tag, m_aiTagToDrawerKey);
    }
    for (const QString &tag : tags) {
        if (m_userAssignedTags.contains(tag))
            return sfPhysicalArchiveFolderNameForPrimaryTag(tag, m_aiTagToDrawerKey);
    }
    const QString drawer = m_tagSetToDrawer.value(key);
    if (!drawer.isEmpty() && drawer != QStringLiteral("📦 雜項"))
        return sanitizeTagFolderName(drawer);
    return sfPhysicalArchiveFolderNameFromAllFileTags(tags, m_aiTagToDrawerKey);
}

QStringList MainWindow::suggestedDrawersForFile(const QString &path) const
{
    QMutexLocker locker(&tagMutex);
    return m_tagSetToSuggestions.value(sfTagSetKey(sfClassifiableTags(&tagManager, path)));
}

static QString extractFirstBalancedJsonObject(const QString &rawIn)
{
    QString raw = rawIn;
    if (raw.size() > 400000)
        raw.truncate(400000);
    const int start = raw.indexOf(QLatin1Char('{'));
    if (start < 0)
        return QStringLiteral("{}");
    int depth = 0;
    bool inStr = false;
    for (int i = start; i < raw.size(); ++i) {
        const QChar c = raw.at(i);
        if (inStr) {
            if (c == QLatin1Char('\\') && i + 1 < raw.size()) {
                ++i;
                continue;
            }
            if (c == QLatin1Char('"'))
                inStr = false;
            continue;
        }
        if (c == QLatin1Char('"')) {
            inStr = true;
            continue;
        }
        if (c == QLatin1Char('{'))
            ++depth;
        else if (c == QLatin1Char('}')) {
            --depth;
            if (depth == 0)
                return raw.mid(start, i - start + 1);
        }
    }
    return QStringLiteral("{}");
}

static QString extractFirstBalancedJsonArray(const QString &rawIn)
{
    QString raw = rawIn;
    if (raw.size() > 400000)
        raw.truncate(400000);
    const int start = raw.indexOf(QLatin1Char('['));
    if (start < 0)
        return QStringLiteral("[]");
    int depth = 0;
    bool inStr = false;
    for (int i = start; i < raw.size(); ++i) {
        const QChar c = raw.at(i);
        if (inStr) {
            if (c == QLatin1Char('\\') && i + 1 < raw.size()) {
                ++i;
                continue;
            }
            if (c == QLatin1Char('"'))
                inStr = false;
            continue;
        }
        if (c == QLatin1Char('"')) {
            inStr = true;
            continue;
        }
        if (c == QLatin1Char('['))
            ++depth;
        else if (c == QLatin1Char(']')) {
            --depth;
            if (depth == 0)
                return raw.mid(start, i - start + 1);
        }
    }
    return QStringLiteral("[]");
}

static void collectIntegersFromJsonArray(const QJsonArray &arr, QVector<int> *out)
{
    if (!out) return;
    for (const QJsonValue &v : arr) {
        if (v.isDouble()) {
            const int n = static_cast<int>(v.toDouble());
            if (n > 0) out->append(n);
        } else if (v.isString()) {
            bool ok = false;
            const int n = v.toString().trimmed().toInt(&ok);
            if (ok && n > 0) out->append(n);
        }
    }
}

static QVector<int> parseSemanticRetrieverIdList(const QString &raw)
{
    try {
        QVector<int> ids;

        const QString arrText = extractFirstBalancedJsonArray(raw);
        QJsonParseError e1{};
        const QJsonDocument d1 = QJsonDocument::fromJson(arrText.toUtf8(), &e1);
        if (e1.error == QJsonParseError::NoError && d1.isArray()) {
            collectIntegersFromJsonArray(d1.array(), &ids);
            if (!ids.isEmpty()) return ids;
        }

        const QString objText = extractFirstBalancedJsonObject(raw);
        QJsonParseError e2{};
        const QJsonDocument d2 = QJsonDocument::fromJson(objText.toUtf8(), &e2);
        if (e2.error == QJsonParseError::NoError && d2.isObject()) {
            const QJsonObject o = d2.object();
            const QStringList keyNames = {QStringLiteral("ids"), QStringLiteral("fileIds"), QStringLiteral("file_ids")};
            for (const QString &k : keyNames) {
                if (o.contains(k) && o.value(k).isArray()) {
                    collectIntegersFromJsonArray(o.value(k).toArray(), &ids);
                    if (!ids.isEmpty()) return ids;
                }
            }
        }

        return ids;
    } catch (...) {
        return {};
    }
}

static QString sfBuildSemanticRetrieverPromptWorker(const QString &userQuery, const QString &idContextLines)
{
    return QStringLiteral(
               "System:\n"
               "You are a precise file retrieval assistant. Your reply MUST be ONLY a JSON array of integers — no object wrapper, "
               "no markdown fences, no explanations, no file paths or names.\n"
               "Correct format example: [1, 5, 12]\n"
               "Pick 5 to 10 file IDs from the list below that best match the user query (fewer if fewer are relevant; at least 1 if any match). "
               "Each integer MUST be copied exactly from an [ID: N] line in the file list. Never invent IDs.\n\n"
               "User query:\n%1\n\n"
               "Files (numeric IDs only; use these IDs in your answer):\n%2\n")
        .arg(userQuery, idContextLines);
}

enum class SfSemanticQueryIntentKind {
    None,
    MediaDirect,
    DatabaseBoost,
    CodeBoost,
    OfficeBoost,
};

struct SfSemanticQueryIntent {
    SfSemanticQueryIntentKind kind = SfSemanticQueryIntentKind::None;
    QSet<QString> targetSuffixes;
    QStringList triggerKeywords;
    bool bypassLlm = false;
};

static bool sfSuffixInSet(const QFileInfo &fi, const QSet<QString> &suffixes)
{
    if (suffixes.isEmpty()) return false;
    const QString sfx = fi.suffix().toLower();
    return !sfx.isEmpty() && suffixes.contains(sfx);
}

static SfSemanticQueryIntent sfInferSemanticQueryIntent(const QString &userQuery)
{
    SfSemanticQueryIntent out;
    const QString q = userQuery.trimmed();
    if (q.isEmpty()) return out;

    auto containsKw = [&q](const QString &kw) {
        return !kw.isEmpty() && q.contains(kw, Qt::CaseInsensitive);
    };
    auto containsAsciiKw = [&q](const QString &kw) {
        return !kw.isEmpty() && q.toLower().contains(kw.toLower());
    };

    static const QStringList kMediaKw = {QStringLiteral("圖"), QStringLiteral("照片"), QStringLiteral("圖片"),
                                         QStringLiteral("影像"), QStringLiteral("影片"), QStringLiteral("截圖")};
    for (const QString &kw : kMediaKw) {
        if (containsKw(kw)) {
            out.kind = SfSemanticQueryIntentKind::MediaDirect;
            out.bypassLlm = true;
            out.triggerKeywords = kMediaKw;
            out.targetSuffixes = {QStringLiteral("png"), QStringLiteral("jpg"), QStringLiteral("jpeg"),
                                  QStringLiteral("gif"), QStringLiteral("mp4"), QStringLiteral("mov")};
            return out;
        }
    }

    static const QStringList kDbKw = {QStringLiteral("資料庫"), QStringLiteral("database"), QStringLiteral("sql")};
    for (const QString &kw : kDbKw) {
        if (containsKw(kw) || containsAsciiKw(kw)) {
            out.kind = SfSemanticQueryIntentKind::DatabaseBoost;
            out.triggerKeywords = kDbKw;
            out.targetSuffixes = {QStringLiteral("sql"), QStringLiteral("db"), QStringLiteral("sqlite")};
            return out;
        }
    }

    static const QStringList kCodeKw = {QStringLiteral("程式"), QStringLiteral("代碼"), QStringLiteral("code"),
                                        QStringLiteral("腳本")};
    for (const QString &kw : kCodeKw) {
        if (containsKw(kw) || containsAsciiKw(kw)) {
            out.kind = SfSemanticQueryIntentKind::CodeBoost;
            out.triggerKeywords = kCodeKw;
            out.targetSuffixes = {QStringLiteral("py"),  QStringLiteral("cpp"), QStringLiteral("js"),
                                  QStringLiteral("html"), QStringLiteral("css"), QStringLiteral("json")};
            return out;
        }
    }

    static const QStringList kOfficeKw = {QStringLiteral("簡報"), QStringLiteral("ppt"), QStringLiteral("報表"),
                                          QStringLiteral("試算表")};
    for (const QString &kw : kOfficeKw) {
        if (containsKw(kw) || containsAsciiKw(kw)) {
            out.kind = SfSemanticQueryIntentKind::OfficeBoost;
            out.triggerKeywords = kOfficeKw;
            out.targetSuffixes = {QStringLiteral("ppt"),  QStringLiteral("pptx"), QStringLiteral("xls"),
                                  QStringLiteral("xlsx"), QStringLiteral("csv")};
            return out;
        }
    }

    return out;
}

static QStringList sfSemanticQueryResidualKeywords(const QString &userQuery, const QStringList &intentTriggers)
{
    QString text = userQuery.trimmed();
    for (const QString &kw : intentTriggers) {
        if (kw.isEmpty()) continue;
        text.replace(kw, QStringLiteral(" "), Qt::CaseInsensitive);
    }
    text.replace(QRegularExpression(QStringLiteral("[\\s,，、;；/\\\\|]+")), QStringLiteral(" "));
    const QStringList raw = text.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    QStringList out;
    for (const QString &tok : raw) {
        const QString t = tok.trimmed();
        if (t.size() < 2) continue;
        out.append(t);
    }
    return out;
}

static bool sfPathMatchesResidualKeywords(const QString &absPath, const QStringList &keywords)
{
    if (keywords.isEmpty()) return true;
    const QFileInfo fi(absPath);
    const QString blob = fi.fileName() + QLatin1Char(' ') + fi.absoluteFilePath();
    for (const QString &kw : keywords) {
        if (kw.isEmpty()) continue;
        if (blob.contains(kw, Qt::CaseInsensitive)) return true;
    }
    return false;
}

static void sfCollectIntentDirectSearchResults(const QString &root,
                                               const QString &userQuery,
                                               const SfSemanticQueryIntent &intent,
                                               QStringList *outPicked,
                                               QSet<QString> *outValidPaths)
{
    if (!outPicked || intent.targetSuffixes.isEmpty()) return;
    const QStringList residual = sfSemanticQueryResidualKeywords(userQuery, intent.triggerKeywords);

    struct Hit {
        QString path;
        qint64 mtimeMs = 0;
    };
    QVector<Hit> hits;
    hits.reserve(256);

    QDirIterator it(root, QDir::Files | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString absPath = QDir::cleanPath(it.next());
        const QFileInfo fi(absPath);
        if (!sfSemanticWorkerIsAnalyzableFile(fi)) continue;
        if (!sfSuffixInSet(fi, intent.targetSuffixes)) continue;
        if (!sfPathMatchesResidualKeywords(absPath, residual)) continue;
        hits.push_back({absPath, fi.lastModified().toMSecsSinceEpoch()});
    }

    std::sort(hits.begin(), hits.end(), [](const Hit &a, const Hit &b) {
        if (a.mtimeMs != b.mtimeMs) return a.mtimeMs > b.mtimeMs;
        return a.path.localeAwareCompare(b.path) < 0;
    });

    QSet<QString> dedupe;
    for (const Hit &h : hits) {
        if (dedupe.contains(h.path)) continue;
        dedupe.insert(h.path);
        outPicked->append(h.path);
        if (outValidPaths) outValidPaths->insert(h.path);
    }
}

static void sfAugmentSemanticResultsWithIntent(const QString &root,
                                               const QString &userQuery,
                                               const SfSemanticQueryIntent &intent,
                                               QStringList *outPicked,
                                               QSet<QString> *outValidPaths)
{
    if (!outPicked || intent.targetSuffixes.isEmpty()) return;

    QSet<QString> dedupe;
    for (const QString &p : std::as_const(*outPicked)) {
        const QString c = QDir::cleanPath(p);
        if (!c.isEmpty()) dedupe.insert(c);
    }

    const QStringList residual = sfSemanticQueryResidualKeywords(userQuery, intent.triggerKeywords);
    QVector<QPair<QString, qint64>> hits;
    QDirIterator it(root, QDir::Files | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString absPath = QDir::cleanPath(it.next());
        if (dedupe.contains(absPath)) continue;
        const QFileInfo fi(absPath);
        if (!sfSemanticWorkerIsAnalyzableFile(fi)) continue;
        if (!sfSuffixInSet(fi, intent.targetSuffixes)) continue;
        if (!sfPathMatchesResidualKeywords(absPath, residual)) continue;
        hits.append(qMakePair(absPath, fi.lastModified().toMSecsSinceEpoch()));
    }

    std::sort(hits.begin(), hits.end(), [](const QPair<QString, qint64> &a, const QPair<QString, qint64> &b) {
        if (a.second != b.second) return a.second > b.second;
        return a.first.localeAwareCompare(b.first) < 0;
    });

    for (const auto &pr : hits) {
        if (dedupe.contains(pr.first)) continue;
        dedupe.insert(pr.first);
        outPicked->prepend(pr.first);
        if (outValidPaths) outValidPaths->insert(pr.first);
    }
}

static bool sfSemanticWorkspaceHasAnalyzableFile(const QString &rootPathRaw,
                                               int maxProbeFiles,
                                               const QSet<QString> &intentSuffixes)
{
    if (rootPathRaw.trimmed().isEmpty()) return false;
    const QString root = QDir::cleanPath(rootPathRaw);
    int scanned = 0;
    QDirIterator it(root, QDir::Files | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        if (scanned >= maxProbeFiles) break;
        ++scanned;
        const QString absPath = QDir::cleanPath(it.next());
        const QFileInfo fi(absPath);
        if (!sfSemanticWorkerIsAnalyzableFile(fi)) continue;
        if (sfPathHasAnalyzableTextOrDocSuffix(absPath) || sfSuffixInSet(fi, intentSuffixes))
            return true;
    }
    return false;
}

static QString sfBuildWorkspaceSemanticIdLines(const QString &root,
                                               const QHash<QString, QString> &summaryByPath,
                                               TagManager *tagMgr,
                                               QMutex *tagMutex,
                                               int maxFiles,
                                               QMap<int, QString> *outIdToPath,
                                               QSet<QString> *outValidPaths,
                                               const QSet<QString> &boostedSuffixes)
{
    if (!outIdToPath || !outValidPaths || !tagMgr || !tagMutex) return {};
    outIdToPath->clear();
    outValidPaths->clear();
    if (root.trimmed().isEmpty() || maxFiles <= 0) return {};

    struct SemanticFileCandidate {
        QString absPath;
        QFileInfo fi;
        bool hasSummary = false;
        bool intentBoost = false;
        qint64 mtimeMs = 0;
    };

    constexpr int kMaxScanCandidates = 4000;
    QVector<SemanticFileCandidate> candidates;
    candidates.reserve(512);

    QDirIterator it(root, QDir::Files | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        if (candidates.size() >= kMaxScanCandidates) break;
        const QString absPath = QDir::cleanPath(it.next());
        const QFileInfo fi(absPath);
        if (!sfSemanticWorkerIsAnalyzableFile(fi)) continue;
        const bool intentBoost = sfSuffixInSet(fi, boostedSuffixes);
        if (!sfPathHasAnalyzableTextOrDocSuffix(absPath) && !intentBoost) continue;
        const QString sumText = summaryByPath.value(absPath).trimmed();
        const bool hasSummary = summaryByPath.contains(absPath) && !sumText.isEmpty();
        candidates.push_back({absPath, fi, hasSummary, intentBoost, fi.lastModified().toMSecsSinceEpoch()});
    }

    std::sort(candidates.begin(), candidates.end(), [](const SemanticFileCandidate &a, const SemanticFileCandidate &b) {
        if (a.intentBoost != b.intentBoost) return a.intentBoost > b.intentBoost;
        if (a.hasSummary != b.hasSummary) return a.hasSummary > b.hasSummary;
        if (a.mtimeMs != b.mtimeMs) return a.mtimeMs > b.mtimeMs;
        return a.absPath.localeAwareCompare(b.absPath) < 0;
    });

    const int pick = qMin(maxFiles, candidates.size());
    QStringList lines;
    lines.reserve(pick);

    for (int i = 0; i < pick; ++i) {
        const int id = i + 1;
        const SemanticFileCandidate &c = candidates[i];
        outIdToPath->insert(id, c.absPath);
        outValidPaths->insert(c.absPath);
        const QString fn = c.fi.fileName();

        if (summaryByPath.contains(c.absPath)) {
            const QString sumRaw = summaryByPath.value(c.absPath).trimmed();
            QString sum;
            if (sumRaw.isEmpty())
                sum = QStringLiteral("(無摘要文字)");
            else if (sumRaw.size() > 50)
                sum = sumRaw.left(50) + QStringLiteral("...");
            else
                sum = sumRaw;

            QStringList tagParts;
            {
                QMutexLocker locker(tagMutex);
                for (const QString &t : tagMgr->getTags(c.absPath)) {
                    const QString tt = t.trimmed();
                    if (!tt.isEmpty())
                        tagParts.append(tt);
                    if (tagParts.size() >= 3) break;
                }
            }
            QString tagsJoined = tagParts.join(QLatin1String(", "));
            if (tagsJoined.isEmpty())
                tagsJoined = QStringLiteral("(無標籤)");
            lines.append(QStringLiteral("[ID: %1] 檔名: %2 | 摘要: %3 | 標籤: %4").arg(id).arg(fn, sum, tagsJoined));
        } else {
            lines.append(QStringLiteral("[ID: %1] 檔名: %2 | (尚未分析)").arg(id).arg(fn));
        }
    }

    return lines.join(QLatin1Char('\n'));
}

/// When the LLM path fails, match the query against filenames / summaries / tags only (no dump-all fallback).
static void sfSemanticSearchKeywordFallback(const QString &userQuery,
                                            const QMap<int, QString> &idToPath,
                                            const QHash<QString, QString> &summaryByPath,
                                            TagManager *tagMgr,
                                            QMutex *tagMutex,
                                            QStringList *outPicked,
                                            const QSet<QString> &boostedSuffixes = {})
{
    if (!outPicked || !tagMgr || !tagMutex) return;

    QSet<QString> dedupe;
    for (const QString &existing : std::as_const(*outPicked)) {
        if (!existing.isEmpty())
            dedupe.insert(QDir::cleanPath(existing));
    }

    const QString q = userQuery.trimmed();

    auto considerPath = [&](const QString &absPathIn) {
        const QString absPath = QDir::cleanPath(absPathIn);
        if (absPath.isEmpty() || dedupe.contains(absPath)) return;

        const QFileInfo finfo(absPath);
        const bool hitByName = !q.isEmpty() && finfo.fileName().contains(q, Qt::CaseInsensitive);
        bool hitByMeta = false;
        if (!q.isEmpty()) {
            const QString sum = summaryByPath.value(absPath).trimmed();
            if (sum.contains(q, Qt::CaseInsensitive))
                hitByMeta = true;
            if (!hitByMeta) {
                std::vector<QString> tags;
                {
                    QMutexLocker locker(tagMutex);
                    tags = tagMgr->getTags(absPath);
                }
                for (const QString &tg : tags) {
                    if (tg.contains(q, Qt::CaseInsensitive)) {
                        hitByMeta = true;
                        break;
                    }
                }
            }
        }

        const bool hit = hitByName || hitByMeta;
        if (!hit) return;
        if (hitByName && !hitByMeta && !sfSuffixInSet(finfo, boostedSuffixes)
            && !sfSuffixEligibleForManualOrSemanticTextAnalysis(finfo))
            return;

        dedupe.insert(absPath);
        outPicked->append(absPath);
    };

    if (!q.isEmpty()) {
        for (auto it = idToPath.constBegin(); it != idToPath.constEnd(); ++it)
            considerPath(it.value());
    }
}

static QString sfPrimaryDrawerKeyForAbsolutePath(const QString &absPath,
                                                 TagManager *tagMgr,
                                                 QMutex *tagMutex,
                                                 const QHash<QString, QString> &aiTagToDrawer)
{
    std::vector<QString> fileTags;
    {
        QMutexLocker locker(tagMutex);
        fileTags = tagMgr->getTags(absPath);
    }

    QSet<QString> drawerSet;
    for (const QString &raw : fileTags) {
        const QString dk = sfResolveDrawerKeyForAiTag(raw, aiTagToDrawer);
        if (!dk.isEmpty())
            drawerSet.insert(dk);
    }

    if (!drawerSet.isEmpty()) {
        const QString kMisc = QStringLiteral("📦 雜項");
        if (drawerSet.size() > 1)
            drawerSet.remove(kMisc);
        const QString primary = sfPickPrimaryDrawerFromDrawerSet(drawerSet);
        if (!primary.isEmpty())
            return primary;
    }

    const QString pseudoTag = QStringLiteral("[AI] ") + QFileInfo(absPath).fileName();
    return sfHeuristicDrawerKeyForAiTag(pseudoTag);
}

static void sfSortSemanticPickedPathsByDrawerCohesion(QStringList *picked,
                                                      TagManager *tagMgr,
                                                      QMutex *tagMutex)
{
    if (!picked || picked->isEmpty() || !tagMgr || !tagMutex)
        return;

    QHash<QString, int> drawerOrder;
    int order = 0;
    for (const QString &dk : sfFixedAiClusterDrawerKeys())
        drawerOrder.insert(dk, order++);

    const QHash<QString, QString> emptyDrawerMap;
    const QString kMisc = QStringLiteral("📦 雜項");

    std::stable_sort(picked->begin(), picked->end(), [&](const QString &a, const QString &b) {
        const QString da = sfPrimaryDrawerKeyForAbsolutePath(a, tagMgr, tagMutex, emptyDrawerMap);
        const QString db = sfPrimaryDrawerKeyForAbsolutePath(b, tagMgr, tagMutex, emptyDrawerMap);
        const int oa = drawerOrder.value(da, drawerOrder.value(kMisc, order));
        const int ob = drawerOrder.value(db, drawerOrder.value(kMisc, order));
        if (oa != ob)
            return oa < ob;
        return QDir::cleanPath(a).localeAwareCompare(QDir::cleanPath(b)) < 0;
    });
}

static SemanticSearchWorkerResult sfRunSemanticSearchWorker(const QString &rootPathRaw,
                                                            int maxFiles,
                                                            const QHash<QString, QString> &summaryByPath,
                                                            TagManager *tagMgr,
                                                            QMutex *tagMutex,
                                                            LlamaEngine *llama,
                                                            const QString &userQuery,
                                                            quint64 workspaceEpochAtSubmit)
{
    SemanticSearchWorkerResult out;
    out.workspaceEpochAtSubmit = workspaceEpochAtSubmit;
    if (!tagMgr || !tagMutex || !llama) return out;
    if (rootPathRaw.trimmed().isEmpty()) return out;
    const QString root = QDir::cleanPath(rootPathRaw);
    const SfSemanticQueryIntent intent = sfInferSemanticQueryIntent(userQuery);

    if (intent.bypassLlm) {
        sfCollectIntentDirectSearchResults(root, userQuery, intent, &out.pickedAbsolutePaths,
                                           &out.validWorkspacePathsSnapshot);
        out.rawLlmText = QStringLiteral("(intent-routed media search)");
        return out;
    }

    if (!sfSemanticWorkspaceHasAnalyzableFile(root, 4000, intent.targetSuffixes))
        return out;

    const QString idLines = sfBuildWorkspaceSemanticIdLines(root, summaryByPath, tagMgr, tagMutex, maxFiles,
                                                              &out.idToPathSnapshot, &out.validWorkspacePathsSnapshot,
                                                              intent.targetSuffixes);
    if (idLines.isEmpty()) return out;

    const QString fullPrompt = sfBuildSemanticRetrieverPromptWorker(userQuery, idLines);
    std::string rawStd;
    try {
        rawStd = llama->generateResponse(fullPrompt.toStdString(), LlamaEngine::kMaxNewTokensSemanticRetriever);
    } catch (...) {
        out.rawLlmText = QStringLiteral("Error: Llama generateResponse exception");
        return out;
    }
    out.rawLlmText = QString::fromStdString(rawStd);
    if (out.rawLlmText.size() > 400000)
        out.rawLlmText.truncate(400000);

    QVector<int> ids;
    try {
        ids = parseSemanticRetrieverIdList(out.rawLlmText);
    } catch (...) {
        ids.clear();
    }

    const bool llmTextLooksLikeError = out.rawLlmText.contains(QStringLiteral("Error"), Qt::CaseInsensitive);
    const bool useKeywordFallback = ids.isEmpty() || llmTextLooksLikeError;

    if (!useKeywordFallback) {
        QSet<QString> dedupe;
        for (int idv : ids) {
            const QString p = out.idToPathSnapshot.value(idv);
            if (!p.isEmpty()) {
                const QString c = QDir::cleanPath(p);
                if (!dedupe.contains(c)) {
                    dedupe.insert(c);
                    out.pickedAbsolutePaths.append(c);
                }
            }
        }
    } else {
        sfSemanticSearchKeywordFallback(userQuery, out.idToPathSnapshot, summaryByPath, tagMgr, tagMutex,
                                        &out.pickedAbsolutePaths, intent.targetSuffixes);
    }

    if (!intent.targetSuffixes.isEmpty()) {
        sfAugmentSemanticResultsWithIntent(root, userQuery, intent, &out.pickedAbsolutePaths,
                                           &out.validWorkspacePathsSnapshot);
    }

    if (useKeywordFallback && !out.pickedAbsolutePaths.isEmpty()) {
        sfSortSemanticPickedPathsByDrawerCohesion(&out.pickedAbsolutePaths, tagMgr, tagMutex);
    }
    return out;
}

void MainWindow::applyTagClusterDrawerUi_commit(const TagClusterWorkerResult &result)
{
    try {
        m_aiTagToDrawerKey = result.newAiTagToDrawerKey;
        if (!result.tagSetToDrawer.isEmpty()) {
            m_tagSetToDrawer = result.tagSetToDrawer;
            m_tagSetToSuggestions = result.tagSetToSuggestions;
        }
        saveAiUiDrawerAssignments();
        if (m_systemTagListWidget && m_aiTagTreeWidget)
            updateTagList();
        if (!m_tagClusterSilent)
            QMessageBox::information(
                this, QStringLiteral("Smartflie"),
                QStringLiteral("已套用 %1 個 AI 標籤的 UI 分類（未修改檔案標籤）。").arg(m_aiTagToDrawerKey.size()));
    } catch (const std::exception &e) {
        QMessageBox::critical(this, QStringLiteral("Smartflie"),
                              QStringLiteral("套用 AI 分類 UI 時發生錯誤：%1")
                                  .arg(QString::fromUtf8(e.what())));
    } catch (...) {
        QMessageBox::critical(this, QStringLiteral("Smartflie"),
                              QStringLiteral("套用 AI 分類 UI 時發生未知錯誤。"));
    }
    m_isConsolidatingTags = false;
    updateAllTexts();
}

void MainWindow::onTagFolderClustersFinished()
{
    restartEmbeddingIdleTimer();
    if (!m_consolidateWatcher) {
        m_isConsolidatingTags = false;
        updateAllTexts();
        return;
    }
    if (m_consolidateWatcher->isCanceled()) {
        m_isConsolidatingTags = false;
        updateAllTexts();
        return;
    }

    TagClusterWorkerResult wr;
    try {
        wr = m_consolidateWatcher->result();
    } catch (...) {
        m_isConsolidatingTags = false;
        updateAllTexts();
        return;
    }

    if (wr.workspaceEpochAtSubmit != static_cast<quint64>(m_workspaceEpoch.load(std::memory_order_acquire))) {
        m_isConsolidatingTags = false;
        updateAllTexts();
        return;
    }

    QStringList synthParents;
    for (const QString &dk : sfFixedAiClusterDrawerKeys())
        synthParents.append(sfAiFolderTagForDrawerCanon(dk));
    {
        QMutexLocker locker(&tagMutex);
        tagManager.stripAiTagParentsForSyntheticFolders(synthParents, false);
        tagManager.saveTags();
    }

    applyTagClusterDrawerUi_commit(wr);
}

void MainWindow::removeGlobalTag() {
    QString data;
    if (m_tagTabWidget && m_tagTabWidget->currentIndex() == 1) {
        if (!m_aiTagTreeWidget) return;
        const QList<QTreeWidgetItem *> sel = m_aiTagTreeWidget->selectedItems();
        if (sel.isEmpty()) {
            QMessageBox::warning(this, QStringLiteral("Warning"), QStringLiteral("請先選擇標籤"));
            return;
        }
        data = sel.first()->data(0, Qt::UserRole).toString();
    } else {
        if (!m_systemTagListWidget) return;
        const QList<QListWidgetItem *> sel = m_systemTagListWidget->selectedItems();
        if (sel.isEmpty()) {
            QMessageBox::warning(this, QStringLiteral("Warning"), QStringLiteral("請先選擇標籤"));
            return;
        }
        data = sel.first()->data(Qt::UserRole).toString();
    }

    if (data == QStringLiteral("ALL")) {
        QMessageBox::warning(this, tr("Warning"), tr("Cannot delete All Files"));
        return;
    }
    if (data.startsWith(QStringLiteral("SF_DRAWER:"))) {
        QMessageBox::information(this, QStringLiteral("Smartflie"), QStringLiteral("請選擇具體的 AI 標籤，而非分類資料夾。"));
        return;
    }
    const QString tag = normalizeDisplayTag(data);
    auto &lm = LanguageManager::instance();

    if (m_tagTabWidget && m_tagTabWidget->currentIndex() == 1 && TagManager::hasAiPrefix(tag)) {
        std::vector<QString> ch;
        {
            QMutexLocker locker(&tagMutex);
            ch = tagManager.directChildTags(tag);
        }
        if (!ch.empty()) {
            QMessageBox box(this);
            box.setIcon(QMessageBox::Question);
            box.setWindowTitle(lm.getText(QStringLiteral("刪除（全域）")));
            box.setText(lm.getText(QStringLiteral("tag_delete_parent_has_children")).arg(tag));
            QPushButton *bDissolve =
                box.addButton(lm.getText(QStringLiteral("tag_delete_dissolve")), QMessageBox::AcceptRole);
            QPushButton *bCascade =
                box.addButton(lm.getText(QStringLiteral("tag_delete_cascade")), QMessageBox::DestructiveRole);
            box.addButton(QMessageBox::Cancel);
            box.setDefaultButton(QMessageBox::Cancel);
            box.exec();
            if (box.clickedButton() == bDissolve) {
                QMutexLocker locker(&tagMutex);
                tagManager.deleteTagDissolveChildren(tag, true);
                tagManager.addRejectedTag(tag);
            } else if (box.clickedButton() == bCascade) {
                QMutexLocker locker(&tagMutex);
                tagManager.deleteTagCascadeAi(tag, true);
                tagManager.addRejectedTag(tag);
            } else {
                return;
            }
        } else {
            const auto reply = QMessageBox::question(this, QStringLiteral("Delete"),
                                                     QStringLiteral("確定刪除標籤「%1」？").arg(tag),
                                                     QMessageBox::Yes | QMessageBox::No);
            if (reply != QMessageBox::Yes) return;
            {
                QMutexLocker locker(&tagMutex);
                tagManager.deleteTag(tag);
                tagManager.addRejectedTag(tag);
                tagManager.saveTags();
            }
        }
    } else {
        const auto reply = QMessageBox::question(this, QStringLiteral("Delete"),
                                                 QStringLiteral("確定刪除標籤「%1」？").arg(tag),
                                                 QMessageBox::Yes | QMessageBox::No);
        if (reply != QMessageBox::Yes) return;
        {
            QMutexLocker locker(&tagMutex);
            tagManager.deleteTag(tag);
            tagManager.addRejectedTag(tag);
            tagManager.saveTags();
        }
    }

    if (TagManager::hasAiPrefix(tag)) {
        m_aiTagToDrawerKey.remove(tag);
        m_userAssignedTags.remove(tag);
        saveAiUiDrawerAssignments();
    }

    fileListMode = FileListMode::PhysicalFolder;
    activeVirtualTag.clear();
    updateTagList();
    reloadCurrentFileListPanel();
}

QStringList MainWindow::getFastPathTags(const QString &filename) {
    QStringList tags;
    const QString lower = filename.toLower();

    if (lower.contains(QStringLiteral("hw")) || lower.contains(QStringLiteral("homework")) || lower.contains(QStringLiteral("作業")) || lower.contains(QStringLiteral("報告")))
        tags << QStringLiteral("🎒學校作業");
    if (lower.contains(QStringLiteral("receipt")) || lower.contains(QStringLiteral("invoice")) || lower.contains(QStringLiteral("收據")) || lower.contains(QStringLiteral("發票")))
        tags << QStringLiteral("💰財務");
    if (lower.contains(QStringLiteral("setup")) || lower.contains(QStringLiteral("install")) || lower.contains(QStringLiteral("installer")) || lower.contains(QStringLiteral("安裝")))
        tags << QStringLiteral("💻安裝檔");
    if (lower.contains(QStringLiteral("backup")) || lower.contains(QStringLiteral("備份"))) tags << QStringLiteral("📦備份檔");
    if (lower.contains(QStringLiteral("meeting")) || lower.contains(QStringLiteral("會議"))) tags << QStringLiteral("🗓️會議");
    if (lower.contains(QStringLiteral("resume")) || lower.contains(QStringLiteral("cv")) || lower.contains(QStringLiteral("履歷"))) tags << QStringLiteral("🧑‍💼履歷");

    if (lower.endsWith(QStringLiteral(".exe")) || lower.endsWith(QStringLiteral(".dmg")) || lower.endsWith(QStringLiteral(".pkg")) || lower.endsWith(QStringLiteral(".msi")))
        tags << QStringLiteral("💻應用程式");
    if (lower.endsWith(QStringLiteral(".cpp")) || lower.endsWith(QStringLiteral(".h")) || lower.endsWith(QStringLiteral(".hpp")) || lower.endsWith(QStringLiteral(".c")) || lower.endsWith(QStringLiteral(".rs")) || lower.endsWith(QStringLiteral(".go")) || lower.endsWith(QStringLiteral(".py")) || lower.endsWith(QStringLiteral(".js")) || lower.endsWith(QStringLiteral(".ts")) || lower.endsWith(QStringLiteral(".java")) || lower.endsWith(QStringLiteral(".cs")))
        tags << QStringLiteral("⌨️程式碼");
    if (lower.endsWith(QStringLiteral(".pdf")) || lower.endsWith(QStringLiteral(".docx")) || lower.endsWith(QStringLiteral(".docm"))
        || lower.endsWith(QStringLiteral(".dotx")) || lower.endsWith(QStringLiteral(".dotm")) || lower.endsWith(QStringLiteral(".xlsx"))
        || lower.endsWith(QStringLiteral(".xlsm")) || lower.endsWith(QStringLiteral(".xltx")) || lower.endsWith(QStringLiteral(".xltm"))
        || lower.endsWith(QStringLiteral(".pptx")) || lower.endsWith(QStringLiteral(".pptm")) || lower.endsWith(QStringLiteral(".potx"))
        || lower.endsWith(QStringLiteral(".potm")) || lower.endsWith(QStringLiteral(".odt")) || lower.endsWith(QStringLiteral(".ods"))
        || lower.endsWith(QStringLiteral(".odp")) || lower.endsWith(QStringLiteral(".epub")) || lower.endsWith(QStringLiteral(".txt"))
        || lower.endsWith(QStringLiteral(".md")) || lower.endsWith(QStringLiteral(".rtf")))
        tags << kTagDoc;
    if (lower.endsWith(QStringLiteral(".jpg")) || lower.endsWith(QStringLiteral(".jpeg")) || lower.endsWith(QStringLiteral(".png")) || lower.endsWith(QStringLiteral(".gif")) || lower.endsWith(QStringLiteral(".webp")) || lower.endsWith(QStringLiteral(".heic")) || lower.endsWith(QStringLiteral(".bmp")))
        tags << kTagImage;
    if (lower.endsWith(QStringLiteral(".mp4")) || lower.endsWith(QStringLiteral(".mov")) || lower.endsWith(QStringLiteral(".mkv")) || lower.endsWith(QStringLiteral(".avi")) || lower.endsWith(QStringLiteral(".webm")))
        tags << kTagVideo;
    if (lower.endsWith(QStringLiteral(".mp3")) || lower.endsWith(QStringLiteral(".wav")) || lower.endsWith(QStringLiteral(".m4a")) || lower.endsWith(QStringLiteral(".flac")) || lower.endsWith(QStringLiteral(".aac")))
        tags << kTagAudio;
    if (lower.endsWith(QStringLiteral(".zip")) || lower.endsWith(QStringLiteral(".rar")) || lower.endsWith(QStringLiteral(".7z")) || lower.endsWith(QStringLiteral(".tar")) || lower.endsWith(QStringLiteral(".gz")))
        tags << QStringLiteral("📦壓縮檔");
    if (lower.endsWith(QStringLiteral(".json")) || lower.endsWith(QStringLiteral(".xml")) || lower.endsWith(QStringLiteral(".yaml")) || lower.endsWith(QStringLiteral(".yml")) || lower.endsWith(QStringLiteral(".toml")) || lower.endsWith(QStringLiteral(".ini")))
        tags << QStringLiteral("🧩設定");
    if (lower.endsWith(QStringLiteral(".blend")) || lower.endsWith(QStringLiteral(".psd")) || lower.endsWith(QStringLiteral(".ai"))) tags << QStringLiteral("🎨設計");
    if (lower.endsWith(QStringLiteral(".sqlite")) || lower.endsWith(QStringLiteral(".db"))) tags << QStringLiteral("🗄️資料庫");

    tags.removeDuplicates();
    return tags;
}
