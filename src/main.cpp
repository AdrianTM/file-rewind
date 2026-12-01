/**********************************************************************
 *  main.cpp
 **********************************************************************
 * Copyright (C) 2023-2026 MX Authors
 *
 * Authors: Adrian
 *          MX Linux <http://mxlinux.org>
 *
 * This is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this package. If not, see <http://www.gnu.org/licenses/>.
 **********************************************************************/

#include <QApplication>
#include <QCommandLineParser>
#include <QDebug>
#include <QIcon>
#include <QLibraryInfo>
#include <QLocale>
#include <QLoggingCategory>
#include <QTranslator>

#include <cstring>
#include <memory>
#include <unistd.h>

#include "git.h"
#include "mainwindow.h"
#include "reminder.h"

#ifndef VERSION
    #define VERSION "?.?.?.?"
#endif

namespace
{
void loadTranslations(QCoreApplication &app)
{
    static QTranslator qtTran;
    if (qtTran.load("qt_" + QLocale::system().name(), QLibraryInfo::path(QLibraryInfo::TranslationsPath))) {
        QCoreApplication::installTranslator(&qtTran);
    }
    static QTranslator qtBaseTran;
    if (qtBaseTran.load("qtbase_" + QLocale::system().name(), QLibraryInfo::path(QLibraryInfo::TranslationsPath))) {
        QCoreApplication::installTranslator(&qtBaseTran);
    }
    static QTranslator appTran;
    const QString name = QCoreApplication::applicationName() + "_" + QLocale::system().name();
    // Installed location first, then next to the program (development builds)
    if (appTran.load(name, "/usr/share/" + QCoreApplication::applicationName() + "/locale")
        || appTran.load(name, QCoreApplication::applicationDirPath())) {
        QCoreApplication::installTranslator(&appTran);
    }
    Q_UNUSED(app)
}

void setupParser(QCommandLineParser &parser, const QCommandLineOption &autoOption,
                 const QCommandLineOption &remindOption)
{
    parser.setApplicationDescription(QObject::tr(
        "Keep checkpoints of a folder and bring back earlier versions of your files.\n\nUses git underneath; if you "
        "need more options, use git directly or another git program."));
    parser.addHelpOption();
    parser.addVersionOption();
    parser.addOption(autoOption);
    parser.addOption(remindOption);
    parser.addPositionalArgument(QStringLiteral("<dir>"), QObject::tr("Folder to show when the program starts"));
}

// Used by scheduled tasks: save a checkpoint without opening a window
int autoCheckpoint(const QString &folder, const QString &store)
{
    QString message;
    if (Git::autoCheckpoint(folder, store, &message) == Git::Result::Failed) {
        qWarning().noquote() << message;
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
} // namespace

int main(int argc, char *argv[])
{
    // Scheduled checkpoints run from cron without a display
    bool headless = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strncmp(argv[i], "--auto-checkpoint", 17) == 0 || std::strcmp(argv[i], "--remind") == 0) {
            headless = true;
        }
    }

    if (getuid() == 0 && !headless) {
        qputenv("XDG_RUNTIME_DIR", "/run/user/0");
        qunsetenv("SESSION_MANAGER");
    }
    // Set Qt platform to XCB (X11) if not already set and we're in X11 environment
    if (!headless && qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) {
        if (!qEnvironmentVariableIsEmpty("DISPLAY") && qEnvironmentVariableIsEmpty("WAYLAND_DISPLAY")) {
            qputenv("QT_QPA_PLATFORM", "xcb");
        }
    }

    std::unique_ptr<QCoreApplication> app;
    if (headless) {
        app = std::make_unique<QCoreApplication>(argc, argv);
    } else {
        app = std::make_unique<QApplication>(argc, argv);
    }
    QCoreApplication::setApplicationName(QStringLiteral("restore-gui"));
    QCoreApplication::setApplicationVersion(QStringLiteral(VERSION));
    QCoreApplication::setOrganizationName(QStringLiteral("MX-Linux"));
    if (getuid() == 0) {
        qputenv("HOME", "/root");
    }
    loadTranslations(*app);

    const QCommandLineOption autoOption(QStringLiteral("auto-checkpoint"),
                                        QObject::tr("Save a checkpoint of <dir> if anything changed, then exit "
                                                    "(used for automatic checkpoints)"),
                                        QStringLiteral("dir"));
    const QCommandLineOption storeOption(QStringLiteral("store"),
                                         QObject::tr("With --auto-checkpoint: the checkpoint store the job was made "
                                                     "for (the job does nothing if the folder now uses another)"),
                                         QStringLiteral("store"));
    const QCommandLineOption remindOption(
        QStringLiteral("remind"),
        QObject::tr("Show a reminder if protected folders have changes that were not saved for a while "
                    "(started at login)"));
    QCommandLineParser parser;
    setupParser(parser, autoOption, remindOption);
    parser.addOption(storeOption);
    parser.process(*app);

    if (parser.isSet(remindOption)) {
        QLoggingCategory::setFilterRules(QStringLiteral("*.debug=false"));
        const int delay = qEnvironmentVariableIsSet("RESTORE_GUI_REMIND_DELAY")
                              ? qEnvironmentVariableIntValue("RESTORE_GUI_REMIND_DELAY")
                              : 90;
        Reminder reminder;
        return reminder.run(delay);
    }
    if (parser.isSet(autoOption)) {
        // cron mails any output to the user, so only report real problems
        QLoggingCategory::setFilterRules(QStringLiteral("*.debug=false"));
        return autoCheckpoint(parser.value(autoOption), parser.value(storeOption));
    }

    QApplication::setWindowIcon(
        QIcon::fromTheme(QApplication::applicationName(), QIcon(QStringLiteral("/usr/share/pixmaps/restore-gui.png"))));
    MainWindow window(parser);
    window.show();
    return QApplication::exec();
}
