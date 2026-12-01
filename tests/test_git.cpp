// Tests for the checkpoint store (src/git.cpp). Build with -DBUILD_TESTING=ON, run with ctest.
#include <QFile>
#include <QProcess>
#include <QTemporaryDir>
#include <QtTest>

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
    QVERIFY(QFileInfo(dir + "/.git").isDir());
}
} // namespace

class TestGit : public QObject
{
    Q_OBJECT

private slots:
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
};

QTEST_GUILESS_MAIN(TestGit)
#include "test_git.moc"
