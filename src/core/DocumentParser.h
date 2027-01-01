#ifndef DOCUMENTPARSER_H
#define DOCUMENTPARSER_H

#include <QString>

class DocumentParser
{
public:
    static constexpr int kAiPdfMaxPages = 5;
    static constexpr int kAiTextMaxChars = 1800;

    static QString extractTextQString(const QString& filePath);
    static QString extractPdfText(const QString& filePath);
    /// Text for LLM analysis: PDF/office routing, page/length limits, metadata fallback.
    static QString extractTextForAi(const QString& filePath, bool *pdfMetadataOnly = nullptr);
    static QString sanitizeTextForAi(const QString& text);
    static QString truncateForAi(const QString& text, int maxChars = kAiTextMaxChars);

    /// Metadata-only descriptor for files whose content cannot be read (images,
    /// binaries, unknown types): filename, extension, MIME type, size, modified
    /// date and—for images—pixel dimensions. Used so EVERY analyzable file can be
    /// classified, even without an extractable text layer.
    static QString extractMetadataContext(const QString& filePath);

    /// Start of a text file, decoded as UTF-8, UTF-16 (with BOM) or Big5.
    /// Empty when the file cannot be opened or looks binary.
    static QString readPlainTextHead(const QString& filePath, qint64 maxBytes);

private:
    static QString parseDocx(const QString& filePath);
    static QString parseXlsx(const QString& filePath);
};

#endif // DOCUMENTPARSER_H
