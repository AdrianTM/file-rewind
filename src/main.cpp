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
#include <QRegularExpression>
#include <QTextStream>
#include <QTranslator>

#include <cstring>
#include <memory>
#include <unistd.h>

#include "git.h"
#include "mainwindow.h"
#include "reminder.h"
#include "schedule.h"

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
        "Save folder checkpoints automatically and bring back earlier versions of your files.\n\nUses git underneath; if you "
        "need more options, use git directly or another git program."));
    parser.addHelpOption();
    parser.addVersionOption();
    parser.addOption(autoOption);
    parser.addOption(remindOption);
    parser.addPositionalArgument(QStringLiteral("<dir>"), QObject::tr("Folder to show when the program starts"));
}

// Run as root by the privileged helper (scripts/helper) for system folders: records or applies file
// metadata, deriving everything from the trusted store and the folder (the same checks as scheduled
// runs as root). Arguments:
//   record STORE FOLDER [PATH...]
//   apply  STORE FOLDER TARGET SAFETY whole|files [PATH...]   (prints what it withheld)
//   check  STORE FOLDER TARGET SAFETY whole|files [PATH...]   (can the restore be done exactly?)
int internalMetadata(const QStringList &args)
{
    const bool testMode = !Cmd::isRoot() && qEnvironmentVariableIsEmpty("PKEXEC_UID")
                          && !qEnvironmentVariableIsEmpty("FILE_REWIND_HELPER_TEST_ROOT");
    if (!Cmd::isRoot() && !testMode) {
        qWarning("only for the privileged helper");
        return 3;
    }
    if (testMode) { // the helper's test locations, the test user standing in for root
        Git::setStoreRootsForTesting({}, qEnvironmentVariable("FILE_REWIND_HELPER_TEST_ROOT")
                                             + QStringLiteral("/var-lib-file-rewind"));
        Git::setActAsRootForTesting(int(getuid()));
    }
    static const QRegularExpression hex(QStringLiteral("^[0-9a-f]{40}$"));
    static const QRegularExpression holder(QStringLiteral("^[0-9]+:[0-9]+$"));
    const bool record = args.size() >= 3 && args.at(0) == QLatin1String("record");
    // check|restore|apply STORE FOLDER HOLDER TARGET SAFETY whole|files PATH...: one restore, for the
    // lock holder the helper verified
    const QString step = args.value(0);
    const bool restoreStep = args.size() >= 7
                             && (step == QLatin1String("check") || step == QLatin1String("restore")
                                 || step == QLatin1String("apply"))
                             && holder.match(args.at(3)).hasMatch() && hex.match(args.at(4)).hasMatch()
                             && hex.match(args.at(5)).hasMatch()
                             // whole: no paths; files: at least one
                             && ((args.at(6) == QLatin1String("whole") && args.size() == 7)
                                 || (args.at(6) == QLatin1String("files") && args.size() > 7));
    // exclude|unexclude STORE FOLDER PATH (an undo reads what to take back from the store)
    const bool exclude = step == QLatin1String("exclude") && args.size() == 4;
    const bool unexclude = step == QLatin1String("unexclude") && args.size() == 4;
    if (!record && !restoreStep && !exclude && !unexclude) {
        qWarning("usage");
        return 3;
    }
    const QString refusal = Git::folderEligibilityError(args.at(2));
    if (!refusal.isEmpty()) {
        qWarning().noquote() << refusal;
        return 3;
    }
    Git git(args.at(2));
    if (git.gitDir() != args.at(1) || !git.runsAsRoot() || !git.untrustedReason().isEmpty()) {
        qWarning().noquote() << (git.untrustedReason().isEmpty() ? QStringLiteral("store does not match the folder")
                                                                  : git.untrustedReason());
        return 3;
    }
    bool ok = false;
    if (exclude) {
        ok = git.excludeFileHere(args.at(3));
    } else if (unexclude) {
        ok = git.undoExclusionHere(args.at(3));
    } else if (record) {
        ok = git.recordMetadataHere(args.mid(3));
    } else {
        git.setLockHolder(args.at(3));
        const QString &target = args.at(4);
        const QString &safety = args.at(5);
        const bool whole = args.at(6) == QLatin1String("whole");
        const QStringList files = args.mid(7);
        ok = step == QLatin1String("check")     ? git.checkPrivateCreationHere(target, safety, files, whole)
             : step == QLatin1String("restore") ? git.restoreCheckoutHere(target, safety, files, whole)
                                                : git.applyMetadataHere(target, safety, files, whole);
    }
    if (!ok) {
        qWarning().noquote() << git.lastError();
        return 1;
    }
    if (!git.lastWarning().isEmpty()) {
        QTextStream(stdout) << git.lastWarning() << '\n';
    }
    return 0;
}
} // namespace

int main(int argc, char *argv[])
{
    if (argc >= 2 && std::strcmp(argv[1], "--internal-metadata") == 0) {
        const QCoreApplication app(argc, argv);
        QCoreApplication::setApplicationName(QStringLiteral("file-rewind"));
        QLoggingCategory::setFilterRules(QStringLiteral("*.debug=false"));
        return internalMetadata(QCoreApplication::arguments().mid(2));
    }

    // Scheduled checkpoints run from cron without a display
    bool headless = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strncmp(argv[i], "--auto-checkpoint", 17) == 0 || std::strcmp(argv[i], "--remind") == 0
            || std::strcmp(argv[i], "--daily") == 0) {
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
    QCoreApplication::setApplicationName(QStringLiteral("file-rewind"));
    QCoreApplication::setApplicationVersion(QStringLiteral(VERSION));
    QCoreApplication::setOrganizationName(QStringLiteral("MX-Linux"));
    if (getuid() == 0) {
        qputenv("HOME", "/root");
    }
    if (!headless) {
        QApplication::setApplicationDisplayName(QStringLiteral("File Rewind"));
        QApplication::setDesktopFileName(QStringLiteral("file-rewind"));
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
        QObject::tr("At login, show a reminder if a protected folder has unsaved changes and its last checkpoint "
                    "is at least a week old"));
    QCommandLineParser parser;
    setupParser(parser, autoOption, remindOption);
    parser.addOption(storeOption);
    const QCommandLineOption dailyOption(QStringLiteral("daily"),
        QObject::tr("Run a due daily checkpoint (requires --auto-checkpoint and --store)"));
    parser.addOption(dailyOption);
    parser.process(*app);

    if (parser.isSet(dailyOption)) {
        QLoggingCategory::setFilterRules(QStringLiteral("*.debug=false"));
        return Schedule::runCheckpoint(parser.value(autoOption), parser.value(storeOption), true);
    }
    if (parser.isSet(remindOption)) {
        QLoggingCategory::setFilterRules(QStringLiteral("*.debug=false"));
        const int delay = qEnvironmentVariableIsSet("FILE_REWIND_REMIND_DELAY")
                              ? qEnvironmentVariableIntValue("FILE_REWIND_REMIND_DELAY")
                              : 90;
        Reminder reminder;
        return reminder.run(delay);
    }
    if (parser.isSet(autoOption)) {
        // cron mails any output to the user, so only report real problems
        QLoggingCategory::setFilterRules(QStringLiteral("*.debug=false"));
        return Schedule::runCheckpoint(parser.value(autoOption), parser.value(storeOption), false);
    }

    QApplication::setWindowIcon(
        QIcon::fromTheme(QApplication::applicationName(), QIcon(QStringLiteral("/usr/share/pixmaps/file-rewind.png"))));
    MainWindow window(parser);
    window.show();
    return QApplication::exec();
}
