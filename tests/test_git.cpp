// Tests for the checkpoint store (src/git.cpp). Build with -DBUILD_TESTING=ON, run with ctest.
#include <QFile>
#include <QProcess>
#include <QTemporaryDir>
#include <QtTest>

#include <fcntl.h>
#include <unistd.h>

#include "git.h"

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
        QCOMPARE(git.createCheckpoint("one"), Git::Result::Created);
        QCOMPARE(QFileInfo(dir.path()).permissions(), before);
    }
};

QTEST_GUILESS_MAIN(TestGit)
#include "test_git.moc"
