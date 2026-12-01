/**********************************************************************
 *  git.cpp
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
#include "git.h"

#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QThread>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QLocale>
#include <QMap>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QSysInfo>

#include <algorithm>
#include <pwd.h>
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace
{
const QString kindTrailer = QStringLiteral("Restore-GUI-Kind");
const QString configKey = QStringLiteral("restore-gui.folder");

// Temporary and lock files that are not worth keeping in checkpoints
const QString defaultExcludes = QStringLiteral("# Added by Restore GUI: temporary files that are not worth keeping\n"
                                               ".~lock.*#\n"
                                               "~$*\n"
                                               "*.swp\n"
                                               "*~\n"
                                               ".Trash-*/\n"
                                               ".cache/\n"
                                               ".thumbnails/\n"
                                               "Thumbs.db\n"
                                               ".DS_Store\n");

QString gitProgram()
{
    static const QString path = [] {
        const QString found = QStandardPaths::findExecutable(QStringLiteral("git"));
        return found.isEmpty() ? QStringLiteral("/usr/bin/git") : found;
    }();
    return path;
}

// Name and e-mail recorded in checkpoints; nobody has to configure git first
QPair<QString, QString> identity()
{
    QString login = qEnvironmentVariable("USER");
    QString name;
    if (const passwd *pw = getpwuid(getuid())) {
        login = QString::fromLocal8Bit(pw->pw_name);
        name = QString::fromLocal8Bit(pw->pw_gecos).section(',', 0, 0).trimmed();
    }
    if (login.isEmpty()) {
        login = QStringLiteral("user");
    }
    if (name.isEmpty()) {
        name = login;
    }
    QString host = QSysInfo::machineHostName();
    if (host.isEmpty()) {
        host = QStringLiteral("localhost");
    }
    return {name, login + '@' + host};
}

QString kindToString(Checkpoint::Kind kind)
{
    switch (kind) {
    case Checkpoint::Kind::Scheduled:
        return QStringLiteral("scheduled");
    case Checkpoint::Kind::Safety:
        return QStringLiteral("safety");
    case Checkpoint::Kind::Restore:
        return QStringLiteral("restore");
    case Checkpoint::Kind::Manual:
        break;
    }
    return QStringLiteral("manual");
}

Checkpoint::Kind kindFromCommit(const QString &trailer, const QString &subject)
{
    if (trailer == QLatin1String("scheduled")) {
        return Checkpoint::Kind::Scheduled;
    }
    if (trailer == QLatin1String("safety")) {
        return Checkpoint::Kind::Safety;
    }
    if (trailer == QLatin1String("restore")) {
        return Checkpoint::Kind::Restore;
    }
    // Checkpoints made by older versions of this program
    if (trailer.isEmpty()) {
        if (subject == QLatin1String("Scheduled checkpoint")) {
            return Checkpoint::Kind::Scheduled;
        }
        if (subject.startsWith(QLatin1String("Restored files: "))) {
            return Checkpoint::Kind::Restore;
        }
    }
    return Checkpoint::Kind::Manual;
}

// Nearest directory that exists, used to decide permissions for a folder that was deleted
QString existingAncestor(QString path)
{
    while (!path.isEmpty() && !QFileInfo::exists(path)) {
        const QString parent = QFileInfo(path).path();
        if (parent == path) {
            break;
        }
        path = parent;
    }
    return path;
}
} // namespace

Git::Git(const QString &folder)
{
    setFolder(folder);
}

namespace
{
QString testUserStoreRoot;
QString testSystemStoreRoot;
bool testForceElevation = false;
int lockWaitMs = 20000;
int testRootTrustUid = -1;

// An existing entry that only the trusted user can change: not a symlink (not followed),
// owned by root or that user, not writable by group or others unless sticky (like /tmp)
bool trustedEntry(const QString &path, uint uid, bool ancestor = false)
{
    struct stat st {};
    if (::lstat(QFile::encodeName(path).constData(), &st) != 0 || S_ISLNK(st.st_mode)) {
        return false;
    }
    if (st.st_uid != 0 && st.st_uid != uid) {
        return false;
    }
    if ((st.st_mode & (S_IWGRP | S_IWOTH)) == 0) {
        return true;
    }
    // A sticky folder (like /tmp) above an entry protects that entry from being renamed; it is no
    // protection for the folder's own contents, so only folders above may be sticky
    return ancestor && S_ISDIR(st.st_mode) && (st.st_mode & S_ISVTX) != 0;
}

// Creates a folder only its owner can enter, and tightens it if it already exists
bool makePrivateDir(const QString &path)
{
    if (!QDir().mkpath(QFileInfo(path).path())) {
        return false;
    }
    if (::mkdir(QFile::encodeName(path).constData(), 0700) != 0 && errno != EEXIST) {
        return false;
    }
    // Only a real folder of our own that nobody else could write to: something others could have
    // changed is refused, not tightened
    struct stat st {};
    if (::lstat(QFile::encodeName(path).constData(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::getuid()
        || (st.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
        return false;
    }
    return ::chmod(QFile::encodeName(path).constData(), 0700) == 0;
}
} // namespace

// As root: create the missing folders one at a time below an existing folder nobody else can write
// to at all (not even a sticky one, where another user could create the next name first)
bool Git::createFolderSafely(const QString &path)
{
    // This exact base is checked (a private folder, owned and reached only through root's folders)
    // and then used; each missing folder is created exclusively and checked
    QString base = existingAncestor(path);
    struct stat st {};
    if (!isTrustedPath(base, trustUid) || ::lstat(QFile::encodeName(base).constData(), &st) != 0
        || !S_ISDIR(st.st_mode)) {
        return false;
    }
    const QStringList missing = path.mid(base.length()).split('/', Qt::SkipEmptyParts);
    for (const QString &part : missing) {
        base += '/' + part;
        if (::mkdir(QFile::encodeName(base).constData(), 0755) != 0
            || ::lstat(QFile::encodeName(base).constData(), &st) != 0 || !S_ISDIR(st.st_mode)
            || st.st_uid != ::getuid()) {
            return false;
        }
    }
    return true;
}

bool Git::isTrustedPath(const QString &path, uint uid)
{
    const QStringList parts = path.split('/', Qt::SkipEmptyParts);
    if (!trustedEntry(QStringLiteral("/"), uid, !parts.isEmpty())) {
        return false;
    }
    QString current;
    for (qsizetype i = 0; i < parts.size(); ++i) {
        current += '/' + parts.at(i);
        if (!trustedEntry(current, uid, i + 1 < parts.size())) { // only folders above may be sticky
            return false;
        }
    }
    return true;
}

void Git::setRootTrustCheckForTesting(int uid)
{
    testRootTrustUid = uid;
}

// Running as root (scheduled checkpoints of system folders, or the program started as root):
// git would read the store's configuration, which can make it run programs, and would write in
// the folder. Use them only if nobody but root can change them, the same rule as the helper.
void Git::checkRootTrust()
{
    untrusted.clear();
    rootMode = false;
    const bool asRoot = (Cmd::isRoot() && !testForceElevation) || testRootTrustUid >= 0;
    if (!asRoot) {
        return;
    }
    const uint uid = testRootTrustUid >= 0 ? uint(testRootTrustUid) : 0;
    trustUid = uid;
    rootMode = true;
    if (suppliedPath != workTree) {
        untrusted = tr("The folder's path contains a symbolic link, so its checkpoints can't be used by the "
                       "administrator.");
        return;
    }
    if (!isTrustedPath(existingAncestor(workTree), uid)) {
        untrusted = tr("This folder can be changed by other users, so its checkpoints can't be used by the "
                       "administrator.");
        return;
    }
    if (!QFileInfo::exists(repoDir)) {
        return; // a new store is created by root in its private folder
    }
    const QString config = repoDir + QStringLiteral("/config");
    bool indirection = false;
    for (const char *other : {"/config.worktree", "/commondir", "/gitdir", "/objects/info/alternates",
                              "/objects/info/http-alternates"}) {
        struct stat st {};
        indirection = indirection || ::lstat(QFile::encodeName(repoDir + QLatin1String(other)).constData(), &st) == 0;
    }
    struct stat configStat {};
    const bool configIsFile = ::lstat(QFile::encodeName(config).constData(), &configStat) == 0
                              && S_ISREG(configStat.st_mode);
    if (!isTrustedPath(repoDir, uid) || !configIsFile || !trustedEntry(config, uid) || indirection) {
        untrusted = tr("The checkpoints of this folder can be changed by other users, so they can't be used by "
                       "the administrator.");
        return;
    }
    const CmdResult includes = Cmd::run(gitProgram(), {QStringLiteral("config"), QStringLiteral("--file"), config,
                                                       QStringLiteral("--get-regexp"), QStringLiteral("^include(if)?\\.")});
    if (includes.exitCode != 1) { // 1: no such settings
        untrusted = tr("The checkpoints of this folder use settings from other files, so they can't be used by the "
                       "administrator.");
        return;
    }
    if (storageMode == Storage::Central) {
        const CmdResult bound = Cmd::run(gitProgram(), {QStringLiteral("config"), QStringLiteral("--file"), config,
                                                        QStringLiteral("-z"), QStringLiteral("--get"), configKey});
        if (!bound.ok() || bound.out != workTree.toUtf8() + '\0') { // exact bytes, nothing trimmed
            untrusted = tr("These checkpoints belong to another folder.");
        }
    }
}

void Git::setLockWaitForTesting(int milliseconds)
{
    lockWaitMs = milliseconds;
}

void Git::setForceElevationForTesting(bool on)
{
    testForceElevation = on;
}

void Git::setStoreRootsForTesting(const QString &user, const QString &system)
{
    testUserStoreRoot = user;
    testSystemStoreRoot = system;
}

QString Git::userStoreRoot()
{
    if (!testUserStoreRoot.isEmpty()) {
        return testUserStoreRoot;
    }
    return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + QStringLiteral("/restore-gui");
}

QString Git::systemStoreRoot()
{
    return testSystemStoreRoot.isEmpty() ? QStringLiteral("/var/lib/restore-gui") : testSystemStoreRoot;
}

QString Git::storeName(const QString &folder)
{
    QString base = QFileInfo(folder).fileName();
    base.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9._-]")), QStringLiteral("_"));
    base = base.left(40);
    if (base.isEmpty()) {
        base = QStringLiteral("folder");
    }
    const QString hash
        = QString::fromLatin1(QCryptographicHash::hash(folder.toUtf8(), QCryptographicHash::Sha1).toHex().left(12));
    return base + '-' + hash + QStringLiteral(".git");
}

void Git::setFolder(const QString &folder)
{
    error.clear();
    QFileInfo info(folder);
    workTree = info.exists() ? info.canonicalFilePath() : QDir::cleanPath(info.absoluteFilePath());
    // As root, the folder must be named by its real path: a symlink (for example a folder that was
    // replaced by one) could point anywhere
    suppliedPath = QDir::cleanPath(info.absoluteFilePath());

    // Folders with checkpoints from older versions keep them inside the folder
    if (QFileInfo(workTree + QStringLiteral("/.git")).isDir()) {
        storageMode = Storage::InFolder;
        repoDir = workTree + QStringLiteral("/.git");
        elevate = !Cmd::isRoot() && !QFileInfo(workTree).isWritable();
        checkRootTrust();
        return;
    }

    storageMode = Storage::Central;
    const QString userRepo = userStoreRoot() + '/' + storeName(workTree);
    const bool writable = QFileInfo(existingAncestor(workTree)).isWritable();
    if (!testForceElevation && !Cmd::isRoot() && (writable || QFileInfo(userRepo).isDir())) {
        repoDir = userRepo;
        elevate = false;
    } else {
        // System folders: kept by root in a private (0700) store
        repoDir = systemStoreRoot() + '/' + storeName(workTree);
        elevate = testForceElevation || !Cmd::isRoot();
    }
    checkRootTrust();
}

bool Git::folderExists() const
{
    return QFileInfo(workTree).isDir();
}

CmdResult Git::git(const QStringList &args, const QByteArray &input)
{
    if (rootMode) {
        checkRootTrust(); // again: the folder or store may have changed since it was opened
    }
    if (!untrusted.isEmpty()) {
        CmdResult refused;
        refused.exitCode = 1;
        refused.err = untrusted.toUtf8();
        return refused;
    }
    if (elevate) {
        // The helper adds the same fixed options itself and only allows the subcommands
        // and options this class uses
        const CmdResult result
            = Cmd::runHelper(QStringList {QStringLiteral("git"), repoDir, workTree} + args, input);
        authCancelled = result.authCancelled;
        return result;
    }
    static const auto [name, email] = identity();
    QStringList fullArgs {QStringLiteral("-c"), QStringLiteral("safe.directory=*"),
                          QStringLiteral("-c"), QStringLiteral("core.quotepath=off"),
                          QStringLiteral("-c"), QStringLiteral("core.hooksPath=/dev/null"),
                          QStringLiteral("-c"), QStringLiteral("commit.gpgsign=false"),
                          QStringLiteral("-c"), QStringLiteral("user.name=") + name,
                          QStringLiteral("-c"), QStringLiteral("user.email=") + email,
                          QStringLiteral("--no-optional-locks"),
                          QStringLiteral("--literal-pathspecs"),
                          QStringLiteral("--git-dir=") + repoDir,
                          QStringLiteral("--work-tree=") + workTree};
    if (storageMode == Storage::Central) {
        // A personal global ignore list must not silently leave files out of checkpoints
        fullArgs << QStringLiteral("-c") << QStringLiteral("core.excludesFile=/dev/null");
    }
    if (folderExists()) {
        fullArgs << QStringLiteral("-C") << workTree;
    }
    fullArgs += args;
    const CmdResult result = Cmd::run(gitProgram(), fullArgs, input);
    authCancelled = result.authCancelled;
    return result;
}

void Git::setError(const CmdResult &result)
{
    authCancelled = result.authCancelled;
    if (result.authCancelled) {
        error = tr("Administrator permission was not given.");
        return;
    }
    error = result.errText();
    if (error.isEmpty()) {
        error = result.outText();
    }
}

// Lock file name shared by every process that writes a folder's checkpoints (the helper
// computes the same name for system folders)
QString Git::lockName() const
{
    return QString::fromLatin1(QCryptographicHash::hash(workTree.toUtf8(), QCryptographicHash::Sha1).toHex().left(16))
           + QStringLiteral(".lock");
}

bool Git::lockStore()
{
    if (lockDepth > 0) { // already held by this object: nested operation
        ++lockDepth;
        return true;
    }
    if (elevate) {
        // Root's lock, shared with scheduled checkpoints running as root; held for this program
        const CmdResult result = Cmd::runHelper({QStringLiteral("lock"), repoDir, workTree});
        if (!result.ok()) {
            setError(result);
            if (!result.authCancelled) {
                error = tr("Another Restore GUI window or an automatic checkpoint is busy with this folder. "
                           "Please try again in a moment.");
            }
            return false;
        }
        lockDepth = 1;
        return true;
    }
    // One persistent lock file per folder, never removed, flock()ed while writing: the kernel drops
    // the lock if the program ends, so there is no stale-lock clean-up. Kept outside the store so
    // it also covers deleting the store. The helper uses the same file for system folders.
    const QString root = Cmd::isRoot() ? systemStoreRoot() : userStoreRoot();
    const QString lockDir = root + QStringLiteral("/locks");
    if (Cmd::isRoot() && !makePrivateDir(root)) { // the system store holds copies of private files
        error = tr("Could not create the folder %1").arg(root);
        return false;
    }
    if (!QDir().mkpath(root) || !makePrivateDir(lockDir)) {
        error = tr("Could not create the folder %1").arg(lockDir);
        return false;
    }
    const QByteArray path = QFile::encodeName(lockDir + '/' + lockName());
    const int fd = ::open(path.constData(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    struct stat st {};
    if (fd < 0 || ::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != ::getuid()) {
        if (fd >= 0) {
            ::close(fd);
        }
        error = tr("Could not create the folder %1").arg(lockDir);
        return false;
    }
    QElapsedTimer waited;
    waited.start();
    while (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        if (waited.elapsed() > lockWaitMs) {
            ::close(fd);
            error = tr("Another Restore GUI window or an automatic checkpoint is busy with this folder. "
                       "Please try again in a moment.");
            return false;
        }
        QThread::msleep(200);
    }
    lockFd = std::shared_ptr<int>(new int(fd), [](int *held) {
        ::close(*held); // releases the flock
        delete held;
    });
    lockDepth = 1; // only once the lock is really held
    return true;
}

void Git::unlockStore()
{
    if (lockDepth == 0 || --lockDepth > 0) {
        return;
    }
    if (elevate) {
        Cmd::runHelper({QStringLiteral("unlock"), repoDir, workTree});
    } else {
        lockFd.reset();
    }
}

bool Git::repoExists()
{
    if (elevate) {
        return git({QStringLiteral("rev-parse"), QStringLiteral("--git-dir")}).ok();
    }
    return QFileInfo::exists(repoDir + QStringLiteral("/HEAD"));
}

QString Git::headId()
{
    const CmdResult result
        = git({QStringLiteral("rev-parse"), QStringLiteral("-q"), QStringLiteral("--verify"), QStringLiteral("HEAD")});
    return result.ok() ? result.outText() : QString();
}

bool Git::isProtected()
{
    return repoExists() && !headId().isEmpty();
}

bool Git::ensureRepo()
{
    if (repoExists()) {
        return true;
    }
    if (authCancelled) {
        error = tr("Administrator permission was not given.");
        return false;
    }

    // Never put checkpoint stores inside checkpoints (e.g. when protecting the home folder)
    QString excludes = defaultExcludes;
    for (const QString &root : {userStoreRoot(), systemStoreRoot()}) {
        if (root.startsWith(workTree + '/')) {
            excludes += root.mid(workTree.length()) + QStringLiteral("/\n");
        }
    }
    if (elevate) {
        // The helper creates the private store root, the repository and its ignore rules
        const CmdResult result = Cmd::runHelper({QStringLiteral("init"), repoDir, workTree}, excludes.toUtf8());
        if (!result.ok()) {
            setError(result);
            return false;
        }
        return true;
    }

    // Only the central store root is created and made private. For an in-folder repository the
    // parent of .git is the user's own folder, whose permissions must never be changed.
    const QString storeRoot = QFileInfo(repoDir).path();
    if (storageMode == Storage::InFolder) {
        // nothing to create: "git init" makes .git inside the existing folder
    } else if (storeRoot == systemStoreRoot() ? !makePrivateDir(storeRoot) : !QDir().mkpath(storeRoot)) {
        error = tr("Could not create the folder %1").arg(storeRoot);
        return false;
    }

    CmdResult result = git({QStringLiteral("init"), QStringLiteral("-q")});
    if (!result.ok()) {
        setError(result);
        return false;
    }
    Cmd::run(gitProgram(), {QStringLiteral("config"), QStringLiteral("--file"), repoDir + QStringLiteral("/config"),
                            configKey, workTree});

    const QString excludeFile = repoDir + QStringLiteral("/info/exclude");
    QDir().mkpath(QFileInfo(excludeFile).path());
    QFile file(excludeFile);
    if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        file.write(excludes.toUtf8());
    }
    return true;
}

QList<Checkpoint> Git::checkpoints()
{
    QList<Checkpoint> list;
    if (!repoExists() || headId().isEmpty()) {
        return list;
    }
    const CmdResult result = git({QStringLiteral("log"), QStringLiteral("-z"), QStringLiteral("--no-show-signature"),
                                  QStringLiteral("--format=") + logFormat()});
    if (!result.ok()) {
        setError(result);
        return list;
    }
    const auto records = result.out.split('\0');
    for (const QByteArray &record : records) {
        const QList<QByteArray> fields = record.split('\x1f');
        if (fields.size() >= 4) {
            list.append(parseCheckpoint(fields));
        }
    }
    return list;
}

QString Git::logFormat()
{
    return QStringLiteral("%H%x1f%at%x1f%s%x1f%(trailers:key=%1,valueonly,separator=)").arg(kindTrailer);
}

Checkpoint Git::parseCheckpoint(const QList<QByteArray> &fields)
{
    Checkpoint checkpoint;
    checkpoint.id = QString::fromLatin1(fields.at(0).trimmed());
    checkpoint.when = QDateTime::fromSecsSinceEpoch(fields.at(1).toLongLong());
    checkpoint.label = QString::fromUtf8(fields.at(2));
    checkpoint.kind = kindFromCommit(QString::fromUtf8(fields.at(3)).trimmed(), checkpoint.label);
    return checkpoint;
}

QList<FileVersion> Git::fileHistory(const QString &path)
{
    QList<FileVersion> versions;
    if (!repoExists() || headId().isEmpty()) {
        return versions;
    }
    // One record per checkpoint in which the file changed, followed by its status line
    const CmdResult result
        = git({QStringLiteral("log"), QStringLiteral("--no-show-signature"), QStringLiteral("--no-renames"),
               QStringLiteral("--name-status"), QStringLiteral("--format=%x1e") + logFormat() + QStringLiteral("%x1f"),
               QStringLiteral("--"), path});
    if (!result.ok()) {
        setError(result);
        return versions;
    }
    for (const QByteArray &record : result.out.split('\x1e')) {
        const QList<QByteArray> fields = record.split('\x1f');
        if (fields.size() < 5) {
            continue;
        }
        FileVersion version;
        version.checkpoint = parseCheckpoint(fields);
        const QByteArray status = fields.at(4).trimmed();
        if (status.startsWith('A')) {
            version.change = FileChange::Kind::Added;
        } else if (status.startsWith('D')) {
            version.change = FileChange::Kind::Deleted;
        } else {
            version.change = FileChange::Kind::Modified;
        }
        versions.append(version);
    }
    return versions;
}

QStringList Git::filesEverSaved()
{
    if (!repoExists() || headId().isEmpty()) {
        return {};
    }
    const CmdResult result = git({QStringLiteral("log"), QStringLiteral("--no-show-signature"),
                                  QStringLiteral("--no-renames"), QStringLiteral("--name-only"), QStringLiteral("-z"),
                                  QStringLiteral("--format=")});
    QSet<QString> unique;
    for (const QByteArray &path : result.out.split('\0')) {
        const QByteArray trimmed = path.trimmed();
        if (!trimmed.isEmpty()) {
            unique.insert(QString::fromUtf8(trimmed));
        }
    }
    QStringList files(unique.cbegin(), unique.cend());
    std::sort(files.begin(), files.end(), [](const QString &a, const QString &b) { return a.localeAwareCompare(b) < 0; });
    return files;
}

QString Git::protectingFolder(const QString &path)
{
    // The nearest folder (the path itself or one above it) that has checkpoints
    QString candidate = QFileInfo(path).absoluteFilePath();
    while (!candidate.isEmpty()) {
        Git git(candidate);
        if (!git.needsElevation() && git.isProtected()) {
            return git.folder();
        }
        const QString parent = QFileInfo(candidate).path();
        if (parent == candidate) {
            break;
        }
        candidate = parent;
    }
    return {};
}

QList<FileChange> Git::changesSince(const QString &id)
{
    QList<FileChange> changes;
    if (!folderExists()) {
        // Everything in the checkpoint is gone
        const CmdResult result = git({QStringLiteral("ls-tree"), QStringLiteral("-r"), QStringLiteral("-z"),
                                      QStringLiteral("--name-only"), id});
        for (const QByteArray &path : result.out.split('\0')) {
            if (!path.isEmpty()) {
                changes.append({FileChange::Kind::Deleted, QString::fromUtf8(path)});
            }
        }
        return changes;
    }

    if (!id.isEmpty()) {
        const CmdResult result = git({QStringLiteral("diff"), QStringLiteral("--name-status"), QStringLiteral("-z"),
                                      QStringLiteral("--no-renames"), id});
        if (!result.ok()) {
            setError(result);
            return changes;
        }
        const QList<QByteArray> fields = result.out.split('\0');
        for (int i = 0; i + 1 < fields.size(); i += 2) {
            const QByteArray &status = fields.at(i);
            if (status.isEmpty()) {
                continue;
            }
            FileChange change;
            change.path = QString::fromUtf8(fields.at(i + 1));
            switch (status.at(0)) {
            case 'A':
                change.kind = FileChange::Kind::Added;
                break;
            case 'D':
                change.kind = FileChange::Kind::Deleted;
                break;
            default:
                change.kind = FileChange::Kind::Modified;
            }
            changes.append(change);
        }
    }

    const CmdResult untracked = git({QStringLiteral("ls-files"), QStringLiteral("-z"), QStringLiteral("--others"),
                                     QStringLiteral("--exclude-standard")});
    for (const QByteArray &path : untracked.out.split('\0')) {
        if (!path.isEmpty()) {
            changes.append({FileChange::Kind::Added, QString::fromUtf8(path)});
        }
    }

    std::sort(changes.begin(), changes.end(),
              [](const FileChange &a, const FileChange &b) { return a.path.localeAwareCompare(b.path) < 0; });
    return changes;
}

QList<FileChange> Git::unsavedChanges()
{
    if (!repoExists()) {
        return {};
    }
    return changesSince(headId());
}

QString Git::diff(const QString &id, const QStringList &files)
{
    QStringList args {QStringLiteral("diff"),          QStringLiteral("--no-color"),        QStringLiteral("--no-ext-diff"),
                      QStringLiteral("--no-textconv"),
                      QStringLiteral("--no-renames"),   QStringLiteral("--src-prefix=a/"), QStringLiteral("--dst-prefix=b/"),
                      id,                               QStringLiteral("--")};
    args += files;
    const CmdResult result = git(args);
    if (!result.ok()) {
        setError(result);
        return {};
    }
    return QString::fromUtf8(result.out);
}

QByteArray Git::fileContent(const QString &id, const QString &path, bool *ok)
{
    const CmdResult result = git({QStringLiteral("cat-file"), QStringLiteral("blob"), id + ':' + path});
    if (ok) {
        *ok = result.ok();
    }
    if (!result.ok()) {
        setError(result);
        return {};
    }
    return result.out;
}

qint64 Git::storageSize()
{
    const CmdResult result = git({QStringLiteral("count-objects"), QStringLiteral("-v")});
    qint64 kib = 0;
    for (const QString &line : result.outText().split('\n')) {
        if (line.startsWith(QLatin1String("size: ")) || line.startsWith(QLatin1String("size-pack: "))) {
            kib += line.section(' ', 1).toLongLong();
        }
    }
    return kib * 1024;
}

QString Git::commitMessage(const QString &label, Checkpoint::Kind kind)
{
    QString subject = label.simplified();
    if (subject.isEmpty()) {
        subject = tr("Checkpoint");
    }
    return subject + QStringLiteral("\n\n") + kindTrailer + QStringLiteral(": ") + kindToString(kind) + '\n';
}

Git::Result Git::createCheckpoint(const QString &label, Checkpoint::Kind kind, const QStringList &files)
{
    error.clear();
    if (!folderExists()) {
        error = tr("The folder %1 does not exist.").arg(workTree);
        return Result::Failed;
    }
    const StoreLock lock(this); // the lock file lives outside the store, so this works before it exists
    if (!lock.locked) {
        return Result::Failed;
    }
    if (requireExistingStore && !repoExists()) {
        error = tr("The checkpoints this job was made for no longer exist.");
        return Result::Failed;
    }
    if (!ensureRepo()) {
        return Result::Failed;
    }
    const bool firstCheckpoint = headId().isEmpty();

    // A safety checkpoint must be complete; a normal one saves what it can and reports the rest
    QStringList addArgs {QStringLiteral("add"), QStringLiteral("-A"),
                         kind == Checkpoint::Kind::Safety ? QStringLiteral("--no-ignore-errors")
                                                          : QStringLiteral("--ignore-errors"),
                         QStringLiteral("--")};
    addArgs += files.isEmpty() ? QStringList {QStringLiteral(".")} : files;
    const CmdResult added = git(addArgs);
    if (!added.ok()) {
        setError(added);
        if (added.authCancelled) {
            return Result::Failed;
        }
        if (kind == Checkpoint::Kind::Safety) {
            // A restore must never run unless everything it may overwrite is saved first
            return Result::Failed;
        }
        // Some files could not be read; keep going with the rest but tell the user
    }

    if (!firstCheckpoint) {
        QStringList diffArgs {QStringLiteral("diff"), QStringLiteral("--cached"), QStringLiteral("--quiet"),
                              QStringLiteral("--")};
        diffArgs += files;
        if (git(diffArgs).ok()) {
            return Result::NothingToSave;
        }
    }

    QStringList commitArgs {QStringLiteral("commit"), QStringLiteral("-q"), QStringLiteral("--no-verify"),
                            QStringLiteral("--cleanup=whitespace"), QStringLiteral("-F"), QStringLiteral("-")};
    if (firstCheckpoint) {
        commitArgs << QStringLiteral("--allow-empty");
    }
    if (!files.isEmpty()) {
        commitArgs << QStringLiteral("--") << files;
    }
    const CmdResult committed = git(commitArgs, commitMessage(label, kind).toUtf8());
    if (!committed.ok()) {
        setError(committed);
        return Result::Failed;
    }
    return Result::Created;
}

bool Git::restoreFolder(const Checkpoint &target, QString *safetyId)
{
    error.clear();
    // Locked before anything is checked or created, and held through the whole restore
    const StoreLock lock(this);
    if (!lock.locked) {
        return false;
    }
    if (!folderExists()) {
        // The folder was deleted or moved: recreate it so the checkpoint can be put back
        bool made = false;
        if (elevate) {
            made = Cmd::runHelper({QStringLiteral("mkdir"), repoDir, workTree}).ok();
        } else if (rootMode) {
            // Only for the existing, bound store this folder belongs to (as the helper requires)
            checkRootTrust();
            made = untrusted.isEmpty() && QFileInfo(repoDir).isDir() && createFolderSafely(workTree);
        } else {
            made = QDir().mkpath(workTree);
        }
        if (!made) {
            error = tr("Could not create the folder %1").arg(workTree);
            return false;
        }
    }

    if (!saveBeforeRestore(target, {}, tr("Before restoring to ‘%1’").arg(referenceName(target)), nullptr,
                           safetyId)) {
        return false;
    }

    const CmdResult restored = git({QStringLiteral("restore"), QStringLiteral("--source=") + target.id,
                                    QStringLiteral("--staged"), QStringLiteral("--worktree"), QStringLiteral("--"),
                                    QStringLiteral(".")});
    if (!restored.ok()) {
        setError(restored);
        return false;
    }
    return createCheckpoint(tr("Restored to ‘%1’").arg(referenceName(target)), Checkpoint::Kind::Restore) != Result::Failed;
}

// What a restore will overwrite or delete is decided by what is really on disk,
// not by git's listings (which skip ignored, unreadable or oddly named entries):
// every target path, every folder above it, and everything inside a folder that
// the checkpoint has as a file. Entries there that git doesn't track yet are
// force-added so the safety checkpoint keeps them. Anything that can't be
// inspected or saved stops the restore before it changes a thing.
//   affected: the restored paths plus existing non-folders that stand where the
//   checkpoint needs a folder; restoring exactly these from the safety checkpoint
//   undoes the restore.
bool Git::stageRestoreCollisions(const Checkpoint &target, const QStringList &files, QStringList *affected,
                                 QByteArray *staged)
{
    const QString unsafeNames
        = tr("Some file names here are not valid text, so Restore GUI can't restore them safely.");
    auto readable = [](const QByteArray &path) { return QString::fromUtf8(path).toUtf8() == path; };

    QStringList treeArgs {QStringLiteral("ls-tree"), QStringLiteral("-r"), QStringLiteral("-z"),
                          QStringLiteral("--name-only"), target.id, QStringLiteral("--")};
    treeArgs += files;
    const CmdResult tree = git(treeArgs);
    if (!tree.ok()) {
        setError(tree);
        return false;
    }
    QSet<QByteArray> targets;
    QSet<QByteArray> ancestors; // folders the checkpoint needs
    for (const QByteArray &path : tree.out.split('\0')) {
        if (path.isEmpty()) {
            continue;
        }
        if (!readable(path)) {
            error = unsafeNames;
            return false;
        }
        targets.insert(path);
        for (qsizetype slash = path.indexOf('/'); slash > 0; slash = path.indexOf('/', slash + 1)) {
            ancestors.insert(path.left(slash));
        }
    }

    QSet<QByteArray> blockers;
    QSet<QByteArray> existing; // non-folders the restore will overwrite or delete
    if (folderExists()) {
        // Folders first, shallowest first: nothing below a file or symlink is ever looked at
        // (find would otherwise resolve a symlink in the middle of a path)
        QMap<int, QList<QByteArray>> byDepth;
        for (const QByteArray &path : std::as_const(ancestors)) {
            byDepth[int(path.count('/'))].append(path);
        }
        QHash<QByteArray, char> types;
        auto reachable = [&types](const QByteArray &path) { // every folder above it is a real folder
            for (qsizetype slash = path.indexOf('/'); slash > 0; slash = path.indexOf('/', slash + 1)) {
                if (types.value(path.left(slash)) != 'd') {
                    return false;
                }
            }
            return true;
        };
        for (auto level = byDepth.cbegin(); level != byDepth.cend(); ++level) {
            QList<QByteArray> probe;
            for (const QByteArray &path : level.value()) {
                if (reachable(path)) {
                    probe.append(path);
                }
            }
            if (!probePaths(probe, &types)) {
                return false;
            }
        }
        for (auto it = types.cbegin(); it != types.cend(); ++it) {
            if (it.value() != 'd') {
                blockers.insert(it.key()); // a file or symlink where the checkpoint has a folder
                existing.insert(it.key());
            }
        }
        QList<QByteArray> probe;
        for (const QByteArray &path : std::as_const(targets)) {
            if (reachable(path)) {
                probe.append(path);
            }
        }
        QHash<QByteArray, char> targetTypes;
        if (!probePaths(probe, &targetTypes)) {
            return false;
        }
        for (auto it = targetTypes.cbegin(); it != targetTypes.cend(); ++it) {
            if (it.value() == 'd') { // a folder where the checkpoint has a file
                QList<QByteArray> inside;
                if (!listInside(it.key(), &inside)) {
                    return false;
                }
                for (const QByteArray &path : std::as_const(inside)) {
                    existing.insert(path);
                }
            } else {
                existing.insert(it.key());
            }
        }
    }

    const CmdResult index = git({QStringLiteral("ls-files"), QStringLiteral("-z"), QStringLiteral("--cached")});
    if (!index.ok()) {
        setError(index);
        return false;
    }
    const QList<QByteArray> indexList = index.out.split('\0');
    const QSet<QByteArray> tracked(indexList.cbegin(), indexList.cend());
    QByteArray toAdd; // NUL-separated raw paths
    for (const QByteArray &path : std::as_const(existing)) {
        if (!readable(path)) {
            error = unsafeNames;
            return false;
        }
        if (!tracked.contains(path)) {
            toAdd += path + '\0';
        }
    }
    if (!toAdd.isEmpty() && storageMode == Storage::InFolder) {
        // Saving these means staging them; in a repository other git programs also use, that
        // can't be undone safely if the checkpoint then fails. Let the user move them instead.
        QStringList names;
        for (const QByteArray &path : toAdd.split('\0')) {
            if (!path.isEmpty() && names.size() < 5) {
                names << QString::fromUtf8(path);
            }
        }
        error = tr("Some files that are not in any checkpoint are in the way of this restore. Move or rename "
                   "them, then try again:")
                + QStringLiteral("\n") + names.join('\n');
        return false;
    }
    if (!toAdd.isEmpty()) {
        // update-index takes the exact paths; "git add" finds files by listing folders and silently
        // skips what it can't list (a folder with permission to enter but not to read). It writes
        // all entries or none, and without --replace it refuses to push out an existing index entry
        // (a file where a folder is now, or the other way round), so a refusal changes nothing.
        const CmdResult added = git({QStringLiteral("update-index"), QStringLiteral("--add"), QStringLiteral("-z"),
                                     QStringLiteral("--stdin")},
                                    toAdd);
        if (!added.ok()) {
            setError(added);
            return false;
        }
        *staged = toAdd;
    }

    if (affected) {
        // A path inside another listed path is covered by it (and would no longer match after
        // that one is restored, e.g. "sub/out" once the file "sub" is back)
        QSet<QString> all(files.cbegin(), files.cend());
        for (const QByteArray &blocker : std::as_const(blockers)) {
            all.insert(QString::fromUtf8(blocker));
        }
        affected->clear();
        for (const QString &path : std::as_const(all)) {
            bool covered = false;
            for (qsizetype slash = path.indexOf('/'); slash > 0 && !covered; slash = path.indexOf('/', slash + 1)) {
                covered = all.contains(path.left(slash));
            }
            if (!covered) {
                *affected << path;
            }
        }
        affected->sort();
    }
    return true;
}

// Runs find (as the same user as the restore) on paths in the work tree. Never follows symlinks.
// find, as the same user as the restore (the helper runs the identical command for system folders)
CmdResult Git::findProbe(const QStringList &relativePaths)
{
    if (elevate) {
        return Cmd::runHelper(QStringList {QStringLiteral("probe"), repoDir, workTree} + relativePaths);
    }
    QStringList args {QStringLiteral("LC_ALL=C"), QStringLiteral("/usr/bin/find"), QStringLiteral("-P")};
    for (const QString &path : relativePaths) {
        args << workTree + '/' + path;
    }
    args << QStringLiteral("-maxdepth") << QStringLiteral("0") << QStringLiteral("-printf")
         << QStringLiteral("%y\\0%p\\0");
    return Cmd::run(QStringLiteral("/usr/bin/env"), args);
}

CmdResult Git::findWalk(const QString &relativePath)
{
    if (elevate) {
        return Cmd::runHelper({QStringLiteral("walk"), repoDir, workTree, relativePath});
    }
    return Cmd::run(QStringLiteral("/usr/bin/env"),
                    {QStringLiteral("LC_ALL=C"), QStringLiteral("/usr/bin/find"), QStringLiteral("-P"),
                     workTree + '/' + relativePath, QStringLiteral("-mindepth"), QStringLiteral("1"),
                     QStringLiteral("-printf"), QStringLiteral("%y\\0%P\\0")});
}

// Type of each existing path ('d' folder, 'f' file, 'l' symlink, ...); missing ones are left out.
// Fails if any path can't be inspected (for example a folder without permission).
bool Git::probePaths(const QList<QByteArray> &paths, QHash<QByteArray, char> *types)
{
    const QByteArray prefix = workTree.toUtf8() + '/';
    constexpr qsizetype chunk = 1000;
    for (qsizetype i = 0; i < paths.size(); i += chunk) {
        QStringList relative;
        for (const QByteArray &path : paths.mid(i, chunk)) {
            relative << QString::fromUtf8(path);
        }
        const CmdResult result = findProbe(relative);
        if (result.authCancelled) {
            setError(result);
            return false;
        }
        for (const QByteArray &line : result.err.split('\n')) {
            // Missing paths are fine: nothing there to lose
            if (!line.isEmpty() && !line.endsWith(": No such file or directory") && !line.endsWith(": Not a directory")) {
                error = tr("Some files in this folder could not be checked, so nothing was restored.") + "\n\n"
                        + QString::fromUtf8(result.err).trimmed();
                return false;
            }
        }
        const QList<QByteArray> fields = result.out.split('\0');
        for (qsizetype f = 0; f + 1 < fields.size(); f += 2) {
            if (!fields.at(f).isEmpty() && fields.at(f + 1).startsWith(prefix)) {
                types->insert(fields.at(f + 1).mid(prefix.size()), fields.at(f).at(0));
            }
        }
    }
    return true;
}

// Every non-folder entry inside a folder of the work tree (relative paths)
bool Git::listInside(const QByteArray &folder, QList<QByteArray> *entries)
{
    const CmdResult result = findWalk(QString::fromUtf8(folder));
    if (!result.ok() || !result.err.trimmed().isEmpty()) {
        if (result.authCancelled) {
            setError(result);
        } else {
            error = tr("Some files in this folder could not be checked, so nothing was restored.") + "\n\n"
                    + QString::fromUtf8(result.err).trimmed();
        }
        return false;
    }
    const QList<QByteArray> fields = result.out.split('\0');
    for (qsizetype f = 0; f + 1 < fields.size(); f += 2) {
        if (!fields.at(f).isEmpty() && fields.at(f) != "d") {
            entries->append(folder + '/' + fields.at(f + 1));
        }
    }
    return true;
}

// Saves everything a restore may change; if that fails the work tree is not changed. The index
// is never copied back from an old snapshot: when the strict "git add" fails it writes nothing,
// and the entries this function added itself (only in the app's own, locked stores) are taken
// out again. A failure after a successful "git add" (e.g. the commit itself) leaves that staging.
bool Git::saveBeforeRestore(const Checkpoint &target, const QStringList &files, const QString &label,
                            QStringList *affected, QString *safetyId)
{
    QByteArray staged;
    bool ok = stageRestoreCollisions(target, files, affected, &staged);
    if (ok && createCheckpoint(label, Checkpoint::Kind::Safety) == Result::Failed) {
        ok = false;
        if (!staged.isEmpty()) {
            const QString reason = error;
            const CmdResult removed = git({QStringLiteral("update-index"), QStringLiteral("--force-remove"),
                                           QStringLiteral("-z"), QStringLiteral("--stdin")},
                                          staged);
            error = reason;
            if (!removed.ok()) {
                error += QStringLiteral("\n\n") + tr("Also, some files could not be unstaged again:") + ' '
                         + removed.errText();
            }
        }
    }
    if (!ok) {
        const QString reason = error;
        error = tr("Some of your current files could not be saved first, so nothing was restored.");
        if (!reason.isEmpty() && !reason.startsWith(error)) {
            error += QStringLiteral("\n\n") + reason;
        }
        return false;
    }
    if (safetyId) {
        *safetyId = headId();
    }
    return true;
}

bool Git::restoreFiles(const Checkpoint &target, const QStringList &files, QString *safetyId, QStringList *affected)
{
    error.clear();
    if (files.isEmpty()) {
        return true;
    }
    const StoreLock lock(this);
    if (!lock.locked) {
        return false;
    }
    QStringList changed;
    if (!saveBeforeRestore(target, files, tr("Before restoring files from ‘%1’").arg(referenceName(target)), &changed,
                           safetyId)) {
        return false;
    }
    if (affected) {
        *affected = changed;
    }

    // Files that did not exist in the checkpoint are removed by git restore
    QStringList args {QStringLiteral("restore"), QStringLiteral("--source=") + target.id, QStringLiteral("--staged"),
                      QStringLiteral("--worktree"), QStringLiteral("--")};
    args += files; // only what was asked for; "changed" (with blocking entries) is for Undo
    const CmdResult restored = git(args);
    if (!restored.ok()) {
        setError(restored);
        return false;
    }
    const QString label = files.size() == 1
                              ? tr("Restored %1 from ‘%2’").arg(QFileInfo(files.first()).fileName(), referenceName(target))
                              : tr("Restored %n file(s) from ‘%1’", nullptr, int(files.size())).arg(referenceName(target));
    // The safety checkpoint left the index equal to it, and git restore --staged staged exactly
    // the restored paths (including removals and file/folder swaps), so commit the index as it is
    const QStringList commitArgs {QStringLiteral("commit"), QStringLiteral("-q"), QStringLiteral("--no-verify"),
                                  QStringLiteral("--cleanup=whitespace"), QStringLiteral("-F"), QStringLiteral("-")};
    const CmdResult committed = git(commitArgs, commitMessage(label, Checkpoint::Kind::Restore).toUtf8());
    if (!committed.ok() && !git({QStringLiteral("diff"), QStringLiteral("--cached"), QStringLiteral("--quiet")}).ok()) {
        setError(committed);
        return false;
    }
    return true;
}

bool Git::deleteAllCheckpoints()
{
    error.clear();
    const StoreLock lock(this); // held until the store is gone
    if (!lock.locked) {
        return false;
    }
    if (elevate) {
        const CmdResult result
            = Cmd::runHelper({QStringLiteral("delete"), repoDir, workTree});
        if (!result.ok()) {
            setError(result);
            return false;
        }
        return true;
    }
    if (rootMode) {
        checkRootTrust(); // never delete a store root no longer trusts or that belongs elsewhere now
        if (!untrusted.isEmpty()) {
            error = untrusted;
            return false;
        }
    }
    if (!QDir(repoDir).removeRecursively()) {
        error = tr("Could not remove %1").arg(repoDir);
        return false;
    }
    return true;
}

QStringList Git::protectedFolders()
{
    QStringList folders;
    const QString root = Cmd::isRoot() ? systemStoreRoot() : userStoreRoot();
    QDirIterator it(root, {QStringLiteral("*.git")}, QDir::Dirs | QDir::NoDotAndDotDot);
    while (it.hasNext()) {
        const QString repo = it.next();
        const CmdResult result = Cmd::run(gitProgram(), {QStringLiteral("config"), QStringLiteral("--file"),
                                                         repo + QStringLiteral("/config"), QStringLiteral("--get"),
                                                         configKey});
        if (result.ok() && !result.outText().isEmpty()) {
            folders << result.outText();
        }
    }
    folders.sort();
    return folders;
}

// How a checkpoint is named inside the label of a new one. Restores of restores
// would nest quotes ("Restored to ‘Restored to …’"), so those are named by time.
QString Git::referenceName(const Checkpoint &checkpoint)
{
    if (checkpoint.kind == Checkpoint::Kind::Restore || checkpoint.kind == Checkpoint::Kind::Safety) {
        return tr("checkpoint of %1").arg(QLocale().toString(checkpoint.when, QLocale::ShortFormat));
    }
    return displayLabel(checkpoint);
}

Git::Result Git::autoCheckpoint(const QString &folder, const QString &store, QString *message)
{
    Git git(folder);
    if (!store.isEmpty() && git.gitDir() != store) {
        *message = tr("The folder %1 no longer uses the checkpoints the job was made for.").arg(folder);
        return Result::Failed;
    }
    if (git.rootMode) {
        // Root only checkpoints an existing, trusted store it was set up for (checked under the lock)
        if (store.isEmpty()) {
            *message = tr("Scheduled checkpoints run by the administrator must name their store (--store).");
            return Result::Failed;
        }
        git.requireExistingStore = true;
    }
    if (!git.folderExists()) {
        *message = tr("The folder %1 does not exist.").arg(folder);
        return Result::Failed;
    }
    const Result result = git.createCheckpoint(tr("Automatic checkpoint"), Checkpoint::Kind::Scheduled);
    *message = git.lastError();
    return result;
}

QString Git::displayLabel(const Checkpoint &checkpoint)
{
    return checkpoint.label.isEmpty() ? tr("Checkpoint") : checkpoint.label;
}
