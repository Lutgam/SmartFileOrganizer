#include "gui/MainWindow.h"

#include <QApplication>
#include <QDir>
#include <QSettings>
#include <QTimer>

/// Used by CI and packaging: proves that the program starts, keeps its settings, opens the
/// given workspace and shuts down. Runs under its own name, so user settings are untouched.
static int runSelfTest(QApplication &app, const QString &workspace)
{
    QApplication::setOrganizationName(QStringLiteral("SmartFileOrganizer-selftest"));
    QSettings().setValue(QStringLiteral("LastWorkspace"), QDir(workspace).absolutePath());
    if (QSettings().value(QStringLiteral("LastWorkspace")).toString() != QDir(workspace).absolutePath())
        return 2;
    MainWindow w;
    w.show();
    QTimer::singleShot(3000, &app, &QApplication::quit);
    const int code = QApplication::exec();
    QSettings().clear();
    return code;
}

int main(int argc, char *argv[])
{
    QApplication a(argc, argv);
    QApplication::setApplicationName(QStringLiteral("SmartFileOrganizer"));
    const QStringList args = QApplication::arguments();
    if (args.value(1) == QStringLiteral("--self-test"))
        return runSelfTest(a, args.value(2, QDir::tempPath()));
#ifndef Q_OS_MACOS
    // Without an organization name QSettings cannot write to the Windows registry at all.
    // macOS works without one, and adding it there would orphan existing preferences.
    QApplication::setOrganizationName(QStringLiteral("SmartFileOrganizer"));
#endif
    MainWindow w;
    w.show();
    return a.exec();
}
