// Tests for the checkpoint store (src/git.cpp). Build with -DBUILD_TESTING=ON, run with ctest.
#include <QFile>
#include <QCryptographicHash>
#include <QLockFile>
#include <QProcess>
#include <QTemporaryDir>
#include <QtTest>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "git.h"
#include "cmd.h"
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
    QTemporaryDir roots;

private slots:
    void initTestCase()
    {
        // Stores and lock files live in a temporary folder, for any user (including root)
        QVERIFY(roots.isValid());
        Git::setStoreRootsForTesting(roots.path() + "/user", roots.path() + "/system");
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

    // An ignored folder that can be entered but not listed (0300): the file is still found and saved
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
        const bool ok = git.restoreFiles(one, {"sub/out"}, &safetyId);
        QFile::setPermissions(dir.path() + "/sub",
                              QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        QVERIFY(ok);
        QCOMPARE(readFile(dir.path() + "/sub/out"), QByteArray("v1"));
        QCOMPARE(git.fileContent(safetyId, "sub/out"), QByteArray("mine"));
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
        qputenv("RESTORE_GUI_HELPER_TEST_ROOT", QFile::encodeName(root.path()));
        Git::setStoreRootsForTesting(roots.path() + "/user", root.path() + "/var-lib-restore-gui");
        Cmd::setHelperForTesting(QStringLiteral(HELPER_PATH));
        Git::setForceElevationForTesting(true);
        return true;
    }
    void cleanup()
    {
        Git::setForceElevationForTesting(false);
        Git::setRootTrustCheckForTesting(-1);
        Cmd::setHelperForTesting({});
        Git::setStoreRootsForTesting(roots.path() + "/user", roots.path() + "/system");
        qunsetenv("RESTORE_GUI_HELPER_TEST_ROOT");
        qunsetenv("RESTORE_GUI_HELPER_TEST_LOCK_TRIES");
    }
    // One persistent flock()ed file per folder, shared with Restore GUI running as root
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
        return root.path() + "/var-lib-restore-gui/locks/"
               + QCryptographicHash::hash(folder.toUtf8(), QCryptographicHash::Sha1).toHex().left(16) + ".lock";
    }
    static void installProgram(const QTemporaryDir &root)
    {
        writeFile(root.path() + "/restore-gui", "#!/bin/sh\n");
        QFile::setPermissions(root.path() + "/restore-gui",
                              QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner
                                  | QFileDevice::ReadOther | QFileDevice::ExeOther);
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
        QCOMPARE(QFileInfo(root.path() + "/var-lib-restore-gui").permissions(),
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
        const QString cron = root.path() + "/cron.d/restore-gui";
        QString error;
        QVERIFY(!Schedule::set(folder, git.gitDir(), true, Schedule::Frequency::Daily, &error));
        QVERIFY(error.contains("not installed"));

        installProgram(root);
        QVERIFY(Schedule::set(folder, git.gitDir(), true, Schedule::Frequency::Daily, &error));
        QCOMPARE(readFile(cron), "30 12 * * * root " + QFile::encodeName(root.path()) + "/restore-gui --auto-checkpoint '"
                                     + QFile::encodeName(parent.path()) + "/it'\\''s 100\\%' --store '"
                                     + QFile::encodeName(git.gitDir()) + "'\n");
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
        QCOMPARE(readFile(root.path() + "/cron.d/restore-gui").count('\n'), 8);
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
        qputenv("RESTORE_GUI_HELPER_TEST_LOCK_WAIT", "1");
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
                                                              "--no-renames", "--name-status", "FMT_H", "--", "a", "b"};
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
            arg.replace("FMT_H", "--format=%x1e%H%x1f%at%x1f%s%x1f%(trailers:key=Restore-GUI-Kind,valueonly,separator=)%x1f");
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
        runGit(dir.path(), {"config", "--file", git.gitDir() + "/config", "restore-gui.folder", "/somewhere/else"});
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
        QVERIFY(again.restoreFolder(one));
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
        const QString cron = dir.path() + "/restore-gui";
        Schedule::setSystemCronFileForTesting(cron);
        writeFile(cron, "0 * * * * root cd /data/direct && git add . && git commit -m \"Scheduled checkpoint\"\n"
                        "0 * * * * root /usr/bin/restore-gui --auto-checkpoint '/data/folder-only'\n"
                        "0 * * * * root /usr/bin/restore-gui --auto-checkpoint '/data/bound' --store '/var/lib/x.git'\n"
                        "0 * * * * root /usr/bin/restore-gui --store '/var/lib/y.git' --auto-checkpoint '/data/misplaced'\n");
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
        const QString program = root.path() + "/restore-gui";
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
        const QString cron = root.path() + "/cron.d/restore-gui";
        QVERIFY(QDir().mkpath(root.path() + "/cron.d"));
        writeFile(cron, "# a comment\n"
                        "0 * * * * root '/home/dev/build/restore-gui' --auto-checkpoint '/etc'\n"
                        "0 * * * * root '/home/dev/build/restore-gui' --auto-checkpoint '/srv' --store '/var/lib/restore-gui/x.git'\n"
                        "0 * * * * root cd /opt && git add . && git commit -m \"Scheduled checkpoint\"\n"
                        + current + "\n");
        if (viaSchedule) {
            QVERIFY(Schedule::set(other, otherGit.gitDir(), true, Schedule::Frequency::Hourly));
        } else {
            QCOMPARE(Cmd::runHelper({"clean-schedules"}).exitCode, 0);
        }
        QByteArray expected = "# a comment\n" + current + "\n";
        if (viaSchedule) {
            expected += "0 * * * * root " + QFile::encodeName(program) + " --auto-checkpoint '"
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
        const QString cron = root.path() + "/cron.d/restore-gui";
        QVERIFY(QDir().mkpath(root.path() + "/cron.d"));
        const QByteArray original = "0 * * * * root /usr/bin/restore-gui --auto-checkpoint '/x' --store '/y'\n";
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
        QVERIFY(script.contains("/usr/lib/restore-gui/helper clean-schedules"));
        // The test helper's path arrives through the environment, quoted, so spaces in it are fine
        script.replace("/usr/lib/restore-gui/helper", "/bin/bash \"$RESTORE_GUI_TEST_HELPER\"");
        qputenv("RESTORE_GUI_TEST_HELPER", HELPER_PATH);
        script.replace("#DEBHELPER#", "");
        writeFile(root.path() + "/postinst", script);
        const QString cron = root.path() + "/cron.d/restore-gui";
        QVERIFY(QDir().mkpath(root.path() + "/cron.d"));
        writeFile(cron, "0 * * * * root '/home/dev/build/restore-gui' --auto-checkpoint '/etc'\n");

        // The cron lock is busy: configuration fails and the old job is still there
        QVERIFY(QDir().mkpath(root.path() + "/var-lib-restore-gui/locks"));
        int fd = -1;
        QVERIFY(tryFlock(root.path() + "/var-lib-restore-gui/locks/cron.lock", &fd));
        qputenv("RESTORE_GUI_HELPER_TEST_LOCK_WAIT", "1");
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
                  "cat() { return 1; }\nsource \"$RESTORE_GUI_REAL_HELPER\" \"$@\"\n");
        qputenv("RESTORE_GUI_REAL_HELPER", HELPER_PATH);
        qputenv("RESTORE_GUI_TEST_HELPER", QFile::encodeName(root.path() + "/failing-read-helper"));
        QProcess unreadable;
        unreadable.start("/bin/sh", {root.path() + "/postinst", "configure"});
        QVERIFY(unreadable.waitForFinished(30000));
        qputenv("RESTORE_GUI_TEST_HELPER", HELPER_PATH);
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
};

QTEST_GUILESS_MAIN(TestGit)
#include "test_git.moc"
