#ifndef PATHUTILS_H
#define PATHUTILS_H

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QStandardPaths>
#include <QString>

namespace PathUtils {

#ifdef Q_OS_WIN
inline constexpr Qt::CaseSensitivity kPathCase = Qt::CaseInsensitive;
#else
inline constexpr Qt::CaseSensitivity kPathCase = Qt::CaseSensitive;
#endif

/// True when \a path is \a root or lies below it. Handles roots that end in a slash,
/// such as "D:/" or "/".
inline bool isSameOrUnder(const QString &path, const QString &root)
{
    if (path.isEmpty() || root.isEmpty())
        return false;
    const QString p = QDir::cleanPath(path);
    QString r = QDir::cleanPath(root);
    if (p.compare(r, kPathCase) == 0)
        return true;
    if (!r.endsWith(QLatin1Char('/')))
        r += QLatin1Char('/');
    return p.startsWith(r, kPathCase);
}

/// True when a path component below \a root starts with a dot (.smartfile, .git, .venv).
/// Directory iterators skip these on macOS and Linux, but not on Windows.
inline bool isInDotFolder(const QString &path, const QString &root)
{
    const qsizetype from = isSameOrUnder(path, root) ? qMax<qsizetype>(0, QDir::cleanPath(root).size() - 1) : 0;
    return path.indexOf(QLatin1String("/."), from) >= 0;
}

/// Where downloaded models go. The program folder can be read-only (AppImage, Program
/// Files) or signed (.app), so models live in the per-user data folder.
inline QString modelDownloadDir()
{
    return QDir(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation))
        .filePath(QStringLiteral("models"));
}

/// Full path of an installed model file, empty if there is none.
inline QString findInstalledModel(const QString &fileName)
{
    const QString appDir = QCoreApplication::applicationDirPath();
    for (const QString &dir : {modelDownloadDir(), appDir + QStringLiteral("/assets/models"),
                               appDir + QStringLiteral("/../assets/models")}) {
        const QString path = QDir::cleanPath(dir + QLatin1Char('/') + fileName);
        if (QFile::exists(path))
            return path;
    }
    return QString();
}

} // namespace PathUtils

#endif // PATHUTILS_H
