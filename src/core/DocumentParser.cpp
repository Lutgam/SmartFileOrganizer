#include "DocumentParser.h"
#include "miniz.h"
#include <QCoreApplication>
#include <QDebug>
#include <QEventLoop>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QDir>
#include <QDateTime>
#include <QMimeDatabase>
#include <QImageReader>
#include <QMimeType>
#include <QRegularExpression>
#include <QSet>
#include <QStringConverter>
#include <QStringList>
#include <QThread>
#include <QXmlStreamReader>
#include <algorithm>
#include <cstring>

#if defined(HAVE_QT_PDF)
#include <QPdfDocument>
#endif

#if defined(HAVE_POPPLER_QT6)
#include <poppler-qt6.h>
#endif

namespace {

/// Read-only view of a ZIP container (OOXML, ODF, EPUB). The file is memory-mapped, so
/// large decks are not copied into RAM just to read a few XML parts.
class ZipReader
{
public:
    explicit ZipReader(const QString &path) : m_file(path)
    {
        std::memset(&m_zip, 0, sizeof(m_zip));
        if (!m_file.open(QIODevice::ReadOnly) || m_file.size() <= 0)
            return;
        qint64 size = m_file.size();
        uchar *data = m_file.map(0, size);
        if (!data) {
            m_copy = m_file.readAll();
            data = reinterpret_cast<uchar *>(m_copy.data());
            size = m_copy.size();
        }
        m_open = mz_zip_reader_init_mem(&m_zip, data, static_cast<size_t>(size), 0);
    }
    ~ZipReader()
    {
        if (m_open)
            mz_zip_reader_end(&m_zip);
    }
    ZipReader(const ZipReader &) = delete;
    ZipReader &operator=(const ZipReader &) = delete;

    bool isOpen() const { return m_open; }

    QStringList entryNames()
    {
        QStringList names;
        const int count = m_open ? static_cast<int>(mz_zip_reader_get_num_files(&m_zip)) : 0;
        for (int i = 0; i < count; ++i) {
            mz_zip_archive_file_stat st{};
            if (mz_zip_reader_file_stat(&m_zip, static_cast<mz_uint>(i), &st))
                names << QString::fromUtf8(st.m_filename);
        }
        return names;
    }

    /// Decompressed bytes of one entry; empty if it is missing, damaged or implausibly large.
    QByteArray read(const QString &entryName)
    {
        if (!m_open)
            return {};
        const int index = mz_zip_reader_locate_file(&m_zip, entryName.toUtf8().constData(), nullptr, 0);
        mz_zip_archive_file_stat st{};
        if (index < 0 || !mz_zip_reader_file_stat(&m_zip, static_cast<mz_uint>(index), &st)
            || st.m_uncomp_size > kMaxEntryBytes)
            return {};
        QByteArray out(static_cast<qsizetype>(st.m_uncomp_size), Qt::Uninitialized);
        if (!mz_zip_reader_extract_to_mem(&m_zip, static_cast<mz_uint>(index), out.data(),
                                          static_cast<size_t>(out.size()), 0))
            return {};
        return out;
    }

private:
    static constexpr mz_uint64 kMaxEntryBytes = 64ull * 1024 * 1024;

    QFile m_file;
    QByteArray m_copy;
    mz_zip_archive m_zip;
    bool m_open = false;
};

} // namespace

/// Strip XML/HTML-like tags and collapse whitespace; removes stray '<' '>' for AI-safe plain text.
static QString cleanseXmlTagNoise(const QString &raw)
{
    QString s = raw;
    static const QRegularExpression tagRe(QStringLiteral("<[^>]*>"));
    s.replace(tagRe, QStringLiteral(" "));
    static const QRegularExpression wsRe(QStringLiteral("\\s+"));
    s.replace(wsRe, QStringLiteral(" "));
    s = s.trimmed();
    s.remove(QLatin1Char('<'));
    s.remove(QLatin1Char('>'));
    return s.trimmed();
}

static QString extractOdfViaCleansedContentXml(const QString &abs)
{
    return cleanseXmlTagNoise(QString::fromUtf8(ZipReader(abs).read(QStringLiteral("content.xml"))));
}

/// EPUB (ZIP): concatenate .html/.htm/.xhtml bodies, then tag-stripped plain text.
static QString extractEpubPlainCleansed(const QString &abs)
{
    ZipReader zip(abs);
    QStringList entryPaths;
    for (const QString &name : zip.entryNames()) {
        const QString ln = name.toLower();
        if (ln.endsWith(QStringLiteral(".html")) || ln.endsWith(QStringLiteral(".htm"))
            || ln.endsWith(QStringLiteral(".xhtml")))
            entryPaths << name;
    }
    std::sort(entryPaths.begin(), entryPaths.end(), [](const QString &a, const QString &b) {
        return a.localeAwareCompare(b) < 0;
    });

    QString blob;
    for (const QString &entryName : std::as_const(entryPaths)) {
        blob += QString::fromUtf8(zip.read(entryName));
        blob += QLatin1Char('\n');
        if (blob.size() > 500000) break;
    }
    return cleanseXmlTagNoise(blob);
}

/// Text of the named elements (local names, e.g. w:t / a:t / t), one per line.
static QString collectElementText(const QByteArray &xmlBytes, const QSet<QString> &elements, qsizetype maxChars)
{
    QXmlStreamReader xml(xmlBytes);
    QString text;
    while (!xml.atEnd() && !xml.hasError() && text.size() < maxChars) {
        if (xml.readNext() == QXmlStreamReader::StartElement && elements.contains(xml.name().toString()))
            text += xml.readElementText(QXmlStreamReader::IncludeChildElements) + QLatin1Char('\n');
    }
    return text;
}

static QString extractPptxText(const QString &abs)
{
    constexpr qsizetype kMaxChars = 8000;
    ZipReader zip(abs);
    QString text;
    for (const QString &name : zip.entryNames()) {
        const bool isSlidePart = (name.contains(QStringLiteral("/slides/"), Qt::CaseInsensitive)
                                  || name.contains(QStringLiteral("/notesSlides/"), Qt::CaseInsensitive))
                                 && name.endsWith(QStringLiteral(".xml"), Qt::CaseInsensitive)
                                 && !name.contains(QStringLiteral("/_rels/"), Qt::CaseInsensitive);
        if (isSlidePart)
            text += collectElementText(zip.read(name), {QStringLiteral("t")}, kMaxChars);
        if (text.size() >= kMaxChars) break;
    }
    return text.simplified();
}

QString DocumentParser::extractTextQString(const QString& filePath)
{
    const QFileInfo fi(filePath);
    if (!fi.exists() || !fi.isFile()) return QString();

    const QString suffix = fi.suffix().toLower();
    const QString abs = fi.absoluteFilePath();

    // Legacy binary formats: never try to unzip/parse.
    if (suffix == QStringLiteral("doc") || suffix == QStringLiteral("xls") || suffix == QStringLiteral("ppt")) {
        return QString();
    }

    if (suffix == QStringLiteral("docx") || suffix == QStringLiteral("docm") || suffix == QStringLiteral("dotx")
        || suffix == QStringLiteral("dotm")) {
        return sanitizeTextForAi(parseDocx(abs));
    }
    if (suffix == QStringLiteral("xlsx") || suffix == QStringLiteral("xlsm") || suffix == QStringLiteral("xltx")
        || suffix == QStringLiteral("xltm")) {
        return parseXlsx(abs).simplified();
    }
    if (suffix == QStringLiteral("pptx") || suffix == QStringLiteral("pptm") || suffix == QStringLiteral("potx")
        || suffix == QStringLiteral("potm")) {
        return extractPptxText(abs);
    }
    if (suffix == QStringLiteral("odt") || suffix == QStringLiteral("ods") || suffix == QStringLiteral("odp")) {
        return extractOdfViaCleansedContentXml(abs);
    }
    if (suffix == QStringLiteral("epub")) {
        return extractEpubPlainCleansed(abs);
    }
    if (suffix == QStringLiteral("pdf")) {
        return extractPdfText(abs);
    }
    return QString();
}

QString DocumentParser::parseDocx(const QString &filePath)
{
    QXmlStreamReader xml(ZipReader(filePath).read(QStringLiteral("word/document.xml")));
    QString text;
    while (!xml.atEnd() && !xml.hasError()) {
        if (xml.readNext() != QXmlStreamReader::StartElement) continue;
        if (xml.name() == QLatin1String("t"))
            text += xml.readElementText(QXmlStreamReader::IncludeChildElements) + QLatin1Char(' ');
        else if (xml.name() == QLatin1String("p"))
            text += QLatin1Char('\n');
    }
    return text.trimmed();
}

QString DocumentParser::parseXlsx(const QString &filePath)
{
    // Labels live in one shared table for the whole workbook, which is usually enough to
    // tell what it is about. Workbooks without labels fall back to the first sheet's cells.
    constexpr qsizetype kMaxChars = 20000;
    ZipReader zip(filePath);
    const QString labels = collectElementText(zip.read(QStringLiteral("xl/sharedStrings.xml")),
                                              {QStringLiteral("t")}, kMaxChars);
    if (!labels.trimmed().isEmpty())
        return labels;
    return collectElementText(zip.read(QStringLiteral("xl/worksheets/sheet1.xml")),
                              {QStringLiteral("t"), QStringLiteral("v")}, kMaxChars);
}

#if defined(HAVE_QT_PDF)
static void waitPdfDocumentReady(QPdfDocument &doc, int timeoutMs = 5000)
{
    QElapsedTimer waitClock;
    waitClock.start();
    while (doc.status() == QPdfDocument::Status::Loading && waitClock.elapsed() < timeoutMs) {
        if (QCoreApplication::instance()
            && QThread::currentThread() == QCoreApplication::instance()->thread()) {
            QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents, 50);
        } else {
            QThread::msleep(10);
        }
    }
}
#endif

static QString extractPdfBinaryHeuristic(const QString &filePath)
{
    QFile f(filePath);
    if (!f.open(QIODevice::ReadOnly))
        return QString();

    const QByteArray data = f.read(4 * 1024 * 1024);
    if (data.isEmpty())
        return QString();

    QString out;
    QString run;
    const auto flushRun = [&]() {
        if (run.size() >= 4) {
            out += run;
            out += QLatin1Char(' ');
        }
        run.clear();
    };

    for (unsigned char c : data) {
        if (c >= 32 && c <= 126) {
            run += QChar(static_cast<char>(c));
        } else if (c == '\n' || c == '\r' || c == '\t') {
            if (!run.isEmpty())
                run += QLatin1Char(' ');
        } else {
            flushRun();
        }
        if (out.size() > DocumentParser::kAiTextMaxChars * 2)
            break;
    }
    flushRun();
    return out.simplified().trimmed();
}

static QString buildFileMetadataContext(const QString &filePath)
{
    const QFileInfo fi(filePath);
    const QMimeType mt = QMimeDatabase().mimeTypeForFile(fi);
    return QStringLiteral("已讀取 Metadata 進行智能分類。檔名: %1，副檔名: %2，MIME: %3，大小: %4 bytes")
        .arg(fi.fileName(), fi.suffix().toLower(), mt.name(), QString::number(fi.size()));
}

static bool sfExtractLooksLowQuality(const QString &text, const QString &suffix)
{
    const QString t = text.trimmed();
    if (t.isEmpty())
        return true;
    if (t.size() < 12)
        return true;

    int meaningful = 0;
    int total = 0;
    for (const QChar &c : t) {
        if (c.isSpace())
            continue;
        ++total;
        const ushort u = c.unicode();
        if (c.isLetterOrNumber() || (u >= 0x4E00 && u <= 0x9FFF))
            ++meaningful;
    }
    if (total > 0 && meaningful * 4 < total)
        return true;

    static const QSet<QString> richOfficeSuffixes = {
        QStringLiteral("docx"), QStringLiteral("docm"), QStringLiteral("dotx"), QStringLiteral("dotm"),
        QStringLiteral("xlsx"), QStringLiteral("xlsm"), QStringLiteral("xltx"), QStringLiteral("xltm"),
        QStringLiteral("pptx"), QStringLiteral("pptm"), QStringLiteral("potx"), QStringLiteral("potm"),
        QStringLiteral("odt"),  QStringLiteral("ods"),  QStringLiteral("odp"),  QStringLiteral("epub"),
    };
    if (richOfficeSuffixes.contains(suffix) && t.size() < 24)
        return true;

    return false;
}

static QString buildPdfMetadataContext(const QString &filePath)
{
    return buildFileMetadataContext(filePath);
}

static QString sanitizeRichAiExtract(QString rawText)
{
    static const QRegularExpression regex(
        QStringLiteral("[^\\x{4E00}-\\x{9FA5}a-zA-Z0-9\\s，。！？、；：「」『』（）()\\-.,!?]"));
    QString cleanText = rawText;
    cleanText.replace(regex, QStringLiteral(" "));
    cleanText.replace(QRegularExpression(QStringLiteral("\\s+")), QStringLiteral(" "));
    cleanText = cleanText.trimmed();
    return cleanText.left(800);
}

QString DocumentParser::sanitizeTextForAi(const QString &text)
{
    QString out;
    out.reserve(text.size());
    for (int i = 0; i < text.size(); ++i) {
        const QChar c = text.at(i);
        if (c == QLatin1Char('\0'))
            continue;
        if (c.isHighSurrogate()) {
            if (i + 1 < text.size() && text.at(i + 1).isLowSurrogate()) {
                out.append(c);
                out.append(text.at(i + 1));
                ++i;
            }
            continue;
        }
        if (c.isLowSurrogate())
            continue;
        if (c.isPrint() || c == QLatin1Char('\n') || c == QLatin1Char('\r') || c == QLatin1Char('\t')) {
            out.append(c);
            continue;
        }
        if (c.category() == QChar::Other_Control)
            continue;
    }
    static const QRegularExpression wsRe(QStringLiteral("\\s+"));
    out.replace(wsRe, QStringLiteral(" "));
    return out.trimmed();
}

QString DocumentParser::truncateForAi(const QString &text, int maxChars)
{
    if (text.size() <= maxChars)
        return text;
    return text.left(maxChars) + QStringLiteral("\n") + QStringLiteral("...[內容過長已截斷]");
}

QString DocumentParser::extractMetadataContext(const QString &filePath)
{
    const QFileInfo fi(filePath);
    if (!fi.exists() || !fi.isFile())
        return QString();

    const QMimeType mt = QMimeDatabase().mimeTypeForFile(fi);
    const QString mime = mt.isValid() ? mt.name() : QStringLiteral("application/octet-stream");

    QString ctx = QStringLiteral("[此檔案無可擷取文字內容，以下為其中繼資料 (Metadata)]\n");
    ctx += QStringLiteral("檔名: %1\n").arg(fi.fileName());
    ctx += QStringLiteral("副檔名: %1\n").arg(fi.suffix().toLower());
    ctx += QStringLiteral("MIME 類型: %1\n").arg(mime);
    ctx += QStringLiteral("大小: %1 KB\n").arg(fi.size() / 1024);
    ctx += QStringLiteral("修改日期: %1\n").arg(fi.lastModified().toString(QStringLiteral("yyyy-MM-dd")));

    const QString parent = fi.dir().dirName();
    if (!parent.isEmpty() && parent != QStringLiteral("."))
        ctx += QStringLiteral("所在資料夾: %1\n").arg(parent);

    // For images, add pixel dimensions without decoding the whole bitmap.
    if (mime.startsWith(QStringLiteral("image/"))) {
        QImageReader reader(fi.absoluteFilePath());
        const QSize sz = reader.size();
        if (sz.isValid())
            ctx += QStringLiteral("影像尺寸: %1 x %2 像素\n").arg(sz.width()).arg(sz.height());
    }
    return ctx.trimmed();
}

QString DocumentParser::readPlainTextHead(const QString &filePath, qint64 maxBytes)
{
    QFile f(filePath);
    if (!f.open(QIODevice::ReadOnly))
        return QString();
    const QByteArray head = f.read(maxBytes);

    if (const auto bom = QStringConverter::encodingForData(head)) {
        QStringDecoder decoder(*bom);
        return decoder.decode(head);
    }
    if (head.contains('\0'))
        return QString(); // binary

    QStringDecoder utf8(QStringDecoder::Utf8);
    const QString text = utf8.decode(head);
    if (!utf8.hasError())
        return text;

    // Older Traditional Chinese files; "Big5" is only available where Qt was built with ICU.
    QStringDecoder big5("Big5");
    if (big5.isValid()) {
        const QString decoded = big5.decode(head);
        if (!big5.hasError())
            return decoded;
    }
    QStringDecoder system(QStringDecoder::System);
    const QString decoded = system.decode(head);
    return system.hasError() ? text : decoded;
}

QString DocumentParser::extractTextForAi(const QString &filePath, bool *pdfMetadataOnly)
{
    if (pdfMetadataOnly)
        *pdfMetadataOnly = false;

    const QFileInfo fi(filePath);
    if (!fi.exists() || !fi.isFile())
        return QString();

    const QString abs = fi.absoluteFilePath();
    const QString suffix = fi.suffix().toLower();
    QString text;
    if (suffix == QStringLiteral("pdf")) {
        text = extractPdfText(abs);
        if (text.trimmed().isEmpty())
            text = extractPdfBinaryHeuristic(abs);
        if (text.trimmed().isEmpty()) {
            text = buildPdfMetadataContext(abs);
            if (pdfMetadataOnly)
                *pdfMetadataOnly = true;
        }
    } else {
        text = sanitizeTextForAi(extractTextQString(abs));
        if (text.trimmed().isEmpty())
            text = sanitizeTextForAi(readPlainTextHead(abs, 8000));
        static const QSet<QString> metadataFallbackSuffixes = {
            QStringLiteral("docx"), QStringLiteral("docm"), QStringLiteral("dotx"), QStringLiteral("dotm"),
            QStringLiteral("xlsx"), QStringLiteral("xlsm"), QStringLiteral("xltx"), QStringLiteral("xltm"),
            QStringLiteral("pptx"), QStringLiteral("pptm"), QStringLiteral("potx"), QStringLiteral("potm"),
            QStringLiteral("odt"),  QStringLiteral("ods"),  QStringLiteral("odp"),  QStringLiteral("epub"),
        };
        if (metadataFallbackSuffixes.contains(suffix) && sfExtractLooksLowQuality(text, suffix)) {
            text = buildFileMetadataContext(abs);
            if (pdfMetadataOnly)
                *pdfMetadataOnly = true;
        }
    }

    static const QSet<QString> richAiSuffixes = {
        QStringLiteral("pdf"),
        QStringLiteral("docx"),
        QStringLiteral("pptx"),
    };
    if (richAiSuffixes.contains(suffix)) {
        text = sanitizeRichAiExtract(text);
        return text;
    }

    return truncateForAi(text, kAiTextMaxChars);
}

QString DocumentParser::extractPdfText(const QString& filePath)
{
    const QString clean = QFileInfo(filePath).absoluteFilePath();

#if defined(HAVE_QT_PDF)
    QPdfDocument doc;
    const auto err = doc.load(clean);
    if (err != QPdfDocument::Error::None) {
        qDebug() << "PDF Error: load failed" << clean << static_cast<int>(err);
        return QString();
    }

    // load() can return before the document is Ready; wait briefly so text APIs work.
    waitPdfDocumentReady(doc);
    if (doc.status() != QPdfDocument::Status::Ready || doc.pageCount() <= 0) {
        qDebug() << "PDF Error: document not ready or empty page count" << clean
                 << "status" << static_cast<int>(doc.status()) << "pages" << doc.pageCount();
        return QString();
    }

    const int pages = doc.pageCount();
    const int maxPages = qMin(pages, kAiPdfMaxPages);
    QString out;
    for (int i = 0; i < maxPages; ++i) {
        QSizeF sz = doc.pagePointSize(i);
        if (sz.width() <= 1 || sz.height() <= 1) {
            qDebug() << "PDF Text Empty: invalid page size" << clean << "page" << i << sz;
            continue;
        }

        QString pageText;
        {
            const QPdfSelection allSel = doc.getAllText(i);
            pageText = allSel.text();
            qDebug() << "Page" << i << "Text:" << pageText.left(50) << "len" << pageText.size()
                     << "getAllText valid" << allSel.isValid();
        }

        if (pageText.trimmed().isEmpty()) {
            const int maxPass = 3;
            for (int pass = 0; pass < maxPass && pageText.trimmed().isEmpty(); ++pass) {
                const qreal w = sz.width() * (1.0 + 0.25 * pass);
                const qreal h = sz.height() * (1.0 + 0.25 * pass);
                const QPdfSelection sel = doc.getSelection(i, QPointF(0, 0), QPointF(w, h));
                pageText = sel.text();
            }
            qDebug() << "Page" << i << "fallback getSelection Text:" << pageText.left(50)
                     << "len" << pageText.size();
        }

        if (pageText.trimmed().isEmpty()) {
            qDebug() << "PDF Text Empty:" << clean << "page" << i << "/" << pages;
        } else {
            out += pageText;
            out += QStringLiteral("\n");
        }
        if (out.size() > kAiTextMaxChars * 2)
            break;
    }
    qDebug() << "PDF extract total chars" << out.size() << "file" << clean;
    return out.trimmed();
#elif defined(HAVE_POPPLER_QT6)
    std::unique_ptr<Poppler::Document> pdf(Poppler::Document::load(clean));
    if (!pdf) {
        qDebug() << "PDF Error: Poppler::Document::load failed" << clean;
        return QString();
    }
    const int pages = pdf->numPages();
    const int maxPages = qMin(pages, kAiPdfMaxPages);
    QString out;
    for (int i = 0; i < maxPages; ++i) {
        std::unique_ptr<Poppler::Page> page(pdf->page(i));
        if (!page) continue;
        QString pageText = page->text(QRectF());
        if (pageText.trimmed().isEmpty()) {
            const QRectF r = page->pageRectF();
            pageText = page->text(r);
        }
        qDebug() << "Page" << i << "Text:" << pageText.left(50) << "len" << pageText.size();
        if (pageText.trimmed().isEmpty()) {
            qDebug() << "PDF Text Empty:" << clean << "page" << i << "/" << pages;
        } else {
            out += pageText;
            out += QStringLiteral("\n");
        }
        if (out.size() > kAiTextMaxChars * 2)
            break;
    }
    qDebug() << "PDF (Poppler) extract total chars" << out.size() << "file" << clean;
    return out.trimmed();
#else
    Q_UNUSED(clean);
    qDebug() << "PDF Error: built without Qt Pdf / Poppler" << filePath;
    return QString();
#endif
}
