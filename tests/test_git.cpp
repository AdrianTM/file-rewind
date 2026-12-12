// Tests for the checkpoint store (src/git.cpp). Build with -DBUILD_TESTING=ON, run with ctest.
#include <QFile>
#include <QCheckBox>
#include <QComboBox>
#include <QLabel>
#include "widgets.h"
#include <QCommandLineParser>
#include <QCryptographicHash>
#include <QDesktopServices>
#include <QListWidget>
#include <QLockFile>
#include <QMenu>
#include <QMessageBox>
#include <QProcess>
#include <QScopeGuard>
#include <QPushButton>
#include <QTemporaryDir>
#include <QTimer>
#include <QTreeWidget>
#include <QtTest>

#include <algorithm>
#include <ctime>
#include <fcntl.h>
#include <future>
#include <signal.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

#include "git.h"
#include "mainwindow.h"
#include "cmd.h"
#include "reminder.h"
#include "schedule.h"

namespace
{
void writeFile(const QString &path, const QByteArray &content)
{
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    file.write(content);
}

QByteArray readFile(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

// A file whose name is raw bytes (not necessarily valid UTF-8)
void writeRawName(const QByteArray &path, const QByteArray &content)
{
    const int fd = ::open(path.constData(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    QVERIFY(fd >= 0);
    QCOMPARE(::write(fd, content.constData(), size_t(content.size())), ssize_t(content.size()));
    ::close(fd);
}

QByteArray readRawName(const QByteArray &path)
{
    QByteArray content(64, '\0');
    const int fd = ::open(path.constData(), O_RDONLY);
    if (fd < 0) {
        return {};
    }
    const ssize_t n = ::read(fd, content.data(), size_t(content.size()));
    ::close(fd);
    return content.left(n < 0 ? 0 : n);
}

QByteArray runGit(const QString &dir, const QStringList &args)
{
    QProcess git;
    git.setWorkingDirectory(dir);
    git.start(QStringLiteral("git"), QStringList {"-c", "user.name=t", "-c", "user.email=t@t"} + args);
    git.waitForFinished();
    return git.readAllStandardOutput();
}

// Every test gets its own repository inside its temporary folder (the in-folder
// storage), so nothing touches a shared checkpoint store, even when run as root.
void initRepo(const QString &dir)
{
    runGit(dir, {"init", "-q"});
    runGit(dir, {"config", "core.excludesFile", "/dev/null"}); // only the test's own ignore rules apply
    QVERIFY(QFileInfo(dir + "/.git").isDir());
}
} // namespace

// Sets an environment variable for one scope, then puts back what was there (set or not)
class EnvOverride
{
public:
    EnvOverride(const char *name, const QByteArray &value)
        : name(name), wasSet(qEnvironmentVariableIsSet(name)), previous(qgetenv(name))
    {
        qputenv(name, value);
    }
    ~EnvOverride()
    {
        if (wasSet) {
            qputenv(name, previous);
        } else {
            qunsetenv(name);
        }
    }
    EnvOverride(const EnvOverride &) = delete;
    EnvOverride &operator=(const EnvOverride &) = delete;

private:
    const char *name;
    bool wasSet;
    QByteArray previous;
};

// Keep window tests away from the user's settings, data and scheduled jobs.
class WindowEnvironment
{
    QTemporaryDir home;
    EnvOverride testHome {"HOME", QFile::encodeName(home.path())};
    EnvOverride testData {"XDG_DATA_HOME", QFile::encodeName(home.filePath("data"))};

public:
    bool init()
    {
        QFile cron(home.filePath("crontab"));
        const QByteArray stub("#!/bin/sh\nexit 0\n");
        if (!home.isValid() || !cron.open(QIODevice::WriteOnly) || cron.write(stub) != stub.size()
            || !cron.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner)) {
            return false;
        }
        Schedule::setSystemCronFileForTesting(home.filePath("system-crontab"));
        Schedule::setUserCrontabForTesting(cron.fileName());
        return true;
    }
    ~WindowEnvironment()
    {
        Schedule::setUserCrontabForTesting({});
        Schedule::setSystemCronFileForTesting({});
    }
};

class PreviewViewer : public QObject
{
    Q_OBJECT
public:
    QStringList paths;
public slots:
    void open(const QUrl &url) { paths << url.toLocalFile(); }
};

// Adds an ignore rule to a folder's checkpoint store (central or in-folder)
void ignore(const Git &git, const QByteArray &pattern)
{
    QFile file(git.gitDir() + "/info/exclude");
    QVERIFY(file.open(QIODevice::Append));
    file.write(pattern);
}

class TestGit : public QObject
{
    Q_OBJECT
    // Work trees must be in an eligible location; /tmp itself is excluded by the application.
    static QString temporaryRoot()
    {
        const QString path = QDir::tempPath();
        return QDir(Git::folderEligibilityError(path).isEmpty() ? path : QStringLiteral("/var/tmp"))
            .filePath(QStringLiteral("file-rewind-test-XXXXXX"));
    }
    QTemporaryDir roots {temporaryRoot()};
    EnvOverride tempLocation {"TMPDIR", QFile::encodeName(roots.path())};

public:
    static void initMain()
    {
        static QTemporaryDir desktop;
        if (!desktop.isValid()) {
            qFatal("Could not create the temporary Qt runtime directory");
        }
        qputenv("QT_QPA_PLATFORM", "offscreen");
        qputenv("XDG_RUNTIME_DIR", QFile::encodeName(desktop.path()));
        qputenv("XDG_CACHE_HOME", QFile::encodeName(desktop.filePath("cache")));
    }

private slots:
    void initTestCase()
    {
        // Stores and lock files live in a temporary folder, for any user (including root)
        QVERIFY(roots.isValid());
        ::umask(022); // new files would be 0644: metadata must put the real modes back
        Git::setStoreRootsForTesting(roots.path() + "/user", roots.path() + "/system");
        QCoreApplication::setOrganizationName("file-rewind-tests");
        QSettings::setPath(QSettings::NativeFormat, QSettings::UserScope, roots.filePath("settings"));
        QSettings::setPath(QSettings::NativeFormat, QSettings::SystemScope, roots.filePath("system-settings"));
    }

    void translationRefreshKeepsCatalogs_data()
    {
        QTest::addColumn<bool>("desktop");
        QTest::newRow("Qt") << false;
        QTest::newRow("desktop") << true;
    }

    void translationRefreshKeepsCatalogs()
    {
        QFETCH(bool, desktop);
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QString project = tmp.filePath("working copy/file-rewind");
        const QString dir = desktop ? "/translations-desktop-file" : "/translations";
        const QString prefix = desktop ? "po/file-rewind-desktop_" : "file-rewind_";
        const QString suffix = desktop ? ".po" : ".ts";
        const QString german = prefix + "de" + suffix;
        const QString italian = prefix + "it" + suffix;
        const QString spanish = prefix + "es" + suffix;
        const QString catalogDir = project + dir + "/";
        const QString tools = tmp.filePath("bin");
        QVERIFY(QDir().mkpath(tools));
        QVERIFY(QDir().mkpath(catalogDir + (desktop ? "po" : ".")));
        QVERIFY(QDir().mkpath(project + "/scripts"));
        QVERIFY(QFile::copy(QStringLiteral(SOURCE_DIR) + dir + "/get_translations", catalogDir + "get_translations"));
        QVERIFY(QFile::copy(QStringLiteral(SOURCE_DIR "/scripts/refresh-translations"),
                            project + "/scripts/refresh-translations"));
        writeFile(catalogDir + german, "old German");
        writeFile(catalogDir + italian, "keep Italian");
        const QString readme = QFileInfo(catalogDir + italian).absolutePath() + "/README";
        writeFile(readme, "catalog notes");
        if (!desktop) {
            writeFile(catalogDir + "file-rewind_en.ts", "original English");
        }

        auto env = QProcessEnvironment::systemEnvironment();
        env.insert("HOME", tmp.path());
        env.insert("PATH", tools);
        QVERIFY(QFile::link("/bin/bash", tools + "/bash"));
        QVERIFY(QFile::link("/usr/bin/dirname", tools + "/dirname"));
        auto refresh = [&] { return Cmd::run("/bin/bash", {catalogDir + "get_translations"}, {}, tmp.path(), &env); };
        QVERIFY(refresh().err.contains("client (tx) is missing"));
        QCOMPARE(readFile(catalogDir + german), "old German");

        env.insert("PATH", tools + ":/usr/bin:/bin");
        env.insert("CATALOG", german);
        env.insert("NEW_CATALOG", spanish);
        env.insert("STALE_NAME", QFileInfo(italian).fileName());
        const QString filter = (desktop ? prefix : "./" + prefix) + "<lang>" + suffix;
        env.insert("FILTER", filter);
        QVERIFY(QDir().mkpath(catalogDir + ".tx"));
        const QByteArray config = "[o:anticapitalista:p:antix-development:r:"
            + QByteArray(desktop ? "file-rewind-desktop" : "file-rewind") + "]\nfile_filter = "
            + QFile::encodeName(catalogDir + filter) + "\ntrans.de = "
            + QFile::encodeName(catalogDir + german) + "\nminimum_perc = 42\n";
        writeFile(catalogDir + ".tx/config", config);
        writeFile(tools + "/tx", "#!/bin/sh\n"
                  "grep -Fxq \"file_filter = $FILTER\" .tx/config || exit 1\n"
                  "grep -Fxq 'minimum_perc = 42' .tx/config || exit 1\n"
                  "if grep -q '^trans.de' .tx/config; then exit 1; fi\n"
                  "test \"$RESULT\" != empty || exit 0\n"
                  "printf 'new German' > \"$CATALOG\"\n"
                  "printf 'new Spanish' > \"$NEW_CATALOG\"\n"
                  "test \"$RESULT\" != failure\n");
        writeFile(tools + "/lupdate", "#!/bin/bash\nprintf ' updated' >> \"${!#}\"\n"
                                      "test \"$RESULT\" != lupdate-failure\n");
        QVERIFY(QFile::setPermissions(tools + "/tx", QFile::ReadOwner | QFile::ExeOwner));
        QVERIFY(QFile::setPermissions(tools + "/lupdate", QFile::ReadOwner | QFile::ExeOwner));
        // Fail once the replacements are in place and the obsolete catalog is being removed.
        writeFile(tools + "/mv", "#!/bin/sh\n"
                  "if [ \"$RESULT\" = publish-failure ] && [ \"${3##*/}\" = \"$STALE_NAME\" ]; then exit 1; fi\n"
                  "exec /bin/mv \"$@\"\n");
        QVERIFY(QFile::setPermissions(tools + "/mv", QFile::ReadOwner | QFile::ExeOwner));
        QStringList failures {"failure", "empty", "publish-failure"};
        if (!desktop) {
            failures << "lupdate-failure";
        }
        for (const QString &result : failures) {
            env.insert("RESULT", result);
            QVERIFY(!refresh().ok());
            QCOMPARE(readFile(catalogDir + german), "old German");
            QCOMPARE(readFile(catalogDir + italian), "keep Italian");
            QVERIFY(!QFileInfo::exists(catalogDir + spanish));
            if (!desktop) {
                QCOMPARE(readFile(catalogDir + "file-rewind_en.ts"), "original English");
            }
        }

        env.insert("RESULT", "success");
        const auto result = refresh();
        QVERIFY2(result.ok(), result.err.constData());
        QCOMPARE(readFile(catalogDir + german), "new German");
        QCOMPARE(readFile(catalogDir + spanish), "new Spanish");
        QVERIFY(!QFileInfo::exists(catalogDir + italian));
        QCOMPARE(readFile(readme), "catalog notes");
        QCOMPARE(readFile(catalogDir + ".tx/config"), config);
        if (!desktop) {
            QCOMPARE(readFile(catalogDir + "file-rewind_en.ts"), "original English updated");
        }
    }

    void reminderUsesLatestCheckpointAge()
    {
        QTemporaryDir folder, stores;
        QVERIFY(folder.isValid() && stores.isValid());
        Git::setStoreRootsForTesting(stores.filePath("user"), stores.filePath("system"));
        Git git(folder.path());
        const QString file = folder.filePath("notes");
        writeFile(file, "saved");
        const QByteArray firstDate("2026-03-01T12:00:00Z");
        const QDateTime first = QDateTime::fromString(QString::fromLatin1(firstDate), Qt::ISODate);
        {
            const EnvOverride date("GIT_AUTHOR_DATE", firstDate);
            QCOMPARE(git.createCheckpoint("first"), Git::Result::Created);
        }

        constexpr int day = 24 * 60 * 60;
        const QDateTime login = first.addSecs(30 * day);
        QVERIFY(Reminder::findStaleFolders(login).isEmpty()); // An old, clean folder.
        writeFile(file, "just edited");
        QVERIFY(Reminder::findStaleFolders(first.addSecs(7 * day - 1)).isEmpty());
        const auto boundary = Reminder::findStaleFolders(first.addSecs(7 * day));
        QCOMPARE(boundary.size(), 1);
        QCOMPARE(boundary.first().path, folder.path());
        QCOMPARE(boundary.first().days, 7);
        const auto afterEdit = Reminder::findStaleFolders(login);
        QCOMPARE(afterEdit.size(), 1);
        QCOMPARE(afterEdit.first().changes, 1);
        QCOMPARE(afterEdit.first().days, 30);

        const EnvOverride date("GIT_AUTHOR_DATE", login.toString(Qt::ISODate).toLatin1());
        QCOMPARE(git.createCheckpoint("second"), Git::Result::Created);
        writeFile(file, "changed again");
        QVERIFY(Reminder::findStaleFolders(login).isEmpty());
    }

    void checkedFilesBelongToTheirFolder()
    {
        WindowEnvironment environment;
        QVERIFY(environment.init());
        QTemporaryDir first, second, unprotected;
        for (const QString &folder : {first.path(), second.path()}) {
            writeFile(folder + "/notes", "saved");
            QCOMPARE(Git(folder).createCheckpoint("one"), Git::Result::Created);
            writeFile(folder + "/notes", "changed");
        }
        QCommandLineParser parser;
        parser.process(QStringList {"test", first.path()});
        MainWindow window(parser);
        QCOMPARE(window.changesTree->topLevelItemCount(), 1);
        window.changesTree->topLevelItem(0)->setCheckState(0, Qt::Checked);
        window.refresh();
        QCOMPARE(window.checkedFiles(), QStringList {"notes"});
        QVERIFY(window.openFolder(first.path() + "/."));
        QCOMPARE(window.checkedFiles(), QStringList {"notes"});
        QVERIFY(window.pushRestoreFiles->isEnabled());
        QVERIFY(window.openFolder(second.path()));
        QCOMPARE(window.changesTree->topLevelItemCount(), 1);
        QCOMPARE(window.changesTree->topLevelItem(0)->text(0), QString("notes"));
        QVERIFY(window.checkedFiles().isEmpty());
        QVERIFY(!window.pushRestoreFiles->isEnabled());

        // A folder without history doesn't rebuild the change list. Returning still starts fresh.
        window.changesTree->topLevelItem(0)->setCheckState(0, Qt::Checked);
        QVERIFY(window.openFolder(unprotected.path()));
        QVERIFY(window.openFolder(second.path()));
        QVERIFY(window.checkedFiles().isEmpty());
        QVERIFY(!window.pushRestoreFiles->isEnabled());
    }

    void timelineArrowKeysSkipHeadings()
    {
        WindowEnvironment environment;
        QVERIFY(environment.init());
        QTemporaryDir dir;
        Git git(dir.path());
        writeFile(dir.filePath("notes"), "old");
        {
            const auto lastYear = QDateTime::currentDateTime().addYears(-1);
            const EnvOverride earlier("GIT_AUTHOR_DATE", lastYear.toString(Qt::ISODate).toLatin1());
            QCOMPARE(git.createCheckpoint("earlier"), Git::Result::Created);
        }
        writeFile(dir.filePath("notes"), "new");
        QCOMPARE(git.createCheckpoint("latest"), Git::Result::Created);
        QCommandLineParser parser;
        parser.process(QStringList {"test", dir.path()});
        MainWindow window(parser);
        window.show();
        QListWidget *timeline = window.timeline;
        timeline->setFocus();
        QCOMPARE(timeline->count(), 5); // Now, heading, latest, heading, earlier
        QVERIFY(window.nowSelected());
        QTest::keyClick(timeline, Qt::Key_Down);
        QCOMPARE(timeline->currentRow(), 2);
        QTest::keyClick(timeline, Qt::Key_Down);
        QCOMPARE(timeline->currentRow(), 4);
        QTest::keyClick(timeline, Qt::Key_Up);
        QCOMPARE(timeline->currentRow(), 2);
        QTest::keyClick(timeline, Qt::Key_Up);
        QVERIFY(window.nowSelected());

        // Skipping a heading must not dim its label or break the colour of the timeline line.
        QPalette palette = timeline->palette();
        palette.setColor(QPalette::Disabled, QPalette::Text, Qt::red);
        timeline->setPalette(palette);
        auto *heading = timeline->item(1);
        const QRect rect = timeline->visualItemRect(heading);
        QVERIFY(rect.isValid());
        const QImage rendered = timeline->viewport()->grab(rect).toImage();
        heading->setFlags(Qt::ItemIsEnabled);
        QCOMPARE(rendered, timeline->viewport()->grab(rect).toImage());
    }

    void historyReadFailureDisablesFirstCheckpoint_data()
    {
        QTest::addColumn<bool>("throughHelper");
        QTest::newRow("personal folder") << false;
        QTest::newRow("system folder") << true;
    }

    void historyReadFailureDisablesFirstCheckpoint()
    {
        WindowEnvironment environment;
        QVERIFY(environment.init());
        QFETCH(bool, throughHelper);
        QTemporaryDir dir, helperRoot;
        if (throughHelper && !useHelper(helperRoot)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        QCommandLineParser parser;
        parser.process(QStringList {"test", dir.path()});
        MainWindow window(parser);
        QVERIFY(window.pushFirstCheckpoint->isEnabled()); // no store
        if (!throughHelper && !Cmd::isRoot()) {
            QVERIFY(QDir().mkpath(window.git.gitDir())); // failed first init, still retryable
            window.refresh();
            QVERIFY(window.pushFirstCheckpoint->isEnabled());
        }
        QVERIFY(window.git.ensureRepo());
        window.refresh();
        QVERIFY(window.pushFirstCheckpoint->isEnabled()); // unborn HEAD
        writeFile(dir.filePath("notes"), "saved");
        QCOMPARE(window.git.createCheckpoint("base"), Git::Result::Created);
        const QString head = window.git.gitDir() + "/HEAD";
        const QByteArray original = readFile(head);
        writeFile(head, QByteArray(40, '1') + '\n'); // references a missing commit
        window.refresh();
        QCOMPARE(window.folderState, Git::Presence::Unavailable);
        QVERIFY(!window.pushFirstCheckpoint->isEnabled());
        QVERIFY(!window.git.lastError().isEmpty());
        writeFile(head, original);
        window.refresh();
        QCOMPARE(window.checkpointList.size(), 1);
    }

    void createdCheckpointSurvivesEmptyRefresh()
    {
        WindowEnvironment environment;
        QVERIFY(environment.init());
        QTemporaryDir dir;
        const QString folder = dir.filePath("work");
        QVERIFY(QDir().mkdir(folder));
        writeFile(folder + "/notes", "old");
        Git git(folder);
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        writeFile(folder + "/notes", "new");
        QCommandLineParser parser;
        parser.process(QStringList {"test", folder});
        MainWindow window(parser);
        window.timeline->setCurrentRow(window.timeline->count() - 1);
        // Returning to Now happens after the checkpoint is written, just before refresh.
        connect(window.timeline, &QListWidget::currentRowChanged, &window, [&](int row) {
            if (row == 0) {
                QVERIFY(QDir().rename(folder, dir.filePath("moved")));
                QVERIFY(QFile::link("/tmp", folder));
            }
        });
        QTimer::singleShot(0, [] { qobject_cast<QDialog *>(QApplication::activeModalWidget())->accept(); });
        window.createCheckpoint();
        QVERIFY(window.checkpointList.isEmpty());
        QVERIFY(window.git.folder().isEmpty());
        QCOMPARE(runGit(dir.path(), {"--git-dir=" + git.gitDir(), "show", "HEAD:notes"}), QByteArray("new"));
    }

    void restoreFailureKeepsOriginalDiagnostic_data()
    {
        QTest::addColumn<bool>("cancelled");
        QTest::newRow("password dismissed") << true;
        QTest::newRow("lock failed") << false;
    }

    void restoreFailureKeepsOriginalDiagnostic()
    {
        QFETCH(bool, cancelled);
        WindowEnvironment environment;
        QVERIFY(environment.init());
        QTemporaryDir dir, helperRoot;
        if (!useHelper(helperRoot)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        writeFile(dir.filePath("notes"), "old");
        QCOMPARE(Git(dir.path()).createCheckpoint("base"), Git::Result::Created);
        QCommandLineParser parser;
        parser.process(QStringList {"test", dir.path()});
        MainWindow window(parser);
        const Checkpoint target = window.checkpointList.first();
        const QString helper = helperRoot.filePath("refuse");
        writeFile(helper, QByteArray("echo \"$1\" >> \"$0.calls\"\necho 'helper refused' >&2\nexit ")
                              + (cancelled ? "126\n" : "3\n"));
        Cmd::setHelperForTesting(helper);
        QStringList details;
        QTimer dismiss;
        connect(&dismiss, &QTimer::timeout, [&] {
            if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
                details << box->detailedText();
                box->accept();
            }
        });
        dismiss.start(10);
        window.runRestoreFiles(target, {"notes"});
        if (cancelled) {
            QCOMPARE(readFile(helper + ".calls"), QByteArray("lock\n"));
            QVERIFY(details.isEmpty());
            const auto labels = window.notification->findChildren<QLabel *>();
            QVERIFY(std::any_of(labels.cbegin(), labels.cend(), [](const QLabel *label) {
                return label->text().contains("administrator password is needed");
            }));
        } else {
            QCOMPARE(readFile(helper + ".calls"), QByteArray("lock\nfolder-state\n"));
            QCOMPARE(details.size(), 1);
            QVERIFY(details.first().contains("busy with this folder"));
        }
    }

    void compareActivationMatchesButton()
    {
        WindowEnvironment environment;
        QVERIFY(environment.init());
        QTemporaryDir dir;
        writeFile(dir.filePath("notes"), "old");
        QCOMPARE(Git(dir.path()).createCheckpoint("base"), Git::Result::Created);
        writeFile(dir.filePath("notes"), "new");
        setMode(dir.path(), 0750);
        QCommandLineParser parser;
        parser.process(QStringList {"test", dir.path()});
        MainWindow window(parser);
        QCOMPARE(window.changesTree->topLevelItemCount(), 2);

        QStringList dialogs;
        QTimer dismiss;
        connect(&dismiss, &QTimer::timeout, [&] {
            if (auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget())) {
                dialogs << dialog->windowTitle();
                dialog->accept();
            }
        });
        dismiss.start(10);
        for (int i = 0; i < window.changesTree->topLevelItemCount(); ++i) {
            auto *row = window.changesTree->topLevelItem(i);
            window.changesTree->setCurrentItem(row);
            const bool contentChanged = window.currentChange()->path == "notes";
            QCOMPARE(window.pushCompare->isEnabled(), contentChanged);
            dialogs.clear();
            window.changesTree->itemActivated(row, 0);
            QCOMPARE(dialogs, contentChanged ? QStringList {"Compare notes"} : QStringList {});
        }
    }

    void previewsKeepTheirRelativePaths()
    {
        WindowEnvironment environment;
        QVERIFY(environment.init());
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkdir("draft"));
        QVERIFY(QDir(dir.path()).mkdir("final"));
        writeFile(dir.filePath("draft/report.txt"), "draft");
        writeFile(dir.filePath("final/report.txt"), "final");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QCommandLineParser parser;
        parser.process(QStringList {"test", dir.path()});
        MainWindow window(parser);
        PreviewViewer viewer;
        QDesktopServices::setUrlHandler("file", &viewer, "open");
        const auto resetViewer = qScopeGuard([] { QDesktopServices::unsetUrlHandler("file"); });
        window.openVersion(one, "draft/report.txt");
        window.openVersion(one, "final/report.txt");
        QCOMPARE(viewer.paths.size(), 2);
        QVERIFY(viewer.paths.first().endsWith("/draft/report.txt"));
        QVERIFY(viewer.paths.last().endsWith("/final/report.txt"));
        QCOMPARE(readFile(viewer.paths.first()), QByteArray("draft"));
        QCOMPARE(readFile(viewer.paths.last()), QByteArray("final"));

        // A failed extraction must not launch a viewer or disturb either earlier preview.
        QTimer closeWarning;
        int warnings = 0;
        connect(&closeWarning, &QTimer::timeout, [&] {
            if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
                ++warnings;
                box->accept();
            }
        });
        closeWarning.start(10);
        window.openVersion(one, "final/missing.txt");
        window.openVersion(one, "draft/report.txt/blocked"); // parent is already a regular file
        QCOMPARE(warnings, 2);
        QCOMPARE(viewer.paths.size(), 2);
        QCOMPARE(readFile(viewer.paths.first()), QByteArray("draft"));
        QCOMPARE(readFile(viewer.paths.last()), QByteArray("final"));
    }

    void historicalFilenamesKeepWhitespace_data()
    {
        QTest::addColumn<bool>("system");
        QTest::newRow("personal") << false;
        QTest::newRow("system folder") << true;
    }

    void historicalFilenamesKeepWhitespace()
    {
        QFETCH(bool, system);
        QTemporaryDir dir, helperRoot;
        if (system && !useHelper(helperRoot)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        const QString plain = QStringLiteral("report");
        const QString padded = QStringLiteral(" report ");
        const QStringList names {plain, padded, QStringLiteral("\treport\n"), QStringLiteral(" \t ")};
        for (const QString &name : names) {
            writeFile(dir.filePath(name), "saved:" + name.toUtf8());
        }
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QVERIFY(QFile::remove(dir.filePath(padded)));
        writeFile(dir.filePath(plain), "edited");
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Created);

        const QStringList listed = git.filesEverSaved();
        QCOMPARE(listed.size(), names.size());
        for (const QString &name : names) {
            QVERIFY2(listed.contains(name), qPrintable(name));
            const auto versions = git.fileHistory(name);
            QCOMPARE(versions.size(), name == plain || name == padded ? 2 : 1);
            QCOMPARE(versions.last().checkpoint.id, one.id);
            QCOMPARE(versions.last().change, FileChange::Kind::Added);
            if (versions.size() == 2) {
                QCOMPARE(versions.first().change, name == padded ? FileChange::Kind::Deleted : FileChange::Kind::Modified);
            }
            bool read = false;
            QCOMPARE(git.fileContent(versions.last().checkpoint.id, name, &read), "saved:" + name.toUtf8());
            QVERIFY(read);
        }
    }

    // Confirm deletion through the window and capture any warning, including its details.
    static QString confirmDeletion(MainWindow &window)
    {
        QTimer answer;
        QString warning;
        connect(&answer, &QTimer::timeout, [&] {
            auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (!box) {
                return;
            }
            for (auto *button : box->buttons()) {
                if (box->buttonRole(button) == QMessageBox::DestructiveRole) {
                    button->click();
                    return;
                }
            }
            warning = box->text() + '\n' + box->detailedText();
            box->accept();
        });
        answer.start(5);
        window.deleteAllCheckpoints();
        return warning;
    }

    void firstCheckpointDailyChoice_data()
    {
        QTest::addColumn<QString>("choice");
        QTest::newRow("default on") << "on";
        QTest::newRow("opt out") << "off";
        QTest::newRow("scheduler unavailable") << "fail";
    }
    void firstCheckpointDailyChoice()
    {
        if (Cmd::isRoot()) {
            QSKIP("personal schedules");
        }
        QFETCH(QString, choice);
        WindowEnvironment environment;
        QVERIFY(environment.init());
        QTemporaryDir dir, jobs;
        const QString tab = jobs.filePath("table");
        writeFile(tab, "");
        const EnvOverride testTable("FILE_REWIND_TEST_TABLE", QFile::encodeName(tab));
        const QString cron = jobs.filePath("crontab");
        writeFile(cron, "#!/bin/sh\nif [ \"$1\" = -l ]; then cat \"$FILE_REWIND_TEST_TABLE\"; else cat > \"$FILE_REWIND_TEST_TABLE\"; fi\n");
        setMode(cron, choice == "fail" ? 0600 : 0700);
        Schedule::setUserCrontabForTesting(cron);
        writeFile(dir.filePath("notes"), "first");
        QCommandLineParser parser;
        parser.process(QStringList {"test", dir.path()});
        MainWindow window(parser);
        QVERIFY(window.checkDaily->isChecked());
        if (choice == "off") {
            window.checkDaily->setChecked(false);
        }
        window.createFirstCheckpoint();
        QCOMPARE(window.git.checkpoints().size(), 1);
        QCOMPARE(Schedule::current(dir.path(), false), choice == "on" ? Schedule::Frequency::Daily : Schedule::Frequency::Off);
        if (choice == "fail") {
            QString notice;
            for (const auto *label : window.notification->findChildren<QLabel *>()) {
                notice += label->text();
            }
            QVERIFY2(notice.contains("Daily checkpoints could not be turned on"), qPrintable(notice));
        }
        if (choice == "on") {
            QVERIFY(readFile(tab).startsWith("*/15 * * * * test ! -x "));
            QVERIFY(readFile(tab).contains(" || "));
            QVERIFY(readFile(tab).contains(" --daily --auto-checkpoint "));
            QVERIFY(Schedule::set(dir.path(), window.git.gitDir(), false, Schedule::Frequency::Off));
        }
        QVERIFY(window.openFolder(dir.path()));
        QCOMPARE(readFile(tab), "");
    }

    void dailyCheckpointCatchesUp()
    {
        if (Cmd::isRoot()) {
            QSKIP("The subprocess must use the temporary personal store root");
        }
        QTemporaryDir home, parent;
        const QString folder = parent.filePath("it's 100% $notes");
        QVERIFY(QDir().mkpath(folder));
        initRepo(folder);
        const QString store = folder + "/.git";
        const QString notes = folder + "/notes";
        auto env = QProcessEnvironment::systemEnvironment();
        env.insert("HOME", home.path());
        env.insert("XDG_DATA_HOME", home.path());
        // Keep the child around local noon, so the hourly retry fixture also works just after midnight.
        env.insert("TZ", "UTC" + QString::number(QDateTime::currentDateTimeUtc().time().hour() - 12));
        auto run = [&] {
            return Cmd::run(FILE_REWIND_BINARY, {"--daily", "--auto-checkpoint", folder, "--store", store}, {}, {}, &env);
        };
        writeFile(notes, "one");
        const auto first = run();
        QVERIFY2(first.ok(), first.err.constData());
        QCOMPARE(runGit(folder, {"show", "HEAD:notes"}), "one");
        writeFile(notes, "two");
        QVERIFY(run().ok());
        QCOMPARE(runGit(folder, {"show", "HEAD:notes"}), "one");
        const QDir spool(home.filePath("file-rewind/daily"));
        const auto stamps = spool.entryList(QDir::Files);
        QCOMPARE(stamps.size(), 1);
        const QByteArray id = QCryptographicHash::hash(folder.toUtf8() + '\0' + store.toUtf8(),
                                                       QCryptographicHash::Sha256).toHex();
        QCOMPARE(stamps.first(), QString::fromLatin1(id));
        const QString stampPath = spool.filePath(stamps.first());
        struct stat st {};
        QVERIFY(::lstat(QFile::encodeName(spool.path()).constData(), &st) == 0);
        QCOMPARE(st.st_mode & 0777U, 0700U);
        QVERIFY(::lstat(QFile::encodeName(stampPath).constData(), &st) == 0);
        QCOMPARE(st.st_mode & 0777U, 0600U);
        writeFile(stampPath, "20000101\n");
        int lockFd = -1;
        QVERIFY(tryFlock(stampPath, &lockFd));
        const auto concurrent = run();
        ::close(lockFd);
        QVERIFY(concurrent.ok());
        QVERIFY(concurrent.err.isEmpty());
        QCOMPARE(runGit(folder, {"show", "HEAD:notes"}), "one");
        QCOMPARE(readFile(stampPath), "20000101\n");
        QVERIFY(run().ok());
        QCOMPARE(runGit(folder, {"show", "HEAD:notes"}), "two");
        QCOMPARE(runGit(folder, {"rev-list", "--count", "HEAD"}).trimmed(), "2");
        QVERIFY(QDir().rename(store, parent.filePath("offline-store")));
        writeFile(notes, "three");
        writeFile(stampPath, "20000101\n");
        const auto removed = run();
        QCOMPARE(removed.exitCode, 1);
        QVERIFY(!removed.err.isEmpty());
        QVERIFY(!QFileInfo::exists(store));
        const auto backedOff = run();
        QVERIFY(backedOff.ok());
        QVERIFY(backedOff.err.isEmpty());
        auto allowRetry = [&] {
            const auto state = readFile(stampPath).split('\n');
            QCOMPARE(state.first(), "20000101"); // failures preserve the last completed date
            const auto failure = QDateTime::fromString(QString::fromLatin1(state.value(1)), Qt::ISODate);
            QVERIFY(failure.isValid());
            writeFile(stampPath, state.first() + '\n' + failure.addSecs(-3700).toString(Qt::ISODate).toLatin1() + '\n');
        };
        allowRetry();
        const auto stillMissing = run();
        QCOMPARE(stillMissing.exitCode, 1);
        QVERIFY(stillMissing.err.isEmpty());
        allowRetry();
        QVERIFY(QDir().rename(parent.filePath("offline-store"), store));
        QVERIFY(run().ok());
        QCOMPARE(runGit(folder, {"show", "HEAD:notes"}), "three");
        QCOMPARE(spool.entryList(QDir::Files), stamps);

        writeFile(folder + "/secret", "private");
        setMode(folder + "/secret", 0000);
        writeFile(notes, "four");
        writeFile(stampPath, "20000101\n");
        const auto partial = run();
        QCOMPARE(partial.exitCode, 2);
        QVERIFY(partial.err.contains("secret"));
        QCOMPARE(runGit(folder, {"show", "HEAD:notes"}), "four");
        const auto alreadySaved = run();
        QVERIFY(alreadySaved.ok());
        QVERIFY(alreadySaved.err.isEmpty());

        const QString other = home.filePath("unrelated");
        writeFile(other, "leave this alone");
        QVERIFY(QFile::remove(stampPath));
        QVERIFY(QFile::link(other, stampPath));
        QCOMPARE(run().exitCode, 1);
        QCOMPARE(readFile(other), "leave this alone");
        QVERIFY(QFile::remove(stampPath));
        QVERIFY(QDir().rmdir(spool.path()));
        QVERIFY(QFile::link(parent.path(), spool.path()));
        QCOMPARE(run().exitCode, 1);
        QVERIFY(!QFileInfo::exists(parent.filePath(stamps.first())));
    }

    void personalScheduleChangesAreSerialized()
    {
        QTemporaryDir jobs;
        const QString cron = jobs.filePath("crontab");
        writeFile(cron, R"(#!/bin/sh
case "$1" in
    -l) cat "$0.table"; sleep 0.2 ;;
    -) cat >"$0.table" ;;
    *) exit 2 ;;
esac
)");
        setMode(cron, 0700);
        writeFile(cron + ".table", "# unrelated\n");
        Schedule::setUserCrontabForTesting(cron);
        const auto reset = qScopeGuard([] { Schedule::setUserCrontabForTesting({}); });
        const auto schedule = [](const QString &folder) {
            return Schedule::set(folder, "/store", false, Schedule::Frequency::Hourly);
        };
        auto first = std::async(std::launch::async, schedule, "/first");
        QVERIFY(schedule("/second"));
        QVERIFY(first.get());
        QCOMPARE(Schedule::current("/first", false), Schedule::Frequency::Hourly);
        QCOMPARE(Schedule::current("/second", false), Schedule::Frequency::Hourly);
        QVERIFY(readFile(cron + ".table").contains("# unrelated"));
    }

    void deletionChecksPersonalSchedule_data()
    {
        QTest::addColumn<QString>("mode");
        QTest::newRow("cannot read") << QString("read-error");
        QTest::newRow("crontab ran and exited 127") << QString("exit-127");
        QTest::newRow("cannot install") << QString("write-error");
        QTest::newRow("installation silently ignored") << QString("ignored");
        QTest::newRow("cannot verify installation") << QString("verify-error");
        QTest::newRow("already off") << QString("off");
        QTest::newRow("no crontab") << QString("no-table");
        QTest::newRow("no crontab executable") << QString("missing-program");
        QTest::newRow("crontab is not executable") << QString("not-executable");
    }

    void deletionChecksPersonalSchedule()
    {
        if (getuid() == 0) {
            QSKIP("root uses system schedules");
        }
        QFETCH(QString, mode);
        WindowEnvironment environment;
        QVERIFY(environment.init());
        QTemporaryDir dir, jobs;
        const QString table = jobs.filePath("table");
        const EnvOverride testTable("RESTORE_TEST_TABLE", QFile::encodeName(table));
        const EnvOverride testMode("RESTORE_TEST_CRON_MODE", mode.toUtf8());
        writeFile(jobs.filePath("crontab"), R"(#!/bin/sh
case "$1" in
    -l)
        case "$RESTORE_TEST_CRON_MODE" in
            no-table) echo 'no crontab for tester' >&2; exit 1 ;;
            read-error) echo 'read denied' >&2; exit 1 ;;
            exit-127) echo 'read denied' >&2; exit 127 ;;
            verify-error) if test -f "$RESTORE_TEST_TABLE.written"; then echo 'verify denied' >&2; exit 1; fi ;;
        esac
        cat "$RESTORE_TEST_TABLE" ;;
    -)
        touch "$RESTORE_TEST_TABLE.written"
        case "$RESTORE_TEST_CRON_MODE" in
            write-error|off|no-table) echo 'install denied' >&2; exit 1 ;;
            ignored) cat >/dev/null ;;
            *) cat >"$RESTORE_TEST_TABLE" ;;
        esac ;;
    *) exit 2 ;;
esac
)");
        const bool noProgram = mode == "missing-program" || mode == "not-executable";
        if (mode == "missing-program") {
            QVERIFY(QFile::remove(jobs.filePath("crontab")));
        } else {
            setMode(jobs.filePath("crontab"), mode == "not-executable" ? 0600 : 0700);
        }
        Schedule::setUserCrontabForTesting(jobs.filePath("crontab"));
        writeFile(dir.filePath("notes"), "mine");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const QString store = git.gitDir();
        const QByteArray other = "# keep this\n0 0 * * * /usr/bin/true\n";
        const QByteArray job = "0 * * * * file-rewind --auto-checkpoint '" + dir.path().toUtf8()
                               + "' --store '" + store.toUtf8() + "'\n";
        const bool active = mode != "off" && mode != "no-table" && !noProgram;
        writeFile(table, active ? other + job : other);
        if (noProgram) {
            QString error;
            QVERIFY(!Schedule::set(dir.path(), store, false, Schedule::Frequency::Daily, &error));
            QVERIFY2(error.contains("“cron” package installed"), qPrintable(error));
        }
        QCommandLineParser parser;
        parser.process(QStringList {"test", dir.path()});
        MainWindow window(parser);
        if (mode == "read-error" || mode == "exit-127") {
            QString error;
            QVERIFY(!Schedule::current(dir.path(), false, &error));
            QVERIFY(error.contains("read denied"));
            QCOMPARE(window.comboSchedule->currentIndex(), -1);
            QVERIFY(!window.comboSchedule->placeholderText().isEmpty());
            QVERIFY(window.comboSchedule->toolTip().contains("read denied"));
            window.folderState = Git::Presence::Missing;
            window.updateSchedule();
            QVERIFY(window.comboSchedule->accessibleDescription().isEmpty());
            QVERIFY(!window.comboSchedule->toolTip().contains("read denied"));
            window.folderState = Git::Presence::Present;
            const EnvOverride retry("RESTORE_TEST_CRON_MODE", "working");
            window.updateSchedule();
            QCOMPARE(window.comboSchedule->currentData().toInt(), int(Schedule::Frequency::Hourly));
            QVERIFY(!window.comboSchedule->toolTip().contains("read denied"));
        } else if (mode == "no-table" || mode == "off") {
            QCOMPARE(window.comboSchedule->currentIndex(), 0);
        }
        const QString warning = confirmDeletion(window);
        if (active) {
            QVERIFY(warning.contains("checkpoints were kept"));
            const QString reason = mode == "ignored" ? QStringLiteral("still scheduled") : QStringLiteral("denied");
            QVERIFY2(warning.contains(reason), qPrintable(warning));
            QCOMPARE(git.checkpoints().size(), 1);
            QCOMPARE(readFile(table), mode == "verify-error" ? other : other + job);
            const EnvOverride retry("RESTORE_TEST_CRON_MODE", "working");
            QCOMPARE(confirmDeletion(window), QString());
            QCOMPARE(readFile(table), other);
        } else {
            QVERIFY(warning.isEmpty());
            QVERIFY(!QFileInfo::exists(table + ".written"));
        }
        QVERIFY(!QFileInfo::exists(store));
        QCOMPARE(readFile(dir.filePath("notes")), QByteArray("mine"));
        QString message;
        QCOMPARE(Git::autoCheckpoint(dir.path(), store, &message), Git::Result::Failed);
        QVERIFY(!QFileInfo::exists(store)); // even a previously dispatched job cannot recreate it
    }

    void deletionChecksSystemSchedule()
    {
        WindowEnvironment environment;
        QVERIFY(environment.init());
        QTemporaryDir root, dir;
        if (!useHelper(root)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        Git git(dir.path());
        writeFile(dir.filePath("notes"), "mine");
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        QVERIFY(Schedule::set(dir.path(), git.gitDir(), true, Schedule::Frequency::Hourly));
        QCommandLineParser parser;
        parser.process(QStringList {"test", dir.path()});
        MainWindow window(parser);
        const QString cronDir = root.filePath("cron.d");
        const auto restoreMode = qScopeGuard([&] { setMode(cronDir, 0700); });
        setMode(cronDir, 0500);
        QVERIFY(confirmDeletion(window).contains("checkpoints were kept"));
        QCOMPARE(git.checkpoints().size(), 1);
        QCOMPARE(Schedule::current(dir.path(), true), Schedule::Frequency::Hourly);
        setMode(cronDir, 0700);
        QCOMPARE(confirmDeletion(window), QString());
        QCOMPARE(Schedule::current(dir.path(), true), Schedule::Frequency::Off);
        QVERIFY(!QFileInfo::exists(git.gitDir()));
        QCOMPARE(readFile(dir.filePath("notes")), QByteArray("mine"));
    }

    void folderEligibilityUsesCanonicalPath()
    {
        QVERIFY(!Git::folderEligibilityError({}).isEmpty());
        QVERIFY(!Git::folderEligibilityError("/").isEmpty());
        for (const QString &area : QStringList {"/proc", "/sys", "/dev", "/run", "/tmp"}) {
            QVERIFY2(!Git::folderEligibilityError(area).isEmpty(), qPrintable(area));
            QVERIFY(!Git::folderEligibilityError(area + "/file-rewind-missing/child").isEmpty());
            QVERIFY(Git::folderEligibilityError(area + "-other").isEmpty());
        }
        QTemporaryDir allowed;
        QTemporaryDir excluded("/tmp/file-rewind-excluded-XXXXXX");
        QVERIFY(allowed.isValid() && excluded.isValid());
        const QString link = allowed.filePath("link");
        QVERIFY(QFile::link(excluded.path(), link));
        QVERIFY(!Git::folderEligibilityError(link).isEmpty());
        QVERIFY(!Git::folderEligibilityError(link + "/../").isEmpty()); // parent of the link target
        QVERIFY(!Git::folderEligibilityError(link + "/missing/child").isEmpty());
        QVERIFY(!Git::folderEligibilityError(QDir::current().relativeFilePath(link)).isEmpty());
        QVERIFY(Git::folderEligibilityError(allowed.filePath("missing/child")).isEmpty());
        const QString reverse = excluded.filePath("allowed");
        QVERIFY(QFile::link(allowed.path(), reverse));
        QVERIFY(Git::folderEligibilityError(reverse).isEmpty());
        QCOMPARE(Git(reverse + "/missing").folder(), allowed.filePath("missing"));
    }

    void removableDriveEligibility_data()
    {
        QTest::addColumn<QString>("folder");
        QTest::addColumn<bool>("eligible");
        QTest::newRow("run") << QString("/run") << false;
        QTest::newRow("media") << QString("/run/media") << false;
        QTest::newRow("mount parent") << QString("/run/media/someone") << false;
        QTest::newRow("runtime files") << QString("/run/user/1000/x") << false;
        QTest::newRow("similar name") << QString("/run/media-other/someone/USB") << false;
        QTest::newRow("drive root") << QString("/run/media/someone/USB") << true;
        QTest::newRow("folder on drive") << QString("/run/media/someone/USB/docs") << true;
    }
    void removableDriveEligibility()
    {
        QFETCH(QString, folder);
        QFETCH(bool, eligible);
        QCOMPARE(Git::folderEligibilityError(folder).isEmpty(), eligible);
        QTemporaryDir root;
        if (useHelper(root)) {
            // An invalid store stops the helper immediately after its folder check, before any I/O there.
            const auto result = Cmd::runHelper({"init", "invalid-store", folder});
            QCOMPARE(result.exitCode, 3);
            QVERIFY2(result.err.contains(eligible ? "invalid store" : "checkpoints cannot be made of this folder"),
                     result.err.constData());
        }
    }

    void excludedFoldersAreRefusedBeforeCheckpoint()
    {
        QTemporaryDir data;
        QTemporaryDir excluded("/tmp/file-rewind-excluded-XXXXXX");
        QVERIFY(data.isValid() && excluded.isValid());
        const QString alias = data.filePath("alias");
        QVERIFY(QFile::link(excluded.path(), alias));
        writeFile(excluded.filePath("notes"), "unsaved");
        for (const QString &path : {excluded.path(), alias}) {
            Git git(path);
            const QString refusal = Git::folderEligibilityError(path);
            QVERIFY(!refusal.isEmpty());
            QCOMPARE(git.createCheckpoint("manual"), Git::Result::Failed);
            QCOMPARE(git.lastError(), refusal);
            QCOMPARE(git.changesSince("HEAD").error, refusal);
            QVERIFY(Git::protectingFolder(path).isEmpty());
            QVERIFY(!QFileInfo::exists(git.gitDir()));
            QProcess process;
            auto env = QProcessEnvironment::systemEnvironment();
            env.insert("HOME", data.path());
            env.insert("XDG_DATA_HOME", data.filePath("store"));
            process.setProcessEnvironment(env);
            process.start(FILE_REWIND_BINARY, {"--auto-checkpoint", path});
            QVERIFY(process.waitForFinished());
            QCOMPARE(process.exitCode(), 1);
            QVERIFY(process.readAllStandardError().contains(refusal.toUtf8()));
            QVERIFY(!QFileInfo::exists(data.filePath("store")));
            QVERIFY(!QFileInfo::exists(excluded.filePath(".git")));
        }
    }

    void helperRejectsExcludedFolder()
    {
        QTemporaryDir root;
        QTemporaryDir excluded("/tmp/file-rewind-excluded-XXXXXX");
        QVERIFY(excluded.isValid());
        if (!useHelper(root)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        Git git(excluded.path());
        const auto result = Cmd::runHelper({"init", git.gitDir(), git.folder()});
        QCOMPARE(result.exitCode, 3);
        QVERIFY(result.err.contains("checkpoints cannot be made of this folder"));
        QVERIFY(!QFileInfo::exists(git.gitDir()));
    }

    void exportVersionReplacesDestinationAtomically_data()
    {
        QTest::addColumn<bool>("preview");
        QTest::newRow("save as") << false;
        QTest::newRow("open temporary copy") << true;
    }

    void exportVersionReplacesDestinationAtomically()
    {
        QFETCH(bool, preview);
        QTemporaryDir dir, exports;
        initRepo(dir.path());
        const QByteArray bytes("one\0two", 7);
        writeFile(dir.filePath("document"), bytes);
        writeFile(dir.filePath("empty"), {});
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const QString id = git.checkpoints().first().id;
        const QString destination = exports.filePath("copy");
        const auto save = [&](const QString &file) {
            return preview ? git.exportReadOnlyPreview(id, file, destination) : git.exportVersion(id, file, destination);
        };
        const QByteArray previous("previous copy");
        if (preview) {
            QVERIFY(save("document")); // first Open creates an owner-only, read-only copy
            struct stat st {};
            QVERIFY(::stat(QFile::encodeName(destination).constData(), &st) == 0);
            QCOMPARE(st.st_mode & 0777, 0400);
        } else {
            writeFile(destination, previous);
        }
        const QByteArray originalBytes = preview ? bytes : previous;

        QVERIFY(!save("missing"));
        QVERIFY(git.lastError().contains("missing"));
        QCOMPARE(readFile(destination), originalBytes);

        // Force a real filesystem error when the buffered bytes are flushed.
        {
            struct rlimit original {};
            QVERIFY(::getrlimit(RLIMIT_FSIZE, &original) == 0);
            struct sigaction ignoreSignal {}, previousSignal {};
            ignoreSignal.sa_handler = SIG_IGN;
            sigemptyset(&ignoreSignal.sa_mask);
            QVERIFY(::sigaction(SIGXFSZ, &ignoreSignal, &previousSignal) == 0);
            const auto restoreSignal = qScopeGuard([&] { ::sigaction(SIGXFSZ, &previousSignal, nullptr); });
            const struct rlimit limited {1, original.rlim_max};
            QVERIFY(::setrlimit(RLIMIT_FSIZE, &limited) == 0);
            const auto restoreLimit = qScopeGuard([&] { ::setrlimit(RLIMIT_FSIZE, &original); });
            QVERIFY(!save("document"));
        }
        QVERIFY2(git.lastError().contains(destination), qPrintable(git.lastError()));
        QCOMPARE(readFile(destination), originalBytes);
        if (preview) {
            struct stat st {};
            QVERIFY(::stat(QFile::encodeName(destination).constData(), &st) == 0);
            QCOMPARE(st.st_mode & 0777, 0400);
        }
        QVERIFY2(save("document"), qPrintable(git.lastError()));
        QCOMPARE(readFile(destination), bytes);
        QVERIFY(save("empty"));
        QCOMPARE(QFileInfo(destination).size(), 0);
        QVERIFY(QFileInfo(destination).isFile());
        if (preview) {
            const QString occupied = exports.filePath("folder");
            QVERIFY(QDir().mkdir(occupied));
            QVERIFY(!git.exportReadOnlyPreview(id, "document", occupied));
            QVERIFY2(git.lastError().contains(occupied), qPrintable(git.lastError()));
            QVERIFY(QFileInfo(occupied).isDir());
        }
    }

    // CODE_REVIEW item 1: a restore must stop when unsaved work can't be saved first
    void restoreStopsWhenSafetyCheckpointIncomplete_data()
    {
        QTest::addColumn<bool>("wholeFolder");
        QTest::newRow("files") << false;
        QTest::newRow("folder") << true;
    }
    void restoreStopsWhenSafetyCheckpointIncomplete()
    {
        if (getuid() == 0) {
            QSKIP("root can read unreadable files");
        }
        QFETCH(bool, wholeFolder);
        QTemporaryDir dir;
        initRepo(dir.path());
        const QString file = dir.path() + "/a.txt";
        const QString other = dir.path() + "/b.txt";
        writeFile(file, "v1");
        writeFile(other, "b committed");
        Git git(dir.path());
        QCOMPARE(git.storage(), Git::Storage::InFolder);
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        writeFile(file, "v2");
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Created);

        // The user's own staged change to an unrelated file, plus a different work-tree version
        writeFile(other, "b staged");
        runGit(dir.path(), {"add", "b.txt"});
        writeFile(other, "b working");
        const QByteArray stagedBlob = runGit(dir.path(), {"rev-parse", ":b.txt"});

        writeFile(file, "unsaved work");
        QFile::setPermissions(file, QFileDevice::Permissions());
        const bool ok = wholeFolder ? git.restoreFolder(one) : git.restoreFiles(one, {"a.txt"});
        QFile::setPermissions(file, QFileDevice::ReadOwner | QFileDevice::WriteOwner);

        QVERIFY(!ok);
        QVERIFY(!git.lastError().isEmpty());
        QCOMPARE(readFile(file), QByteArray("unsaved work"));
        QCOMPARE(git.checkpoints().size(), 2); // no safety or restore checkpoint was added
        QCOMPARE(runGit(dir.path(), {"rev-parse", ":b.txt"}), stagedBlob); // staged version untouched
        QCOMPARE(readFile(other), QByteArray("b working"));
    }

    void restoreKeepsUnsavedWorkInSafetyCheckpoint()
    {
        QTemporaryDir dir;
        initRepo(dir.path());
        const QString file = dir.path() + "/a.txt";
        writeFile(file, "v1");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        writeFile(file, "unsaved work");

        QString safetyId;
        QVERIFY(git.restoreFiles(one, {"a.txt"}, &safetyId));
        QCOMPARE(readFile(file), QByteArray("v1"));
        bool read = false;
        QCOMPARE(git.fileContent(safetyId, "a.txt", &read), QByteArray("unsaved work"));
        QVERIFY(read);
    }

    // CODE_REVIEW item 2: ignored files that a restore overwrites must be saved first
    void restoreSavesOverwrittenIgnoredFile_data()
    {
        QTest::addColumn<bool>("wholeFolder");
        QTest::newRow("files") << false;
        QTest::newRow("folder") << true;
    }
    void restoreSavesOverwrittenIgnoredFile()
    {
        QFETCH(bool, wholeFolder);
        QTemporaryDir dir;
        const QString file = dir.path() + "/a.txt";
        writeFile(file, "v1");
        Git git(dir.path()); // the app's own (central, locked) store
        QCOMPARE(git.storage(), Git::Storage::Central);
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QFile::remove(file);
        QCOMPARE(git.createCheckpoint("deleted"), Git::Result::Created);
        ignore(git, "a.txt\n");
        writeFile(file, "precious");

        QString safetyId;
        QVERIFY(wholeFolder ? git.restoreFolder(one, &safetyId) : git.restoreFiles(one, {"a.txt"}, &safetyId));
        QCOMPARE(readFile(file), QByteArray("v1"));
        bool read = false;
        QCOMPARE(git.fileContent(safetyId, "a.txt", &read), QByteArray("precious"));
        QVERIFY(read);
    }

    void restoreSavesIgnoredFolderReplacedByFile()
    {
        QTemporaryDir dir;
        writeFile(dir.path() + "/cache", "v1");
        Git git(dir.path()); // the app's own (central, locked) store
        QCOMPARE(git.storage(), Git::Storage::Central);
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QFile::remove(dir.path() + "/cache");
        QCOMPARE(git.createCheckpoint("deleted"), Git::Result::Created);
        ignore(git, "cache/\n");
        QVERIFY(QDir(dir.path()).mkdir("cache"));
        writeFile(dir.path() + "/cache/inner.txt", "inner");

        QString safetyId;
        QVERIFY(git.restoreFolder(one, &safetyId));
        QCOMPARE(readFile(dir.path() + "/cache"), QByteArray("v1"));
        bool read = false;
        QCOMPARE(git.fileContent(safetyId, "cache/inner.txt", &read), QByteArray("inner"));
        QVERIFY(read);
    }

    void restoreSavesFileInsideIgnoredFolder()
    {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkdir("build"));
        writeFile(dir.path() + "/build/out.txt", "v1");
        writeFile(dir.path() + "/build/other.txt", "not involved");
        Git git(dir.path()); // the app's own (central, locked) store
        QCOMPARE(git.storage(), Git::Storage::Central);
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QFile::remove(dir.path() + "/build/out.txt");
        QFile::remove(dir.path() + "/build/other.txt");
        QCOMPARE(git.createCheckpoint("deleted"), Git::Result::Created);
        ignore(git, "build/\n");
        writeFile(dir.path() + "/build/out.txt", "mine");

        QString safetyId;
        QVERIFY(git.restoreFiles(one, {"build/out.txt"}, &safetyId));
        QCOMPARE(readFile(dir.path() + "/build/out.txt"), QByteArray("v1"));
        bool read = false;
        QCOMPARE(git.fileContent(safetyId, "build/out.txt", &read), QByteArray("mine"));
        QVERIFY(read);
    }

    // A target file replaces a folder holding a tracked file, an ignored file and an ignored subfolder
    void restoreSavesIgnoredFilesInReplacedFolder_data()
    {
        QTest::addColumn<bool>("wholeFolder");
        QTest::newRow("files") << false;
        QTest::newRow("folder") << true;
    }
    void restoreSavesIgnoredFilesInReplacedFolder()
    {
        QFETCH(bool, wholeFolder);
        QTemporaryDir dir;
        writeFile(dir.path() + "/dir", "v1");
        Git git(dir.path()); // the app's own (central, locked) store
        QCOMPARE(git.storage(), Git::Storage::Central);
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QFile::remove(dir.path() + "/dir");
        QVERIFY(QDir(dir.path()).mkpath("dir/sub"));
        writeFile(dir.path() + "/dir/tracked", "tracked");
        QCOMPARE(git.createCheckpoint("folder"), Git::Result::Created);
        ignore(git, "private\nsub/\n");
        writeFile(dir.path() + "/dir/private", "secret");
        writeFile(dir.path() + "/dir/sub/deep", "deep");

        QString safetyId;
        QVERIFY(wholeFolder ? git.restoreFolder(one, &safetyId) : git.restoreFiles(one, {"dir"}, &safetyId));
        QCOMPARE(readFile(dir.path() + "/dir"), QByteArray("v1"));
        QCOMPARE(git.fileContent(safetyId, "dir/private"), QByteArray("secret"));
        QCOMPARE(git.fileContent(safetyId, "dir/sub/deep"), QByteArray("deep"));
    }

    // Inside an ignored folder: an ignored file or a dangling symlink where the target needs a folder or file
    void restoreSavesBlockingEntriesInIgnoredFolder_data()
    {
        QTest::addColumn<bool>("wholeFolder");
        QTest::newRow("files") << false;
        QTest::newRow("folder") << true;
    }
    void restoreSavesBlockingEntriesInIgnoredFolder()
    {
        QFETCH(bool, wholeFolder);
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("build/sub"));
        writeFile(dir.path() + "/build/sub/out", "v1");
        writeFile(dir.path() + "/build/link", "v1 link target file");
        Git git(dir.path()); // the app's own (central, locked) store
        QCOMPARE(git.storage(), Git::Storage::Central);
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QVERIFY(QDir(dir.path() + "/build").removeRecursively());
        QCOMPARE(git.createCheckpoint("deleted"), Git::Result::Created);
        ignore(git, "build/\n");
        QVERIFY(QDir(dir.path()).mkdir("build"));
        writeFile(dir.path() + "/build/sub", "a file where a folder was");
        QVERIFY(QFile::link("/nonexistent/target", dir.path() + "/build/link"));

        QString safetyId;
        QVERIFY(wholeFolder ? git.restoreFolder(one, &safetyId)
                            : git.restoreFiles(one, {"build/sub/out", "build/link"}, &safetyId));
        QCOMPARE(readFile(dir.path() + "/build/sub/out"), QByteArray("v1"));
        QCOMPARE(git.fileContent(safetyId, "build/sub"), QByteArray("a file where a folder was"));
        QCOMPARE(git.fileContent(safetyId, "build/link"), QByteArray("/nonexistent/target")); // symlink saved
    }

    // Undo after a restore that replaced a file with a folder brings the file back
    void undoRestoresBlockingFile()
    {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkdir("sub"));
        writeFile(dir.path() + "/sub/out", "v1");
        Git git(dir.path()); // the app's own (central, locked) store
        QCOMPARE(git.storage(), Git::Storage::Central);
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QVERIFY(QDir(dir.path() + "/sub").removeRecursively());
        QCOMPARE(git.createCheckpoint("deleted"), Git::Result::Created);
        ignore(git, "sub\n");
        writeFile(dir.path() + "/sub", "blocking file");

        QString safetyId;
        QStringList changed;
        QVERIFY(git.restoreFiles(one, {"sub/out"}, &safetyId, &changed));
        QCOMPARE(readFile(dir.path() + "/sub/out"), QByteArray("v1"));
        QCOMPARE(changed, QStringList {"sub"});

        Checkpoint safety;
        for (const Checkpoint &checkpoint : git.checkpoints()) {
            if (checkpoint.id == safetyId) {
                safety = checkpoint;
            }
        }
        QVERIFY(!safety.id.isEmpty());
        QVERIFY(git.restoreFiles(safety, changed));
        QVERIFY(QFileInfo(dir.path() + "/sub").isFile());
        QCOMPARE(readFile(dir.path() + "/sub"), QByteArray("blocking file"));
    }

    // A file/folder clash with the user's own staged entry: the restore is refused and the index is untouched
    void failedRestoreKeepsIndex()
    {
        if (getuid() == 0) {
            QSKIP("root can read unreadable files");
        }
        QTemporaryDir dir;
        initRepo(dir.path());
        writeFile(dir.path() + "/dir", "v1");
        writeFile(dir.path() + "/b.txt", "b1");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QFile::remove(dir.path() + "/dir");
        QCOMPARE(git.createCheckpoint("deleted"), Git::Result::Created);

        // The user's own staged file "dir", while the work tree now has a folder with an ignored file
        writeFile(dir.path() + "/dir", "staged");
        runGit(dir.path(), {"add", "dir"});
        QFile::remove(dir.path() + "/dir");
        QVERIFY(QDir(dir.path()).mkdir("dir"));
        writeFile(dir.path() + "/.git/info/exclude", "ignored\n");
        writeFile(dir.path() + "/dir/ignored", "precious");
        const QByteArray indexBefore = readFile(dir.path() + "/.git/index");

        writeFile(dir.path() + "/b.txt", "unsaved");
        QFile::setPermissions(dir.path() + "/b.txt", QFileDevice::Permissions());
        const bool ok = git.restoreFolder(one);
        QFile::setPermissions(dir.path() + "/b.txt", QFileDevice::ReadOwner | QFileDevice::WriteOwner);

        QVERIFY(!ok);
        QCOMPARE(readFile(dir.path() + "/.git/index"), indexBefore);
        QCOMPARE(readFile(dir.path() + "/dir/ignored"), QByteArray("precious"));
    }

    // Restoring one selected file never restores its siblings, even when a file blocks their folder
    void restoreKeepsToSelection()
    {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkdir("sub"));
        writeFile(dir.path() + "/sub/out", "v1");
        writeFile(dir.path() + "/sub/sibling", "old sibling");
        Git git(dir.path()); // the app's own (central, locked) store
        QCOMPARE(git.storage(), Git::Storage::Central);
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QVERIFY(QDir(dir.path() + "/sub").removeRecursively());
        QCOMPARE(git.createCheckpoint("deleted"), Git::Result::Created);
        ignore(git, "sub\n");
        writeFile(dir.path() + "/sub", "blocking file");

        QString safetyId;
        QStringList changed;
        QVERIFY(git.restoreFiles(one, {"sub/out"}, &safetyId, &changed));
        QCOMPARE(readFile(dir.path() + "/sub/out"), QByteArray("v1"));
        QVERIFY(!QFile::exists(dir.path() + "/sub/sibling"));
        QCOMPARE(git.fileContent(safetyId, "sub"), QByteArray("blocking file"));
    }

    // The index still has a file "sub" but the disk already has a folder with an ignored sibling
    void restoreLeavesIgnoredSiblingAlone()
    {
        QTemporaryDir dir;
        initRepo(dir.path());
        QVERIFY(QDir(dir.path()).mkdir("sub"));
        writeFile(dir.path() + "/sub/out", "v1");
        writeFile(dir.path() + "/sub/sibling", "old sibling");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QVERIFY(QDir(dir.path() + "/sub").removeRecursively());
        writeFile(dir.path() + "/sub", "file in the index");
        QCOMPARE(git.createCheckpoint("file"), Git::Result::Created);
        QFile::remove(dir.path() + "/sub");
        QVERIFY(QDir(dir.path()).mkdir("sub"));
        writeFile(dir.path() + "/.git/info/exclude", "sibling\n");
        writeFile(dir.path() + "/sub/sibling", "current sibling");

        QVERIFY(git.restoreFiles(one, {"sub/out"}));
        QCOMPARE(readFile(dir.path() + "/sub/out"), QByteArray("v1"));
        QCOMPARE(readFile(dir.path() + "/sub/sibling"), QByteArray("current sibling"));
    }

    // An ignored folder that can be entered but not listed (0300): its file is found by exact path,
    // saved with its permissions, restored, and the restore can be undone
    void restoreSavesFileInUnlistableFolder()
    {
        if (getuid() == 0) {
            QSKIP("root ignores permissions");
        }
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkdir("sub"));
        writeFile(dir.path() + "/sub/out", "v1");
        Git git(dir.path()); // the app's own (central, locked) store
        QCOMPARE(git.storage(), Git::Storage::Central);
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QVERIFY(QDir(dir.path() + "/sub").removeRecursively());
        QCOMPARE(git.createCheckpoint("deleted"), Git::Result::Created);
        ignore(git, "sub/\n");
        QVERIFY(QDir(dir.path()).mkdir("sub"));
        writeFile(dir.path() + "/sub/out", "mine");
        QFile::setPermissions(dir.path() + "/sub", QFileDevice::WriteOwner | QFileDevice::ExeOwner);

        QString safetyId;
        QStringList changed;
        const bool ok = git.restoreFiles(one, {"sub/out"}, &safetyId, &changed);
        QVERIFY2(ok, qPrintable(git.lastError()));
        QCOMPARE(readFile(dir.path() + "/sub/out"), QByteArray("v1"));
        QCOMPARE(git.fileContent(safetyId, "sub/out"), QByteArray("mine"));
        Checkpoint safety;
        for (const Checkpoint &checkpoint : git.checkpoints()) {
            if (checkpoint.id == safetyId) {
                safety = checkpoint;
            }
        }
        QVERIFY2(git.restoreFiles(safety, changed), qPrintable(git.lastError()));
        QFile::setPermissions(dir.path() + "/sub",
                              QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        QCOMPARE(readFile(dir.path() + "/sub/out"), QByteArray("mine"));
    }

    // A folder that can't be entered at all: the restore stops and changes nothing
    void restoreStopsAtUninspectableFolder()
    {
        if (getuid() == 0) {
            QSKIP("root ignores permissions");
        }
        QTemporaryDir dir;
        initRepo(dir.path());
        QVERIFY(QDir(dir.path()).mkdir("sub"));
        writeFile(dir.path() + "/sub/out", "v1");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QVERIFY(QDir(dir.path() + "/sub").removeRecursively());
        QCOMPARE(git.createCheckpoint("deleted"), Git::Result::Created);
        writeFile(dir.path() + "/.git/info/exclude", "sub/\n");
        QVERIFY(QDir(dir.path()).mkdir("sub"));
        writeFile(dir.path() + "/sub/out", "mine");
        QFile::setPermissions(dir.path() + "/sub", QFileDevice::Permissions());

        const bool ok = git.restoreFiles(one, {"sub/out"});
        QFile::setPermissions(dir.path() + "/sub",
                              QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        QVERIFY(!ok);
        QCOMPARE(readFile(dir.path() + "/sub/out"), QByteArray("mine"));
        QCOMPARE(git.checkpoints().size(), 2);
    }

    // File names that are not valid UTF-8 can't be told apart safely: refuse instead of guessing
    void restoreRefusesNamesThatAreNotText()
    {
        QTemporaryDir dir;
        initRepo(dir.path());
        const QByteArray base = QFile::encodeName(dir.path());
        const QByteArray invalid = base + "/x\xff";
        const QByteArray replacement = base + "/x\xef\xbf\xbd";
        const auto cleanupName = qScopeGuard([&] { ::unlink(invalid.constData()); }); // QTemporaryDir uses QString
        writeRawName(invalid, "old ff");
        writeRawName(replacement, "old fffd");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        ::unlink(invalid.constData());
        ::unlink(replacement.constData());
        QCOMPARE(git.createCheckpoint("deleted"), Git::Result::Created);
        writeFile(dir.path() + "/.git/info/exclude", "x*\n");
        writeRawName(invalid, "mine ff");
        writeRawName(replacement, "mine fffd");

        QVERIFY(!git.restoreFolder(one));
        QCOMPARE(readRawName(invalid), QByteArray("mine ff"));
        QCOMPARE(readRawName(replacement), QByteArray("mine fffd"));
    }

    // A symlink stands where the checkpoint has a folder: only the link is saved, its target is never touched
    void restoreSavesSymlinkBlockerWithoutFollowingIt()
    {
        QTemporaryDir dir;
        QTemporaryDir elsewhere;
        QVERIFY(QDir(dir.path()).mkdir("sub"));
        writeFile(dir.path() + "/sub/out", "v1");
        Git git(dir.path()); // the app's own (central, locked) store
        QCOMPARE(git.storage(), Git::Storage::Central);
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QVERIFY(QDir(dir.path() + "/sub").removeRecursively());
        QCOMPARE(git.createCheckpoint("deleted"), Git::Result::Created);
        ignore(git, "sub\n");
        writeFile(elsewhere.path() + "/out", "outside the folder");
        QVERIFY(QFile::link(elsewhere.path(), dir.path() + "/sub"));

        QString safetyId;
        QStringList changed;
        QVERIFY(git.restoreFiles(one, {"sub/out"}, &safetyId, &changed));
        QVERIFY(!QFileInfo(dir.path() + "/sub").isSymLink());
        QCOMPARE(readFile(dir.path() + "/sub/out"), QByteArray("v1"));
        QCOMPARE(readFile(elsewhere.path() + "/out"), QByteArray("outside the folder"));
        QCOMPARE(git.fileContent(safetyId, "sub"), QFile::encodeName(elsewhere.path())); // the link itself
        QCOMPARE(changed, QStringList {"sub"});
    }

    // In a repository other git programs share, files in the way are not staged behind the user's back
    void inFolderRestoreRefusesUnsavedFilesInTheWay()
    {
        QTemporaryDir dir;
        initRepo(dir.path());
        writeFile(dir.path() + "/a.txt", "v1");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QFile::remove(dir.path() + "/a.txt");
        QCOMPARE(git.createCheckpoint("deleted"), Git::Result::Created);
        ignore(git, "a.txt\n");
        writeFile(dir.path() + "/a.txt", "precious");
        const QByteArray indexBefore = readFile(dir.path() + "/.git/index");

        QVERIFY(!git.restoreFolder(one));
        QVERIFY(git.lastError().contains("a.txt"));
        QCOMPARE(readFile(dir.path() + "/a.txt"), QByteArray("precious"));
        QCOMPARE(readFile(dir.path() + "/.git/index"), indexBefore);
        QCOMPARE(git.checkpoints().size(), 2);
    }

    // The test roots are used for every store and lock; nothing is created in the real locations
    void storesStayInTestRoots()
    {
        QVERIFY(Git::userStoreRoot().startsWith(roots.path()));
        QVERIFY(Git::systemStoreRoot().startsWith(roots.path()));
    }

    // A lock that couldn't be taken is not counted as held: a retry must really lock again
    void failedLockIsNotRemembered()
    {
        QTemporaryDir dir;
        writeFile(dir.path() + "/a.txt", "v1");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        // Make the lock folder impossible to create: a file where the folder should be
        const QString locks = (Cmd::isRoot() ? Git::systemStoreRoot() : Git::userStoreRoot()) + "/locks";
        QVERIFY(QDir(locks).removeRecursively());
        writeFile(locks, "not a folder");
        writeFile(dir.path() + "/a.txt", "v2");
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Failed);
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Failed); // still no lock, still refused
        QFile::remove(locks);
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Created);
    }

    // A damaged in-folder repository: the user's folder keeps its permissions
    void inFolderRepairNeverChangesFolderPermissions()
    {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkdir(".git")); // empty: not a repository yet
        QFile::setPermissions(dir.path(), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner
                                              | QFileDevice::ReadGroup | QFileDevice::ExeGroup
                                              | QFileDevice::ReadOther | QFileDevice::ExeOther);
        const auto before = QFileInfo(dir.path()).permissions();
        writeFile(dir.path() + "/a.txt", "v1");
        Git git(dir.path());
        QCOMPARE(git.storage(), Git::Storage::InFolder);
        // As root a half-made .git can't be verified, so it is refused; either way nothing is chmodded
        QCOMPARE(git.createCheckpoint("one"), Cmd::isRoot() ? Git::Result::Failed : Git::Result::Created);
        QCOMPARE(QFileInfo(dir.path()).permissions(), before);
    }

    // ---- CODE_REVIEW item 3: system folders through the restricted helper (run without pkexec) ----

    // Point the helper's locations into a test root and make new folders system folders.
    // Never as root or under pkexec: the helper then ignores the test root and would use real paths.
    bool useHelper(const QTemporaryDir &root)
    {
        if (getuid() == 0 || qEnvironmentVariableIsSet("PKEXEC_UID")) {
            return false;
        }
        qputenv("FILE_REWIND_HELPER_TEST_ROOT", QFile::encodeName(root.path()));
        installProgram(root);
        Git::setStoreRootsForTesting(roots.path() + "/user", root.path() + "/var-lib-file-rewind");
        Cmd::setHelperForTesting(QStringLiteral(HELPER_PATH));
        Git::setForceElevationForTesting(true);
        Schedule::setSystemCronFileForTesting(root.filePath("cron.d/file-rewind"));
        return true;
    }
    void cleanup()
    {
        Schedule::setSystemCronFileForTesting({});
        Git::setForceElevationForTesting(false);
        Git::setRootTrustCheckForTesting(-1);
        Git::setLockHolderForTesting({});
        Git::setFailRecordForTesting(false);
        Git::setFailExclusionForTesting(false);
        Git::setShortAppendForTesting(-1);
        Git::setFailMetadataForTesting(false);
        Cmd::setHelperForTesting({});
        Git::setStoreRootsForTesting(roots.path() + "/user", roots.path() + "/system");
        qunsetenv("FILE_REWIND_HELPER_TEST_ROOT");
        qunsetenv("FILE_REWIND_HELPER_TEST_LOCK_TRIES");
    }
    // One persistent flock()ed file per folder, shared with File Rewind running as root
    static bool tryFlock(const QString &path, int *fd)
    {
        *fd = ::open(QFile::encodeName(path).constData(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (*fd >= 0 && ::flock(*fd, LOCK_EX | LOCK_NB) == 0) {
            return true;
        }
        if (*fd >= 0) {
            ::close(*fd);
        }
        return false;
    }
    static QString lockPath(const QTemporaryDir &root, const QString &folder)
    {
        return root.path() + "/var-lib-file-rewind/locks/"
               + QCryptographicHash::hash(folder.toUtf8(), QCryptographicHash::Sha1).toHex().left(16) + ".lock";
    }
    // The helper runs the installed program (as root) to record and apply permissions:
    // in tests, a copy of the program just built
    static void installProgram(const QTemporaryDir &root)
    {
        QFile::remove(root.path() + "/file-rewind");
        QVERIFY(QFile::copy(FILE_REWIND_BINARY, root.path() + "/file-rewind"));
        QFile::setPermissions(root.path() + "/file-rewind",
                              QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner
                                  | QFileDevice::ReadOther | QFileDevice::ExeOther);
    }

    void inspectSystemFolder_data()
    {
        QTest::addColumn<bool>("legacy");
        QTest::newRow("central") << false;
        QTest::newRow("legacy") << true;
    }

    void inspectSystemFolder()
    {
        QFETCH(bool, legacy);
        QTemporaryDir root, parent;
        if (!useHelper(root)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        const QString folder = parent.filePath("work");
        QVERIFY(QDir().mkdir(folder));
        if (legacy) {
            initRepo(folder);
        }
        writeFile(folder + "/notes", "one");
        const auto reopen = qScopeGuard([&] { setMode(parent.path(), 0700); });
        setMode(parent.path(), 0000);
        QCOMPARE(Git::localFolderState(folder), Git::Presence::Unavailable);
        Git git(folder);
        // Even the test helper cannot enter this parent. Inspection must fail without declaring deletions.
        QCOMPARE(git.folderState(), Git::Presence::Unavailable);
        QVERIFY(git.lastError().contains("Permission denied"));
        QVERIFY(!git.changesSince("HEAD").ok());
        QCOMPARE(git.createCheckpoint("denied"), Git::Result::Failed);
        QVERIFY(git.lastError().contains("could not be checked"));

        // Simulate the access that pkexec grants, only inside this fixture: each operation starts with
        // the parent closed to the GUI and the test helper opens it when first invoked.
        const EnvOverride testParent("RESTORE_TEST_PARENT", QFile::encodeName(parent.path()));
        const EnvOverride testHelper("RESTORE_TEST_HELPER", HELPER_PATH);
        const QString wrapper = root.filePath("inspect-helper");
        writeFile(wrapper, "chmod 0700 -- \"$RESTORE_TEST_PARENT\" || exit 3\n"
                           "exec /bin/bash \"$RESTORE_TEST_HELPER\" \"$@\"\n");
        Cmd::setHelperForTesting(wrapper);
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        QCOMPARE(git.storage(), legacy ? Git::Storage::InFolder : Git::Storage::Central);
        const Checkpoint one = git.checkpoints().first();
        setMode(parent.path(), 0000);
        const auto files = git.fileStates({"notes", "missing"});
        QCOMPARE(files.value("notes"), Git::Presence::Present);
        QCOMPARE(files.value("missing"), Git::Presence::Missing);
        writeFile(folder + "/notes", "two");
        setMode(parent.path(), 0000);
        const ChangeScan scan = git.changesSince(one.id);
        QVERIFY2(scan.ok(), qPrintable(scan.error));
        QCOMPARE(scan.changes.size(), 1);
        QCOMPARE(scan.changes.first().kind, FileChange::Kind::Modified);
        QCOMPARE(scan.changes.first().path, QString("notes"));
        setMode(parent.path(), 0000);
        QVERIFY2(git.restoreFolder(one), qPrintable(git.lastError()));
        QCOMPARE(readFile(folder + "/notes"), QByteArray("one"));

        QVERIFY(QDir().rename(folder, parent.filePath("moved")));
        setMode(parent.path(), 0000);
        QCOMPARE(git.folderState(), Git::Presence::Missing);
        if (!legacy) { // the central store survives moving the folder
            const ChangeScan missing = git.changesSince(one.id);
            QVERIFY2(missing.ok(), qPrintable(missing.error));
            QCOMPARE(missing.changes.size(), 1);
            QCOMPARE(missing.changes.first().kind, FileChange::Kind::Deleted);
        }
    }

    void systemFolderWorksThroughHelper()
    {
        QTemporaryDir root;
        QTemporaryDir dir;
        if (!useHelper(root)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        writeFile(dir.path() + "/a.txt", "v1");
        writeFile(dir.path() + "/b.txt", "b in the checkpoint");
        Git git(dir.path());
        QVERIFY(git.needsElevation());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        QCOMPARE(QFileInfo(root.path() + "/var-lib-file-rewind").permissions(),
                 QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner | QFileDevice::ReadUser
                     | QFileDevice::WriteUser | QFileDevice::ExeUser);
        const Checkpoint one = git.checkpoints().first();
        writeFile(dir.path() + "/a.txt", "v2");
        QFile::remove(dir.path() + "/b.txt");
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Created);
        QVERIFY(git.diff(one.id, {"a.txt"}).contains("+v2"));

        // b.txt comes back from "one" over an ignored file of the same name: captured first
        ignore(git, "b.txt\n");
        writeFile(dir.path() + "/b.txt", "ignored bytes");
        QString safetyId;
        QVERIFY(git.restoreFolder(one, &safetyId));
        QCOMPARE(readFile(dir.path() + "/a.txt"), QByteArray("v1"));
        QCOMPARE(readFile(dir.path() + "/b.txt"), QByteArray("b in the checkpoint"));
        QCOMPARE(git.fileContent(safetyId, "b.txt"), QByteArray("ignored bytes"));
        QCOMPARE(git.fileHistory("a.txt").size(), 3);
        int fd = -1;
        QVERIFY(tryFlock(lockPath(root, git.folder()), &fd)); // released
        ::close(fd);

        QVERIFY(git.deleteAllCheckpoints());
        QVERIFY(!QFileInfo::exists(git.gitDir()));
    }

    void systemScheduleOnlyRunsInstalledProgram()
    {
        QTemporaryDir root;
        QTemporaryDir parent;
        if (!useHelper(root)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        const QString folder = parent.path() + "/it's 100%";
        QVERIFY(QDir().mkpath(folder));
        writeFile(folder + "/a.txt", "v1");
        Git git(folder);
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const QString cron = root.path() + "/cron.d/file-rewind";
        QString error;
        QFile::remove(root.path() + "/file-rewind");
        QVERIFY(!Schedule::set(folder, git.gitDir(), true, Schedule::Frequency::Daily, &error));
        QVERIFY(error.contains("not installed"));

        installProgram(root);
        QVERIFY(Schedule::set(folder, git.gitDir(), true, Schedule::Frequency::Daily, &error));
        const QByteArray program = QFile::encodeName(root.filePath("file-rewind"));
        QCOMPARE(readFile(cron), "*/15 * * * * root test ! -x " + program + " || " + program + " --daily --auto-checkpoint '"
                                     + QFile::encodeName(parent.path()) + "/it'\\''s 100\\%' --store '"
                                     + QFile::encodeName(git.gitDir()) + "'\n");
        QVERIFY(QFile::remove(root.filePath("file-rewind")));
        const auto command = readFile(cron).mid(QByteArray("*/15 * * * * root ").size());
        const auto uninstalled = Cmd::run("/bin/sh", {"-s"}, command);
        QVERIFY(uninstalled.ok());
        QVERIFY(uninstalled.err.isEmpty());
        QVERIFY(Schedule::set(folder, git.gitDir(), true, Schedule::Frequency::Off, &error));
        QVERIFY(!QFile::exists(cron));
    }

    // Many schedule changes at once: none is lost
    void systemScheduleChangesAreSerialized()
    {
        QTemporaryDir root;
        QTemporaryDir parent;
        if (!useHelper(root)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        installProgram(root);
        QList<QProcess *> jobs;
        for (int i = 0; i < 8; ++i) {
            const QString folder = parent.path() + "/f" + QString::number(i);
            QVERIFY(QDir().mkpath(folder));
            Git git(folder);
            QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
            auto *job = new QProcess(this);
            job->start("/bin/bash", {HELPER_PATH, "schedule", git.gitDir(), folder, "hourly"});
            jobs << job;
        }
        for (QProcess *job : jobs) {
            QVERIFY(job->state() == QProcess::NotRunning || job->waitForFinished(30000));
            QCOMPARE(job->exitCode(), 0);
        }
        QCOMPARE(readFile(root.path() + "/cron.d/file-rewind").count('\n'), 8);
    }

    void helperLockIsSharedWithRootJobs()
    {
        QTemporaryDir root;
        QTemporaryDir dir;
        if (!useHelper(root)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        writeFile(dir.path() + "/a.txt", "v1");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const QString lock = lockPath(root, git.folder());
        const QStringList lockArgs {"lock", git.gitDir(), git.folder()};
        int fd = -1;

        QCOMPARE(Cmd::runHelper(lockArgs).exitCode, 0);
        QCOMPARE(Cmd::runHelper(lockArgs).exitCode, 0); // already this program's
        QVERIFY(!tryFlock(lock, &fd));                  // a root job would wait
        QCOMPARE(Cmd::runHelper({"unlock", git.gitDir(), git.folder()}).exitCode, 0);
        QVERIFY(tryFlock(lock, &fd));
        QVERIFY(QFile::exists(lock)); // never removed

        // While a root job holds it, another program asking the helper gets "busy"
        qputenv("FILE_REWIND_HELPER_TEST_LOCK_WAIT", "1");
        QProcess contender;
        contender.start("/bin/bash", {"-c", "/bin/bash \"$0\" lock \"$1\" \"$2\"; exit $?", HELPER_PATH,
                                      git.gitDir(), git.folder()});
        QVERIFY(contender.waitForFinished(30000));
        QCOMPARE(contender.exitCode(), 3);
        ::close(fd);

        // A program that ends without unlocking: its lock goes with it
        QProcess shortLived;
        // ("; true" keeps a separate shell as the lock's owner instead of exec'ing the helper)
        shortLived.start("/bin/bash", {"-c", "/bin/bash \"$0\" lock \"$1\" \"$2\"; true", HELPER_PATH, git.gitDir(),
                                       git.folder()});
        QVERIFY(shortLived.waitForFinished(30000));
        QCOMPARE(shortLived.exitCode(), 0);
        bool released = false;
        for (int i = 0; i < 30 && !released; ++i) {
            QTest::qWait(200);
            released = tryFlock(lock, &fd);
        }
        QVERIFY(released);
        ::close(fd);
    }

    void helperRefusesAnythingElse_data()
    {
        QTest::addColumn<QStringList>("args");
        QTest::newRow("unknown operation") << QStringList {"run", "/bin/sh"};
        QTest::newRow("git config") << QStringList {"git", "STORE", "FOLDER", "config", "core.pager", "sh"};
        QTest::newRow("git -c") << QStringList {"git", "STORE", "FOLDER", "log", "-c", "x"};
        QTest::newRow("diff --output") << QStringList {"git", "STORE", "FOLDER", "diff", "--output=/tmp/x", "HEAD"};
        QTest::newRow("diff --ext-diff") << QStringList {"git", "STORE", "FOLDER", "diff", "--ext-diff", "HEAD"};
        QTest::newRow("patch without --no-ext-diff") << QStringList {"git", "STORE", "FOLDER", "diff", "HEAD"};
        QTest::newRow("revision expression") << QStringList {"git", "STORE", "FOLDER", "diff", "HEAD~1"};
        QTest::newRow("restore source") << QStringList {"git", "STORE", "FOLDER", "restore", "--source=main", "--", "."};
        QTest::newRow("commit with editor") << QStringList {"git", "STORE", "FOLDER", "commit", "-q", "--no-verify"};
        QTest::newRow("custom log format") << QStringList {"git", "STORE", "FOLDER", "log", "--no-show-signature", "--format=%H"};
        QTest::newRow("commit -F out of order") << QStringList {"git", "STORE", "FOLDER", "commit", "-q", "--no-verify",
                                                                "--cleanup=whitespace", "-F", "--allow-empty", "-"};
        QTest::newRow("commit -F twice") << QStringList {"git", "STORE", "FOLDER", "commit", "-q", "--no-verify",
                                                         "--cleanup=whitespace", "-F", "-", "-F", "-"};
        QTest::newRow("cached patch") << QStringList {"git", "STORE", "FOLDER", "diff", "--cached", "HEAD"};
        QTest::newRow("history of two files") << QStringList {"git", "STORE", "FOLDER", "log", "--no-show-signature",
                                                              "--no-renames", "--raw", "-z", "FMT_H", "--", "a", "b"};
        QTest::newRow("restore without paths") << QStringList {"git", "STORE", "FOLDER", "restore", "--source=HEAD",
                                                               "--staged", "--worktree", "--"};
        QTest::newRow("literal placeholder") << QStringList {"git", "STORE", "FOLDER", "diff", "--name-status", "-z",
                                                             "--no-renames", "REV"};
        QTest::newRow("braced placeholder") << QStringList {"git", "STORE", "FOLDER", "diff", "--name-status", "-z",
                                                            "--no-renames", "{REV}"};
        QTest::newRow("multiword subcommand") << QStringList {"git", "STORE", "FOLDER", "diff --cached", "--quiet"};
        QTest::newRow("probe through name with line break") << QStringList {"probe", "STORE", "FOLDER", "x\nlink/z"};
        QTest::newRow("other store") << QStringList {"git", "/tmp/other.git", "FOLDER", "log"};
        QTest::newRow("relative folder") << QStringList {"git", "STORE", "relative", "log"};
        QTest::newRow("dot-dot folder") << QStringList {"probe", "STORE", "FOLDER/../x", "a"};
        QTest::newRow("probe outside") << QStringList {"probe", "STORE", "FOLDER", "../../etc/shadow"};
        QTest::newRow("probe through symlink") << QStringList {"probe", "STORE", "FOLDER", "link/x"};
        QTest::newRow("walk absolute") << QStringList {"walk", "STORE", "FOLDER", "/etc"};
        QTest::newRow("walk through symlink") << QStringList {"walk", "STORE", "FOLDER", "link"};
        QTest::newRow("init in folder") << QStringList {"init", "FOLDER/.git", "FOLDER"};
        QTest::newRow("schedule relative") << QStringList {"schedule", "STORE", "relative", "daily"};
        QTest::newRow("schedule frequency") << QStringList {"schedule", "STORE", "FOLDER", "* * * * *"};
        QTest::newRow("schedule other folder") << QStringList {"schedule", "STORE", "/somewhere/else", "daily"};
        QTest::newRow("delete other folder's store") << QStringList {"delete", "STORE", "/somewhere/else"};
    }
    void helperRefusesAnythingElse()
    {
        QFETCH(QStringList, args);
        QTemporaryDir root;
        QTemporaryDir dir;
        QTemporaryDir outside;
        if (!useHelper(root)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        writeFile(dir.path() + "/a.txt", "v1");
        QVERIFY(QFile::link(outside.path(), dir.path() + "/link"));
        QVERIFY(QDir(dir.path()).mkdir("x"));
        QVERIFY(QFile::link(outside.path(), dir.path() + "/x\nlink"));
        installProgram(root);
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        for (QString &arg : args) {
            arg.replace("STORE", git.gitDir()).replace("FOLDER", git.folder());
            arg.replace("FMT_H", "--format=%x1e%H%x1f%at%x1f%s%x1f%(trailers:key=File-Rewind-Kind,valueonly,separator=)%x1f");
        }
        const CmdResult result = Cmd::runHelper(args);
        QCOMPARE(result.exitCode, 3);
        QVERIFY(QFileInfo::exists(git.gitDir()));
    }

    // A folder other users can change is refused before git or the file system is touched
    void helperRefusesFolderOthersCanChange()
    {
        QTemporaryDir root;
        QTemporaryDir dir;
        if (!useHelper(root)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        writeFile(dir.path() + "/a.txt", "v1");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        QFile::setPermissions(dir.path(), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner
                                              | QFileDevice::WriteGroup | QFileDevice::ExeGroup);
        const CmdResult result = Cmd::runHelper({"git", git.gitDir(), git.folder(), "log", "--no-show-signature"});
        QFile::setPermissions(dir.path(), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        QCOMPARE(result.exitCode, 3);
        QVERIFY(result.errText().contains("changed by other users"));
    }

    // Running as root (scheduled checkpoints) uses a folder's own .git only if root alone can change it
    void rootUsesOnlyTrustedRepositories()
    {
        QTemporaryDir dir;
        initRepo(dir.path());
        writeFile(dir.path() + "/a.txt", "v1");
        Git::setRootTrustCheckForTesting(int(getuid()));
        {
            Git git(dir.path());
            QCOMPARE(git.untrustedReason(), QString());
            QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        }
        const auto privateMode = QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner;
        QFile::setPermissions(dir.path(), privateMode | QFileDevice::WriteGroup | QFileDevice::ExeGroup);
        {
            Git git(dir.path());
            QVERIFY(!git.untrustedReason().isEmpty());
            writeFile(dir.path() + "/a.txt", "v2");
            QCOMPARE(git.createCheckpoint("two"), Git::Result::Failed);
        }
        QFile::setPermissions(dir.path(), privateMode);
        runGit(dir.path(), {"config", "include.path", "/tmp/anything"});
        {
            Git git(dir.path());
            QVERIFY(!git.untrustedReason().isEmpty());
        }
    }

    // Store indirection (commondir, alternates) is refused even in a store root owns
    void helperRefusesStoreIndirection()
    {
        QTemporaryDir root;
        QTemporaryDir dir;
        if (!useHelper(root)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        writeFile(dir.path() + "/a.txt", "v1");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        writeFile(git.gitDir() + "/commondir", "/somewhere/else\n");
        const CmdResult result = Cmd::runHelper({"git", git.gitDir(), git.folder(), "count-objects", "-v"});
        QCOMPARE(result.exitCode, 3);
        QVERIFY(result.errText().contains("unexpected layout"));
    }

    // A deleted folder is recreated only below a folder nobody else can write to (not even a sticky one)
    void helperRecreatesFolderOnlyBelowPrivateParent()
    {
        QTemporaryDir root;
        QTemporaryDir parent;
        if (!useHelper(root)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        const QString folder = parent.path() + "/deep/folder";
        QVERIFY(QDir().mkpath(folder));
        writeFile(folder + "/a.txt", "v1");
        Git git(folder);
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        QVERIFY(QDir(parent.path() + "/deep").removeRecursively());
        QFile::setPermissions(parent.path(), QFileDevice::Permissions(0x7777)); // rwx for everyone...
        QVERIFY(::chmod(QFile::encodeName(parent.path()).constData(), 01777) == 0); // ...and sticky
        QCOMPARE(Cmd::runHelper({"mkdir", git.gitDir(), folder}).exitCode, 3);
        QVERIFY(!QFile::exists(parent.path() + "/deep"));
        QVERIFY(::chmod(QFile::encodeName(parent.path()).constData(), 0700) == 0);
        QCOMPARE(Cmd::runHelper({"mkdir", git.gitDir(), folder}).exitCode, 0);
        QVERIFY(QFileInfo(folder).isDir());
    }

    // As root, a folder named through a symlink is refused (it could point anywhere)
    void rootRefusesFolderReachedThroughSymlink()
    {
        QTemporaryDir dir;
        QTemporaryDir links;
        writeFile(dir.path() + "/a.txt", "v1");
        QVERIFY(QFile::link(dir.path(), links.path() + "/folder"));
        Git::setRootTrustCheckForTesting(int(getuid()));
        Git viaLink(links.path() + "/folder");
        QVERIFY(!viaLink.untrustedReason().isEmpty());
        Git direct(dir.path());
        QCOMPARE(direct.untrustedReason(), QString());
    }

    // A scheduled job checkpoints only the store it was made for
    void autoCheckpointChecksItsStore()
    {
        QTemporaryDir dir;
        writeFile(dir.path() + "/a.txt", "v1");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        writeFile(dir.path() + "/a.txt", "v2");
        QString message;
        QCOMPARE(Git::autoCheckpoint(dir.path(), roots.path() + "/user/other.git", &message), Git::Result::Failed);
        QVERIFY(!message.isEmpty());
        QCOMPARE(Git::autoCheckpoint(dir.path(), git.gitDir(), &message), Git::Result::Created);
        QCOMPARE(git.checkpoints().first().kind, Checkpoint::Kind::Scheduled);
    }

    // The lock passes from one live program to another, and the second can still release it itself
    void helperLockHandsOverBetweenPrograms()
    {
        QTemporaryDir root;
        QTemporaryDir dir;
        if (!useHelper(root)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        writeFile(dir.path() + "/a.txt", "v1");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        QCOMPARE(Cmd::runHelper({"lock", git.gitDir(), git.folder()}).exitCode, 0);

        QProcess second; // locks (waiting for us), unlocks itself, then stays alive a while
        second.start("/bin/bash", {"-c", "bash \"$0\" lock \"$1\" \"$2\" && echo locked && sleep 1 && "
                                         "bash \"$0\" unlock \"$1\" \"$2\" && echo unlocked && sleep 5",
                                   HELPER_PATH, git.gitDir(), git.folder()});
        QTest::qWait(500);
        QCOMPARE(Cmd::runHelper({"unlock", git.gitDir(), git.folder()}).exitCode, 0);
        QByteArray output;
        auto said = [&](const QByteArray &line) {
            output += second.readAllStandardOutput();
            return output.contains(line);
        };
        QTRY_VERIFY_WITH_TIMEOUT(said("locked\n"), 10000);
        QTRY_VERIFY_WITH_TIMEOUT(said("unlocked\n"), 10000);
        QCOMPARE(second.state(), QProcess::Running); // still alive, lock released by its own unlock
        int fd = -1;
        QVERIFY(tryFlock(lockPath(root, git.folder()), &fd));
        ::close(fd);
        second.kill();
        second.waitForFinished();
    }

    // ---- root-mode rules applied by the program itself ----

    void rootRefusesWritableConfigEvenIfSticky()
    {
        QTemporaryDir dir;
        initRepo(dir.path());
        Git::setRootTrustCheckForTesting(int(getuid()));
        QVERIFY(::chmod(QFile::encodeName(dir.path() + "/.git/config").constData(), 01666) == 0);
        Git git(dir.path());
        QVERIFY(!git.untrustedReason().isEmpty());
    }

    void rootDeleteRechecksBinding()
    {
        QTemporaryDir dir;
        writeFile(dir.path() + "/a.txt", "v1");
        Git setup(dir.path());
        QCOMPARE(setup.createCheckpoint("one"), Git::Result::Created);
        Git::setRootTrustCheckForTesting(int(getuid()));
        Git git(dir.path());
        QCOMPARE(git.untrustedReason(), QString());
        runGit(dir.path(), {"config", "--file", git.gitDir() + "/config", "file-rewind.folder", "/somewhere/else"});
        QVERIFY(!git.deleteAllCheckpoints());
        QVERIFY(QFileInfo::exists(git.gitDir()));
    }

    void rootRecreatesFolderOnlyBelowPrivateParent()
    {
        QTemporaryDir parent;
        const QString folder = parent.path() + "/deep/folder";
        QVERIFY(QDir().mkpath(folder));
        writeFile(folder + "/a.txt", "v1");
        Git setup(folder);
        QCOMPARE(setup.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = setup.checkpoints().first();
        QVERIFY(QDir(parent.path() + "/deep").removeRecursively());
        QVERIFY(::chmod(QFile::encodeName(parent.path()).constData(), 01777) == 0);
        Git::setRootTrustCheckForTesting(int(getuid()));
        Git git(folder);
        QVERIFY(!git.restoreFolder(one));
        QVERIFY(!QFile::exists(parent.path() + "/deep"));
        QVERIFY(::chmod(QFile::encodeName(parent.path()).constData(), 0700) == 0);
        Git again(folder);
        QVERIFY2(again.restoreFolder(one), qPrintable(again.lastError()));
        QCOMPARE(readFile(folder + "/a.txt"), QByteArray("v1"));
    }

    // A scheduled run as root never creates a store: the one it was set up for must exist
    void rootScheduledRunNeedsExistingStore()
    {
        QTemporaryDir dir;
        writeFile(dir.path() + "/a.txt", "v1");
        Git::setRootTrustCheckForTesting(int(getuid()));
        Git git(dir.path());
        QVERIFY(git.runsAsRoot());
        QString message;
        QCOMPARE(Git::autoCheckpoint(dir.path(), git.gitDir(), &message), Git::Result::Failed);
        QVERIFY(!QFileInfo::exists(git.gitDir()));
        QCOMPARE(Git::autoCheckpoint(dir.path(), QString(), &message), Git::Result::Failed);
    }

    // ---- sticky only protects what is already inside a folder ----

    static mode_t modeOf(const QString &path)
    {
        struct stat st {};
        ::lstat(QFile::encodeName(path).constData(), &st);
        return st.st_mode & 07777;
    }

    void helperRefusesWritableStickyFolderOrStore_data()
    {
        QTest::addColumn<bool>("store");
        QTest::newRow("folder") << false;
        QTest::newRow("store") << true;
    }
    void helperRefusesWritableStickyFolderOrStore()
    {
        QFETCH(bool, store);
        QTemporaryDir root;
        QTemporaryDir dir;
        if (!useHelper(root)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        writeFile(dir.path() + "/a.txt", "v1");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const QString target = store ? git.gitDir() : git.folder();
        const mode_t before = modeOf(target);
        QVERIFY(::chmod(QFile::encodeName(target).constData(), 01777) == 0);
        const CmdResult result = Cmd::runHelper({"git", git.gitDir(), git.folder(), "count-objects", "-v"});
        QCOMPARE(result.exitCode, 3);
        QCOMPARE(modeOf(target), mode_t(01777)); // refused, not "fixed"
        QVERIFY(::chmod(QFile::encodeName(target).constData(), before) == 0);
    }

    void rootRefusesWritableStickyRepository_data()
    {
        QTest::addColumn<QString>("which");
        QTest::newRow("folder") << QString();
        QTest::newRow(".git") << QStringLiteral("/.git");
    }
    void rootRefusesWritableStickyRepository()
    {
        QFETCH(QString, which);
        QTemporaryDir dir;
        initRepo(dir.path());
        QVERIFY(::chmod(QFile::encodeName(dir.path() + which).constData(), 01777) == 0);
        Git::setRootTrustCheckForTesting(int(getuid()));
        Git git(dir.path());
        QVERIFY(!git.untrustedReason().isEmpty());
        QCOMPARE(modeOf(dir.path() + which), mode_t(01777));
        QVERIFY(::chmod(QFile::encodeName(dir.path() + which).constData(), 0700) == 0);
    }

    // As root, a deleted folder is recreated only for the store it still belongs to
    void rootDoesNotRecreateFolderWithoutStore()
    {
        QTemporaryDir parent;
        const QString folder = parent.path() + "/folder";
        QVERIFY(QDir().mkpath(folder));
        writeFile(folder + "/a.txt", "v1");
        Git setup(folder);
        QCOMPARE(setup.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = setup.checkpoints().first();
        Git::setRootTrustCheckForTesting(int(getuid()));
        Git git(folder);
        QVERIFY(QDir(folder).removeRecursively());
        QVERIFY(QDir(git.gitDir()).removeRecursively()); // store gone after the folder was opened
        QVERIFY(!git.restoreFolder(one));
        QVERIFY(!QFile::exists(folder));
    }

    // If the owner record can't be written, the lock is given up at once
    void helperReleasesLockWhenOwnerRecordFails()
    {
        QTemporaryDir root;
        QTemporaryDir dir;
        if (!useHelper(root)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        writeFile(dir.path() + "/a.txt", "v1");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const QString lock = lockPath(root, git.folder());
        QVERIFY(QDir().mkpath(lock + ".owner.new")); // a folder where the record is written
        QCOMPARE(Cmd::runHelper({"lock", git.gitDir(), git.folder()}).exitCode, 3);
        int fd = -1;
        QVERIFY(tryFlock(lock, &fd)); // free again while this program is still running
        ::close(fd);
    }

    // Which system jobs are really active
    void systemJobFormats()
    {
        QTemporaryDir dir;
        const QString cron = dir.path() + "/file-rewind";
        Schedule::setSystemCronFileForTesting(cron);
        writeFile(cron, "0 * * * * root cd /data/direct && git add . && git commit -m \"Scheduled checkpoint\"\n"
                        "0 * * * * root /usr/bin/file-rewind --auto-checkpoint '/data/folder-only'\n"
                        "0 * * * * root /usr/bin/file-rewind --auto-checkpoint '/data/bound' --store '/var/lib/x.git'\n"
                        "0 * * * * root /usr/bin/file-rewind --store '/var/lib/y.git' --auto-checkpoint '/data/misplaced'\n");
        QCOMPARE(Schedule::current("/data/direct", true), Schedule::Frequency::Hourly);   // runs git directly
        QCOMPARE(Schedule::current("/data/folder-only", true), Schedule::Frequency::Off); // refused when it runs
        QCOMPARE(Schedule::current("/data/bound", true), Schedule::Frequency::Hourly);
        QCOMPARE(Schedule::current("/data/misplaced", true), Schedule::Frequency::Off);
        Schedule::setSystemCronFileForTesting({});
    }

    // A folder where the final owner record goes: also refused, and the lock is free at once
    void helperReleasesLockWhenOwnerRecordIsAFolder()
    {
        QTemporaryDir root;
        QTemporaryDir dir;
        if (!useHelper(root)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        writeFile(dir.path() + "/a.txt", "v1");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const QString lock = lockPath(root, git.folder());
        QVERIFY(QDir().mkpath(lock + ".owner"));
        QCOMPARE(Cmd::runHelper({"lock", git.gitDir(), git.folder()}).exitCode, 3);
        int fd = -1;
        QVERIFY(tryFlock(lock, &fd));
        ::close(fd);
    }

    // Unlocking works even if the folder became unusable while it was locked
    void helperUnlocksAfterFolderChanged()
    {
        QTemporaryDir root;
        QTemporaryDir dir;
        if (!useHelper(root)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        writeFile(dir.path() + "/a.txt", "v1");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        QCOMPARE(Cmd::runHelper({"lock", git.gitDir(), git.folder()}).exitCode, 0);
        const auto privateMode = QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner;
        QFile::setPermissions(dir.path(), privateMode | QFileDevice::WriteGroup | QFileDevice::ExeGroup);
        QCOMPARE(Cmd::runHelper({"unlock", git.gitDir(), git.folder()}).exitCode, 0);
        QFile::setPermissions(dir.path(), privateMode);
        int fd = -1;
        bool released = false; // (not QTRY_VERIFY: it evaluates once more, and a held flock fails the 2nd try)
        for (int i = 0; i < 30 && !released; ++i) {
            released = tryFlock(lockPath(root, git.folder()), &fd);
            if (!released) {
                QTest::qWait(100);
            }
        }
        QVERIFY(released);
        ::close(fd);
    }

    // A restore that can't get the lock leaves a deleted folder deleted
    void busyRestoreCreatesNothing()
    {
        QTemporaryDir parent;
        const QString folder = parent.path() + "/folder";
        QVERIFY(QDir().mkpath(folder));
        writeFile(folder + "/a.txt", "v1");
        Git git(folder);
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QVERIFY(QDir(folder).removeRecursively());
        // (root keeps its locks with the system store)
        const QString lockDir = (Cmd::isRoot() ? Git::systemStoreRoot() : Git::userStoreRoot()) + "/locks";
        QVERIFY(QDir().mkpath(lockDir));
        const QString lock = lockDir + '/'
                             + QCryptographicHash::hash(folder.toUtf8(), QCryptographicHash::Sha1).toHex().left(16)
                             + ".lock";
        int fd = -1;
        QVERIFY(tryFlock(lock, &fd)); // another writer holds it
        Git::setLockWaitForTesting(300);
        const bool ok = git.restoreFolder(one);
        Git::setLockWaitForTesting(20000);
        ::close(fd);
        QVERIFY(!ok);
        QVERIFY(!QFile::exists(folder));
    }

    // Jobs written by earlier versions (another program path, or git run directly) are dropped
    // on install/upgrade and whenever the file is rewritten; current jobs are kept
    void helperDropsOldSystemJobs_data()
    {
        QTest::addColumn<bool>("viaSchedule");
        QTest::newRow("clean-schedules (install/upgrade)") << false;
        QTest::newRow("scheduling another folder") << true;
    }
    void helperDropsOldSystemJobs()
    {
        QFETCH(bool, viaSchedule);
        QTemporaryDir root;
        QTemporaryDir parent;
        if (!useHelper(root)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        installProgram(root);
        const QString program = root.path() + "/file-rewind";
        const QString kept = parent.path() + "/kept";
        const QString other = parent.path() + "/other";
        QVERIFY(QDir().mkpath(kept));
        QVERIFY(QDir().mkpath(other));
        Git keptGit(kept);
        QCOMPARE(keptGit.createCheckpoint("one"), Git::Result::Created);
        Git otherGit(other);
        QCOMPARE(otherGit.createCheckpoint("one"), Git::Result::Created);
        const QByteArray current = "30 12 * * * root " + QFile::encodeName(program) + " --auto-checkpoint '"
                                   + QFile::encodeName(kept) + "' --store '" + QFile::encodeName(keptGit.gitDir()) + "'";
        const QString cron = root.path() + "/cron.d/file-rewind";
        QVERIFY(QDir().mkpath(root.path() + "/cron.d"));
        writeFile(cron, "# a comment\n"
                        "0 * * * * root '/home/dev/build/file-rewind' --auto-checkpoint '/etc'\n"
                        "0 * * * * root '/home/dev/build/file-rewind' --auto-checkpoint '/srv' --store '/var/lib/file-rewind/x.git'\n"
                        "0 * * * * root cd /opt && git add . && git commit -m \"Scheduled checkpoint\"\n"
                        + current + "\n");
        if (viaSchedule) {
            QVERIFY(Schedule::set(other, otherGit.gitDir(), true, Schedule::Frequency::Hourly));
        } else {
            QCOMPARE(Cmd::runHelper({"clean-schedules"}).exitCode, 0);
        }
        QByteArray expected = "# a comment\n" + current + "\n";
        if (viaSchedule) {
            expected += "0 * * * * root test ! -x " + QFile::encodeName(program) + " || " + QFile::encodeName(program) + " --auto-checkpoint '"
                        + QFile::encodeName(other) + "' --store '" + QFile::encodeName(otherGit.gitDir()) + "'\n";
        }
        QCOMPARE(readFile(cron), expected);
    }

    // An existing cron file that can't be read is never replaced or removed
    void helperKeepsUnreadableCronFile()
    {
        if (getuid() == 0) {
            QSKIP("root can read unreadable files");
        }
        QTemporaryDir root;
        QTemporaryDir dir;
        if (!useHelper(root)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        installProgram(root);
        Git git(dir.path());
        writeFile(dir.path() + "/a.txt", "v1");
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const QString cron = root.path() + "/cron.d/file-rewind";
        QVERIFY(QDir().mkpath(root.path() + "/cron.d"));
        const QByteArray original = "0 * * * * root /usr/bin/file-rewind --auto-checkpoint '/x' --store '/y'\n";
        writeFile(cron, original);
        QFile::setPermissions(cron, QFileDevice::WriteOwner);
        const int cleaned = Cmd::runHelper({"clean-schedules"}).exitCode;
        const int scheduled = Cmd::runHelper({"schedule", git.gitDir(), git.folder(), "daily"}).exitCode;
        QFile::setPermissions(cron, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        QCOMPARE(cleaned, 3);
        QCOMPARE(scheduled, 3);
        QCOMPARE(readFile(cron), original);
    }

    // The package's postinst fails (so dpkg reports it and retries) when the clean-up fails
    void postinstReportsFailedCleanup()
    {
        QTemporaryDir root;
        if (!useHelper(root)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        installProgram(root);
        QFile file(QStringLiteral(SOURCE_DIR "/debian/postinst"));
        QVERIFY(file.open(QIODevice::ReadOnly));
        QByteArray script = file.readAll();
        QVERIFY(script.contains("/usr/lib/file-rewind/helper clean-schedules"));
        // The test helper's path arrives through the environment, quoted, so spaces in it are fine
        script.replace("/usr/lib/file-rewind/helper", "/bin/bash \"$FILE_REWIND_TEST_HELPER\"");
        qputenv("FILE_REWIND_TEST_HELPER", HELPER_PATH);
        script.replace("#DEBHELPER#", "");
        writeFile(root.path() + "/postinst", script);
        const QString cron = root.path() + "/cron.d/file-rewind";
        QVERIFY(QDir().mkpath(root.path() + "/cron.d"));
        writeFile(cron, "0 * * * * root '/home/dev/build/file-rewind' --auto-checkpoint '/etc'\n");

        // The cron lock is busy: configuration fails and the old job is still there
        QVERIFY(QDir().mkpath(root.path() + "/var-lib-file-rewind/locks"));
        int fd = -1;
        QVERIFY(tryFlock(root.path() + "/var-lib-file-rewind/locks/cron.lock", &fd));
        qputenv("FILE_REWIND_HELPER_TEST_LOCK_WAIT", "1");
        QProcess first;
        first.start("/bin/sh", {root.path() + "/postinst", "configure"});
        QVERIFY(first.waitForFinished(30000));
        QVERIFY(first.exitCode() != 0);
        QVERIFY(readFile(cron).contains("/home/dev/build"));

        // A read error fails too: a test-only bash wrapper defines a failing "cat", then runs the
        // real helper in the same shell (postinst itself still runs with /bin/sh)
        ::close(fd);
        const QByteArray before = readFile(cron);
        writeFile(root.path() + "/failing-read-helper",
                  "cat() { return 1; }\nsource \"$FILE_REWIND_REAL_HELPER\" \"$@\"\n");
        qputenv("FILE_REWIND_REAL_HELPER", HELPER_PATH);
        qputenv("FILE_REWIND_TEST_HELPER", QFile::encodeName(root.path() + "/failing-read-helper"));
        QProcess unreadable;
        unreadable.start("/bin/sh", {root.path() + "/postinst", "configure"});
        QVERIFY(unreadable.waitForFinished(30000));
        qputenv("FILE_REWIND_TEST_HELPER", HELPER_PATH);
        QVERIFY(unreadable.exitCode() != 0);
        QVERIFY(unreadable.readAllStandardError().contains("cannot read"));
        QCOMPARE(readFile(cron), before);

        // Retried once the lock is free and the file readable: succeeds and the old job is gone
        QProcess retry;
        retry.start("/bin/sh", {root.path() + "/postinst", "configure"});
        QVERIFY(retry.waitForFinished(30000));
        QCOMPARE(retry.exitCode(), 0);
        QVERIFY(!QFile::exists(cron));
    }

    // ---- CODE_REVIEW item 5: permissions survive a restore ----

    static void setMode(const QString &path, mode_t mode)
    {
        QVERIFY(::chmod(QFile::encodeName(path).constData(), mode) == 0);
    }

    void deletedPrivateFileComesBackPrivate_data()
    {
        QTest::addColumn<bool>("wholeFolder");
        QTest::addColumn<bool>("system");
        QTest::newRow("files") << false << false;
        QTest::newRow("folder") << true << false;
        QTest::newRow("files, system folder") << false << true;
        QTest::newRow("folder, system folder") << true << true;
    }
    void deletedPrivateFileComesBackPrivate()
    {
        QFETCH(bool, wholeFolder);
        QFETCH(bool, system);
        QTemporaryDir root;
        QTemporaryDir dir;
        if (system && !useHelper(root)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        writeFile(dir.path() + "/secret", "key");
        setMode(dir.path() + "/secret", 0600);
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QFile::remove(dir.path() + "/secret");
        QCOMPARE(git.createCheckpoint("deleted"), Git::Result::Created);

        QVERIFY(wholeFolder ? git.restoreFolder(one) : git.restoreFiles(one, {"secret"}));
        QCOMPARE(readFile(dir.path() + "/secret"), QByteArray("key"));
        QCOMPARE(modeOf(dir.path() + "/secret"), mode_t(0600));
    }

    void modifiedFileGetsCheckpointModeBack()
    {
        QTemporaryDir dir;
        writeFile(dir.path() + "/secret", "key");
        setMode(dir.path() + "/secret", 0600);
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        setMode(dir.path() + "/secret", 0644);
        writeFile(dir.path() + "/secret", "changed");

        QString safetyId;
        QStringList changed;
        QVERIFY(git.restoreFiles(one, {"secret"}, &safetyId, &changed));
        QCOMPARE(modeOf(dir.path() + "/secret"), mode_t(0600));

        // Undo brings back what was there before the restore, mode included
        Checkpoint safety;
        for (const Checkpoint &checkpoint : git.checkpoints()) {
            if (checkpoint.id == safetyId) {
                safety = checkpoint;
            }
        }
        QVERIFY(git.restoreFiles(safety, changed));
        QCOMPARE(readFile(dir.path() + "/secret"), QByteArray("changed"));
        QCOMPARE(modeOf(dir.path() + "/secret"), mode_t(0644));
    }

    void deletedFolderComesBackWithItsModes()
    {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkdir("private"));
        writeFile(dir.path() + "/private/run.sh", "#!/bin/sh\n");
        setMode(dir.path() + "/private/run.sh", 0750);
        setMode(dir.path() + "/private", 0700);
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QVERIFY(QDir(dir.path() + "/private").removeRecursively());
        QCOMPARE(git.createCheckpoint("deleted"), Git::Result::Created);

        QVERIFY(git.restoreFolder(one));
        QCOMPARE(modeOf(dir.path() + "/private"), mode_t(0700));
        QCOMPARE(modeOf(dir.path() + "/private/run.sh"), mode_t(0750));
    }

    // Checkpoints from before metadata was recorded: be cautious instead of exposing files
    void checkpointWithoutMetadataIsRestoredCautiously()
    {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkdir("private"));
        setMode(dir.path() + "/private", 0700);
        writeFile(dir.path() + "/private/new", "was deleted");
        writeFile(dir.path() + "/kept", "v1");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QFile::remove(dir.path() + "/private/new");
        writeFile(dir.path() + "/kept", "v2");
        setMode(dir.path() + "/kept", 0600);
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Created);
        runGit(dir.path(), {"--git-dir=" + git.gitDir(), "update-ref", "-d", "refs/notes/file-rewind-meta"});

        QVERIFY(git.restoreFiles(one, {"kept", "private/new"}));
        QCOMPARE(readFile(dir.path() + "/kept"), QByteArray("v1"));
        QCOMPARE(modeOf(dir.path() + "/kept"), mode_t(0600));        // what it had before the restore
        QCOMPARE(modeOf(dir.path() + "/private/new") & 077, mode_t(0)); // its folder lets nobody else in
    }

    // The helper takes no permissions from its caller: only which checkpoint and paths
    void helperMetadataOperationsRefuseBadArguments_data()
    {
        QTest::addColumn<QStringList>("args");
        QTest::newRow("records on the command line") << QStringList {"apply-metadata", "STORE", "FOLDER", "600 0 0 f a.txt"};
        QTest::newRow("revision expression") << QStringList {"apply-metadata", "STORE", "FOLDER", "HEAD", "HEAD", "whole", "--"};
        QTest::newRow("bad scope") << QStringList {"apply-metadata", "STORE", "FOLDER", "HEX", "HEX", "everything", "--"};
        QTest::newRow("no separator") << QStringList {"apply-metadata", "STORE", "FOLDER", "HEX", "HEX", "files", "a.txt"};
        QTest::newRow("path outside") << QStringList {"apply-metadata", "STORE", "FOLDER", "HEX", "HEX", "files", "--", "../x"};
        QTest::newRow("record outside") << QStringList {"record-metadata", "STORE", "FOLDER", "--", "../x"};
        QTest::newRow("record without separator") << QStringList {"record-metadata", "STORE", "FOLDER", "a.txt"};
        QTest::newRow("writing notes directly") << QStringList {"git", "STORE", "FOLDER", "notes", "--ref=file-rewind-meta",
                                                                "add", "-f", "-C", "HEX", "HEX"};
        QTest::newRow("hash-object") << QStringList {"git", "STORE", "FOLDER", "hash-object", "-w", "--stdin"};
        QTest::newRow("exclude outside") << QStringList {"exclude-file", "STORE", "FOLDER", "../x"};
        QTest::newRow("undo exclusion outside") << QStringList {"unexclude-file", "STORE", "FOLDER", "../x"};
        QTest::newRow("undo exclusion with a claim") << QStringList {"unexclude-file", "STORE", "FOLDER", "11s", "a.txt"};
    }
    void helperMetadataOperationsRefuseBadArguments()
    {
        QFETCH(QStringList, args);
        QTemporaryDir root;
        QTemporaryDir dir;
        if (!useHelper(root)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        writeFile(dir.path() + "/a.txt", "v1");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const QString head = git.checkpoints().first().id;
        for (QString &arg : args) {
            arg.replace("STORE", git.gitDir()).replace("FOLDER", git.folder()).replace("HEX", head);
        }
        QCOMPARE(Cmd::runHelper(args).exitCode, 3);
    }

    // A restored symlink keeps pointing where it did; whatever it points to is never changed
    void restoredSymlinkTargetIsNeverChanged()
    {
        QTemporaryDir root;
        QTemporaryDir dir;
        QTemporaryDir outside;
        if (!useHelper(root)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        writeFile(outside.path() + "/x", "outside");
        QVERIFY(QFile::link(outside.path() + "/x", dir.path() + "/leaf"));
        writeFile(dir.path() + "/a.txt", "v1");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QFile::remove(dir.path() + "/leaf");
        setMode(outside.path() + "/x", 0640);
        QCOMPARE(git.createCheckpoint("deleted"), Git::Result::Created);
        QVERIFY(git.restoreFolder(one));
        QVERIFY(QFileInfo(dir.path() + "/leaf").isSymLink());
        QCOMPARE(modeOf(outside.path() + "/x"), mode_t(0640));
    }

    void selectedRestoreKeepsExcludedFiles()
    {
        QTemporaryDir dir;
        const QString file = dir.filePath("file");
        writeFile(file, "saved");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QVERIFY(git.excludeFile("file"));
        QCOMPARE(git.createCheckpoint("exclude"), Git::Result::Created);

        for (int i = 0; i < 3; ++i) {
            if (i == 1) {
                writeFile(file, "changed");
            } else if (i == 2) {
                QVERIFY(QFile::remove(file));
            }
            QVERIFY2(git.restoreFiles(one, {"file"}), qPrintable(git.lastError()));
            QCOMPARE(readFile(file), QByteArray("saved"));
            QCOMPARE(git.changesSince(git.checkpoints().first().id, true).pendingExclusions, QStringList {"file"});
            QCOMPARE(git.createCheckpoint("exclude again"), Git::Result::Created);
        }
        writeFile(file, "later edit");
        QCOMPARE(git.createCheckpoint("later"), Git::Result::NothingToSave);
    }

    void fileHistorySkipsDescendants()
    {
        QTemporaryDir dir;
        const QString name = QStringLiteral("item\x1e\n");
        const QString path = dir.filePath(name);
        Git git(dir.path());
        writeFile(path, "file");
        QCOMPARE(git.createCheckpoint("file"), Git::Result::Created);
        QVERIFY(QFile::remove(path));
        QVERIFY(QDir().mkdir(path));
        writeFile(path + "/child", "first");
        QCOMPARE(git.createCheckpoint("folder"), Git::Result::Created);
        writeFile(path + "/child", "second");
        QCOMPARE(git.createCheckpoint("child"), Git::Result::Created);

        const auto versions = git.fileHistory(name);
        QCOMPARE(versions.size(), 2);
        QCOMPARE(versions.first().checkpoint.label, QString("folder"));
        QCOMPARE(versions.first().change, FileChange::Kind::Deleted);
        QCOMPARE(versions.last().change, FileChange::Kind::Added);
        QCOMPARE(git.fileHistory(name + "/child").size(), 2);
    }

    void restoreEmptyFolderMode()
    {
        QTemporaryDir dir;
        setMode(dir.path(), 0700);
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("empty"), Git::Result::Created);
        const Checkpoint empty = git.checkpoints().first();
        setMode(dir.path(), 0750);
        QCOMPARE(git.changesSince(empty.id).changes.size(), 1);
        QVERIFY2(git.restoreFolder(empty), qPrintable(git.lastError()));
        QCOMPARE(modeOf(dir.path()), mode_t(0700));

        writeFile(dir.filePath("later"), "remove me");
        QVERIFY2(git.restoreFolder(empty), qPrintable(git.lastError()));
        QVERIFY(!QFileInfo::exists(dir.filePath("later")));
    }

    void rootPublishesOnlyCompleteStore_data()
    {
        QTest::addColumn<bool>("helper");
        QTest::newRow("direct") << false;
        QTest::newRow("helper") << true;
    }

    void rootPublishesOnlyCompleteStore()
    {
        QFETCH(bool, helper);
        QTemporaryDir dir, templates, root;
        if (helper) {
            if (!useHelper(root)) {
                QSKIP("helper tests run as an ordinary user only");
            }
        } else {
            Git::setRootTrustCheckForTesting(int(getuid()));
        }
        Git git(dir.path());
        QVERIFY(git.runsAsRoot() || git.needsElevation());
        QVERIFY(QDir().mkpath(templates.filePath("info/exclude")));
        writeFile(templates.filePath("info/exclude/block"), "not a rules file");
        {
            EnvOverride badTemplate("GIT_TEMPLATE_DIR", QFile::encodeName(templates.path()));
            QVERIFY(!git.ensureRepo());
            QVERIFY(!QFileInfo::exists(git.gitDir()));
        }
        QVERIFY2(git.ensureRepo(), qPrintable(git.lastError()));
        if (!helper) {
            QVERIFY(Git::protectedFolders().contains(dir.path()));
        }
        QCOMPARE(git.createCheckpoint("first"), Git::Result::Created);
    }

    void incompleteStoreRetriesAfterInit()
    {
        if (Cmd::isRoot()) {
            QSKIP("personal stores only");
        }
        QTemporaryDir dir;
        Git git(dir.path());
        const QString path = git.gitDir() + "/info/exclude";
        QVERIFY(QDir().mkpath(path)); // a directory prevents writing the rules
        QVERIFY(!git.ensureRepo());
        QVERIFY(!git.lastError().isEmpty());
        QVERIFY(QFileInfo::exists(git.gitDir() + "/HEAD"));
        QVERIFY(QDir().rmdir(path));
        writeFile(path, "custom");
        const QString lock = git.gitDir() + "/config.lock";
        writeFile(lock, "");
        QVERIFY(!git.ensureRepo());
        QVERIFY(!git.lastError().isEmpty());
        QVERIFY(QFile::remove(lock));

        Git retry(dir.path());
        QCOMPARE(retry.createCheckpoint("first"), Git::Result::Created);
        QVERIFY(Git::protectedFolders().contains(dir.path()));
        const QByteArray rules = readFile(path);
        QVERIFY(rules.startsWith("custom\n"));
        QVERIFY(rules.contains("*.swp\n"));
        QVERIFY(retry.ensureRepo());
        QCOMPARE(readFile(path), rules);
    }

    void selectedRestoreKeepsExistingParentMode()
    {
        QTemporaryDir dir;
        const QString sub = dir.filePath("sub");
        QVERIFY(QDir().mkdir(sub));
        setMode(sub, 0755);
        writeFile(sub + "/file", "saved");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();

        QVERIFY(QFile::remove(sub + "/file"));
        setMode(sub, 0700);
        QVERIFY2(git.restoreFiles(one, {"sub/file"}), qPrintable(git.lastError()));
        QCOMPARE(readFile(sub + "/file"), QByteArray("saved"));
        QCOMPARE(modeOf(sub), mode_t(0700));

        QVERIFY(QDir(sub).removeRecursively());
        QVERIFY2(git.restoreFiles(one, {"sub/file"}), qPrintable(git.lastError()));
        QCOMPARE(modeOf(sub), mode_t(0755));
    }

    // A change of permissions alone is a checkpoint, and Undo brings it back
    void permissionChangeAloneIsKept()
    {
        QTemporaryDir dir;
        writeFile(dir.path() + "/a.txt", "same bytes");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        setMode(dir.path() + "/a.txt", 0600);
        QCOMPARE(git.createCheckpoint("private now"), Git::Result::Created);
        QCOMPARE(git.createCheckpoint("again"), Git::Result::NothingToSave);

        QString safetyId;
        QStringList changed;
        QVERIFY(git.restoreFiles(one, {"a.txt"}, &safetyId, &changed));
        QCOMPARE(modeOf(dir.path() + "/a.txt"), mode_t(0644));
        Checkpoint safety;
        for (const Checkpoint &checkpoint : git.checkpoints()) {
            if (checkpoint.id == safetyId) {
                safety = checkpoint;
            }
        }
        QVERIFY(git.restoreFiles(safety, changed));
        QCOMPARE(modeOf(dir.path() + "/a.txt"), mode_t(0600));
    }

    // If applying permissions is interrupted, restored files are left private, never exposed
    void interruptedRestoreLeavesFilesPrivate()
    {
        QTemporaryDir dir;
        writeFile(dir.path() + "/public.txt", "v1");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QFile::remove(dir.path() + "/public.txt");
        QCOMPARE(git.createCheckpoint("deleted"), Git::Result::Created);
        Git::setFailMetadataForTesting(true);
        const bool ok = git.restoreFiles(one, {"public.txt"});
        Git::setFailMetadataForTesting(false);
        QVERIFY(!ok);
        QCOMPARE(modeOf(dir.path() + "/public.txt") & 077, mode_t(0));
    }

    // The folder itself, folders the restore turns back into folders, and existing folders on a
    // whole-folder restore get their recorded modes
    void folderModesAreRestored()
    {
        QTemporaryDir parent;
        const QString folder = parent.path() + "/protected";
        QVERIFY(QDir().mkpath(folder + "/d"));
        writeFile(folder + "/d/x", "x");
        writeFile(folder + "/keep", "k");
        setMode(folder + "/d", 0750);
        setMode(folder, 0710);
        Git git(folder);
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();

        setMode(folder + "/d", 0755); // an existing folder whose mode changed
        QVERIFY(git.restoreFolder(one));
        QCOMPARE(modeOf(folder + "/d"), mode_t(0750));

        QVERIFY(QDir(folder + "/d").removeRecursively()); // a file where the folder was
        writeFile(folder + "/d", "now a file");
        QCOMPARE(git.createCheckpoint("file"), Git::Result::Created);
        QVERIFY(git.restoreFiles(one, {"d/x"}));
        QCOMPARE(modeOf(folder + "/d"), mode_t(0750));

        QVERIFY(QDir(folder).removeRecursively()); // the whole folder deleted
        QVERIFY(git.restoreFolder(one));
        QCOMPARE(modeOf(folder), mode_t(0710));
    }

    // A checkpoint of selected files records the other files' metadata from the previous one
    void selectedFileCheckpointKeepsOthersMetadata()
    {
        QTemporaryDir dir;
        writeFile(dir.path() + "/a", "a1");
        writeFile(dir.path() + "/b", "b1");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        writeFile(dir.path() + "/a", "a2");
        setMode(dir.path() + "/b", 0600); // not part of the next checkpoint
        QCOMPARE(git.createCheckpoint("only a", Checkpoint::Kind::Manual, {"a"}), Git::Result::Created);
        const Checkpoint onlyA = git.checkpoints().first();
        QVERIFY(git.restoreFiles(onlyA, {"b"}));
        QCOMPARE(modeOf(dir.path() + "/b"), mode_t(0644)); // what "only a" really contains for b
    }

    // Damaged recorded metadata stops a restore before anything changes
    void damagedMetadataStopsRestore()
    {
        QTemporaryDir dir;
        writeFile(dir.path() + "/a.txt", "v1");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        writeFile(dir.path() + "/a.txt", "v2");
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Created);
        runGit(dir.path(), {"--git-dir=" + git.gitDir(), "notes", "--ref=file-rewind-meta", "add", "-f", "-m",
                            "garbage", one.id});
        const ChangeScan scan = git.changesSince(one.id);
        QVERIFY(!scan.ok());
        QVERIFY2(scan.error.contains("permissions"), qPrintable(scan.error));
        QVERIFY(!git.restoreFiles(one, {"a.txt"}));
        QCOMPARE(readFile(dir.path() + "/a.txt"), QByteArray("v2"));
    }

    // ---- item 5, third round ----

    // Older checkpoints without metadata work whatever language git speaks
    void checkpointWithoutMetadataInGerman()
    {
        qputenv("LC_ALL", "de_DE.UTF-8");
        qputenv("LANGUAGE", "de");
        checkpointWithoutMetadataIsRestoredCautiously();
        qunsetenv("LC_ALL");
        qunsetenv("LANGUAGE");
    }

    // If saving permissions fails, the next checkpoint saves them even when nothing else changed
    void failedPermissionRecordIsRetried()
    {
        QTemporaryDir dir;
        writeFile(dir.path() + "/a.txt", "v1");
        Git git(dir.path());
        Git::setFailRecordForTesting(true);
        const Git::Result first = git.createCheckpoint("one");
        Git::setFailRecordForTesting(false);
        QCOMPARE(first, Git::Result::Partial); // saved, but not completely
        QVERIFY(!git.lastError().isEmpty()); // reported
        QCOMPARE(runGit(dir.path(), {"--git-dir=" + git.gitDir(), "notes", "--ref=file-rewind-meta", "list", "HEAD"}),
                 QByteArray());
        QCOMPARE(git.createCheckpoint("again"), Git::Result::Created);
        QVERIFY(!runGit(dir.path(), {"--git-dir=" + git.gitDir(), "notes", "--ref=file-rewind-meta", "list", "HEAD"})
                     .isEmpty());
    }

    // A clean latest checkpoint from an older version: the restore first records the live permissions,
    // so Undo brings them back
    void undoAfterLegacyCheckpointKeepsModes()
    {
        QTemporaryDir dir;
        writeFile(dir.path() + "/a.txt", "v1");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        writeFile(dir.path() + "/a.txt", "v2");
        setMode(dir.path() + "/a.txt", 0600);
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Created);
        runGit(dir.path(), {"--git-dir=" + git.gitDir(), "update-ref", "-d", "refs/notes/file-rewind-meta"});

        QString safetyId;
        QVERIFY(git.restoreFolder(one, &safetyId));
        QCOMPARE(readFile(dir.path() + "/a.txt"), QByteArray("v1"));
        Checkpoint safety;
        for (const Checkpoint &checkpoint : git.checkpoints()) {
            if (checkpoint.id == safetyId) {
                safety = checkpoint;
            }
        }
        QVERIFY(git.restoreFolder(safety));
        QCOMPARE(readFile(dir.path() + "/a.txt"), QByteArray("v2"));
        QCOMPARE(modeOf(dir.path() + "/a.txt"), mode_t(0600));
    }

    void excludeFromCheckpoints_data()
    {
        QTest::addColumn<QString>("store");
        QTest::newRow("central") << QString("central");
        QTest::newRow("git project") << QString("project");
        QTest::newRow("system folder") << QString("system");
    }

    void excludeFromCheckpoints()
    {
        QFETCH(QString, store);
        QTemporaryDir dir, helperRoot;
        if (store == "system" && !useHelper(helperRoot)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        if (store == "project") {
            initRepo(dir.path());
        }
        QVERIFY(QDir().mkdir(dir.filePath("sub")));
        const QString file = "sub/:[v]*?\\ ";
        const QString rules = dir.filePath("sub/.gitignore");
        writeFile(rules, "# existing rule without a newline");
        writeFile(dir.filePath(file), "old");
        writeFile(dir.filePath("sub/keep"), "old");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("before"), Git::Result::Created);
        const QString before = git.checkpoints().first().id;
        writeFile(dir.filePath(file), "current");
        writeFile(dir.filePath("sub/keep"), "new content");
        writeFile(dir.filePath("new"), "new file");

        QVERIFY2(git.excludeFile(file), qPrintable(git.lastError()));
        QVERIFY2(git.excludeFile("new"), qPrintable(git.lastError()));
        QVERIFY2(git.excludeFile(file), qPrintable(git.lastError()));
        QCOMPARE(readFile(rules), QByteArray("# existing rule without a newline\n/:\\[v\\]\\*\\?\\\\\\ \n"));
        QCOMPARE(readFile(dir.filePath(".gitignore")), QByteArray("/new\n"));
        const ChangeScan pending = git.changesSince(before, true);
        QVERIFY2(pending.ok(), qPrintable(pending.error));
        QCOMPARE(pending.pendingExclusions, QStringList {file});
        for (const FileChange &change : pending.changes) {
            QVERIFY(change.path != file && change.path != "new");
        }
        QCOMPARE(git.createCheckpoint("just keep", Checkpoint::Kind::Manual, {"sub/keep"}), Git::Result::Created);
        QCOMPARE(git.fileContent(git.checkpoints().first().id, file), QByteArray("old"));
        QCOMPARE(git.createCheckpoint("all", Checkpoint::Kind::Scheduled), Git::Result::Created);
        const QString after = git.checkpoints().first().id;
        bool ok = false;
        QVERIFY(git.fileContent(after, file, &ok).isEmpty());
        QVERIFY(!ok);
        QVERIFY(git.fileContent(after, "new", &ok).isEmpty());
        QVERIFY(!ok);
        QCOMPARE(git.fileContent(before, file), QByteArray("old"));
        QCOMPARE(readFile(dir.filePath(file)), QByteArray("current"));
        QCOMPARE(readFile(dir.filePath("new")), QByteArray("new file"));
        QCOMPARE(git.changesSince(after, true).changeCount(), 0);
        QVERIFY(git.diff(before, {file}).contains("+current"));
        QVERIFY(QFile::remove(dir.filePath(".gitignore")));
        QCOMPARE(git.createCheckpoint("include again"), Git::Result::Created);
        QCOMPARE(git.fileContent(git.checkpoints().first().id, "new"), QByteArray("new file"));
    }

    void pendingExclusionScanHandlesStagedNestedProject()
    {
        QTemporaryDir dir;
        initRepo(dir.path());
        const QString sub = dir.filePath("sub");
        QVERIFY(QDir().mkdir(sub));
        writeFile(sub + "/a", "saved");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("before"), Git::Result::Created);
        const QString before = git.checkpoints().first().id;
        initRepo(sub);
        runGit(sub, {"add", "a"});
        runGit(sub, {"commit", "-qm", "inner"});
        runGit(dir.path(), {"rm", "--cached", "-r", "--", "sub"});
        runGit(dir.path(), {"add", "--", "sub"});
        QVERIFY(runGit(dir.path(), {"ls-files", "-s", "--", "sub"}).startsWith("160000 "));
        const auto scan = git.changesSince(before, true);
        QVERIFY2(scan.ok(), qPrintable(scan.error));
        QVERIFY(scan.pendingExclusions.isEmpty());
    }

    void failedExclusionPreservesFilesAndIndex()
    {
        QTemporaryDir dir, elsewhere;
        initRepo(dir.path());
        const QString file = dir.filePath("notes");
        writeFile(file, "saved");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("base"), Git::Result::Created);
        writeFile(file, "staged");
        runGit(dir.path(), {"add", "--", "notes"});
        writeFile(file, "working");
        QVERIFY(!git.excludeFile("notes"));
        QVERIFY(!QFileInfo::exists(dir.filePath(".gitignore")));
        QCOMPARE(runGit(dir.path(), {"show", ":notes"}), QByteArray("staged"));
        runGit(dir.path(), {"restore", "--staged", "--", "notes"});
        writeFile(elsewhere.filePath("rules"), "unchanged");
        QVERIFY(QFile::link(elsewhere.filePath("rules"), dir.filePath(".gitignore")));
        QVERIFY(!git.excludeFile("notes"));
        QVERIFY(!git.excludeFile("../notes"));
        QCOMPARE(readFile(elsewhere.filePath("rules")), QByteArray("unchanged"));
        QCOMPARE(runGit(dir.path(), {"show", ":notes"}), QByteArray("saved"));
        QCOMPARE(readFile(file), QByteArray("working"));
    }

    void excludeFromChangesMenu()
    {
        WindowEnvironment environment;
        QVERIFY(environment.init());
        QTemporaryDir dir;
        writeFile(dir.filePath("notes"), "saved");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        writeFile(dir.filePath("new"), "keep locally");
        QCommandLineParser parser;
        parser.process(QStringList {"test", dir.path()});
        MainWindow window(parser);
        window.show();
        auto *tree = window.changesTree;
        QCOMPARE(tree->topLevelItemCount(), 1);
        QCOMPARE(tree->topLevelItem(0)->text(0), QString("new"));
        QTimer::singleShot(0, [] {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            QVERIFY(menu);
            menu->close();
            for (QAction *action : menu->actions()) {
                if (action->text() == "Exclude from future checkpoints…") {
                    QTimer::singleShot(0, [] {
                        auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
                        QVERIFY(box);
                        for (auto *button : box->buttons()) {
                            if (box->buttonRole(button) == QMessageBox::AcceptRole) {
                                button->click();
                                return;
                            }
                        }
                        box->reject();
                        QFAIL("Missing exclusion confirmation");
                    });
                    action->trigger();
                    return;
                }
            }
            QFAIL("Missing exclusion action");
        });
        window.changesContextMenu(tree->visualItemRect(tree->topLevelItem(0)).center());
        QCOMPARE(tree->topLevelItemCount(), 1);
        QCOMPARE(tree->topLevelItem(0)->text(0), QString(".gitignore"));
        QCOMPARE(readFile(dir.filePath("new")), QByteArray("keep locally"));

        QPushButton *undo = nullptr;
        for (auto *button : window.findChildren<QPushButton *>()) {
            if (button->text() == "Undo" && button->isVisible()) {
                undo = button;
            }
        }
        QVERIFY(undo);
        undo->click();
        QVERIFY(!QFileInfo::exists(dir.filePath(".gitignore")));
        QCOMPARE(tree->topLevelItemCount(), 1);
        QCOMPARE(tree->topLevelItem(0)->text(0), QString("new"));
    }

    void undoExclusion_data()
    {
        QTest::addColumn<QString>("store");
        QTest::newRow("central") << QString("central");
        QTest::newRow("git project") << QString("project");
        QTest::newRow("system folder") << QString("system");
    }

    void undoExclusion()
    {
        QFETCH(QString, store);
        QTemporaryDir dir, helperRoot;
        if (store == "system" && !useHelper(helperRoot)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        if (store == "project") {
            initRepo(dir.path());
        }
        auto listed = [](const ChangeScan &scan, const QString &path) {
            return std::any_of(scan.changes.cbegin(), scan.changes.cend(),
                               [&path](const FileChange &change) { return change.path == path; });
        };
        QVERIFY(QDir().mkdir(dir.filePath("sub")));
        const QString rules = dir.filePath("sub/.gitignore");
        writeFile(dir.filePath("sub/saved"), "saved");
        writeFile(dir.filePath("sub/staged"), "old");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("base"), Git::Result::Created);
        const QString base = git.checkpoints().first().id;
        writeFile(dir.filePath("sub/saved"), "changed");

        // A tracked file: the rule created .gitignore, and the undo removes both again. The undo
        // record never goes through a link.
        QTemporaryDir outside;
        writeFile(outside.filePath("target"), "untouched");
        const QString record = git.gitDir() + "/file-rewind-exclusion";
        QVERIFY(QFile::link(outside.filePath("target"), record));
        QVERIFY2(git.excludeFile("sub/saved"), qPrintable(git.lastError()));
        QCOMPARE(readFile(outside.filePath("target")), QByteArray("untouched"));
        QVERIFY(QFileInfo(record).isFile() && !QFileInfo(record).isSymLink());
        QCOMPARE(git.changesSince(base, true).pendingExclusions, QStringList {"sub/saved"});

        // Another Git process holding the index: nothing changes, and the undo can be tried again
        const QString indexLock = git.gitDir() + "/index.lock";
        writeFile(indexLock, "");
        QVERIFY(!git.undoExclusion("sub/saved"));
        QVERIFY2(git.lastError().contains("busy"), qPrintable(git.lastError()));
        QVERIFY(QFileInfo::exists(indexLock));
        QCOMPARE(readFile(rules), QByteArray("/saved\n"));
        QCOMPARE(git.changesSince(base, true).pendingExclusions, QStringList {"sub/saved"});
        QVERIFY(QFile::remove(indexLock));
        writeFile(dir.filePath("other"), "other");
        writeFile(indexLock, "");
        QVERIFY(!git.excludeFile("other"));
        QVERIFY(git.lastError().contains("busy"));
        QVERIFY(!QFileInfo::exists(dir.filePath(".gitignore")));
        QVERIFY(QFile::remove(indexLock));
        QVERIFY(QFile::remove(dir.filePath("other")));
        QVERIFY(!git.undoExclusion("sub/staged")); // only the latest exclusion, of that file
        QVERIFY2(git.undoExclusion("sub/saved"), qPrintable(git.lastError()));
        QVERIFY(!QFileInfo::exists(rules));
        ChangeScan scan = git.changesSince(base, true);
        QVERIFY(scan.pendingExclusions.isEmpty());
        QVERIFY(listed(scan, "sub/saved"));
        QVERIFY(!git.undoExclusion("sub/saved")); // used up
        if (store == "project") {
            QCOMPARE(runGit(dir.path(), {"show", ":sub/saved"}), QByteArray("saved"));
        }

        // A new file next to existing rules without a final newline: they come back byte for byte
        writeFile(dir.filePath(".gitignore"), "# mine\r\n!keep");
        writeFile(dir.filePath("new"), "new file");
        QVERIFY2(git.excludeFile("new"), qPrintable(git.lastError()));
        QCOMPARE(readFile(dir.filePath(".gitignore")), QByteArray("# mine\r\n!keep\n/new\n"));
        QVERIFY(!listed(git.changesSince(base, true), "new"));
        QVERIFY2(git.undoExclusion("new"), qPrintable(git.lastError()));
        QCOMPARE(readFile(dir.filePath(".gitignore")), QByteArray("# mine\r\n!keep"));
        QVERIFY(listed(git.changesSince(base, true), "new"));

        // Rules edited since: nothing is changed, and the undo can be tried again once they are back
        QVERIFY2(git.excludeFile("new"), qPrintable(git.lastError()));
        writeFile(dir.filePath(".gitignore"), "# mine\r\n!keep\n/new\n!new\n/new\n");
        QVERIFY(!git.undoExclusion("new"));
        QVERIFY(git.lastError().contains(".gitignore"));
        QCOMPARE(readFile(dir.filePath(".gitignore")), QByteArray("# mine\r\n!keep\n/new\n!new\n/new\n"));
        writeFile(dir.filePath(".gitignore"), "# mine\r\n!keep\n/new\n");
        QVERIFY2(git.undoExclusion("new"), qPrintable(git.lastError()));
        QCOMPARE(readFile(dir.filePath(".gitignore")), QByteArray("# mine\r\n!keep"));

        // Undone after a checkpoint of the whole folder has recorded the removal
        QVERIFY2(git.excludeFile("sub/saved"), qPrintable(git.lastError()));
        QCOMPARE(git.createCheckpoint("all"), Git::Result::Created);
        bool ok = true;
        QVERIFY(git.fileContent(git.checkpoints().first().id, "sub/saved", &ok).isEmpty());
        QVERIFY(!ok);
        QVERIFY2(git.undoExclusion("sub/saved"), qPrintable(git.lastError()));
        QVERIFY(!QFileInfo::exists(rules));
        QCOMPARE(git.createCheckpoint("again"), Git::Result::Created);
        QCOMPARE(git.fileContent(git.checkpoints().first().id, "sub/saved"), QByteArray("changed"));

        if (store == "project") {
            // The version staged in the user's project is staged again, not later edits
            writeFile(dir.filePath("sub/staged"), "staged");
            runGit(dir.path(), {"add", "--", "sub/staged"});
            QVERIFY2(git.excludeFile("sub/staged"), qPrintable(git.lastError()));
            writeFile(dir.filePath("sub/staged"), "edited later");
            QVERIFY2(git.undoExclusion("sub/staged"), qPrintable(git.lastError()));
            QCOMPARE(runGit(dir.path(), {"show", ":sub/staged"}), QByteArray("staged"));
            QCOMPARE(readFile(dir.filePath("sub/staged")), QByteArray("edited later"));

            // Something staged where the file was since is never displaced
            runGit(dir.path(), {"add", "--", "sub/staged"});
            QVERIFY2(git.excludeFile("sub/staged"), qPrintable(git.lastError()));
            runGit(dir.path(), {"rm", "-q", "-r", "--cached", "--", "sub"});
            const QByteArray blob = runGit(dir.path(), {"hash-object", "-w", "--", "new"}).trimmed();
            runGit(dir.path(), {"update-index", "--add", "--cacheinfo", "100644," + QString::fromLatin1(blob) + ",sub"});
            const QByteArray index = runGit(dir.path(), {"ls-files", "-s"});
            QVERIFY(index.contains("\tsub\n"));
            QVERIFY(!git.undoExclusion("sub/staged"));
            QCOMPARE(runGit(dir.path(), {"ls-files", "-s"}), index);
            QCOMPARE(readFile(rules), QByteArray("/staged\n")); // and the undo is still there to retry
            runGit(dir.path(), {"rm", "-q", "--cached", "--", "sub"});
            QVERIFY2(git.undoExclusion("sub/staged"), qPrintable(git.lastError()));
            QVERIFY(!QFileInfo::exists(rules));
            runGit(dir.path(), {"add", "--", "sub"});

            // An unrelated same-size edit that only the index's timestamp reveals stays visible
            runGit(dir.path(), {"config", "core.trustctime", "false"});
            writeFile(dir.filePath("racy"), "1111");
            writeFile(dir.filePath("sub/plain"), "plain");
            const struct timespec past[2] = {{std::time(nullptr) - 3600, 0}, {std::time(nullptr) - 3600, 0}};
            auto backdate = [&past](const QString &file) {
                return ::utimensat(AT_FDCWD, QFile::encodeName(file).constData(), past, 0) == 0;
            };
            QVERIFY(backdate(dir.filePath("racy")));
            runGit(dir.path(), {"add", "--", "racy", "sub/plain"});
            QVERIFY(backdate(dir.filePath(".git/index")));
            writeFile(dir.filePath("racy"), "2222");
            QVERIFY(backdate(dir.filePath("racy")));
            QCOMPARE(runGit(dir.path(), {"diff-files", "--name-only"}), QByteArray("racy\n"));
            QVERIFY2(git.excludeFile("sub/plain"), qPrintable(git.lastError()));
            QCOMPARE(runGit(dir.path(), {"diff-files", "--name-only"}), QByteArray("racy\n"));
            QVERIFY2(git.undoExclusion("sub/plain"), qPrintable(git.lastError()));

            // A separate project's entry (a gitlink) is never excluded
            const QString head = QString::fromLatin1(runGit(dir.path(), {"rev-parse", "HEAD"}).trimmed());
            writeFile(dir.filePath("sub/link"), "a file where Git has a project");
            runGit(dir.path(), {"update-index", "--add", "--cacheinfo", "160000," + head + ",sub/link"});
            QVERIFY(!git.excludeFile("sub/link"));
            QVERIFY(!QFileInfo::exists(rules));
            QCOMPARE(runGit(dir.path(), {"ls-files", "-s", "--", "sub/link"}).left(7), QByteArray("160000 "));
            runGit(dir.path(), {"rm", "-q", "--cached", "--", "sub/link"});
            QVERIFY(QFile::remove(dir.filePath("sub/link")));

            // Something staged inside the file's name (as if it were a folder): refused, kept for a retry
            runGit(dir.path(), {"add", "--", "sub/staged"});
            QVERIFY2(git.excludeFile("sub/staged"), qPrintable(git.lastError()));
            runGit(dir.path(), {"update-index", "--add", "--cacheinfo",
                                "100644," + QString::fromLatin1(blob) + ",sub/staged/child"});
            QVERIFY(!git.undoExclusion("sub/staged"));
            QVERIFY2(git.lastError().contains("inside"), qPrintable(git.lastError()));
            QCOMPARE(readFile(rules), QByteArray("/staged\n"));
            runGit(dir.path(), {"rm", "-q", "--cached", "--", "sub/staged/child"});

            // The index keeps its permissions, and an alternate index in the environment is never used
            QVERIFY(QFile::setPermissions(dir.filePath(".git/index"), QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                                                       | QFileDevice::ReadGroup | QFileDevice::WriteGroup));
            QTemporaryDir elsewhere;
            const QString alternate = elsewhere.filePath("index");
            qputenv("GIT_INDEX_FILE", QFile::encodeName(alternate));
            const bool undone = git.undoExclusion("sub/staged");
            qunsetenv("GIT_INDEX_FILE");
            QVERIFY2(undone, qPrintable(git.lastError()));
            QVERIFY(!QFileInfo::exists(alternate));
            QCOMPARE(runGit(dir.path(), {"ls-files", "--", "sub/staged"}), QByteArray("sub/staged\n"));
            QVERIFY(QFileInfo(dir.filePath(".git/index")).permissions().testFlag(QFileDevice::WriteGroup));

            // Git's special index flags can't be given back, so such files are left alone, and the
            // undo of the exclusion before stays available
            writeFile(dir.filePath("sub/committed"), "committed");
            runGit(dir.path(), {"add", "--", "sub/committed"});
            runGit(dir.path(), {"commit", "-q", "-m", "committed"});
            runGit(dir.path(), {"rm", "-q", "--cached", "--", "sub/committed"});
            runGit(dir.path(), {"add", "-N", "--", "sub/committed"});
            writeFile(dir.filePath("sub/planned"), "content");
            runGit(dir.path(), {"add", "-N", "--", "sub/planned"});
            runGit(dir.path(), {"update-index", "--assume-unchanged", "--", "sub/saved"});
            QVERIFY2(git.excludeFile("sub/staged"), qPrintable(git.lastError()));
            for (const QString &file : {QString("sub/committed"), QString("sub/planned"), QString("sub/saved")}) {
                QVERIFY(!git.excludeFile(file));
                QVERIFY2(git.lastError().contains("special"), qPrintable(file + ": " + git.lastError()));
            }
            QCOMPARE(readFile(rules), QByteArray("/staged\n"));
            QCOMPARE(runGit(dir.path(), {"ls-files", "--", "sub/committed", "sub/planned", "sub/saved"}),
                     QByteArray("sub/committed\nsub/planned\nsub/saved\n"));
            QVERIFY2(git.undoExclusion("sub/staged"), qPrintable(git.lastError()));
            QVERIFY(!QFileInfo::exists(rules));

            // A staged version that Git no longer has: nothing changes and the undo stays available
            writeFile(dir.filePath("sub/staged"), "only ever staged");
            runGit(dir.path(), {"add", "--", "sub/staged"});
            const QString object = QString::fromLatin1(runGit(dir.path(), {"rev-parse", ":sub/staged"}).trimmed());
            QVERIFY2(git.excludeFile("sub/staged"), qPrintable(git.lastError()));
            const QString loose = dir.filePath(".git/objects/" + object.left(2) + "/" + object.mid(2));
            QVERIFY(QFile::setPermissions(loose, QFileDevice::ReadOwner | QFileDevice::WriteOwner));
            QVERIFY(QFile::remove(loose));
            QVERIFY(!git.undoExclusion("sub/staged"));
            QVERIFY(git.lastError().contains("no longer has"));
            QCOMPARE(runGit(dir.path(), {"ls-files", "--", "sub/staged"}), QByteArray());
            QCOMPARE(readFile(rules), QByteArray("/staged\n"));
            runGit(dir.path(), {"hash-object", "-w", "--", "sub/staged"});
            QVERIFY2(git.undoExclusion("sub/staged"), qPrintable(git.lastError()));
            QCOMPARE(runGit(dir.path(), {"show", ":sub/staged"}), QByteArray("only ever staged"));

            // Staged again since, and the old version pruned: the undo needs only to remove the rule
            writeFile(dir.filePath("sub/staged"), "another staged version");
            runGit(dir.path(), {"add", "--", "sub/staged"});
            const QString older = QString::fromLatin1(runGit(dir.path(), {"rev-parse", ":sub/staged"}).trimmed());
            QVERIFY2(git.excludeFile("sub/staged"), qPrintable(git.lastError()));
            writeFile(dir.filePath("sub/staged"), "newest staged version");
            runGit(dir.path(), {"add", "-f", "--", "sub/staged"});
            const QString olderLoose = dir.filePath(".git/objects/" + older.left(2) + "/" + older.mid(2));
            QVERIFY(QFile::setPermissions(olderLoose, QFileDevice::ReadOwner | QFileDevice::WriteOwner));
            QVERIFY(QFile::remove(olderLoose));
            QVERIFY2(git.undoExclusion("sub/staged"), qPrintable(git.lastError()));
            QVERIFY(!QFileInfo::exists(rules));
            QCOMPARE(runGit(dir.path(), {"show", ":sub/staged"}), QByteArray("newest staged version"));
        }

        // Files in the store that happen to have likely names are left alone
        const QString recordPath = git.gitDir() + "/file-rewind-exclusion";
        const QStringList bystanders {git.gitDir() + "/file-rewind-index", recordPath + ".previous",
                                      recordPath + ".claimed"};
        for (const QString &bystander : bystanders) {
            writeFile(bystander, "not ours");
        }
        writeFile(dir.filePath("sub/second"), "second");
        QVERIFY2(git.excludeFile("sub/second"), qPrintable(git.lastError()));
        QVERIFY2(git.excludeFile("sub/staged"), qPrintable(git.lastError())); // the previous record moves aside
        QVERIFY2(git.undoExclusion("sub/staged"), qPrintable(git.lastError()));
        QCOMPARE(readFile(rules), QByteArray("/second\n"));
        for (const QString &bystander : bystanders) {
            QCOMPARE(readFile(bystander), QByteArray("not ours"));
            QVERIFY(QFile::remove(bystander));
        }
        QVERIFY(QFile::remove(rules));
        QVERIFY(QFile::remove(dir.filePath("sub/second")));
        // ...and only a regular file is ever taken for the record
        QVERIFY(QDir().mkdir(recordPath));
        QVERIFY(!git.excludeFile("sub/staged"));
        QVERIFY(QFileInfo(recordPath).isDir());
        QVERIFY(!QFileInfo::exists(rules));
        QVERIFY(QDir().rmdir(recordPath));

        if (store != "system") { // the failure is made in this process, not in the helper's
            // A failed exclusion takes back what it changed, and the undo before stays available
            QVERIFY2(git.excludeFile("new"), qPrintable(git.lastError()));
            writeFile(dir.filePath("sub/failing"), "f");
            runGit(dir.path(), {"add", "--", "sub/failing"});
            Git::setFailExclusionForTesting(true);
            QVERIFY(!git.excludeFile("sub/failing"));
            Git::setFailExclusionForTesting(false);
            QVERIFY(!QFileInfo::exists(rules));
            QVERIFY2(git.undoExclusion("new"), qPrintable(git.lastError()));
            QCOMPARE(readFile(dir.filePath(".gitignore")), QByteArray("# mine\r\n!keep"));
            QVERIFY2(git.excludeFile("sub/failing"), qPrintable(git.lastError()));
            QCOMPARE(readFile(rules), QByteArray("/failing\n"));
            QVERIFY2(git.undoExclusion("sub/failing"), qPrintable(git.lastError()));
            QVERIFY(!QFileInfo::exists(rules));

            // A rule only partly written is taken back exactly, and the previous record keeps its
            // own file (even one this process could not read)
            QVERIFY2(git.excludeFile("new"), qPrintable(git.lastError()));
            const QString record = git.gitDir() + "/file-rewind-exclusion";
            const QByteArray saved = readFile(record);
            QVERIFY(QFile::setPermissions(record, {}));
            writeFile(dir.filePath("other"), "other");
            Git::setShortAppendForTesting(2);
            QVERIFY(!git.excludeFile("other"));
            Git::setShortAppendForTesting(-1);
            QCOMPARE(readFile(dir.filePath(".gitignore")), QByteArray("# mine\r\n!keep\n/new\n"));
            QCOMPARE(QFileInfo(record).permissions(), QFileDevice::Permissions());
            QVERIFY(QFile::setPermissions(record, QFileDevice::ReadOwner | QFileDevice::WriteOwner));
            QCOMPARE(readFile(record), saved);
            QVERIFY2(git.undoExclusion("new"), qPrintable(git.lastError()));
            QCOMPARE(readFile(dir.filePath(".gitignore")), QByteArray("# mine\r\n!keep"));
            QVERIFY2(git.excludeFile("other"), qPrintable(git.lastError()));
            QVERIFY2(git.undoExclusion("other"), qPrintable(git.lastError()));
            QCOMPARE(readFile(dir.filePath(".gitignore")), QByteArray("# mine\r\n!keep"));
            QVERIFY(QFile::remove(dir.filePath("other")));
        }

        // A same-length edit at the end of the rules is noticed too
        QVERIFY2(git.excludeFile("new"), qPrintable(git.lastError()));
        writeFile(dir.filePath(".gitignore"), "# mine\r\n!keep\n/wen\n");
        QVERIFY(!git.undoExclusion("new"));
        QCOMPARE(readFile(dir.filePath(".gitignore")), QByteArray("# mine\r\n!keep\n/wen\n"));
        // Nothing is left behind in the store but the record of the exclusion not undone
        QCOMPARE(QDir(git.gitDir()).entryList({"file-rewind-*", "*.lock", "*.claimed", "*.new-*"},
                                              QDir::Files | QDir::Hidden | QDir::System),
                 QStringList {"file-rewind-exclusion"});
        QCOMPARE(readFile(dir.filePath("sub/saved")), QByteArray("changed"));
    }

    // Running as root, an undo rechecks the store before it reads or changes anything
    void rootUndoExclusionRechecksTrust()
    {
        QTemporaryDir dir;
        initRepo(dir.path());
        writeFile(dir.filePath("a.txt"), "v1");
        Git::setRootTrustCheckForTesting(int(getuid()));
        Git git(dir.path());
        QCOMPARE(git.untrustedReason(), QString());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        writeFile(dir.filePath("new"), "new file");
        QVERIFY2(git.excludeFile("new"), qPrintable(git.lastError()));
        const QString record = git.gitDir() + "/file-rewind-exclusion";
        QVERIFY(QFileInfo::exists(record));
        const auto privateMode = QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner;
        QVERIFY(QFile::setPermissions(dir.path(), privateMode | QFileDevice::WriteGroup | QFileDevice::ExeGroup));
        QVERIFY(!git.undoExclusion("new"));
        QVERIFY(git.lastError().contains("other users"));
        QFile::setPermissions(dir.path(), privateMode);
        QVERIFY(QFileInfo::exists(record));
        QCOMPARE(readFile(dir.filePath(".gitignore")), QByteArray("/new\n"));
        QVERIFY2(git.undoExclusion("new"), qPrintable(git.lastError()));
        QVERIFY(!QFileInfo::exists(dir.filePath(".gitignore")));
        QVERIFY(!QFileInfo::exists(record));
    }

    void recreatedFileIsComparedWithSelectedCheckpoint_data()
    {
        QTest::addColumn<bool>("throughHelper");
        QTest::newRow("personal folder") << false;
        QTest::newRow("system folder") << true;
    }

    void recreatedFileIsComparedWithSelectedCheckpoint()
    {
        QFETCH(bool, throughHelper);
        QTemporaryDir dir, helperRoot;
        if (throughHelper && !useHelper(helperRoot)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        const QString name = QStringLiteral("sub/-[draft]\tcopy.txt");
        const QString file = dir.filePath(name);
        QVERIFY(QDir().mkdir(dir.filePath("sub")));
        writeFile(file, "saved line\n");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("before deletion"), Git::Result::Created);
        const QString before = git.checkpoints().first().id;
        QVERIFY(QFile::remove(file));
        QCOMPARE(git.createCheckpoint("deleted"), Git::Result::Created);
        const QString after = git.checkpoints().first().id;
        writeFile(file, "current line\n");
        const QByteArray originalIndex = readFile(git.gitDir() + "/index");
        QVERIFY(!originalIndex.isEmpty());

        const ChangeScan old = git.changesSince(before);
        QVERIFY2(old.ok(), qPrintable(old.error));
        QCOMPARE(old.changes.size(), 1);
        QCOMPARE(old.changes.first().kind, FileChange::Kind::Modified);
        QCOMPARE(old.changes.first().path, name);
        QVERIFY(!old.changes.first().permissionsOnly);
        const ChangeScan latest = git.changesSince(after);
        QVERIFY2(latest.ok(), qPrintable(latest.error));
        QCOMPARE(latest.changes.size(), 1);
        QCOMPARE(latest.changes.first().kind, FileChange::Kind::Added);
        bool ok = false;
        const QString patch = git.diff(before, {name}, &ok);
        QVERIFY2(ok, qPrintable(git.lastError()));
        QVERIFY2(patch.contains("-saved line\n+current line\n"), qPrintable(patch));
        QVERIFY(!patch.contains("/dev/null"));

        ignore(git, "*.txt\n");
        const ChangeScan ignored = git.changesSince(before);
        QVERIFY2(ignored.ok(), qPrintable(ignored.error));
        QCOMPARE(ignored.changes.size(), 1);
        QCOMPARE(ignored.changes.first().kind, FileChange::Kind::Modified);
        writeFile(file, "saved line\n");
        const ChangeScan identical = git.changesSince(before);
        QVERIFY2(identical.ok(), qPrintable(identical.error));
        QVERIFY(identical.changes.isEmpty());
        QVERIFY(git.diff(before, {name}, &ok).isEmpty());
        QVERIFY2(ok, qPrintable(git.lastError()));
        setMode(file, 0600);
        const ChangeScan permissions = git.changesSince(before);
        QVERIFY2(permissions.ok(), qPrintable(permissions.error));
        QCOMPARE(permissions.changes.size(), 1);
        QVERIFY(permissions.changes.first().permissionsOnly);
        QCOMPARE(readFile(git.gitDir() + "/index"), originalIndex);
    }

    void historicalDiffIncludesTrackedAdditions()
    {
        QTemporaryDir dir;
        initRepo(dir.path());
        writeFile(dir.filePath("recreated"), "old\n");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const QString one = git.checkpoints().first().id;
        QVERIFY(QFile::remove(dir.filePath("recreated")));
        writeFile(dir.filePath("new"), "added\n");
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Created);
        writeFile(dir.filePath("recreated"), "back\n");
        writeFile(dir.filePath("new"), "staged\n");
        runGit(dir.path(), {"add", "--", "new"});
        writeFile(dir.filePath("new"), "working\n");
        const QByteArray index = readFile(git.gitDir() + "/index");
        bool ok = false;
        const QString patch = git.diff(one, {"new", "recreated"}, &ok);
        QVERIFY2(ok, qPrintable(git.lastError()));
        QVERIFY2(patch.contains("-old\n+back\n"), qPrintable(patch));
        QVERIFY2(patch.contains("+working\n"), qPrintable(patch));
        QCOMPARE(patch.count("diff --git "), 2);
        QCOMPARE(readFile(git.gitDir() + "/index"), index);
    }

    void recreatedBinaryFilesAndLinksAreCompared()
    {
        QTemporaryDir dir;
        const QString file = dir.filePath("data.bin");
        const QString link = dir.filePath("shortcut");
        const QByteArray original("abc\0one", 7);
        writeFile(file, original);
        QVERIFY(QFile::link("old-target", link));
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const QString one = git.checkpoints().first().id;
        QVERIFY(QFile::remove(file));
        QVERIFY(QFile::remove(link));
        QCOMPARE(git.createCheckpoint("deleted"), Git::Result::Created);
        writeFile(file, QByteArray("abc\0two", 7)); // same size, different bytes after the NUL
        QVERIFY(QFile::link("new-target", link));
        const ChangeScan changed = git.changesSince(one);
        QVERIFY2(changed.ok(), qPrintable(changed.error));
        QCOMPARE(changed.changes.size(), 2);
        for (const FileChange &change : changed.changes) {
            QCOMPARE(change.kind, FileChange::Kind::Modified);
        }
        bool ok = false;
        const QString patch = git.diff(one, {"data.bin", "shortcut"}, &ok);
        QVERIFY2(ok, qPrintable(git.lastError()));
        QVERIFY2(patch.contains("Binary files"), qPrintable(patch));
        QVERIFY2(patch.contains("-old-target") && patch.contains("+new-target"), qPrintable(patch));
        writeFile(file, original);
        QVERIFY(QFile::remove(link));
        QVERIFY(QFile::link("old-target", link));
        const ChangeScan same = git.changesSince(one);
        QVERIFY2(same.ok(), qPrintable(same.error));
        QVERIFY(same.changes.isEmpty());
    }

    void unreadableRecreatedFileReportsComparisonError()
    {
        if (getuid() == 0) {
            QSKIP("root can read the file");
        }
        QTemporaryDir dir;
        const QString path = dir.filePath("document");
        writeFile(path, "old");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const QString one = git.checkpoints().first().id;
        QVERIFY(QFile::remove(path));
        QCOMPARE(git.createCheckpoint("deleted"), Git::Result::Created);
        writeFile(path, "new");
        setMode(path, 0000);
        const ChangeScan scan = git.changesSince(one);
        bool ok = true;
        const QString patch = git.diff(one, {"document"}, &ok);
        setMode(path, 0600);
        QVERIFY(!scan.ok());
        QVERIFY2(scan.error.contains("document"), qPrintable(scan.error));
        QVERIFY(!ok);
        QVERIFY(patch.isEmpty());
        QVERIFY2(git.lastError().contains("document"), qPrintable(git.lastError()));
    }

    void failedChangeScanIsDistinctFromClean()
    {
        QTemporaryDir dir;
        writeFile(dir.filePath("notes"), "saved");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const QString id = git.checkpoints().first().id;
        const QString index = git.gitDir() + "/index";
        const QByteArray original = readFile(index);
        QVERIFY(!original.isEmpty());
        writeFile(index, "damaged index");
        const ChangeScan failed = git.changesSince(id);
        QVERIFY(!failed.ok());
        QVERIFY2(failed.error.contains("index"), qPrintable(failed.error));
        QVERIFY(failed.changes.isEmpty());
        // With no baseline, the first command that reads the damaged index is the untracked listing.
        const ChangeScan untracked = git.changesSince({});
        QVERIFY(!untracked.ok());
        QVERIFY2(untracked.error.contains("index"), qPrintable(untracked.error));
        QVERIFY(untracked.incompleteNote.isEmpty());
        writeFile(index, original);
        const ChangeScan clean = git.changesSince(id);
        QVERIFY2(clean.ok(), qPrintable(clean.error));
        QVERIFY(clean.changes.isEmpty());
    }

    void missingFolderScanChecksCheckpointTree()
    {
        QTemporaryDir root;
        const QString folder = root.filePath("work");
        QVERIFY(QDir().mkdir(folder));
        writeFile(folder + "/notes", "saved");
        Git git(folder);
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const QString id = git.checkpoints().first().id;
        QVERIFY(QDir(root.path()).rename("work", "moved"));
        const ChangeScan missing = git.changesSince(id);
        QVERIFY2(missing.ok(), qPrintable(missing.error));
        QCOMPARE(missing.changes.size(), 1);
        QCOMPARE(missing.changes.first().kind, FileChange::Kind::Deleted);
        const ChangeScan failed = git.changesSince(QString(40, '1'));
        QVERIFY(!failed.ok());
        QVERIFY(failed.changes.isEmpty());
    }

    void unreadableFolderLeavesChangeScanIncomplete_data()
    {
        QTest::addColumn<bool>("tracked");
        QTest::addColumn<bool>("ignored");
        QTest::addColumn<bool>("throughHelper");
        QTest::newRow("untracked folder") << false << false << false;
        QTest::newRow("folder with saved files") << true << false << false;
        QTest::newRow("saved files below an ignored folder") << true << true << false;
        QTest::newRow("folder with saved files through helper") << true << false << true;
    }

    void unreadableFolderLeavesChangeScanIncomplete()
    {
        if (getuid() == 0) {
            QSKIP("root can list the closed folder");
        }
        QFETCH(bool, tracked);
        QFETCH(bool, ignored);
        QFETCH(bool, throughHelper);
        QTemporaryDir dir, helperRoot;
        if (throughHelper && !useHelper(helperRoot)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        writeFile(dir.filePath("notes"), "saved");
        const QString name = tracked ? QStringLiteral("closed") : QStringLiteral("it's closed\ntoday");
        const QString closed = dir.filePath(name);
        QVERIFY(QDir().mkpath(closed + "/sub"));
        setMode(closed, 0700);
        if (tracked) {
            writeFile(closed + "/a.txt", "saved");
            writeFile(closed + "/sub/b.txt", "saved");
            writeFile(dir.filePath("gone.txt"), "saved");
        }
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const QString id = git.checkpoints().first().id;
        if (ignored) {
            ignore(git, "closed/\n"); // ls-files skips it: the exact lookup must identify the closed folder
        }
        if (tracked) {
            QVERIFY(QFile::remove(dir.filePath("gone.txt")));
        }
        writeFile(closed + "/draft", "unsaved");
        writeFile(dir.filePath("notes"), "changed"); // the tracked part of the scan succeeds
        setMode(closed, 0000);
        const ChangeScan partial = git.changesSince(id);
        writeFile(dir.filePath("notes"), "saved");
        if (tracked) {
            writeFile(dir.filePath("gone.txt"), "saved");
        }
        const ChangeScan contentsUnchanged = git.changesSince(id);
        setMode(closed, 0700);
        QVERIFY2(partial.ok(), qPrintable(partial.error));
        QStringList modified, deleted;
        for (const FileChange &change : partial.changes) {
            if (change.permissionsOnly) {
                QVERIFY(change.folder);
                QCOMPARE(change.path, name);
            } else if (change.kind == FileChange::Kind::Deleted) {
                deleted << change.path;
            } else {
                QCOMPARE(change.kind, FileChange::Kind::Modified);
                modified << change.path;
            }
        }
        QCOMPARE(modified, QStringList {"notes"});
        QCOMPARE(deleted, tracked ? QStringList {"gone.txt"} : QStringList {});
        QCOMPARE(partial.incompleteNote.section(":\n", 1), name + '/');
        QVERIFY2(contentsUnchanged.ok(), qPrintable(contentsUnchanged.error));
        for (const FileChange &change : contentsUnchanged.changes) {
            QVERIFY(change.permissionsOnly);
            QCOMPARE(change.path, name);
        }
        QCOMPARE(contentsUnchanged.incompleteNote, partial.incompleteNote);
        const ChangeScan readable = git.changesSince(id);
        QVERIFY2(readable.ok(), qPrintable(readable.error));
        QVERIFY(readable.incompleteNote.isEmpty());
        QCOMPARE(readable.changes.size(), ignored ? 0 : 1);
        if (!ignored) {
            QCOMPARE(readable.changes.first().path, name + "/draft");
        }
    }

    // Permission-only changes are listed, so they can be saved and restored like any other change
    void permissionChangesAreListed()
    {
        QTemporaryDir dir;
        writeFile(dir.path() + "/a.txt", "same");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        setMode(dir.path() + "/a.txt", 0600);
        const QList<FileChange> unsaved = git.changesSince(one.id).changes;
        QCOMPARE(unsaved.size(), 1);
        QVERIFY(unsaved.first().permissionsOnly);
        QCOMPARE(git.createCheckpoint("private"), Git::Result::Created);
        const ChangeScan latest = git.changesSince(git.checkpoints().first().id);
        QVERIFY2(latest.ok(), qPrintable(latest.error));
        QVERIFY(latest.changes.isEmpty());
        const QList<FileChange> sinceOne = git.changesSince(one.id).changes;
        QCOMPARE(sinceOne.size(), 1);
        QVERIFY(sinceOne.first().permissionsOnly);
        QVERIFY(git.restoreFiles(one, {"a.txt"}));
        QCOMPARE(modeOf(dir.path() + "/a.txt"), mode_t(0644));
    }

    // A deleted folder recreated by an interrupted restore stays private
    void interruptedFolderRecreationStaysPrivate()
    {
        QTemporaryDir parent;
        const QString folder = parent.path() + "/protected";
        QVERIFY(QDir().mkpath(folder));
        writeFile(folder + "/a.txt", "v1");
        setMode(folder, 0755);
        Git git(folder);
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QVERIFY(QDir(folder).removeRecursively());
        Git::setFailMetadataForTesting(true);
        const bool ok = git.restoreFolder(one);
        Git::setFailMetadataForTesting(false);
        QVERIFY(!ok);
        QCOMPARE(modeOf(folder), mode_t(0700));
        QCOMPARE(modeOf(folder + "/a.txt") & 077, mode_t(0));
    }

    // The helper's permission operations belong to a checkpoint or restore the caller is doing now
    void helperMetadataNeedsTheRestoreInProgress()
    {
        QTemporaryDir root;
        QTemporaryDir dir;
        if (!useHelper(root)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        writeFile(dir.path() + "/a.txt", "v1");
        setMode(dir.path() + "/a.txt", 0755);
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const QString one = git.checkpoints().first().id;
        writeFile(dir.path() + "/a.txt", "v2");
        setMode(dir.path() + "/a.txt", 0644);
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Created);
        const QString two = git.checkpoints().first().id;
        const QStringList apply {"apply-metadata", git.gitDir(), git.folder(), one, two, "files", "--", "a.txt"};

        QCOMPARE(Cmd::runHelper(apply).exitCode, 3); // not locked by the caller
        QCOMPARE(Cmd::runHelper({"lock", git.gitDir(), git.folder()}).exitCode, 0);
        QVERIFY(Cmd::runHelper({"record-metadata", git.gitDir(), git.folder(), "--"}).exitCode != 0); // note exists
        QVERIFY(Cmd::runHelper({"apply-metadata", git.gitDir(), git.folder(), one, one, "files", "--", "a.txt"})
                    .exitCode
                != 0); // "safety" isn't the latest checkpoint
        // one's 0755 belongs to one's contents ("v1"); the file now holds "v2": refused, left as it is
        QVERIFY(Cmd::runHelper(apply).exitCode != 0);
        QCOMPARE(modeOf(dir.path() + "/a.txt"), mode_t(0644));
        QCOMPARE(Cmd::runHelper({"unlock", git.gitDir(), git.folder()}).exitCode, 0);
    }

    // ---- item 5, eighth round ----

    // The empty folder git needs for a deleted folder belongs to the central store, never sits next
    // to a store: deleting an old in-folder store leaves the user's own ".git.empty" alone
    void deletingCheckpointsKeepsUserFolders()
    {
        QTemporaryDir dir;
        initRepo(dir.path());
        QVERIFY(QDir().mkpath(dir.path() + "/.git.empty"));
        writeFile(dir.path() + "/.git.empty/my-document", "mine");
        Git git(dir.path());
        QCOMPARE(git.storage(), Git::Storage::InFolder);
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        QVERIFY(git.deleteAllCheckpoints());
        QVERIFY(!QFileInfo::exists(dir.path() + "/.git"));
        QCOMPARE(readFile(dir.path() + "/.git.empty/my-document"), QByteArray("mine"));

        // A deleted folder with central checkpoints: read with the store root's empty folder
        QTemporaryDir parent;
        const QString folder = parent.path() + "/gone";
        QVERIFY(QDir().mkpath(folder));
        writeFile(folder + "/a.txt", "v1");
        Git central(folder);
        QCOMPARE(central.storage(), Git::Storage::Central);
        QCOMPARE(central.createCheckpoint("one"), Git::Result::Created);
        QVERIFY(QDir(folder).removeRecursively());
        QCOMPARE(central.checkpoints().size(), 1);
        const QString empty = QFileInfo(central.gitDir()).absolutePath() + "/empty";
        QVERIFY(QFileInfo(empty).isDir());
        QVERIFY(!QFileInfo::exists(central.gitDir() + ".empty"));
        QVERIFY(central.deleteAllCheckpoints());
        QVERIFY(QFileInfo(empty).isDir() && QDir(empty).isEmpty());
    }

    // Rules for how files are stored (.gitattributes) decide what git writes: a restore that would
    // change them is refused before anything changes; restoring other files is fine
    void restoreChangingGitattributesIsRefused()
    {
        QTemporaryDir dir;
        writeFile(dir.path() + "/.gitattributes", "*.txt text eol=crlf\n");
        writeFile(dir.path() + "/a.txt", "one\n");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QFile::remove(dir.path() + "/.gitattributes");
        writeFile(dir.path() + "/a.txt", "two\n");
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Created);
        const qsizetype count = git.checkpoints().size();

        QVERIFY(!git.restoreFolder(one));
        QVERIFY(git.lastError().contains(".gitattributes"));
        QVERIFY(!git.restoreFiles(one, {".gitattributes", "a.txt"}));
        QVERIFY(git.lastError().contains(".gitattributes"));
        QCOMPARE(readFile(dir.path() + "/a.txt"), QByteArray("two\n"));
        QVERIFY(!QFileInfo::exists(dir.path() + "/.gitattributes"));
        QCOMPARE(git.checkpoints().size(), count);

        // Without the rules: written as stored, under the rules in place now
        QVERIFY(git.restoreFiles(one, {"a.txt"}));
        QCOMPARE(readFile(dir.path() + "/a.txt"), QByteArray("one\n"));
        QVERIFY(!QFileInfo::exists(dir.path() + "/.gitattributes"));
    }

    // The check, the restore itself and applying permissions are one restore: for the same lock
    // holder, in that order, each once
    void restoreStepsBelongToOneLockHolder()
    {
        QTemporaryDir dir;
        writeFile(dir.path() + "/a.txt", "v1");
        setMode(dir.path() + "/a.txt", 0640);
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const QString one = git.checkpoints().first().id;
        writeFile(dir.path() + "/a.txt", "v2");
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Created);
        const QString two = git.checkpoints().first().id;
        const QStringList files {"a.txt"};

        QVERIFY(!git.checkPrivateCreationHere(one, two, files, false)); // the folder isn't locked
        Git::setLockHolderForTesting("100:1");
        QVERIFY(!git.checkPrivateCreationHere(one, one, files, false)); // "safety" isn't the latest
        QVERIFY(git.checkPrivateCreationHere(one, two, files, false));
        // Interrupted: the holder went away. A later one can't do the restore or apply permissions,
        // and the first one can't come back to it either: the plan is gone
        Git::setLockHolderForTesting("200:2");
        QVERIFY(!git.restoreCheckoutHere(one, two, files, false));
        QVERIFY(!git.applyMetadataHere(one, two, files, false));
        Git::setLockHolderForTesting("100:1");
        QVERIFY(!git.restoreCheckoutHere(one, two, files, false));
        QCOMPARE(readFile(dir.path() + "/a.txt"), QByteArray("v2"));
        // Permissions only after the restore; the restore only with the checked selection
        QVERIFY(git.checkPrivateCreationHere(one, two, files, false));
        QVERIFY(!git.applyMetadataHere(one, two, files, false));
        QVERIFY(git.checkPrivateCreationHere(one, two, files, false));
        QVERIFY(!git.restoreCheckoutHere(one, two, {"a.txt", "b.txt"}, false));
        QCOMPARE(readFile(dir.path() + "/a.txt"), QByteArray("v2"));

        QVERIFY(git.checkPrivateCreationHere(one, two, files, false));
        QVERIFY(git.restoreCheckoutHere(one, two, files, false));
        QCOMPARE(readFile(dir.path() + "/a.txt"), QByteArray("v1"));
        QCOMPARE(modeOf(dir.path() + "/a.txt"), mode_t(0600)); // private until its permissions are applied
        Git::setLockHolderForTesting("200:2");
        QVERIFY(!git.applyMetadataHere(one, two, files, false)); // another holder: refused, plan dropped
        Git::setLockHolderForTesting("100:1");
        QVERIFY(!git.applyMetadataHere(one, two, files, false));
        QCOMPARE(modeOf(dir.path() + "/a.txt"), mode_t(0600));

        QVERIFY(git.checkPrivateCreationHere(one, two, files, false));
        QVERIFY(git.restoreCheckoutHere(one, two, files, false));
        QVERIFY(git.applyMetadataHere(one, two, files, false));
        QCOMPARE(modeOf(dir.path() + "/a.txt"), mode_t(0640));
        QVERIFY(!git.applyMetadataHere(one, two, files, false)); // once
        Git::setLockHolderForTesting({});
    }

    // ---- item 5, ninth round ----

    // A file git leaves in place (clean under conversion rules that did not change) gets its
    // recorded permissions: its bytes are checked before anything is written
    void unchangedConvertedFileGetsItsPermissions()
    {
        QTemporaryDir dir;
        writeFile(dir.path() + "/.gitattributes", "p text eol=crlf\n");
        writeFile(dir.path() + "/p", "line\n"); // LF on disk, although git would write CRLF
        setMode(dir.path() + "/p", 0644);
        writeFile(dir.path() + "/sibling", "first");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        setMode(dir.path() + "/p", 0600);
        writeFile(dir.path() + "/sibling", "second");
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Created);

        QVERIFY2(git.restoreFolder(one), qPrintable(git.lastError()));
        QCOMPARE(readFile(dir.path() + "/p"), QByteArray("line\n"));
        QCOMPARE(modeOf(dir.path() + "/p"), mode_t(0644));
        QCOMPARE(readFile(dir.path() + "/sibling"), QByteArray("first"));
    }

    // A deleted folder whose checkpoint has rules for storing files: refused before the folder is
    // made again or anything is saved
    void deletedFolderWithRulesStaysDeleted()
    {
        QTemporaryDir parent;
        const QString folder = parent.path() + "/protected";
        QVERIFY(QDir().mkpath(folder));
        writeFile(folder + "/.gitattributes", "*.txt text\n");
        writeFile(folder + "/a.txt", "v1\n");
        Git git(folder);
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QVERIFY(QDir(folder).removeRecursively());
        const qsizetype count = git.checkpoints().size();
        QVERIFY(!git.restoreFolder(one));
        QVERIFY(git.lastError().contains(".gitattributes"));
        QVERIFY(!QFileInfo::exists(folder));
        QCOMPARE(git.checkpoints().size(), count);
    }

    // The scope is one thing: the whole folder names no paths, files name at least one
    void restoreScopeMustMatchPaths()
    {
        QTemporaryDir dir;
        writeFile(dir.path() + "/a.txt", "v1");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const QString one = git.checkpoints().first().id;
        writeFile(dir.path() + "/a.txt", "v2");
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Created);
        const QString two = git.checkpoints().first().id;
        Git::setLockHolderForTesting("100:1");
        QVERIFY(!git.checkPrivateCreationHere(one, two, {"a.txt"}, true));
        QVERIFY(!git.checkPrivateCreationHere(one, two, {}, false));
        QVERIFY(git.checkPrivateCreationHere(one, two, {"a.txt"}, false));
        QVERIFY(!git.restoreCheckoutHere(one, two, {"a.txt"}, true));
        QCOMPARE(readFile(dir.path() + "/a.txt"), QByteArray("v2"));
        Git::setLockHolderForTesting({});
    }

    // Permissions go only to the objects the restore made: a folder swapped after the restore
    // keeps its private mode
    void applyNeedsTheObjectsTheRestoreMade()
    {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.path() + "/sub"));
        setMode(dir.path() + "/sub", 0755);
        writeFile(dir.path() + "/sub/x", "x");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const QString one = git.checkpoints().first().id;
        QVERIFY(QDir(dir.path() + "/sub").removeRecursively());
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Created);
        const QString two = git.checkpoints().first().id;

        Git::setLockHolderForTesting("100:1");
        QVERIFY(git.checkPrivateCreationHere(one, two, {"sub/x"}, false));
        QVERIFY(git.restoreCheckoutHere(one, two, {"sub/x"}, false));
        QCOMPARE(modeOf(dir.path() + "/sub"), mode_t(0700));
        QVERIFY(QDir().rename(dir.path() + "/sub", dir.path() + "/made"));
        QVERIFY(::mkdir(QFile::encodeName(dir.path() + "/sub").constData(), 0700) == 0);
        QVERIFY(QFile::rename(dir.path() + "/made/x", dir.path() + "/sub/x"));
        QVERIFY(!git.applyMetadataHere(one, two, {"sub/x"}, false));
        QVERIFY(git.lastError().contains("sub"));
        QCOMPARE(modeOf(dir.path() + "/sub"), mode_t(0700));
        Git::setLockHolderForTesting({});
    }

    // Each holding of the lock is its own: a check made under one can't be carried on under the next
    void restoreStepsNeedTheSameHoldingOfTheLock()
    {
        QTemporaryDir dir;
        writeFile(dir.path() + "/a.txt", "v1");
        setMode(dir.path() + "/a.txt", 0640);
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const QString one = git.checkpoints().first().id;
        writeFile(dir.path() + "/a.txt", "v2");
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Created);
        const QString two = git.checkpoints().first().id;
        const QStringList files {"a.txt"};

        QVERIFY(git.lockStore());
        QVERIFY(git.checkPrivateCreationHere(one, two, files, false));
        git.unlockStore();
        QVERIFY(git.lockStore());
        QVERIFY(!git.restoreCheckoutHere(one, two, files, false));
        QCOMPARE(readFile(dir.path() + "/a.txt"), QByteArray("v2"));
        QVERIFY(git.checkPrivateCreationHere(one, two, files, false));
        QVERIFY(git.restoreCheckoutHere(one, two, files, false));
        QVERIFY(git.lockStore()); // nested: still the same holding
        QVERIFY(git.applyMetadataHere(one, two, files, false));
        git.unlockStore();
        git.unlockStore();
        QCOMPARE(readFile(dir.path() + "/a.txt"), QByteArray("v1"));
        QCOMPARE(modeOf(dir.path() + "/a.txt"), mode_t(0640));
    }

    // ---- item 5, tenth round ----

    // Hard links: a file with other names can't get permissions of its own, so the restore is
    // refused (selected or whole) and nothing changes
    void hardLinkedFilesAreNotWidened()
    {
        QTemporaryDir dir;
        const QString a = dir.path() + "/a";
        const QString b = dir.path() + "/b";
        writeFile(a, "same");
        setMode(a, 0644);
        writeFile(b, "same");
        setMode(b, 0600);
        writeFile(dir.path() + "/c", "first");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QVERIFY(QFile::remove(a));
        QCOMPARE(::link(QFile::encodeName(b).constData(), QFile::encodeName(a).constData()), 0);
        writeFile(dir.path() + "/c", "second");
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Created);

        QVERIFY(!git.restoreFiles(one, {"a"}));
        QVERIFY(git.lastError().contains("hard links"));
        QCOMPARE(modeOf(a), mode_t(0600));
        QCOMPARE(modeOf(b), mode_t(0600));
        QVERIFY(!git.restoreFolder(one));
        QVERIFY(git.lastError().contains("hard links"));
        QCOMPARE(modeOf(a), mode_t(0600));
        QCOMPARE(modeOf(b), mode_t(0600));
        QCOMPARE(readFile(dir.path() + "/c"), QByteArray("second"));
        struct stat sa {};
        struct stat sb {};
        QVERIFY(::stat(QFile::encodeName(a).constData(), &sa) == 0 && ::stat(QFile::encodeName(b).constData(), &sb) == 0);
        QCOMPARE(sa.st_ino, sb.st_ino); // still one file
    }

    // An old in-folder repository with SHA-256 object ids: contents are checked in that format
    void sha256RepositoryRestoresPermissions()
    {
        // Only this repository's settings: a personal core.autocrlf would hide raw blob checks
        const EnvOverride global("GIT_CONFIG_GLOBAL", "/dev/null");
        const EnvOverride system("GIT_CONFIG_NOSYSTEM", "1");
        QTemporaryDir dir;
        runGit(dir.path(), {"init", "-q", "--object-format=sha256"});
        if (runGit(dir.path(), {"rev-parse", "--show-object-format"}).trimmed() != "sha256") {
            QSKIP("this git has no SHA-256 repositories");
        }
        runGit(dir.path(), {"config", "core.autocrlf", "false"});
        writeFile(dir.path() + "/a.txt", "v1");
        setMode(dir.path() + "/a.txt", 0644);
        Git git(dir.path());
        QCOMPARE(git.storage(), Git::Storage::InFolder);
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        writeFile(dir.path() + "/a.txt", "v2");
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Created);
        QVERIFY2(git.restoreFiles(one, {"a.txt"}), qPrintable(git.lastError()));
        QCOMPARE(readFile(dir.path() + "/a.txt"), QByteArray("v1"));
        QCOMPARE(modeOf(dir.path() + "/a.txt"), mode_t(0644));
    }

    // New stores use SHA-1 ids whatever the personal default is
    void newStoresUseSha1()
    {
        QTemporaryDir config;
        writeFile(config.path() + "/gitconfig", "[init]\n\tdefaultObjectFormat = sha256\n");
        const EnvOverride global("GIT_CONFIG_GLOBAL", QFile::encodeName(config.path() + "/gitconfig"));
        QTemporaryDir dir;
        writeFile(dir.path() + "/a.txt", "v1");
        Git git(dir.path());
        QCOMPARE(git.storage(), Git::Storage::Central);
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        QCOMPARE(runGit(dir.path(), {"--git-dir=" + git.gitDir(), "rev-parse", "--show-object-format"}).trimmed(),
                 QByteArray("sha1"));
    }

    // ---- item 5, eleventh round ----

    // A store that writes symlinks as plain files (core.symlinks=false): a restore that would
    // create a link is refused before anything changes; other files can still be restored
    void storeWithoutSymlinksRefusesLinks_data()
    {
        QTest::addColumn<bool>("wholeFolder");
        QTest::newRow("whole folder") << true;
        QTest::newRow("files") << false;
    }
    void storeWithoutSymlinksRefusesLinks()
    {
        QFETCH(bool, wholeFolder);
        QTemporaryDir dir;
        initRepo(dir.path());
        runGit(dir.path(), {"config", "core.symlinks", "false"});
        writeFile(dir.path() + "/doc", "first");
        const QByteArray shortcut = QFile::encodeName(dir.path() + "/shortcut");
        QCOMPARE(::symlink("doc", shortcut.constData()), 0);
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QVERIFY(QFile::remove(dir.path() + "/shortcut"));
        writeFile(dir.path() + "/doc", "second");
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Created);

        QVERIFY(wholeFolder ? !git.restoreFolder(one) : !git.restoreFiles(one, {"shortcut", "doc"}));
        QVERIFY(git.lastError().contains("shortcut"));
        QCOMPARE(readFile(dir.path() + "/doc"), QByteArray("second"));
        struct stat st {};
        QVERIFY(::lstat(shortcut.constData(), &st) != 0);

        QVERIFY2(git.restoreFiles(one, {"doc"}), qPrintable(git.lastError()));
        QCOMPARE(readFile(dir.path() + "/doc"), QByteArray("first"));
    }

    // ---- CODE_REVIEW item 6: personal checkpoint stores are private ----

    void personalStoresArePrivate()
    {
        if (getuid() == 0) {
            QSKIP("root keeps checkpoints in the system store");
        }
        // (the suite runs with umask 022, which would make new folders 0755)
        QTemporaryDir dir;
        writeFile(dir.path() + "/secret", "key");
        setMode(dir.path() + "/secret", 0600);
        Git git(dir.path());
        QCOMPARE(git.storage(), Git::Storage::Central);
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        QCOMPARE(modeOf(Git::userStoreRoot()), mode_t(0700));
        QCOMPARE(modeOf(git.gitDir()), mode_t(0700));

        // Left open by an older version: tightened on the next checkpoint
        setMode(Git::userStoreRoot(), 0775);
        setMode(git.gitDir(), 0755);
        writeFile(dir.path() + "/secret", "new key");
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Created);
        QCOMPARE(modeOf(Git::userStoreRoot()), mode_t(0700));
        QCOMPARE(modeOf(git.gitDir()), mode_t(0700));
        // ...and as soon as the program starts (it lists the protected folders), hidden folders'
        // stores included, but nothing that isn't one of this program's stores
        QTemporaryDir parent;
        const QString hidden = parent.path() + "/.config";
        QVERIFY(QDir().mkpath(hidden));
        writeFile(hidden + "/settings", "x");
        Git hiddenGit(hidden);
        QCOMPARE(hiddenGit.createCheckpoint("one"), Git::Result::Created);
        QVERIFY(QFileInfo(hiddenGit.gitDir()).fileName().startsWith('.'));
        const QString unrelated = Git::userStoreRoot() + "/unrelated.git";
        runGit(Git::userStoreRoot(), {"init", "-q", "--bare", unrelated});
        QVERIFY(QFileInfo(unrelated + "/config").exists());
        for (const QString &path : {Git::userStoreRoot(), git.gitDir(), hiddenGit.gitDir(), unrelated}) {
            setMode(path, 0755);
        }
        const QStringList listed = Git::protectedFolders();
        QVERIFY(listed.contains(git.folder()));
        QVERIFY(listed.contains(hiddenGit.folder()));
        QCOMPARE(modeOf(Git::userStoreRoot()), mode_t(0700));
        QCOMPARE(modeOf(git.gitDir()), mode_t(0700));
        QCOMPARE(modeOf(hiddenGit.gitDir()), mode_t(0700));
        QCOMPARE(modeOf(unrelated), mode_t(0755)); // not ours: listed nowhere, left alone
        QVERIFY(QDir(unrelated).removeRecursively());

        // A large (valid) settings file is read completely
        {
            QFile config(git.gitDir() + "/config");
            QVERIFY(config.open(QIODevice::Append));
            config.write("# " + QByteArray(1024 * 1024 + 10, 'x') + "\n");
        }
        setMode(git.gitDir(), 0755);
        QVERIFY(Git::protectedFolders().contains(git.folder()));
        QCOMPARE(modeOf(git.gitDir()), mode_t(0700));

        // Even folders their owner can't read (but may change) are made private
        setMode(Git::userStoreRoot(), 0355);
        setMode(git.gitDir(), 0755);
        QVERIFY(Git::protectedFolders().contains(git.folder()));
        QCOMPARE(modeOf(Git::userStoreRoot()), mode_t(0700));
        QCOMPARE(modeOf(git.gitDir()), mode_t(0700));
        setMode(git.gitDir(), 0355);
        QVERIFY(Git::protectedFolders().contains(git.folder()));
        QCOMPARE(modeOf(git.gitDir()), mode_t(0700));

        // A store root that is a symlink is not used, and nothing it points to is changed
        QTemporaryDir elsewhere;
        const QString target = elsewhere.path() + "/target";
        QVERIFY(QDir().mkpath(target));
        QProcess::execute("cp", {"-a", git.gitDir(), target + "/"});
        const QString copied = target + '/' + QFileInfo(git.gitDir()).fileName();
        setMode(target, 0755);
        setMode(copied, 0755);
        QVERIFY(QFile::link(target, elsewhere.path() + "/link"));
        Git::setStoreRootsForTesting(elsewhere.path() + "/link", roots.path() + "/system");
        QVERIFY(Git::protectedFolders().isEmpty());
        Git::setStoreRootsForTesting(roots.path() + "/user", roots.path() + "/system");
        QCOMPARE(modeOf(target), mode_t(0755));
        QCOMPARE(modeOf(copied), mode_t(0755));
    }

    // ---- CODE_REVIEW item 8: nested Git projects are named, not silently left out ----

    // The folders a checkpoint's warning lists as separate projects (the lines after its first)
    static QStringList listedProjects(const Git &git)
    {
        const QString warning = git.lastWarning();
        return warning.isEmpty() ? QStringList() : warning.section(QStringLiteral("\n\n"), 0, 0).split('\n').mid(1);
    }
    // A Git project with one commit inside folder
    static void makeProject(const QString &folder)
    {
        QVERIFY(QDir().mkpath(folder));
        runGit(folder, {"init", "-q"});
        writeFile(folder + "/code.c", "int x;");
        runGit(folder, {"add", "code.c"});
        runGit(folder, {"-c", "commit.gpgsign=false", "commit", "-q", "-m", "start"});
        QVERIFY(!runGit(folder, {"rev-parse", "-q", "--verify", "HEAD"}).trimmed().isEmpty());
    }

    void nestedProjectsAreReported()
    {
        QTemporaryDir dir;
        writeFile(dir.path() + "/notes.txt", "mine");
        makeProject(dir.path() + "/project");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Partial);
        QCOMPARE(listedProjects(git), QStringList {"project"});
        const QString one = git.checkpoints().first().id;
        QCOMPARE(git.fileContent(one, "notes.txt"), QByteArray("mine"));
        QVERIFY(runGit(dir.path(), {"--git-dir=" + git.gitDir(), "ls-tree", one, "project"}).startsWith("160000 commit "));

        // Its files changed, which the checkpoint can't see: still said
        writeFile(dir.path() + "/project/code.c", "int y;");
        QCOMPARE(git.createCheckpoint("two"), Git::Result::NothingToSave);
        QCOMPARE(listedProjects(git), QStringList {"project"});

        // Saving only other files: nothing to report about them
        writeFile(dir.path() + "/notes.txt", "changed");
        QCOMPARE(git.createCheckpoint("three", Checkpoint::Kind::Manual, {"notes.txt"}), Git::Result::Created);
        QVERIFY(git.lastWarning().isEmpty());

        // A folder without any
        QTemporaryDir plain;
        writeFile(plain.path() + "/a.txt", "a");
        Git plainGit(plain.path());
        QCOMPARE(plainGit.createCheckpoint("one"), Git::Result::Created);
        QVERIFY(plainGit.lastWarning().isEmpty());
    }

    // Found on disk: also when the folder's own ignore rules hide the project, or git can't name it
    void hiddenNestedProjectsAreReported()
    {
        QTemporaryDir dir;
        writeFile(dir.path() + "/notes.txt", "mine");
        writeFile(dir.path() + "/.gitignore", "ignored/\n");
        makeProject(dir.path() + "/ignored");
        const QString odd = dir.path() + "/odd\nname";
        QVERIFY(QDir().mkpath(odd));
        runGit(odd, {"init", "-q"}); // no commit yet
        writeFile(odd + "/draft.txt", "draft");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Partial);
        QCOMPARE(git.lastError(), QString()); // not "could not be read"
        QCOMPARE(git.fileContent(git.checkpoints().first().id, "notes.txt"), QByteArray("mine"));
        // (the listing is line-based; the newline in a name shows as one)
        QCOMPARE(git.lastWarning().section(QStringLiteral("\n\n"), 0, 0).split('\n').mid(1).join('\n'),
                 QStringLiteral("ignored\nodd\nname"));
    }

    // A selection: the projects in it are left out (never the whole folder taken instead)
    void selectedNestedProjectIsLeftOut()
    {
        QTemporaryDir dir;
        writeFile(dir.path() + "/notes.txt", "old");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const QString one = git.checkpoints().first().id;
        writeFile(dir.path() + "/notes.txt", "new");
        writeFile(dir.path() + "/other.txt", "not selected");
        QVERIFY(QDir().mkpath(dir.path() + "/fresh"));
        runGit(dir.path() + "/fresh", {"init", "-q"});
        writeFile(dir.path() + "/fresh/draft.txt", "draft");
        QStringList selection;
        for (const FileChange &change : git.changesSince(one).changes) {
            if (change.path != "other.txt") {
                selection << change.path;
            }
        }
        QCOMPARE(selection.size(), 2); // notes.txt and fresh/

        QStringList freshOnly;
        for (const QString &path : selection) {
            if (path.startsWith("fresh")) {
                freshOnly << path;
            }
        }
        QCOMPARE(git.createCheckpoint("only the project", Checkpoint::Kind::Manual, freshOnly),
                 Git::Result::NothingToSave);
        QVERIFY(git.incomplete()); // nothing saved, and the selection was not complete
        QCOMPARE(listedProjects(git), QStringList {"fresh"});
        QCOMPARE(git.checkpoints().first().id, one);

        QCOMPARE(git.createCheckpoint("two", Checkpoint::Kind::Manual, selection), Git::Result::Partial);
        QCOMPARE(listedProjects(git), QStringList {"fresh"});
        const QString two = git.checkpoints().first().id;
        QCOMPARE(git.fileContent(two, "notes.txt"), QByteArray("new"));
        bool ok = true;
        QVERIFY(git.fileContent(two, "other.txt", &ok).isEmpty());
        QVERIFY(!ok); // only the selection
    }

    // Selected paths are looked at from the top, without following links: a file, a link to a
    // project elsewhere and a path inside a new project are each handled as what they are
    void selectedPathsAreCheckedFromTheTop()
    {
        QTemporaryDir outside;
        makeProject(outside.path() + "/elsewhere");
        QTemporaryDir dir;
        writeFile(dir.path() + "/notes", "old");
        QVERIFY(QDir().mkpath(dir.path() + "/project"));
        writeFile(dir.path() + "/project/code", "v1");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        QVERIFY(git.lastWarning().isEmpty());

        writeFile(dir.path() + "/notes", "new");
        QCOMPARE(git.createCheckpoint("notes", Checkpoint::Kind::Manual, {"notes"}), Git::Result::Created);
        QVERIFY(git.lastWarning().isEmpty());

        QVERIFY(QFile::link(outside.path() + "/elsewhere", dir.path() + "/link"));
        QCOMPARE(git.createCheckpoint("link", Checkpoint::Kind::Manual, {"link"}), Git::Result::Created);
        QVERIFY(git.lastWarning().isEmpty());
        QVERIFY(runGit(dir.path(), {"--git-dir=" + git.gitDir(), "ls-tree", "HEAD", "link"}).startsWith("120000 "));

        // project/ becomes a separate project after its files were saved
        runGit(dir.path() + "/project", {"init", "-q"});
        runGit(dir.path() + "/project", {"add", "code"});
        runGit(dir.path() + "/project", {"-c", "commit.gpgsign=false", "commit", "-q", "-m", "start"});
        const QString before = git.checkpoints().first().id;
        writeFile(dir.path() + "/project/code", "v2");
        writeFile(dir.path() + "/notes", "newer");
        QCOMPARE(git.createCheckpoint("selected", Checkpoint::Kind::Manual, {"project/code", "notes"}),
                 Git::Result::Partial);
        QCOMPARE(listedProjects(git), QStringList {"project"});
        QCOMPARE(git.fileContent(git.checkpoints().first().id, "notes"), QByteArray("newer"));
        QCOMPARE(git.fileContent(git.checkpoints().first().id, "project/code"), QByteArray("v1")); // not v2
        QCOMPARE(git.createCheckpoint("only inside", Checkpoint::Kind::Manual, {"project/code"}),
                 Git::Result::NothingToSave);
        QCOMPARE(listedProjects(git), QStringList {"project"});

        // The whole folder: what it reports is what it saves (older checkpoints keep their copy)
        QCOMPARE(git.createCheckpoint("whole"), Git::Result::Partial);
        QCOMPARE(listedProjects(git), QStringList {"project"});
        const QString whole = git.checkpoints().first().id;
        bool ok = true;
        QVERIFY(git.fileContent(whole, "project/code", &ok).isEmpty());
        QVERIFY(!ok);
        QVERIFY(runGit(dir.path(), {"--git-dir=" + git.gitDir(), "ls-tree", whole, "project"}).startsWith("160000 "));
        QCOMPARE(git.fileContent(before, "project/code"), QByteArray("v1"));
    }

    // A committed and a new project together: both named, nothing reported as unreadable; a real
    // read failure next to them is still reported
    void mixedNestedProjects()
    {
        QTemporaryDir dir;
        writeFile(dir.path() + "/notes", "mine");
        makeProject(dir.path() + "/committed");
        QVERIFY(QDir().mkpath(dir.path() + "/fresh"));
        runGit(dir.path() + "/fresh", {"init", "-q"});
        writeFile(dir.path() + "/fresh/draft", "draft");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Partial);
        QCOMPARE(git.lastError(), QString());
        QCOMPARE(listedProjects(git), (QStringList {"committed", "fresh"}));

        if (getuid() == 0) {
            return; // root reads everything
        }
        writeFile(dir.path() + "/secret", "key");
        setMode(dir.path() + "/secret", 0000);
        writeFile(dir.path() + "/notes", "changed");
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Partial);
        setMode(dir.path() + "/secret", 0600);
        QVERIFY(git.lastError().contains("secret"));
        QVERIFY(!git.lastError().contains("fresh"));
        QCOMPARE(listedProjects(git), (QStringList {"committed", "fresh"}));
    }

    // A restore never changes files inside a folder that has become a separate project (nothing
    // could undo it); restoring other files still works
    void restoreRefusesChangesInNestedProjects()
    {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.path() + "/outer/project"));
        writeFile(dir.path() + "/outer/project/code", "v1");
        writeFile(dir.path() + "/outer/notes", "old");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("base"), Git::Result::Created);
        const Checkpoint base = git.checkpoints().first();
        runGit(dir.path() + "/outer/project", {"init", "-q"});
        runGit(dir.path() + "/outer/project", {"add", "code"});
        runGit(dir.path() + "/outer/project", {"-c", "commit.gpgsign=false", "commit", "-q", "-m", "start"});
        writeFile(dir.path() + "/outer/project/code", "unsaved edit");
        writeFile(dir.path() + "/outer/notes", "new");

        QVERIFY(!git.restoreFolder(base));
        QVERIFY(git.lastError().contains("outer/project"));
        QVERIFY(!git.restoreFiles(base, {"outer/project/code"}));
        QVERIFY(!git.restoreFiles(base, {"outer"}));
        QCOMPARE(readFile(dir.path() + "/outer/project/code"), QByteArray("unsaved edit"));
        // ...also after a checkpoint has stopped tracking the project's files
        QCOMPARE(git.createCheckpoint("now"), Git::Result::Partial);
        QVERIFY(!git.restoreFolder(base));
        QCOMPARE(readFile(dir.path() + "/outer/project/code"), QByteArray("unsaved edit"));

        QVERIFY2(git.restoreFiles(base, {"outer/notes"}), qPrintable(git.lastError()));
        QCOMPARE(readFile(dir.path() + "/outer/notes"), QByteArray("old"));
    }

    void restoreBesideUnbornProjects_data()
    {
        QTest::addColumn<bool>("throughHelper");
        QTest::newRow("personal folder") << false;
        QTest::newRow("system folder") << true;
    }

    void restoreBesideUnbornProjects()
    {
        QFETCH(bool, throughHelper);
        QTemporaryDir dir, helperRoot;
        if (throughHelper && !useHelper(helperRoot)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        writeFile(dir.filePath("fresh1"), "old");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("base"), Git::Result::Created);
        const Checkpoint base = git.checkpoints().first();
        for (const QString &name : {QStringLiteral("fresh[1]"), QStringLiteral("other")}) {
            QVERIFY(QDir().mkdir(dir.filePath(name)));
            runGit(dir.filePath(name), {"init", "-q"});
            writeFile(dir.filePath(name + "/notes"), "project data");
        }
        writeFile(dir.filePath("fresh1"), "unsaved");
        QString safety;
        QVERIFY2(git.restoreFiles(base, {"fresh1"}, &safety), qPrintable(git.lastError()));
        QCOMPARE(git.fileContent(safety, "fresh1"), QByteArray("unsaved"));
        QCOMPARE(readFile(dir.filePath("fresh1")), QByteArray("old"));
        QCOMPARE(readFile(dir.filePath("fresh[1]/notes")), QByteArray("project data"));
    }

    // The safety checkpoint before a restore never changes what is staged, even when it fails
    void failedSafetyCheckpointKeepsTheIndex()
    {
        QTemporaryDir dir;
        initRepo(dir.path());
        QVERIFY(QDir().mkpath(dir.path() + "/project"));
        writeFile(dir.path() + "/project/code", "v1");
        writeFile(dir.path() + "/notes", "old");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        writeFile(dir.path() + "/project/code", "staged");
        runGit(dir.path(), {"add", "project/code"});
        writeFile(dir.path() + "/project/code", "working");
        runGit(dir.path() + "/project", {"init", "-q"}); // no commit yet
        writeFile(dir.path() + "/notes", "new");

        QVERIFY(!git.restoreFolder(one)); // refused: it would change project/
        QCOMPARE(runGit(dir.path(), {"show", ":project/code"}), QByteArray("staged"));
        // A restore of other files: its safety checkpoint (the whole folder) saves the file's current
        // bytes as before, and never drops it from the index
        QString safety;
        QVERIFY2(git.restoreFiles(one, {"notes"}, &safety), qPrintable(git.lastError()));
        QCOMPARE(readFile(dir.path() + "/notes"), QByteArray("old"));
        QCOMPARE(git.fileContent(safety, "project/code"), QByteArray("working"));
        QCOMPARE(runGit(dir.path(), {"show", ":project/code"}), QByteArray("working"));
        QCOMPARE(readFile(dir.path() + "/project/code"), QByteArray("working"));
    }

    // A selected folder: projects found below it are left out like anywhere else
    void selectedParentLeavesNestedProjectsOut()
    {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.path() + "/outer/project"));
        writeFile(dir.path() + "/outer/project/code", "v1");
        writeFile(dir.path() + "/outer/notes", "old");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        runGit(dir.path() + "/outer/project", {"init", "-q"});
        runGit(dir.path() + "/outer/project", {"add", "code"});
        runGit(dir.path() + "/outer/project", {"-c", "commit.gpgsign=false", "commit", "-q", "-m", "start"});
        writeFile(dir.path() + "/outer/project/code", "v2");
        writeFile(dir.path() + "/outer/notes", "new");
        QCOMPARE(git.createCheckpoint("outer", Checkpoint::Kind::Manual, {"outer"}), Git::Result::Partial);
        QCOMPARE(listedProjects(git), QStringList {"outer/project"});
        const QString id = git.checkpoints().first().id;
        QCOMPARE(git.fileContent(id, "outer/notes"), QByteArray("new"));
        QCOMPARE(git.fileContent(id, "outer/project/code"), QByteArray("v1")); // its earlier copy, not v2
    }

    // Something named .git that isn't a repository is ordinary content
    void strayGitMarkersAreContent()
    {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.path() + "/junkfile"));
        writeFile(dir.path() + "/junkfile/.git", "junk");
        writeFile(dir.path() + "/junkfile/a.txt", "a");
        QVERIFY(QDir().mkpath(dir.path() + "/emptydir/.git"));
        writeFile(dir.path() + "/emptydir/b.txt", "b");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        QVERIFY2(git.lastWarning().isEmpty(), qPrintable(git.lastWarning()));
        const QString id = git.checkpoints().first().id;
        QCOMPARE(git.fileContent(id, "junkfile/a.txt"), QByteArray("a"));
        QCOMPARE(git.fileContent(id, "emptydir/b.txt"), QByteArray("b"));
    }

    // A checkpoint's file where a project (or a folder above it) now is: refused, the project and
    // its history stay
    void restoreNeverReplacesAProject_data()
    {
        QTest::addColumn<QString>("fileInCheckpoint"); // what the checkpoint has as a file
        QTest::addColumn<QString>("project");
        QTest::newRow("at the project") << "project" << "project";
        QTest::newRow("above it") << "outer" << "outer/project";
    }
    void restoreNeverReplacesAProject()
    {
        QFETCH(QString, fileInCheckpoint);
        QFETCH(QString, project);
        QTemporaryDir dir;
        writeFile(dir.path() + '/' + fileInCheckpoint, "a file");
        writeFile(dir.path() + "/notes", "old");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QVERIFY(QFile::remove(dir.path() + '/' + fileInCheckpoint));
        const QString repo = dir.path() + '/' + project;
        makeProject(repo);
        runGit(repo, {"rm", "-q", "code.c"});
        runGit(repo, {"-c", "commit.gpgsign=false", "commit", "-q", "-m", "removed"});
        QCOMPARE(runGit(repo, {"rev-list", "--count", "HEAD"}).trimmed(), QByteArray("2"));
        writeFile(dir.path() + "/notes", "new");

        QVERIFY(!git.restoreFolder(one));
        QVERIFY(!git.restoreFiles(one, {fileInCheckpoint}));
        QCOMPARE(runGit(repo, {"rev-list", "--count", "HEAD"}).trimmed(), QByteArray("2"));
        QVERIFY(QFileInfo(repo + "/.git").isDir());
        QVERIFY2(git.restoreFiles(one, {"notes"}), qPrintable(git.lastError()));
        QCOMPARE(readFile(dir.path() + "/notes"), QByteArray("old"));
    }

    // The same project in both checkpoints: restoring the folder leaves it (and its unsaved work) alone
    void unchangedProjectIsLeftAlone()
    {
        QTemporaryDir dir;
        writeFile(dir.path() + "/notes", "old");
        makeProject(dir.path() + "/project");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Partial);
        const Checkpoint one = git.checkpoints().first();
        writeFile(dir.path() + "/notes", "new");
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Partial);
        writeFile(dir.path() + "/project/code.c", "unsaved");
        QVERIFY2(git.restoreFolder(one), qPrintable(git.lastError()));
        QCOMPARE(readFile(dir.path() + "/notes"), QByteArray("old"));
        QCOMPARE(readFile(dir.path() + "/project/code.c"), QByteArray("unsaved"));
    }

    // A .git that can't be told apart (here a link) counts as a project for restores
    void undecidedProjectIsProtected()
    {
        QTemporaryDir outside;
        makeProject(outside.path() + "/real");
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.path() + "/project"));
        writeFile(dir.path() + "/project/code", "v1");
        writeFile(dir.path() + "/notes", "old");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QVERIFY(QFile::link(outside.path() + "/real/.git", dir.path() + "/project/.git"));
        writeFile(dir.path() + "/project/code", "edited");
        writeFile(dir.path() + "/notes", "new");
        QVERIFY(!git.restoreFolder(one));
        QVERIFY(!git.restoreFiles(one, {"project/code"}));
        QCOMPARE(readFile(dir.path() + "/project/code"), QByteArray("edited"));
        QVERIFY2(git.restoreFiles(one, {"notes"}), qPrintable(git.lastError()));
        QVERIFY(git.createCheckpoint("two") != Git::Result::Failed);
        QVERIFY(git.lastWarning().endsWith("\nproject"));
    }

    // Past a .git that isn't a repository, projects further down are still found
    void projectBelowAStrayMarker()
    {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.path() + "/outer/project"));
        writeFile(dir.path() + "/outer/project/code.c", "v1");
        writeFile(dir.path() + "/outer/notes", "old");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("base"), Git::Result::Created);
        const Checkpoint base = git.checkpoints().first();
        writeFile(dir.path() + "/outer/.git", "junk");
        runGit(dir.path() + "/outer/project", {"init", "-q"});
        runGit(dir.path() + "/outer/project", {"add", "code.c"});
        runGit(dir.path() + "/outer/project", {"-c", "commit.gpgsign=false", "commit", "-q", "-m", "start"});
        writeFile(dir.path() + "/outer/project/code.c", "v2");
        writeFile(dir.path() + "/outer/notes", "new");
        QCOMPARE(git.createCheckpoint("outer", Checkpoint::Kind::Manual, {"outer"}), Git::Result::Partial);
        QCOMPARE(git.fileContent(git.checkpoints().first().id, "outer/notes"), QByteArray("new"));
        QCOMPARE(listedProjects(git), QStringList {"outer/project"});
        QCOMPARE(git.fileContent(git.checkpoints().first().id, "outer/project/code.c"), QByteArray("v1"));
        QVERIFY(!git.restoreFiles(base, {"outer/project/code.c"}));
        QCOMPARE(readFile(dir.path() + "/outer/project/code.c"), QByteArray("v2"));
    }

    // Through the helper: a project whose .git file can't be read is protected like a project
    void helperUndecidedProjectIsProtected()
    {
        QTemporaryDir root;
        QTemporaryDir dir;
        QTemporaryDir outside;
        if (!useHelper(root)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        QVERIFY(QDir().mkpath(dir.path() + "/project"));
        writeFile(dir.path() + "/project/code", "v1");
        writeFile(dir.path() + "/notes", "old");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        runGit(dir.path() + "/project", {"init", "-q", "--separate-git-dir", outside.path() + "/project.git"});
        QVERIFY(QFileInfo(dir.path() + "/project/.git").isFile());
        writeFile(dir.path() + "/project/code", "edited");
        writeFile(dir.path() + "/notes", "new");
        QVERIFY(!git.restoreFolder(one));
        QCOMPARE(readFile(dir.path() + "/project/code"), QByteArray("edited"));
        QVERIFY2(git.restoreFiles(one, {"notes"}), qPrintable(git.lastError()));
        QCOMPARE(readFile(dir.path() + "/notes"), QByteArray("old"));
    }

    // A registered submodule with recursion turned on in the repository: a restore still never
    // checks it out (its HEAD and unsaved edits stay)
    void restoreNeverRecursesIntoSubmodules_data()
    {
        QTest::addColumn<bool>("wholeFolder");
        QTest::newRow("whole folder") << true;
        QTest::newRow("files") << false;
    }
    void restoreNeverRecursesIntoSubmodules()
    {
        QFETCH(bool, wholeFolder);
        QTemporaryDir dir;
        initRepo(dir.path());
        runGit(dir.path(), {"config", "submodule.recurse", "true"});
        makeProject(dir.path() + "/mod");
        writeFile(dir.path() + "/.gitmodules", "[submodule \"mod\"]\n\tpath = mod\n\turl = ./mod\n");
        runGit(dir.path(), {"config", "submodule.mod.url", dir.path() + "/mod"});
        runGit(dir.path(), {"config", "submodule.mod.active", "true"});
        writeFile(dir.path() + "/notes", "old");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("base"), Git::Result::Partial);
        const Checkpoint base = git.checkpoints().first();
        writeFile(dir.path() + "/mod/code.c", "v2");
        runGit(dir.path() + "/mod", {"-c", "commit.gpgsign=false", "commit", "-q", "-am", "v2"});
        const QByteArray v2 = runGit(dir.path() + "/mod", {"rev-parse", "HEAD"});
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Partial);
        writeFile(dir.path() + "/mod/code.c", "dirty");
        writeFile(dir.path() + "/notes", "new");

        const bool ok = wholeFolder ? git.restoreFolder(base) : git.restoreFiles(base, {"mod", "notes"});
        QVERIFY2(ok, qPrintable(git.lastError()));
        QCOMPARE(runGit(dir.path() + "/mod", {"rev-parse", "HEAD"}), v2);
        QCOMPARE(readFile(dir.path() + "/mod/code.c"), QByteArray("dirty"));
        QCOMPARE(readFile(dir.path() + "/notes"), QByteArray("old"));
    }

    // A project whose .git can be entered but not listed is still recognised
    void unlistableProjectIsRecognised()
    {
        if (getuid() == 0) {
            QSKIP("root can list every folder");
        }
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.path() + "/project"));
        writeFile(dir.path() + "/project/code.c", "v1");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("base"), Git::Result::Created);
        const Checkpoint base = git.checkpoints().first();
        runGit(dir.path() + "/project", {"init", "-q"});
        writeFile(dir.path() + "/project/code.c", "dirty");
        setMode(dir.path() + "/project/.git", 0111);
        const bool restored = git.restoreFolder(base);
        setMode(dir.path() + "/project/.git", 0755);
        QVERIFY(!restored);
        QCOMPARE(readFile(dir.path() + "/project/code.c"), QByteArray("dirty"));
    }

    // A selection with a folder that may be a project: left out, the rest saved, the doubt said
    void selectedUndecidedProjectIsLeftOut()
    {
        QTemporaryDir outside;
        QVERIFY(QDir().mkpath(outside.path() + "/unborn"));
        runGit(outside.path() + "/unborn", {"init", "-q"});
        QTemporaryDir dir;
        writeFile(dir.path() + "/notes", "old");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        QVERIFY(QDir().mkpath(dir.path() + "/mod"));
        QVERIFY(QFile::link(outside.path() + "/unborn/.git", dir.path() + "/mod/.git"));
        writeFile(dir.path() + "/mod/draft", "draft");
        writeFile(dir.path() + "/notes", "new");
        QStringList selection;
        for (const FileChange &change : git.changesSince(git.checkpoints().first().id).changes) {
            selection << change.path;
        }
        QCOMPARE(git.createCheckpoint("two", Checkpoint::Kind::Manual, selection), Git::Result::Partial);
        QCOMPARE(git.fileContent(git.checkpoints().first().id, "notes"), QByteArray("new"));
        QVERIFY(git.lastWarning().contains("could not check"));
        QVERIFY(git.lastWarning().endsWith("\nmod"));
    }

    // A folder that can be entered but not listed hides its .git from the folder listing: the
    // restore looks it up by name on the way to what it changes
    void projectInUnlistableFolder()
    {
        if (getuid() == 0) {
            QSKIP("root can list every folder");
        }
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.path() + "/mod"));
        writeFile(dir.path() + "/mod/code", "v1");
        writeFile(dir.path() + "/notes", "old");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("base"), Git::Result::Created);
        const Checkpoint base = git.checkpoints().first();
        runGit(dir.path() + "/mod", {"init", "-q"});
        writeFile(dir.path() + "/mod/code", "dirty");
        writeFile(dir.path() + "/notes", "new");
        setMode(dir.path() + "/mod", 0300);
        const bool whole = git.restoreFolder(base);
        const QString wholeError = git.lastError();
        const bool selected = git.restoreFiles(base, {"mod"});
        setMode(dir.path() + "/mod", 0755);
        QVERIFY(!whole);
        QVERIFY(!selected);
        QCOMPARE(readFile(dir.path() + "/mod/code"), QByteArray("dirty"));
        QVERIFY2(wholeError.contains("mod"), qPrintable(wholeError));
        QVERIFY2(git.restoreFiles(base, {"notes"}), qPrintable(git.lastError()));
        QCOMPARE(readFile(dir.path() + "/notes"), QByteArray("old"));
    }

    // A selected project whose .git can't be looked into: undecided, left out, the rest saved
    void selectedProjectWithClosedGitFolder()
    {
        if (getuid() == 0) {
            QSKIP("root can look into every folder");
        }
        QTemporaryDir dir;
        writeFile(dir.path() + "/notes", "old");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        QVERIFY(QDir().mkpath(dir.path() + "/mod"));
        runGit(dir.path() + "/mod", {"init", "-q"});
        writeFile(dir.path() + "/mod/draft", "draft");
        writeFile(dir.path() + "/notes", "new");
        setMode(dir.path() + "/mod/.git", 0000);
        const Git::Result result = git.createCheckpoint("two", Checkpoint::Kind::Manual, {"mod/", "notes"});
        const QString warning = git.lastWarning();
        setMode(dir.path() + "/mod/.git", 0755);
        QCOMPARE(result, Git::Result::Partial);
        QCOMPARE(git.fileContent(git.checkpoints().first().id, "notes"), QByteArray("new"));
        QVERIFY2(warning.endsWith("\nmod"), qPrintable(warning));
    }

    // One .git that can't be looked into makes only its own folder undecided
    void closedGitFolderNextToAStrayOne()
    {
        if (getuid() == 0) {
            QSKIP("root can look into every folder");
        }
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.path() + "/group/docs"));
        writeFile(dir.path() + "/group/notes", "old");
        writeFile(dir.path() + "/group/docs/report", "old");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        QVERIFY(QDir().mkpath(dir.path() + "/group/mod"));
        runGit(dir.path() + "/group/mod", {"init", "-q"});
        QVERIFY(QDir().mkpath(dir.path() + "/group/docs/.git")); // empty: not a repository
        writeFile(dir.path() + "/group/notes", "new");
        writeFile(dir.path() + "/group/docs/report", "new");
        setMode(dir.path() + "/group/mod/.git", 0000);
        const Git::Result result = git.createCheckpoint("two", Checkpoint::Kind::Manual, {"group"});
        const QString warning = git.lastWarning();
        setMode(dir.path() + "/group/mod/.git", 0755);
        QCOMPARE(result, Git::Result::Partial);
        const QString id = git.checkpoints().first().id;
        QCOMPARE(git.fileContent(id, "group/notes"), QByteArray("new"));
        QCOMPARE(git.fileContent(id, "group/docs/report"), QByteArray("new"));
        QVERIFY2(warning.endsWith(":\ngroup/mod"), qPrintable(warning));
    }

    // Through the helper (system folders): a selected file is probed as a file
    void helperSelectedFileCheckpoint()
    {
        QTemporaryDir root;
        QTemporaryDir dir;
        if (!useHelper(root)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        writeFile(dir.path() + "/notes", "old");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        writeFile(dir.path() + "/notes", "new");
        QCOMPARE(git.createCheckpoint("notes", Checkpoint::Kind::Manual, {"notes"}), Git::Result::Created);
        QCOMPARE(git.fileContent(git.checkpoints().first().id, "notes"), QByteArray("new"));
    }

    // ---- CODE_REVIEW item 9: a partial checkpoint is never reported as a complete one ----

    void partialCheckpointsAreDistinct()
    {
        if (getuid() == 0) {
            QSKIP("root can read unreadable files");
        }
        QTemporaryDir dir;
        writeFile(dir.path() + "/notes", "mine");
        writeFile(dir.path() + "/secret", "key");
        setMode(dir.path() + "/secret", 0000);
        Git git(dir.path());
        const Git::Result first = git.createCheckpoint("one"); // the first checkpoint, too
        setMode(dir.path() + "/secret", 0600);
        QCOMPARE(first, Git::Result::Partial);
        QVERIFY(git.lastError().contains("secret"));
        QCOMPARE(git.fileContent(git.checkpoints().first().id, "notes"), QByteArray("mine"));

        // Only an unreadable change: no new checkpoint, but not complete either
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Created); // secret, readable now
        setMode(dir.path() + "/secret", 0000);
        QCOMPARE(git.createCheckpoint("closed"), Git::Result::Partial); // its new mode saved, not re-read
        setMode(dir.path() + "/secret", 0200);
        writeFile(dir.path() + "/secret", "new key");
        setMode(dir.path() + "/secret", 0000); // the recorded mode: only the unreadable bytes changed
        const Git::Result unread = git.createCheckpoint("three");
        setMode(dir.path() + "/secret", 0600);
        QCOMPARE(unread, Git::Result::NothingToSave);
        QVERIFY(git.incomplete());
        QVERIFY(git.lastError().contains("secret"));
        QCOMPARE(git.createCheckpoint("four"), Git::Result::Created); // readable again: complete
        QVERIFY(!git.incomplete());
    }

    // Scheduled runs: a checkpoint that left something out exits with 2, a repeat that needed no
    // new checkpoint with 3, and both say what (cron mails the output)
    void scheduledIncompleteCheckpointExitCodes_data()
    {
        QTest::addColumn<QString>("leftOut");
        QTest::newRow("unreadable file") << "secret";
        QTest::newRow("unreadable folder") << "closed";
        QTest::newRow("new project") << "fresh";
        QTest::newRow("project in an unlistable folder") << "mod";
    }
    void scheduledIncompleteCheckpointExitCodes()
    {
        QFETCH(QString, leftOut);
        if (getuid() == 0) {
            QSKIP("scheduled runs as root need a system store");
        }
        QTemporaryDir data;
        QTemporaryDir dir;
        writeFile(dir.path() + "/notes", "mine");
        const QString path = dir.path() + '/' + leftOut;
        if (leftOut == "secret") {
            writeFile(path, "key");
        } else if (leftOut == "mod") { // a committed project with unsaved work, its folder 0300
            makeProject(path);
            writeFile(path + "/draft", "unsaved");
        } else {
            QVERIFY(QDir().mkpath(path));
            writeFile(path + "/draft", "draft");
            if (leftOut == "fresh") {
                runGit(path, {"init", "-q"});
            }
        }
        if (leftOut == "mod") {
            setMode(path, 0300);
        } else if (leftOut != "fresh") {
            setMode(path, 0000);
        }
        auto run = [&](QByteArray *output) {
            QProcess process;
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert("XDG_DATA_HOME", data.path()); // its own personal store
            env.insert("HOME", data.path());
            process.setProcessEnvironment(env);
            process.start(FILE_REWIND_BINARY, {"--auto-checkpoint", dir.path()});
            process.waitForFinished(60000);
            *output = process.readAllStandardError();
            return process.exitCode();
        };
        QByteArray first;
        QByteArray repeat;
        const int firstCode = run(&first);
        const int repeatCode = run(&repeat);
        setMode(path, 0700);
        QCOMPARE(firstCode, 2);
        QVERIFY2(first.contains(leftOut.toUtf8()) && first.contains("was saved, but not everything"), first.constData());
        QCOMPARE(repeatCode, 3);
        QVERIFY2(repeat.contains(leftOut.toUtf8()) && repeat.contains("No new checkpoint"), repeat.constData());
    }

    // Checking the recorded projects fails after the checkpoint was made: it stays, gets its
    // permissions, and is reported as incomplete (exit status 2 for a scheduled run)
    void failedProjectCheckAfterCommit()
    {
        if (getuid() == 0) {
            QSKIP("root can list every folder");
        }
        QTemporaryDir dir;
        writeFile(dir.path() + "/notes", "mine");
        makeProject(dir.path() + "/mod");
        writeFile(dir.path() + "/mod/draft", "unsaved");
        Git git(dir.path());
        setMode(dir.path() + "/mod", 0300); // so the search for projects is incomplete
        QString message;
        Git::setFailGitlinkCheckOnceForTesting();
        const Git::Result result = Git::autoCheckpoint(dir.path(), {}, &message);
        setMode(dir.path() + "/mod", 0700);
        QCOMPARE(result, Git::Result::Partial);
        QVERIFY2(message.contains("test: reading the checkpoint failed"), qPrintable(message));
        QCOMPARE(git.checkpoints().size(), 1);
        QCOMPARE(git.fileContent(git.checkpoints().first().id, "notes"), QByteArray("mine"));
        QVERIFY(!runGit(dir.path(), {"--git-dir=" + git.gitDir(), "notes", "--ref=file-rewind-meta", "list", "HEAD"})
                     .trimmed()
                     .isEmpty());
    }

    // Several problems with one checkpoint: every reason is reported
    void everyReasonIsReported_data()
    {
        QTest::addColumn<bool>("unreadableFile");
        QTest::addColumn<bool>("failRecord");
        QTest::newRow("unreadable file + project check") << true << false;
        QTest::newRow("project check + permissions") << false << true;
    }
    void everyReasonIsReported()
    {
        QFETCH(bool, unreadableFile);
        QFETCH(bool, failRecord);
        if (getuid() == 0) {
            QSKIP("root can read everything");
        }
        QTemporaryDir dir;
        writeFile(dir.path() + "/notes", "mine");
        writeFile(dir.path() + "/secret", "key");
        makeProject(dir.path() + "/mod");
        if (unreadableFile) {
            setMode(dir.path() + "/secret", 0000);
        }
        setMode(dir.path() + "/mod", 0300);
        QString message;
        Git::setFailGitlinkCheckOnceForTesting();
        Git::setFailRecordForTesting(failRecord);
        const Git::Result result = Git::autoCheckpoint(dir.path(), {}, &message);
        Git::setFailRecordForTesting(false);
        setMode(dir.path() + "/mod", 0700);
        setMode(dir.path() + "/secret", 0600);
        QCOMPARE(result, Git::Result::Partial);
        QVERIFY2(message.contains("test: reading the checkpoint failed"), qPrintable(message));
        QCOMPARE(message.contains("secret"), unreadableFile);
        QCOMPARE(message.contains("permissions of the files could not be saved"), failRecord);
    }

    // An unreadable folder the folder's own rules ignore leaves nothing out
    void ignoredUnreadableFolderIsNotAnOmission()
    {
        if (getuid() == 0) {
            QSKIP("scheduled runs as root need a system store");
        }
        QTemporaryDir data;
        QTemporaryDir dir;
        writeFile(dir.path() + "/notes", "mine");
        writeFile(dir.path() + "/.gitignore", "cache/\n");
        QVERIFY(QDir().mkpath(dir.path() + "/cache"));
        writeFile(dir.path() + "/cache/draft", "draft");
        setMode(dir.path() + "/cache", 0000);
        QList<int> codes;
        QByteArray output;
        for (int i = 0; i < 2; ++i) {
            QProcess process;
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert("XDG_DATA_HOME", data.path());
            env.insert("HOME", data.path());
            process.setProcessEnvironment(env);
            process.start(FILE_REWIND_BINARY, {"--auto-checkpoint", dir.path()});
            process.waitForFinished(60000);
            codes << process.exitCode();
            output += process.readAllStandardError();
        }
        setMode(dir.path() + "/cache", 0700);
        QCOMPARE(codes, (QList<int> {0, 0}));
        QVERIFY2(output.isEmpty(), output.constData());
    }

    void elevatedRestoreClearsCheckpointWarning_data()
    {
        QTest::addColumn<bool>("wholeFolder");
        QTest::newRow("selected files") << false;
        QTest::newRow("whole folder") << true;
    }

    void elevatedRestoreClearsCheckpointWarning()
    {
        QFETCH(bool, wholeFolder);
        QTemporaryDir dir, helperRoot, elsewhere;
        if (!useHelper(helperRoot)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        const QString project = dir.filePath("project");
        QVERIFY(QDir().mkdir(project));
        runGit(project, {"init", "-q"});
        writeFile(dir.filePath("notes"), "old");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("base"), Git::Result::Partial);
        const Checkpoint base = git.checkpoints().first();
        QVERIFY(git.lastWarning().contains("project"));
        QVERIFY(QDir().rename(project, elsewhere.filePath("project")));
        writeFile(dir.filePath("notes"), "new");
        const bool ok = wholeFolder ? git.restoreFolder(base) : git.restoreFiles(base, {"notes"});
        QVERIFY2(ok, qPrintable(git.lastError()));
        QVERIFY2(git.lastWarning().isEmpty(), qPrintable(git.lastWarning()));
        QCOMPARE(readFile(dir.filePath("notes")), QByteArray("old"));
    }

    // A restore whose own closing checkpoint misses something is still a completed restore (with
    // Undo), and says so
    void restoreWithIncompleteClosingCheckpoint_data()
    {
        QTest::addColumn<bool>("wholeFolder");
        QTest::newRow("whole folder") << true;
        QTest::newRow("files") << false;
    }
    void restoreWithIncompleteClosingCheckpoint()
    {
        QFETCH(bool, wholeFolder);
        QTemporaryDir dir;
        writeFile(dir.path() + "/a.txt", "v1");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        writeFile(dir.path() + "/a.txt", "v2");
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Created);
        Git::setFailRecordForTesting(true);
        const bool ok = wholeFolder ? git.restoreFolder(one) : git.restoreFiles(one, {"a.txt"});
        Git::setFailRecordForTesting(false);
        QVERIFY2(ok, qPrintable(git.lastError()));
        QCOMPARE(readFile(dir.path() + "/a.txt"), QByteArray("v1"));
        QVERIFY(git.lastWarning().startsWith("The restore is done, but its checkpoint is not complete"));
        QVERIFY(git.lastWarning().contains("permissions"));
    }

    // Through the helper: the steps of one restore need the caller's same lock, not a later one,
    // and git's restore can't be run on its own
    void helperRestoreStepsNeedTheSameLock()
    {
        QTemporaryDir root;
        QTemporaryDir dir;
        if (!useHelper(root)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        writeFile(dir.path() + "/a.txt", "v1");
        setMode(dir.path() + "/a.txt", 0640);
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const QString one = git.checkpoints().first().id;
        writeFile(dir.path() + "/a.txt", "v2");
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Created);
        const QString two = git.checkpoints().first().id;
        const QStringList step {git.gitDir(), git.folder(), one, two, "files", "--", "a.txt"};
        auto run = [&](const QString &operation) { return Cmd::runHelper(QStringList {operation} + step).exitCode; };

        QCOMPARE(run("check-restore"), 3); // not locked by the caller
        // the scope and the paths must agree, before anything else
        QCOMPARE(Cmd::runHelper({"check-restore", git.gitDir(), git.folder(), one, two, "whole", "--", "a.txt"}).exitCode,
                 3);
        QCOMPARE(Cmd::runHelper({"restore", git.gitDir(), git.folder(), one, two, "whole", "--", "a.txt"}).exitCode, 3);
        QCOMPARE(Cmd::runHelper({"restore", git.gitDir(), git.folder(), one, two, "files", "--"}).exitCode, 3);
        QCOMPARE(readFile(dir.path() + "/a.txt"), QByteArray("v2"));
        QCOMPARE(Cmd::runHelper({"lock", git.gitDir(), git.folder()}).exitCode, 0);
        QCOMPARE(run("check-restore"), 0);
        QCOMPARE(Cmd::runHelper({"unlock", git.gitDir(), git.folder()}).exitCode, 0);
        QCOMPARE(Cmd::runHelper({"lock", git.gitDir(), git.folder()}).exitCode, 0); // a new holder
        QVERIFY(run("restore") != 0);
        QCOMPARE(readFile(dir.path() + "/a.txt"), QByteArray("v2"));
        QCOMPARE(Cmd::runHelper({"git", git.gitDir(), git.folder(), "restore", "--source=" + one, "--staged",
                                 "--worktree", "--", "a.txt"})
                     .exitCode,
                 3);
        QCOMPARE(readFile(dir.path() + "/a.txt"), QByteArray("v2"));

        QCOMPARE(run("check-restore"), 0);
        QCOMPARE(run("restore"), 0);
        QCOMPARE(readFile(dir.path() + "/a.txt"), QByteArray("v1"));
        QCOMPARE(run("apply-metadata"), 0);
        QCOMPARE(modeOf(dir.path() + "/a.txt"), mode_t(0640));
        QVERIFY(run("apply-metadata") != 0); // once
        QCOMPARE(Cmd::runHelper({"unlock", git.gitDir(), git.folder()}).exitCode, 0);
    }

    // ---- item 5, fourth round ----

    // A folder whose default ACL decides the access of new files: nothing is created there by a restore
    void defaultAclFolderRefusesRestore()
    {
        QTemporaryDir dir;
        writeFile(dir.path() + "/secret", "key");
        setMode(dir.path() + "/secret", 0600);
        writeFile(dir.path() + "/public", "hello");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QFile::remove(dir.path() + "/secret");
        QFile::remove(dir.path() + "/public");
        QCOMPARE(git.createCheckpoint("deleted"), Git::Result::Created);
        // default ACL u::rw g::r o::r (raw xattr: setfacl may not be installed)
        const QByteArray acl = QByteArray::fromHex("0200000001000600ffffffff04000400ffffffff20000400ffffffff");
        if (::setxattr(QFile::encodeName(dir.path()).constData(), "system.posix_acl_default", acl.constData(),
                       size_t(acl.size()), 0)
            != 0) {
            QSKIP("this file system has no POSIX ACLs");
        }
        QVERIFY(!git.restoreFiles(one, {"secret"}));
        QVERIFY(git.lastError().contains("secret"));
        QVERIFY(!QFile::exists(dir.path() + "/secret"));
        QVERIFY(!git.restoreFiles(one, {"public"})); // the ACL could grant write access too
        QVERIFY(!QFile::exists(dir.path() + "/public"));
    }

    // Set-user-ID bits on a file can't be restored safely: the restore is refused before anything changes
    void specialBitsRefuseRestore()
    {
        QTemporaryDir dir;
        writeFile(dir.path() + "/tool", "#!/bin/sh\n");
        setMode(dir.path() + "/tool", 04755);
        if (modeOf(dir.path() + "/tool") != mode_t(04755)) {
            QSKIP("set-user-ID bits can't be set here");
        }
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QFile::remove(dir.path() + "/tool");
        QCOMPARE(git.createCheckpoint("deleted"), Git::Result::Created);
        QVERIFY(!git.restoreFiles(one, {"tool"}));
        QVERIFY(git.lastError().contains("tool"));
        QVERIFY(!QFile::exists(dir.path() + "/tool"));
    }

    // A group the user belongs to is restored, with its access
    void groupIsRestored()
    {
        gid_t groups[64];
        const int count = ::getgroups(64, groups);
        gid_t other = getgid();
        for (int i = 0; i < count; ++i) {
            if (groups[i] != getgid()) {
                other = groups[i];
            }
        }
        if (other == getgid()) {
            QSKIP("this account has only one group");
        }
        QTemporaryDir dir;
        writeFile(dir.path() + "/shared", "for the team");
        QVERIFY(::chown(QFile::encodeName(dir.path() + "/shared").constData(), uid_t(-1), other) == 0);
        setMode(dir.path() + "/shared", 0640);
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QFile::remove(dir.path() + "/shared");
        QCOMPARE(git.createCheckpoint("deleted"), Git::Result::Created);
        QVERIFY(git.restoreFiles(one, {"shared"}));
        struct stat st {};
        QVERIFY(::stat(QFile::encodeName(dir.path() + "/shared").constData(), &st) == 0);
        QCOMPARE(st.st_gid, other);
        QCOMPARE(st.st_mode & 0777, mode_t(0640));
        QVERIFY(git.lastWarning().isEmpty());
    }

    // A checkpoint without metadata over a 0640 file with other contents: the 0640 stays
    void legacyRestoreKeepsOrdinaryBits()
    {
        QTemporaryDir dir;
        writeFile(dir.path() + "/a.txt", "v1");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        runGit(dir.path(), {"--git-dir=" + git.gitDir(), "update-ref", "-d", "refs/notes/file-rewind-meta"});
        writeFile(dir.path() + "/a.txt", "v2");
        setMode(dir.path() + "/a.txt", 0640);
        QVERIFY(git.restoreFiles(one, {"a.txt"}));
        QCOMPARE(readFile(dir.path() + "/a.txt"), QByteArray("v1"));
        QCOMPARE(modeOf(dir.path() + "/a.txt"), mode_t(0640));
    }

    // A change to the protected folder's own permissions is a change: saved and restorable
    void folderPermissionChangeIsListed()
    {
        QTemporaryDir parent;
        const QString folder = parent.path() + "/protected";
        QVERIFY(QDir().mkpath(folder));
        writeFile(folder + "/a.txt", "v1");
        setMode(folder, 0700);
        Git git(folder);
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        setMode(folder, 0750);
        const QList<FileChange> unsaved = git.changesSince(one.id).changes;
        QCOMPARE(unsaved.size(), 1);
        QVERIFY(unsaved.first().folder);
        QCOMPARE(git.createCheckpoint("shared folder"), Git::Result::Created);
        QVERIFY(git.restoreFolder(one));
        QCOMPARE(modeOf(folder), mode_t(0700));
    }

    // Recorded metadata that contradicts the checkpoint (wrong types) stops a restore before it starts
    void contradictoryMetadataStopsRestore()
    {
        QTemporaryDir dir;
        writeFile(dir.path() + "/a.txt", "v1");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        writeFile(dir.path() + "/a.txt", "v2");
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Created);
        const QByteArray ids = QByteArray::number(getuid()) + ' ' + QByteArray::number(getgid());
        QProcess hash;
        hash.start("git", {"--git-dir=" + git.gitDir(), "hash-object", "-w", "--stdin"});
        // "." recorded as a file and a.txt as a folder
        hash.write(QByteArray("644 " + ids + " f ") + '.' + '\0' + "644 " + ids + " d a.txt" + '\0');
        hash.closeWriteChannel();
        QVERIFY(hash.waitForFinished());
        const QString blob = QString::fromLatin1(hash.readAllStandardOutput().trimmed());
        runGit(dir.path(), {"--git-dir=" + git.gitDir(), "notes", "--ref=file-rewind-meta", "add", "-f", "-C", blob, one.id});
        QVERIFY(!git.restoreFiles(one, {"a.txt"}));
        QCOMPARE(readFile(dir.path() + "/a.txt"), QByteArray("v2"));
    }

    // A scheduled checkpoint whose permissions couldn't be saved reports it (cron mails the output)
    void scheduledRunReportsMetadataProblem()
    {
        QTemporaryDir dir;
        writeFile(dir.path() + "/a.txt", "v1");
        Git git(dir.path()); // the job's store exists (as a scheduled run as root requires)
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        writeFile(dir.path() + "/a.txt", "v2");
        QString message;
        Git::setFailRecordForTesting(true);
        const Git::Result result = Git::autoCheckpoint(dir.path(), git.gitDir(), &message);
        Git::setFailRecordForTesting(false);
        QCOMPARE(result, Git::Result::Partial);
        QVERIFY(message.contains("permissions"));
    }

    // ---- item 5, fifth round ----

    // Protective folder bits survive: an existing sticky folder, a recreated set-group-ID project folder
    void folderSpecialBitsAreKept()
    {
        gid_t groups[64];
        const int count = ::getgroups(64, groups);
        gid_t team = getgid();
        for (int i = 0; i < count; ++i) {
            if (groups[i] != getgid()) {
                team = groups[i];
            }
        }
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkdir("drop"));
        setMode(dir.path() + "/drop", 01777);
        writeFile(dir.path() + "/drop/x", "x");
        QVERIFY(QDir(dir.path()).mkdir("project"));
        QVERIFY(::chown(QFile::encodeName(dir.path() + "/project").constData(), uid_t(-1), team) == 0);
        setMode(dir.path() + "/project", 02770);
        writeFile(dir.path() + "/project/plan.txt", "plan");
        writeFile(dir.path() + "/a.txt", "v1");
        if (modeOf(dir.path() + "/project") != mode_t(02770)) {
            QSKIP("set-group-ID folders can't be made here");
        }
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QVERIFY(QDir(dir.path() + "/project").removeRecursively());
        writeFile(dir.path() + "/a.txt", "v2");
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Created);

        QVERIFY2(git.restoreFolder(one), qPrintable(git.lastError()));
        QCOMPARE(modeOf(dir.path() + "/drop"), mode_t(01777)); // unchanged existing folder kept
        QCOMPARE(modeOf(dir.path() + "/project"), mode_t(02770));
        struct stat st {};
        QVERIFY(::stat(QFile::encodeName(dir.path() + "/project").constData(), &st) == 0);
        QCOMPARE(st.st_gid, team);
    }

    // A recorded group the user doesn't belong to: refused before anything changes
    void unrestorableGroupRefusesRestore()
    {
        gid_t groups[64];
        const int count = ::getgroups(64, groups);
        for (int i = 0; i < count; ++i) {
            if (groups[i] == 0) {
                QSKIP("this account is in group 0");
            }
        }
        QTemporaryDir dir;
        writeFile(dir.path() + "/a.txt", "v1");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        writeFile(dir.path() + "/a.txt", "v2");
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Created);
        // one's record says a.txt belongs to group 0
        const QByteArray uid = QByteArray::number(getuid());
        QProcess hash;
        hash.start("git", {"--git-dir=" + git.gitDir(), "hash-object", "-w", "--stdin"});
        hash.write("700 " + uid + ' ' + QByteArray::number(getgid()) + " d " + '\0' + "644 " + uid + " 0 f a.txt" + '\0');
        hash.closeWriteChannel();
        QVERIFY(hash.waitForFinished());
        runGit(dir.path(), {"--git-dir=" + git.gitDir(), "notes", "--ref=file-rewind-meta", "add", "-f", "-C",
                            QString::fromLatin1(hash.readAllStandardOutput().trimmed()), one.id});
        QVERIFY(!git.restoreFiles(one, {"a.txt"}));
        QVERIFY(git.lastError().contains("a.txt"));
        QCOMPARE(readFile(dir.path() + "/a.txt"), QByteArray("v2"));
    }

    // Default ACLs: also where a file becomes a folder again, and for a readable file in a private folder
    void defaultAclRefusesNewFolders_data()
    {
        QTest::addColumn<bool>("blocker");
        QTest::newRow("file where the folder was") << true;
        QTest::newRow("private folder with a readable file") << false;
    }
    void defaultAclRefusesNewFolders()
    {
        QFETCH(bool, blocker);
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkdir("p"));
        writeFile(dir.path() + "/p/readme", "readable");
        setMode(dir.path() + "/p", 0700);
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QVERIFY(QDir(dir.path() + "/p").removeRecursively());
        if (blocker) {
            writeFile(dir.path() + "/p", "a file now");
        }
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Created);
        const QByteArray acl = QByteArray::fromHex("0200000001000700ffffffff04000500ffffffff20000500ffffffff");
        if (::setxattr(QFile::encodeName(dir.path()).constData(), "system.posix_acl_default", acl.constData(),
                       size_t(acl.size()), 0)
            != 0) {
            QSKIP("this file system has no POSIX ACLs");
        }
        QVERIFY(!git.restoreFiles(one, {"p/readme"}));
        QVERIFY(!QFileInfo(dir.path() + "/p").isDir());
    }

    // ---- item 5, sixth round ----

    // An existing folder that can be entered but not listed (0300): left alone when its recorded mode
    // already matches; when it would have to change, the restore is refused before any file changes
    void unlistableFolderOnWholeRestore_data()
    {
        QTest::addColumn<bool>("recordedUnlistable");
        QTest::newRow("matches: restored") << true;
        QTest::newRow("must change: refused") << false;
    }
    void unlistableFolderOnWholeRestore()
    {
        if (getuid() == 0) {
            QSKIP("root ignores permissions");
        }
        QFETCH(bool, recordedUnlistable);
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkdir("locked"));
        writeFile(dir.path() + "/locked/inside.txt", "inside");
        writeFile(dir.path() + "/doc.txt", "first");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("readable"), Git::Result::Created);
        if (recordedUnlistable) {
            setMode(dir.path() + "/locked", 0300);
            QCOMPARE(git.createCheckpoint("unlistable"), Git::Result::Partial); // a permission change alone
        }
        const Checkpoint target = git.checkpoints().first();
        setMode(dir.path() + "/locked", 0300);
        writeFile(dir.path() + "/doc.txt", "second");
        QCOMPARE(git.createCheckpoint("later"), Git::Result::Partial);

        const bool ok = git.restoreFolder(target);
        setMode(dir.path() + "/locked", 0700);
        if (recordedUnlistable) {
            QVERIFY2(ok, qPrintable(git.lastError()));
            QCOMPARE(readFile(dir.path() + "/doc.txt"), QByteArray("first"));
        } else {
            QVERIFY(!ok);
            QVERIFY(git.lastError().contains("locked"));
            QCOMPARE(readFile(dir.path() + "/doc.txt"), QByteArray("second"));
        }
    }

    // Restoring a deleted folder that can't be restored exactly: refused, and the folder stays absent
    void refusedRestoreDoesNotRecreateFolder_data()
    {
        QTest::addColumn<bool>("acl");
        QTest::newRow("set-group-ID file") << false;
        QTest::newRow("default ACL on the parent") << true;
    }
    void refusedRestoreDoesNotRecreateFolder()
    {
        QFETCH(bool, acl);
        QTemporaryDir parent;
        const QString folder = parent.path() + "/protected";
        QVERIFY(QDir().mkpath(folder));
        writeFile(folder + "/file", "x");
        if (!acl) {
            setMode(folder + "/file", 02600);
            if (modeOf(folder + "/file") != mode_t(02600)) {
                QSKIP("set-group-ID can't be set here");
            }
        }
        Git git(folder);
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        QVERIFY(QDir(folder).removeRecursively());
        if (acl) {
            const QByteArray value = QByteArray::fromHex("0200000001000700ffffffff04000500ffffffff20000500ffffffff");
            if (::setxattr(QFile::encodeName(parent.path()).constData(), "system.posix_acl_default", value.constData(),
                           size_t(value.size()), 0)
                != 0) {
                QSKIP("this file system has no POSIX ACLs");
            }
        }
        QVERIFY(!git.restoreFolder(one));
        QVERIFY(!QFile::exists(folder));
    }

    // A file recorded with the sticky bit: refused before anything changes
    void stickyFileRefusesRestore()
    {
        QTemporaryDir dir;
        writeFile(dir.path() + "/odd", "v1");
        setMode(dir.path() + "/odd", 01600);
        if (modeOf(dir.path() + "/odd") != mode_t(01600)) {
            QSKIP("the sticky bit can't be set on files here");
        }
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        setMode(dir.path() + "/odd", 0600);
        writeFile(dir.path() + "/odd", "v2");
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Created);
        QVERIFY(!git.restoreFiles(one, {"odd"}));
        QCOMPARE(readFile(dir.path() + "/odd"), QByteArray("v2"));
        QCOMPARE(modeOf(dir.path() + "/odd"), mode_t(0600));
    }

    // ---- item 5, seventh round ----

    // Files git converts on the way out (CRLF line endings) are verified and get their modes back
    void convertedFilesAreRestored()
    {
        QTemporaryDir dir;
        writeFile(dir.path() + "/.gitattributes", "*.txt text eol=crlf\n");
        writeFile(dir.path() + "/a.txt", "one\r\ntwo\r\nthree\r\n");
        writeFile(dir.path() + "/b.txt", "alpha\r\nbeta\r\n");
        setMode(dir.path() + "/b.txt", 0600);
        writeFile(dir.path() + "/plain.bin", "raw");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        writeFile(dir.path() + "/a.txt", "changed\r\n");
        writeFile(dir.path() + "/b.txt", "changed\r\n");
        writeFile(dir.path() + "/plain.bin", "changed");
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Created);

        QVERIFY2(git.restoreFiles(one, {"a.txt", "b.txt", "plain.bin"}), qPrintable(git.lastError()));
        QCOMPARE(readFile(dir.path() + "/a.txt"), QByteArray("one\r\ntwo\r\nthree\r\n"));
        QCOMPARE(readFile(dir.path() + "/b.txt"), QByteArray("alpha\r\nbeta\r\n"));
        QCOMPARE(readFile(dir.path() + "/plain.bin"), QByteArray("raw"));
        QCOMPARE(modeOf(dir.path() + "/a.txt"), mode_t(0644));
        QCOMPARE(modeOf(dir.path() + "/b.txt"), mode_t(0600));
        QVERIFY2(git.restoreFolder(git.checkpoints().at(1)), qPrintable(git.lastError()));
        QCOMPARE(readFile(dir.path() + "/a.txt"), QByteArray("changed\r\n"));
    }

    // An unchanged file whose mode must change but which can't be read to verify it: refused
    // before anything is written
    void unverifiableExistingFileRefusesRestore()
    {
        if (getuid() == 0) {
            QSKIP("root can read unreadable files");
        }
        QTemporaryDir dir;
        writeFile(dir.path() + "/sealed", "same");
        writeFile(dir.path() + "/doc.txt", "first");
        Git git(dir.path());
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const Checkpoint one = git.checkpoints().first();
        writeFile(dir.path() + "/doc.txt", "second");
        setMode(dir.path() + "/sealed", 0200); // same bytes, other mode, unreadable
        QCOMPARE(git.createCheckpoint("two"), Git::Result::Partial);
        const bool ok = git.restoreFolder(one);
        setMode(dir.path() + "/sealed", 0600);
        QVERIFY(!ok);
        QVERIFY(git.lastError().contains("sealed"));
        QCOMPARE(readFile(dir.path() + "/doc.txt"), QByteArray("second"));
    }

    // While the folder is missing, git may only read: anything that would write a work tree is refused
    void missingFolderAllowsOnlyReading()
    {
        QTemporaryDir root;
        QTemporaryDir parent;
        if (!useHelper(root)) {
            QSKIP("helper tests run as an ordinary user only");
        }
        const QString folder = parent.path() + "/protected";
        QVERIFY(QDir().mkpath(folder));
        writeFile(folder + "/a.txt", "v1");
        Git git(folder);
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        const QString head = git.checkpoints().first().id;
        QVERIFY(QDir(folder).removeRecursively());
        QCOMPARE(Cmd::runHelper({"git", git.gitDir(), folder, "ls-tree", "-r", "-z", "--name-only", head}).exitCode, 0);
        QCOMPARE(Cmd::runHelper({"git", git.gitDir(), folder, "restore", "--source=" + head, "--staged", "--worktree",
                                 "--", "."})
                     .exitCode,
                 3);
        QCOMPARE(Cmd::runHelper({"git", git.gitDir(), folder, "add", "-A", "--ignore-errors", "--", "."}).exitCode, 3);
        QVERIFY(QDir(git.gitDir() + ".empty").isEmpty());
        QVERIFY(!QFile::exists(folder));
    }
};

QTEST_MAIN(TestGit)
#include "test_git.moc"
