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
#include <QDataStream>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSaveFile>
#include <QScopeGuard>
#include <QScopedValueRollback>
#include <QSet>
#include <QStandardPaths>
#include <QSysInfo>
#include <QTemporaryDir>

#include <algorithm>
#include <pwd.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <dirent.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

namespace
{
const QString kindTrailer = QStringLiteral("File-Rewind-Kind");
const QString configKey = QStringLiteral("file-rewind.folder");
int openParent(const QByteArray &root, const QByteArray &rel, QByteArray *leaf, qsizetype *parentLength = nullptr);

// Git reports these skips on stderr even when the command succeeds. Keep the whole
// diagnostic for checkpoints and the directory name for the change list.
QRegularExpressionMatchIterator unreadableDirectoryWarnings(const QByteArray &diagnostics)
{
    static const QRegularExpression warning(
        QStringLiteral("^warning: could not open directory '(.*?/)': [^\n]+$"),
        QRegularExpression::MultilineOption | QRegularExpression::DotMatchesEverythingOption);
    return warning.globalMatch(QString::fromUtf8(diagnostics));
}

// Temporary and lock files that are not worth keeping in checkpoints
const QString defaultExcludes = QStringLiteral("# Added by File Rewind: temporary files that are not worth keeping\n"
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

// Keep a missing suffix (a protected folder may have been moved), resolving any
// symlinks in its existing parents before deciding which folder the name denotes.
QString resolvedFolder(const QString &path)
{
    const QString absolute = QDir::current().absoluteFilePath(path);
    const QString ancestor = existingAncestor(absolute);
    const QString real = QFileInfo(ancestor).canonicalFilePath();
    return QDir::cleanPath(real.isEmpty() ? absolute : real + '/' + absolute.mid(ancestor.size()));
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
bool testActAsRoot = false;
bool testFailMetadata = false;
bool testFailRecord = false;
bool testFailExclusion = false;
int testShortAppend = -1;
QString testLockHolder;
bool testFailGitlinkCheck = false;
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

// The user's own checkpoint folders (their store root and personal stores) hold copies of private
// files: created owner-only, and an existing one that is really the user's own folder is tightened
// (also from older versions, which left them readable by everyone)
// A descriptor of a real folder (a symlink is not opened) owned by this user, which needs no
// permission on the folder itself; -1 otherwise (errno ENOENT if there is nothing there)
int openOwnFolder(const QByteArray &path, int at = AT_FDCWD)
{
    const int fd = ::openat(at, path.constData(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    struct stat st {};
    if (fd >= 0 && (::fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::getuid())) {
        ::close(fd);
        errno = EPERM;
        return -1;
    }
    return fd;
}

// Owner-only, on exactly the folder that descriptor holds (through its /proc entry, which names
// that object, not a path that could be swapped)
bool makePrivate(int fd)
{
    struct stat st {};
    if (::fstat(fd, &st) != 0) {
        return false;
    }
    return (st.st_mode & 07777) == 0700
           || ::chmod(QByteArray("/proc/self/fd/" + QByteArray::number(fd)).constData(), 0700) == 0;
}

bool makeOwnFolderPrivate(const QString &path, bool create)
{
    const QByteArray name = QFile::encodeName(path);
    if (create && (!QDir().mkpath(QFileInfo(path).path()) || (::mkdir(name.constData(), 0700) != 0 && errno != EEXIST))) {
        return false;
    }
    const int fd = openOwnFolder(name);
    if (fd < 0) {
        return !create && errno == ENOENT; // nothing to tighten yet
    }
    const bool ok = makePrivate(fd);
    ::close(fd);
    return ok;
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
        if (::mkdir(QFile::encodeName(base).constData(), 0700) != 0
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

void Git::setActAsRootForTesting(int uid)
{
    testActAsRoot = uid >= 0;
    testRootTrustUid = uid;
}

void Git::setFailMetadataForTesting(bool on)
{
    testFailMetadata = on;
}

void Git::setShortAppendForTesting(int bytes)
{
    testShortAppend = bytes;
}

void Git::setFailExclusionForTesting(bool on)
{
    testFailExclusion = on;
}

void Git::setFailRecordForTesting(bool on)
{
    testFailRecord = on;
}

void Git::setFailGitlinkCheckOnceForTesting()
{
    testFailGitlinkCheck = true;
}

void Git::setLockHolderForTesting(const QString &token)
{
    testLockHolder = token;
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
    return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + QStringLiteral("/file-rewind");
}

QString Git::systemStoreRoot()
{
    return testSystemStoreRoot.isEmpty() ? QStringLiteral("/var/lib/file-rewind") : testSystemStoreRoot;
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

QString Git::folderEligibilityError(const QString &folder)
{
    if (folder.isEmpty()) {
        return tr("Choose a folder to protect.");
    }
    const QString path = resolvedFolder(folder);
    // udisks mounts removable drives under /run/media/<user>/<drive>.
    static const QRegularExpression removableDrive(QStringLiteral("^/run/media/[^/]+/[^/]+"));
    if (removableDrive.match(path).hasMatch()) {
        return {};
    }
    static const QStringList excluded {QStringLiteral("/proc"), QStringLiteral("/sys"), QStringLiteral("/dev"),
                                       QStringLiteral("/run"), QStringLiteral("/tmp")};
    if (path == QLatin1String("/") || std::any_of(excluded.cbegin(), excluded.cend(), [&](const QString &area) {
            return path == area || path.startsWith(area + '/');
        })) {
        return tr("Checkpoints can't be made of this folder.\n\nTo be able to go back to an earlier "
                  "state of the whole system, use a system snapshot tool such as Timeshift.");
    }
    return {};
}

void Git::setFolder(const QString &folder)
{
    error.clear();
    authCancelled = false;
    QFileInfo info(folder);
    workTree = folder.isEmpty() ? QString() : resolvedFolder(folder);
    // As root, the folder must be named by its real path: a symlink (for example a folder that was
    // replaced by one) could point anywhere
    suppliedPath = QDir::cleanPath(info.absoluteFilePath());

    // Folders with checkpoints from older versions keep them inside the folder
    struct stat legacy {};
    const int lookup = ::stat(QFile::encodeName(workTree + QStringLiteral("/.git")).constData(), &legacy);
    storeNeedsInspection = lookup < 0 && (errno == EACCES || errno == EPERM);
    if (lookup == 0 && S_ISDIR(legacy.st_mode)) {
        storageMode = Storage::InFolder;
        repoDir = workTree + QStringLiteral("/.git");
        elevate = !Cmd::isRoot() && !QFileInfo(workTree).isWritable();
        checkRootTrust();
        return;
    }

    storageMode = Storage::Central;
    const QString userRepo = userStoreRoot() + '/' + storeName(workTree);
    const bool writable = QFileInfo(existingAncestor(workTree)).isWritable();
    if (!testForceElevation && !testActAsRoot && !Cmd::isRoot() && (writable || QFileInfo(userRepo).isDir())) {
        repoDir = userRepo;
        elevate = false;
    } else {
        // System folders: kept by root in a private (0700) store
        repoDir = systemStoreRoot() + '/' + storeName(workTree);
        elevate = !testActAsRoot && (testForceElevation || !Cmd::isRoot());
    }
    checkRootTrust();
}

Git::Presence Git::folderState()
{
    if (elevate) {
        const CmdResult result = Cmd::runHelper({QStringLiteral("folder-state"), repoDir, workTree});
        if (result.ok() && result.out == "missing\n") {
            authCancelled = false;
            storeNeedsInspection = false;
            return Presence::Missing;
        }
        if (result.ok() && (result.out == "central\n" || result.out == "in-folder\n")) {
            if (storeNeedsInspection && result.out == "in-folder\n") {
                storageMode = Storage::InFolder;
                repoDir = workTree + QStringLiteral("/.git");
            }
            storeNeedsInspection = false;
            authCancelled = false;
            return Presence::Present;
        }
        setError(result);
        error = tr("The folder %1 could not be checked.").arg(workTree) + ' ' + error;
        return Presence::Unavailable;
    }
    return localFolderState(workTree, &error);
}

// Listing a menu or resolving a startup argument must not prompt for each candidate.
Git::Presence Git::localFolderState(const QString &path, QString *problem)
{
    struct stat st {};
    if (::stat(QFile::encodeName(path).constData(), &st) == 0) {
        if (S_ISDIR(st.st_mode)) {
            return Presence::Present;
        }
        if (problem) {
            *problem = tr("%1 is not a folder.").arg(path);
        }
    } else if (errno == ENOENT || errno == ENOTDIR) {
        return Presence::Missing;
    } else if (problem) {
        const QString reason = QString::fromLocal8Bit(std::strerror(errno));
        *problem = tr("The folder %1 could not be checked.").arg(path) + ' ' + reason;
    }
    return Presence::Unavailable;
}

QHash<QString, Git::Presence> Git::fileStates(const QStringList &paths)
{
    QHash<QString, Presence> states;
    QList<QByteArray> inaccessible;
    for (const QString &path : paths) {
        struct stat st {};
        if (::lstat(QFile::encodeName(workTree + '/' + path).constData(), &st) == 0) {
            states.insert(path, Presence::Present);
        } else if (errno == ENOENT || errno == ENOTDIR) {
            states.insert(path, Presence::Missing);
        } else {
            states.insert(path, Presence::Unavailable);
            if (elevate) {
                inaccessible << path.toUtf8();
            }
        }
    }
    QHash<QByteArray, char> types;
    const bool complete = probePaths(inaccessible, &types);
    for (const QByteArray &path : std::as_const(inaccessible)) {
        if (types.contains(path) || complete) {
            states.insert(QString::fromUtf8(path), types.contains(path) ? Presence::Present : Presence::Missing);
        }
    }
    return states;
}

CmdResult Git::git(const QStringList &args, const QByteArray &input, const QString &temporaryIndex, bool appendInputPaths)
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
        if (storeNeedsInspection && folderState() == Presence::Unavailable) {
            CmdResult refused;
            refused.exitCode = 1;
            refused.err = error.toUtf8();
            refused.authCancelled = authCancelled;
            return refused;
        }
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
                          QStringLiteral("-c"), QStringLiteral("advice.addEmbeddedRepo=false"),
                          // a separate project inside the folder is never checked out or changed
                          QStringLiteral("-c"), QStringLiteral("submodule.recurse=false"),
                          QStringLiteral("-c"), QStringLiteral("user.name=") + name,
                          QStringLiteral("-c"), QStringLiteral("user.email=") + email,
                          QStringLiteral("--no-optional-locks"),
                          QStringLiteral("--literal-pathspecs"),
                          QStringLiteral("--git-dir=") + repoDir};
    if (!temporaryIndex.isEmpty()) {
        fullArgs << QStringLiteral("-c") << QStringLiteral("core.splitIndex=false")
                 << QStringLiteral("-c") << QStringLiteral("core.sparseCheckout=false");
    }
    const Presence state = folderState();
    if (state == Presence::Unavailable) {
        CmdResult refused;
        refused.exitCode = 1;
        refused.err = error.toUtf8();
        return refused;
    }
    if (state == Presence::Present) {
        fullArgs << QStringLiteral("--work-tree=") + workTree;
    } else {
        // A deleted folder: only commands that don't touch a work tree. git rejects a missing work
        // tree (also the one recorded in the store's settings), so they get an empty, private folder
        // of the central store (never next to the store: an old store lives inside the folder, which
        // may be back by now). It is never removed.
        static const QStringList readOnly {QStringLiteral("rev-parse"), QStringLiteral("log"),
                                           QStringLiteral("ls-tree"), QStringLiteral("cat-file"),
                                           QStringLiteral("count-objects"), QStringLiteral("merge-base"),
                                           QStringLiteral("check-attr")};
        const bool allowed = !args.isEmpty() && storageMode == Storage::Central
                             && (readOnly.contains(args.first())
                                 || (args.first() == QLatin1String("notes") && args.contains(QStringLiteral("show")))
                                 || (args.first() == QLatin1String("diff") && args.contains(QStringLiteral("--cached")))
                                 || (args.first() == QLatin1String("config") && args.contains(QStringLiteral("--get"))));
        const QByteArray empty = QFile::encodeName(QFileInfo(repoDir).absolutePath() + QStringLiteral("/empty"));
        if (allowed) {
            ::mkdir(empty.constData(), 0700); // checked below, without following links
        }
        struct stat st {};
        if (!allowed || ::lstat(empty.constData(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::geteuid()
            || (st.st_mode & 077) != 0) {
            CmdResult refused;
            refused.exitCode = 1;
            refused.err = "the folder does not exist";
            return refused;
        }
        fullArgs << QStringLiteral("--work-tree=") + QFile::decodeName(empty);
    }
    if (storageMode == Storage::Central) {
        // A personal global ignore list must not silently leave files out of checkpoints
        fullArgs << QStringLiteral("-c") << QStringLiteral("core.excludesFile=/dev/null");
    }
    if (state == Presence::Present) {
        fullArgs << QStringLiteral("-C") << workTree;
    }
    fullArgs += args;
    // A fixed locale: some of git's messages are recognised ("no note found")
    // Never an alternate index inherited from the environment: every command uses the same one
    QStringList env {QStringLiteral("-u"), QStringLiteral("GIT_INDEX_FILE"), QStringLiteral("LC_ALL=C"),
                     QStringLiteral("LANGUAGE=")};
    if (!temporaryIndex.isEmpty()) {
        env << QStringLiteral("GIT_INDEX_FILE=") + temporaryIndex;
    }
    if (appendInputPaths) {
        // Append NUL-delimited paths after "--" in batches that fit the system argument limit.
        env << QStringLiteral("/usr/bin/xargs") << QStringLiteral("-0") << QStringLiteral("-r");
    }
    env << gitProgram();
    const CmdResult result = Cmd::run(QStringLiteral("/usr/bin/env"), env + fullArgs, input);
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

// Names one holding of the lock (from taking it to giving it up), for the steps of a restore
static QString newAcquisition()
{
    QByteArray random(16, Qt::Uninitialized);
    QRandomGenerator::system()->fillRange(reinterpret_cast<quint32 *>(random.data()), 4);
    return QStringLiteral("self:") + QString::fromLatin1(random.toHex());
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
                error = tr("Another File Rewind window or an automatic checkpoint is busy with this folder. "
                           "Please try again in a moment.");
            }
            return false;
        }
        lockDepth = 1;
        acquisition = newAcquisition();
        return true;
    }
    // One persistent lock file per folder, never removed, flock()ed while writing: the kernel drops
    // the lock if the program ends, so there is no stale-lock clean-up. Kept outside the store so
    // it also covers deleting the store. The helper uses the same file for system folders.
    const QString root = Cmd::isRoot() ? systemStoreRoot() : userStoreRoot();
    const QString lockDir = root + QStringLiteral("/locks");
    // Both store roots hold copies of private files: owner-only, as is this folder's personal store
    if (Cmd::isRoot() ? !makePrivateDir(root) : !makeOwnFolderPrivate(root, true)) {
        error = tr("Could not create the folder %1").arg(root);
        return false;
    }
    if (!Cmd::isRoot() && storageMode == Storage::Central && repoDir.startsWith(root + '/')
        && !makeOwnFolderPrivate(repoDir, false)) {
        error = tr("Could not make the folder %1 private").arg(repoDir);
        return false;
    }
    if (!makePrivateDir(lockDir)) {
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
            error = tr("Another File Rewind window or an automatic checkpoint is busy with this folder. "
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
    acquisition = newAcquisition();
    return true;
}

void Git::unlockStore()
{
    if (lockDepth == 0 || --lockDepth > 0) {
        return;
    }
    acquisition.clear();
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
    const bool exists = repoExists();
    const QString pending = repoDir + QStringLiteral("/file-rewind-initializing");
    if (exists && (elevate || rootMode || !QFileInfo::exists(pending))) {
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
    } else if (storeRoot == systemStoreRoot() ? !makePrivateDir(storeRoot)
                                              : (!makeOwnFolderPrivate(storeRoot, true)
                                                 || (!rootMode && !makeOwnFolderPrivate(repoDir, true)))) {
        error = tr("Could not create the folder %1").arg(storeRoot);
        return false;
    }

    if (rootMode) {
        // Root must never adopt an unbound store. Publish only a fully initialized one.
        if (storageMode != Storage::Central || QFileInfo::exists(repoDir) || !untrusted.isEmpty()) {
            error = untrusted.isEmpty() ? tr("Could not create the folder %1").arg(repoDir) : untrusted;
            return false;
        }
        QTemporaryDir staging(storeRoot + QStringLiteral("/init-XXXXXX"));
        if (!staging.isValid()) {
            error = staging.errorString();
            return false;
        }
        const QString destination = repoDir;
        QScopedValueRollback<QString> restore(repoDir, staging.filePath(QStringLiteral("store")));
        if (!initializeStore(excludes.toUtf8(), false)) {
            return false;
        }
        if (!QDir().rename(repoDir, destination)) {
            error = tr("Could not create the folder %1").arg(destination);
            return false;
        }
        return true;
    }

    // Only retry repositories whose initialization we started, never an existing Git project.
    QFile marker(pending);
    if (!marker.open(QIODevice::WriteOnly | QIODevice::Append)) {
        error = pending + QStringLiteral(": ") + marker.errorString();
        return false;
    }
    marker.close();
    if (!initializeStore(excludes.toUtf8(), exists)) {
        if (!repoExists()) {
            marker.remove(); // leave an empty directory retryable from the first-checkpoint UI
        }
        return false;
    }
    if (!marker.remove()) {
        error = pending + QStringLiteral(": ") + marker.errorString();
        return false;
    }
    return true;
}

bool Git::initializeStore(const QByteArray &excludes, bool initialized)
{
    if (!initialized) {
        const CmdResult result
            = git({QStringLiteral("init"), QStringLiteral("-q"), QStringLiteral("--object-format=sha1")});
        if (!result.ok()) {
            setError(result);
            return false;
        }
    }
    const CmdResult bound = Cmd::run(gitProgram(), {QStringLiteral("config"), QStringLiteral("--file"),
                                                    repoDir + QStringLiteral("/config"), configKey, workTree});
    if (!bound.ok()) {
        setError(bound);
        return false;
    }

    const QString info = repoDir + QStringLiteral("/info");
    if (!QDir().mkpath(info)) {
        error = tr("Could not create the folder %1").arg(info);
        return false;
    }
    const QString path = info + QStringLiteral("/exclude");
    QFile previous(path);
    QByteArray rules;
    if (previous.exists()) {
        if (!previous.open(QIODevice::ReadOnly)) {
            error = path + QStringLiteral(": ") + previous.errorString();
            return false;
        }
        rules = previous.readAll();
        if (previous.error() != QFile::NoError) {
            error = path + QStringLiteral(": ") + previous.errorString();
            return false;
        }
        if (rules.contains(excludes)) {
            return true;
        }
        if (!rules.endsWith('\n') && !rules.isEmpty()) {
            rules += '\n';
        }
    }
    rules += excludes;
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(rules) != rules.size() || !file.flush() || !file.commit()) {
        error = path + QStringLiteral(": ") + file.errorString();
        return false;
    }
    return true;
}

QList<Checkpoint> Git::checkpoints()
{
    QList<Checkpoint> list;
    readCheckpoints(list);
    return list;
}

// A failed first git init can leave an empty personal store that ensureRepo can retry.
static bool isEmptyStoreDirectory(const QString &path)
{
    const int fd = ::open(QFile::encodeName(path).constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    DIR *dir = ::fdopendir(fd);
    if (!dir) {
        ::close(fd);
        return false;
    }
    errno = 0;
    while (const dirent *entry = ::readdir(dir)) {
        if (std::strcmp(entry->d_name, ".") != 0 && std::strcmp(entry->d_name, "..") != 0) {
            ::closedir(dir);
            return false;
        }
    }
    const bool empty = errno == 0;
    ::closedir(dir);
    return empty;
}

bool Git::readCheckpoints(QList<Checkpoint> &list)
{
    list.clear();
    if (elevate) {
        const CmdResult probe = git({QStringLiteral("rev-parse"), QStringLiteral("--git-dir")});
        if (!probe.ok()) {
            if (probe.exitCode == 1 && probe.err.isEmpty() && probe.out.isEmpty() && !probe.authCancelled) {
                return true; // helper found no store
            }
            setError(probe);
            return false;
        }
    } else {
        struct stat st {};
        if (::lstat(QFile::encodeName(repoDir).constData(), &st) != 0) {
            if (errno == ENOENT) {
                return true;
            }
            error = repoDir + QStringLiteral(": ") + QString::fromLocal8Bit(std::strerror(errno));
            return false;
        }
    }
    const CmdResult result = git({QStringLiteral("log"), QStringLiteral("-z"), QStringLiteral("--no-show-signature"),
                                  QStringLiteral("--format=") + logFormat()});
    if (!result.ok()) {
        // Git distinguishes an unborn branch from a broken HEAD here. The runner fixes LC_ALL=C.
        static const QRegularExpression unborn(
            QStringLiteral("\\Afatal: your current branch '[^\\n]+' does not have any commits yet\\n\\z"));
        if (result.exitCode == 128 && (unborn.match(QString::fromUtf8(result.err)).hasMatch()
                                       || (!rootMode && !elevate && isEmptyStoreDirectory(repoDir)))) {
            return true;
        }
        setError(result);
        return false;
    }
    const auto records = result.out.split('\0');
    for (const QByteArray &record : records) {
        const QList<QByteArray> fields = record.split('\x1f');
        if (fields.size() >= 4) {
            list.append(parseCheckpoint(fields));
        }
    }
    return true;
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
    // Raw records include both modes, so a gitlink cannot masquerade as a file version.
    const CmdResult result
        = git({QStringLiteral("log"), QStringLiteral("--no-show-signature"), QStringLiteral("--no-renames"),
               QStringLiteral("--raw"), QStringLiteral("-z"), QStringLiteral("--format=%x1e") + logFormat() + QStringLiteral("%x1f"),
               QStringLiteral("--"), path});
    if (!result.ok()) {
        setError(result);
        return versions;
    }
    const QByteArray wanted = path.toUtf8();
    const auto records = result.out.split('\0');
    Checkpoint checkpoint;
    for (qsizetype i = 0; i < records.size(); ++i) {
        const QByteArray &record = records.at(i);
        if (record.startsWith('\x1e')) {
            const auto fields = record.mid(1).split('\x1f');
            checkpoint = fields.size() >= 5 ? parseCheckpoint(fields) : Checkpoint {};
            continue;
        }
        // With renames disabled each raw status has exactly one NUL-terminated path.
        const QByteArray status = record.trimmed();
        if (!status.startsWith(':') || i + 1 >= records.size()) {
            continue;
        }
        if (records.at(++i) != wanted || checkpoint.id.isEmpty()) {
            continue;
        }
        const auto fields = status.mid(1).split(' ');
        const auto blob = [](const QByteArray &mode) { return mode.startsWith("100") || mode == "120000"; };
        if (fields.size() != 5 || (!blob(fields.at(0)) && !blob(fields.at(1)))) {
            continue;
        }
        FileVersion version;
        version.checkpoint = checkpoint;
        version.change = !blob(fields.at(1)) ? FileChange::Kind::Deleted
                         : !blob(fields.at(0)) ? FileChange::Kind::Added
                                               : FileChange::Kind::Modified;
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
        if (!path.isEmpty()) {
            unique.insert(QString::fromUtf8(path));
        }
    }
    QStringList files(unique.cbegin(), unique.cend());
    std::sort(files.begin(), files.end(), [](const QString &a, const QString &b) { return a.localeAwareCompare(b) < 0; });
    return files;
}

QString Git::protectingFolder(const QString &path)
{
    // The nearest folder (the path itself or one above it) that has checkpoints
    QString candidate = resolvedFolder(path);
    while (folderEligibilityError(candidate).isEmpty()) {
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

// A tracked diff may call an inaccessible file deleted. Verify the name and remember
// the directory where traversal stopped if its presence cannot be determined.
Git::DeletionCheck Git::checkDeletion(const QByteArray &path, QSet<QString> *skipped)
{
    qsizetype parentLength = 0;
    QByteArray leaf;
    const int dir = openParent(QFile::encodeName(workTree), path, &leaf, &parentLength);
    struct stat st {};
    int lookupError = errno;
    if (dir >= 0) {
        lookupError = ::fstatat(dir, leaf.constData(), &st, AT_SYMLINK_NOFOLLOW) == 0 ? 0 : errno;
        ::close(dir);
    }
    // A directory replacing the saved file also means the file itself is gone.
    if (lookupError == ENOENT || lookupError == ENOTDIR || (lookupError == 0 && S_ISDIR(st.st_mode))) {
        return DeletionCheck::Deleted;
    }
    if (lookupError == 0) {
        return DeletionCheck::Present;
    }

    // The helper that ran the diff may be able to check a name the GUI cannot reach.
    if (elevate && QString::fromUtf8(path).toUtf8() == path) {
        const CmdResult result = findProbe({QString::fromUtf8(path)});
        if (result.ok()) {
            return result.out.startsWith(QByteArray("d\0", 2)) ? DeletionCheck::Deleted : DeletionCheck::Present;
        }
        if (result.exitCode == 1 && (result.err.endsWith(": No such file or directory\n")
                                     || result.err.endsWith(": Not a directory\n"))) {
            return DeletionCheck::Deleted;
        }
        if (result.authCancelled || (result.exitCode != 1 && !result.err.contains("cannot safely check a path"))) {
            setError(result);
            return DeletionCheck::Failed;
        }
    }
    skipped->insert(parentLength ? QString::fromUtf8(path.left(parentLength)) : QStringLiteral("./"));
    return DeletionCheck::Unknown;
}

namespace
{
// What the latest exclusion changed, kept in the store: an undo takes nothing but the path from
// its caller (the helper's caller included)
struct ExclusionRecord {
    QString path;
    QByteArray entry;     // the index entry as "mode object stage" (ls-files -s); empty: not tracked
    qint64 offset {0};    // the size of .gitignore before the rule was appended
    QByteArray appended;  // exactly what was appended; empty: the rule was already there
    bool created {false}; // .gitignore did not exist before
};
const QString exclusionMagic = QStringLiteral("file-rewind-exclusion-1");

bool writeFully(int fd, const QByteArray &data)
{
    for (qsizetype done = 0; done < data.size();) {
        const ssize_t written = ::write(fd, data.constData() + done, size_t(data.size() - done));
        if (written < 0 && errno != EINTR) {
            return false;
        }
        done += std::max<ssize_t>(written, 0);
    }
    return true;
}

// A new private file renamed over name: never written through whatever is at name now
bool replacePrivately(const QByteArray &name, const QByteArray &data)
{
    const QByteArray temporary = name + ".new-" + QByteArray::number(QRandomGenerator::global()->generate64(), 16);
    const int fd = ::open(temporary.constData(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        return false;
    }
    bool ok = writeFully(fd, data) && ::fsync(fd) == 0;
    ok = ::close(fd) == 0 && ok;
    if (ok && ::rename(temporary.constData(), name.constData()) == 0) {
        return true;
    }
    ::unlink(temporary.constData());
    return false;
}

// A file or symlink entry (the only kinds that are excluded and given back)
bool validIndexEntry(const QByteArray &entry)
{
    static const QRegularExpression valid(QStringLiteral("^(100644|100755|120000) [0-9a-f]{40}([0-9a-f]{24})? 0$"));
    return valid.match(QString::fromLatin1(entry)).hasMatch();
}

// The appended bytes still end the same, singly linked .gitignore that rules has open
bool rulesEndWith(QFile &rules, const QString &rulesPath, qint64 offset, const QByteArray &appended)
{
    struct stat named {};
    struct stat opened {};
    if (!rules.isOpen() || ::lstat(QFile::encodeName(rulesPath).constData(), &named) != 0
        || ::fstat(rules.handle(), &opened) != 0 || named.st_dev != opened.st_dev || named.st_ino != opened.st_ino
        || opened.st_nlink != 1 || !rules.seek(0)) {
        return false;
    }
    const QByteArray content = rules.readAll();
    return rules.error() == QFileDevice::NoError && content.size() == offset + appended.size()
           && content.endsWith(appended);
}

// Takes back the appended bytes (checked with rulesEndWith right before): truncating cannot touch
// the rules that were there before
bool dropAppended(QFile &rules, const QString &rulesPath, qint64 offset, bool created)
{
    if (created) {
        rules.close();
        return QFile::remove(rulesPath);
    }
    return rules.resize(offset);
}
} // namespace

QString Git::exclusionRecordPath() const
{
    return repoDir + QStringLiteral("/file-rewind-exclusion");
}

bool Git::excludeFile(const QString &path)
{
    authCancelled = false;
    error = folderEligibilityError(workTree);
    if (!error.isEmpty()) {
        return false;
    }
    const StoreLock lock(this);
    if (!lock.locked) {
        return false;
    }
    if (elevate) {
        const CmdResult result = Cmd::runHelper({QStringLiteral("exclude-file"), repoDir, workTree, path});
        if (!result.ok()) {
            setError(result);
        }
        return result.ok();
    }
    return excludeFileHere(path);
}

bool Git::undoExclusion(const QString &path)
{
    authCancelled = false;
    error = folderEligibilityError(workTree);
    if (!error.isEmpty()) {
        return false;
    }
    const StoreLock lock(this);
    if (!lock.locked) {
        return false;
    }
    if (elevate) {
        const CmdResult result = Cmd::runHelper({QStringLiteral("unexclude-file"), repoDir, workTree, path});
        if (!result.ok()) {
            setError(result);
        }
        return result.ok();
    }
    return undoExclusionHere(path);
}

// The .gitignore next to path and the anchored literal rule for its name
bool Git::exclusionRule(const QString &path, QString *rulesPath, QByteArray *rule)
{
    const QStringList parts = path.split('/');
    const QString name = parts.last();
    if (parts.contains(QString()) || parts.contains(QStringLiteral(".")) || parts.contains(QStringLiteral(".."))
        || parts.contains(QStringLiteral(".git"), Qt::CaseInsensitive) || name == QLatin1String(".gitignore")
        || path.contains(QChar::Null) || path.contains(QChar::ReplacementCharacter)
        || name.contains('\n') || name.contains('\r')) {
        error = tr("This file name cannot be added to .gitignore.");
        return false;
    }
    const QString parent = QFileInfo(workTree + '/' + path).absolutePath();
    if (QFileInfo(parent).canonicalFilePath() != parent || (rootMode && !isTrustedPath(parent, trustUid))) {
        error = tr("Choose a file inside the protected folder.");
        return false;
    }
    // An anchored literal rule in the file's own directory takes precedence over parent rules.
    rule->clear();
    *rule += '/';
    for (const char c : name.toUtf8()) {
        if (QByteArrayView("\\*?[] ").contains(c)) {
            *rule += '\\';
        }
        *rule += c;
    }
    *rulesPath = parent + QStringLiteral("/.gitignore");
    return true;
}

// Opens .gitignore in place (appending creates it), preserving its permissions
bool Git::openRules(const QString &rulesPath, bool append, QFile *rules, bool *created)
{
    const QFileInfo rulesInfo(rulesPath);
    if (rulesInfo.isSymLink() || (rulesInfo.exists() && (!rulesInfo.isFile()
        || (rootMode && !isTrustedPath(rulesPath, trustUid))))) {
        error = tr("%1 must be a regular, writable file.").arg(rulesPath);
        return false;
    }
    // Created only if this very open makes it, so nobody else's new file is ever taken for ours
    const QByteArray name = QFile::encodeName(rulesPath);
    const int flags = O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC | (append ? O_APPEND : 0);
    int fd = append ? ::open(name.constData(), flags | O_CREAT | O_EXCL, 0666) : -1;
    if (created) {
        *created = fd >= 0;
    }
    if (fd < 0 && (!append || errno == EEXIST)) {
        fd = ::open(name.constData(), flags);
    }
    if (fd < 0) {
        error = tr("Could not open %1: %2").arg(rulesPath, QString::fromLocal8Bit(std::strerror(errno)));
        return false;
    }
    const QIODevice::OpenMode mode = append ? QIODevice::ReadWrite | QIODevice::Append : QIODevice::ReadWrite;
    if (!rules->open(fd, mode, QFileDevice::AutoCloseHandle)) {
        ::close(fd);
        error = rules->errorString();
        return false;
    }
    struct stat st {};
    if (::fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_nlink != 1) {
        error = tr("%1 must be a regular file with no other links.").arg(rulesPath);
        return false;
    }
    return true;
}

// Runs change on a private copy of the index while holding Git's own index lock, then makes the
// copy the index the way Git does (when change sets *write), so no other Git process can change
// the index in between.
bool Git::withIndexLocked(const std::function<bool(const QString &index, bool *write)> &change)
{
    const QString indexPath = repoDir + QStringLiteral("/index");
    const QByteArray indexName = QFile::encodeName(indexPath);
    const QByteArray lockName = indexName + ".lock";
    const int lockFd = ::open(lockName.constData(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (lockFd < 0) {
        error = errno == EEXIST
                    ? tr("Git is busy with this folder (%1). Try again in a moment.").arg(QFile::decodeName(lockName))
                    : tr("Could not open %1: %2").arg(QFile::decodeName(lockName),
                                                      QString::fromLocal8Bit(std::strerror(errno)));
        return false;
    }
    bool published = false;
    const auto unlock = qScopeGuard([&] {
        ::close(lockFd);
        if (!published) {
            ::unlink(lockName.constData());
        }
    });
    // Inspected only now that no Git process can replace it
    struct stat indexStat {};
    mode_t mode = 0;
    const bool hasIndex = ::lstat(indexName.constData(), &indexStat) == 0;
    if (hasIndex) {
        if (!S_ISREG(indexStat.st_mode)) {
            error = tr("%1 must be a regular file.").arg(indexPath);
            return false;
        }
        mode = indexStat.st_mode & 0666;
    } else if (errno == ENOENT) {
        mode = ::umask(0);
        ::umask(mode);
        mode = 0666 & ~mode;
    } else {
        error = tr("Could not open %1: %2").arg(indexPath, QString::fromLocal8Bit(std::strerror(errno)));
        return false;
    }
    QTemporaryDir scratch(repoDir + QStringLiteral("/file-rewind-XXXXXX")); // private, removed afterwards
    if (!scratch.isValid()) {
        error = tr("Could not create a temporary folder in %1.").arg(repoDir);
        return false;
    }
    const QString copy = scratch.filePath(QStringLiteral("index"));
    // With the index's own timestamp: Git compares files' times with it to tell which ones it must
    // read again to see a change
    const struct timespec indexTimes[2] = {indexStat.st_atim, indexStat.st_mtim};
    if (hasIndex && (!QFile::copy(indexPath, copy)
                     || ::utimensat(AT_FDCWD, QFile::encodeName(copy).constData(), indexTimes, AT_SYMLINK_NOFOLLOW) != 0)) {
        error = tr("Could not copy %1.").arg(indexPath);
        return false;
    }
    bool write = false;
    if (!change(copy, &write)) {
        return false;
    }
    if (!write) {
        return true;
    }
    const int copyFd = ::open(QFile::encodeName(copy).constData(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    struct stat copyStat {};
    QFile updated;
    const bool opened = copyFd >= 0 && ::fstat(copyFd, &copyStat) == 0 && S_ISREG(copyStat.st_mode)
                        && updated.open(copyFd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle);
    if (copyFd >= 0 && !opened) {
        ::close(copyFd);
    }
    const QByteArray content = opened ? updated.readAll() : QByteArray();
    // Published with the time Git wrote it, as Git itself would have
    const struct timespec copyTimes[2] = {copyStat.st_atim, copyStat.st_mtim};
    if (!opened || updated.error() != QFileDevice::NoError || content.isEmpty() || content.size() != copyStat.st_size
        || ::fchmod(lockFd, mode) != 0 || !writeFully(lockFd, content) || ::futimens(lockFd, copyTimes) != 0
        || ::fsync(lockFd) != 0 || ::rename(lockName.constData(), indexName.constData()) != 0) {
        error = tr("Could not update %1.").arg(indexPath);
        return false;
    }
    published = true;
    return true;
}

bool Git::excludeFileHere(const QString &path)
{
    if (rootMode) {
        checkRootTrust(); // again: the folder or store may have changed since it was opened
    }
    if (!untrusted.isEmpty()) {
        error = untrusted;
        return false;
    }
    QString rulesPath;
    QByteArray rule;
    if (!exclusionRule(path, &rulesPath, &rule)) {
        return false;
    }
    const QFileInfo target(workTree + '/' + path);
    if (!target.isSymLink() && !target.isFile()) {
        error = tr("Choose a file inside the protected folder.");
        return false;
    }
    QStringList projects, uncertain;
    bool complete = false;
    if (!projectRoots({path}, &projects, &uncertain, &complete, false)) {
        return false;
    }
    if (!projects.isEmpty() || !uncertain.isEmpty() || !complete) {
        error = tr("The file may belong to a separate Git project.");
        return false;
    }
    // Everything that reads or changes the index happens under Git's own index lock, so the
    // record describes exactly the entry that is removed
    QFile rules;
    ExclusionRecord record;
    qint64 written = 0; // of record.appended, as far as it got
    bool recordReplaced = false;
    bool hadPrevious = false; // the previous record, kept aside until this one is done
    const QByteArray recordName = QFile::encodeName(exclusionRecordPath());
    const QByteArray previousName = recordName + ".previous-" + newAcquisition().mid(5).toLatin1(); // fresh
    const bool excluded = withIndexLocked([&](const QString &index, bool *write) {
        const QStringList remove {QStringLiteral("rm"), QStringLiteral("--cached"), QStringLiteral("--ignore-unmatch")};
        const QStringList fileArg {QStringLiteral("--"), path};
        // Refuse to discard a separately staged version or an unresolved merge.
        const CmdResult conflicts = git({QStringLiteral("ls-files"), QStringLiteral("-u"), QStringLiteral("-z"),
                                         QStringLiteral("--"), path},
                                        {}, index);
        if (!conflicts.ok()) {
            setError(conflicts);
            return false;
        }
        if (!conflicts.out.isEmpty()) {
            error = tr("Resolve the Git merge conflict for this file before excluding it.");
            return false;
        }
        const CmdResult ready = git(remove + QStringList {QStringLiteral("--dry-run")} + fileArg, {}, index);
        if (!ready.ok()) {
            setError(ready);
            return false;
        }
        record.path = path;
        const CmdResult staged = git({QStringLiteral("ls-files"), QStringLiteral("-s"), QStringLiteral("-z"),
                                      QStringLiteral("--"), path},
                                     {}, index);
        if (!staged.ok()) {
            setError(staged);
            return false;
        }
        if (!staged.out.isEmpty()) {
            const qsizetype tab = staged.out.indexOf('\t');
            record.entry = staged.out.left(tab);
            if (record.entry.startsWith("160000 ")) {
                error = tr("Git tracks %1 as a separate project, so File Rewind leaves it as it is.").arg(path);
                return false;
            }
            if (tab < 0 || staged.out.mid(tab + 1) != path.toUtf8() + '\0' || !validIndexEntry(record.entry)) {
                error = tr("Git listed %1 in an unexpected way.").arg(path);
                return false;
            }
            // Flags an index entry can't be given back with (intent to add, assume unchanged, skip
            // worktree): such a file is left as it is
            const CmdResult tags = git({QStringLiteral("ls-files"), QStringLiteral("-v"), QStringLiteral("-z"),
                                        QStringLiteral("--"), path},
                                       {}, index);
            const QStringList changedArgs {QStringLiteral("diff"), QStringLiteral("--cached"), QStringLiteral("--raw"),
                                           QStringLiteral("-z")};
            const CmdResult visible = git(changedArgs + QStringList {QStringLiteral("--ita-visible-in-index"),
                                                                     QStringLiteral("--"), path},
                                          {}, index);
            const CmdResult invisible = git(changedArgs + QStringList {QStringLiteral("--ita-invisible-in-index"),
                                                                       QStringLiteral("--"), path},
                                            {}, index);
            for (const CmdResult &result : {tags, visible, invisible}) {
                if (!result.ok()) {
                    setError(result);
                    return false;
                }
            }
            if (!tags.out.startsWith("H ") || visible.out != invisible.out) {
                error = tr("Git keeps special settings for this file in your project, so File Rewind leaves it as it is.");
                return false;
            }
        }

        if (!openRules(rulesPath, true, &rules, &record.created)) {
            return false;
        }
        record.offset = rules.size();
        if (record.offset > 0) {
            record.created = false; // written to by someone else since it was created: theirs to keep
        }
        // Read enough of the tail to recognize our last rule on a retry, with either line ending.
        if (!rules.seek(std::max<qint64>(0, record.offset - rule.size() - 4))) {
            error = rules.errorString();
            return false;
        }
        const QByteArray tail = rules.readAll();
        if (rules.error() != QFileDevice::NoError) {
            error = rules.errorString();
            return false;
        }
        const QByteArray newline = tail.endsWith("\r\n") ? QByteArray("\r\n") : QByteArray("\n");
        QByteArray last = tail;
        if (last.endsWith(newline)) {
            last.chop(newline.size());
        }
        if (last != rule && !last.endsWith('\n' + rule)) {
            record.appended = (!tail.isEmpty() && !tail.endsWith('\n') ? newline : QByteArray()) + rule + newline;
        }

        // Recorded before anything changes, so even a partial exclusion can be undone. It replaces the
        // record of the previous exclusion only now, once this one is sure to go ahead.
        QByteArray data;
        QDataStream out(&data, QIODevice::WriteOnly);
        out << exclusionMagic << record.path << record.entry << record.offset << record.appended << record.created;
        // The previous record keeps its own file (and owner and mode) until this exclusion is done
        struct stat existing {};
        if (::lstat(recordName.constData(), &existing) == 0) {
            // A file or a link (the entry itself is moved, never what it points to), never a folder
            if (!(S_ISREG(existing.st_mode) || S_ISLNK(existing.st_mode))
                || ::rename(recordName.constData(), previousName.constData()) != 0) {
                error = tr("Could not write %1.").arg(QFile::decodeName(recordName));
                return false;
            }
            hadPrevious = true;
        } else if (errno != ENOENT) {
            error = tr("Could not write %1.").arg(QFile::decodeName(recordName));
            return false;
        }
        if (!replacePrivately(recordName, data)) {
            error = tr("Could not write %1.").arg(QFile::decodeName(recordName));
            return false;
        }
        recordReplaced = true;

        // Written directly, counting what got there, so a failure takes back exactly that
        const qint64 limit = testShortAppend >= 0 ? std::min<qint64>(testShortAppend, record.appended.size())
                                                  : record.appended.size();
        while (written < limit) {
            const ssize_t count = ::write(rules.handle(), record.appended.constData() + written, size_t(limit - written));
            if (count < 0 && errno == EINTR) {
                continue;
            }
            if (count <= 0) {
                error = tr("Could not write %1: %2").arg(rulesPath, QString::fromLocal8Bit(std::strerror(errno)));
                return false;
            }
            written += count;
        }
        if (written < record.appended.size()) {
            error = tr("Could not write %1.").arg(rulesPath);
            return false;
        }
        const CmdResult ignored = git({QStringLiteral("--no-literal-pathspecs"), QStringLiteral("check-ignore"),
                                       QStringLiteral("--no-index"), QStringLiteral("--"), QStringLiteral("./") + path});
        if (!ignored.ok()) {
            setError(ignored);
            error = tr("Git could not apply the rule in %1.").arg(rulesPath) + '\n' + error;
            return false;
        }
        const CmdResult removed = testFailExclusion ? CmdResult {} : git(remove + fileArg, {}, index);
        if (!removed.ok()) {
            setError(removed);
            return false;
        }
        *write = !record.entry.isEmpty(); // an untracked file leaves the index as it is
        return true;
    });
    if (excluded) {
        if (hadPrevious) {
            ::unlink(previousName.constData());
        }
        return true;
    }
    // A failed exclusion takes back what it changed (also when the index could not be replaced),
    // so a retry starts where this one did and the previous undo stays available
    bool rulesBack = true;
    if (written > 0 || record.created) {
        rulesBack = rulesEndWith(rules, rulesPath, record.offset, record.appended.left(written))
                    && dropAppended(rules, rulesPath, record.offset, record.created);
        if (!rulesBack) {
            error += '\n' + tr("The rule “%1” may still be in %2.").arg(QString::fromUtf8(rule), rulesPath);
        }
    }
    if (!rulesBack) { // the record of this exclusion is what can still undo it
        if (hadPrevious) {
            ::unlink(previousName.constData());
        }
    } else if (hadPrevious) {
        if (::rename(previousName.constData(), recordName.constData()) != 0) {
            error += '\n' + tr("The previous exclusion can no longer be undone.");
        }
    } else if (recordReplaced) {
        ::unlink(recordName.constData());
    }
    return false;
}

bool Git::undoExclusionHere(const QString &path)
{
    if (rootMode) {
        checkRootTrust(); // again: the folder or store may have changed since it was opened
    }
    if (!untrusted.isEmpty()) {
        error = untrusted;
        return false;
    }
    QString rulesPath;
    QByteArray rule;
    if (!exclusionRule(path, &rulesPath, &rule)) {
        return false;
    }
    // Claimed first, so a finished undo has always used it up; any failure puts it back for a retry
    const QByteArray recordName = QFile::encodeName(exclusionRecordPath());
    const QByteArray claimed = recordName + ".claimed-" + newAcquisition().mid(5).toLatin1(); // fresh
    const QString gone = tr("This exclusion can no longer be undone.");
    if (::rename(recordName.constData(), claimed.constData()) != 0) {
        error = gone;
        return false;
    }
    auto unclaim = qScopeGuard([&recordName, &claimed] { ::rename(claimed.constData(), recordName.constData()); });
    ExclusionRecord record;
    {
        const int fd = ::open(claimed.constData(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        struct stat st {};
        const bool own = fd >= 0 && ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == ::geteuid()
                         && (st.st_mode & 077) == 0;
        QFile file;
        const bool read = own && file.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle);
        if (fd >= 0 && !read) {
            ::close(fd);
        }
        QDataStream in(read ? file.readAll() : QByteArray());
        QString magic;
        in >> magic >> record.path >> record.entry >> record.offset >> record.appended >> record.created;
        if (!read || in.status() != QDataStream::Ok || !in.atEnd() || magic != exclusionMagic || record.path != path
            || (!record.entry.isEmpty() && !validIndexEntry(record.entry)) || record.offset < 0
            || (record.created && record.offset != 0)) {
            error = gone;
            return false;
        }
    }

    // The appended bytes must still end the same .gitignore: checked before anything changes, and
    // again right before it is changed
    const QFileInfo rulesInfo(rulesPath);
    QFile rules;
    const bool takeBack = !record.appended.isEmpty() && (rulesInfo.exists() || rulesInfo.isSymLink());
    const QString changed = tr("%1 has changed since the file was excluded. To include the file again, remove the "
                               "line “%2” from it and create a checkpoint of the whole folder.")
                                .arg(rulesPath, QString::fromUtf8(rule));
    if (takeBack && (!openRules(rulesPath, false, &rules) || !rulesEndWith(rules, rulesPath, record.offset, record.appended))) {
        error = changed;
        return false;
    }

    // The same index entry as before (not the file as it is now), unless it is staged again: under
    // Git's own index lock, so no other Git process can stage anything in between, and --cacheinfo
    // without --replace refuses to displace a file or folder staged since.
    if (!record.entry.isEmpty()) {
        const QList<QByteArray> fields = record.entry.split(' '); // mode, object, stage 0
        const bool restored = withIndexLocked([&](const QString &index, bool *write) {
            const CmdResult tracked = git({QStringLiteral("ls-files"), QStringLiteral("-z"), QStringLiteral("--cached"),
                                           QStringLiteral("--"), path},
                                          {}, index);
            if (!tracked.ok()) {
                setError(tracked);
                return false;
            }
            if (tracked.out == path.toUtf8() + '\0') {
                return true; // tracked again already
            }
            if (!tracked.out.isEmpty()) { // only entries inside it, as if it were a folder
                error = tr("Something is staged inside “%1” in your project, so the file can't be tracked again. "
                           "Unstage it and try again.")
                            .arg(path);
                return false;
            }
            // update-index accepts an object that is gone (e.g. a staged version pruned since)
            const CmdResult type = git({QStringLiteral("cat-file"), QStringLiteral("-t"),
                                        QString::fromLatin1(fields.at(1))});
            if (!type.ok() || type.out != "blob\n") {
                error = tr("Git no longer has the version of %1 that was staged, so the exclusion can't be undone.")
                            .arg(path);
                return false;
            }
            const CmdResult added = git({QStringLiteral("update-index"), QStringLiteral("--add"),
                                         QStringLiteral("--cacheinfo"),
                                         QString::fromLatin1(fields.at(0) + ',' + fields.at(1)) + ',' + path},
                                        {}, index);
            if (!added.ok()) {
                setError(added);
                return false;
            }
            *write = true;
            return true;
        });
        if (!restored) {
            return false;
        }
    }

    if (takeBack) {
        if (!rulesEndWith(rules, rulesPath, record.offset, record.appended)) { // checked again right before
            error = changed;
            return false;
        }
        if (!dropAppended(rules, rulesPath, record.offset, record.created)) {
            error = tr("Could not remove the rule “%1” from %2.").arg(QString::fromUtf8(rule), rulesPath);
            return false;
        }
    }
    unclaim.dismiss();
    ::unlink(claimed.constData()); // under its claimed name it is never read again
    return true;
}

ChangeScan Git::changesSince(const QString &id, bool forNextCheckpoint)
{
    const QString ineligible = folderEligibilityError(workTree);
    if (!ineligible.isEmpty()) {
        return {{}, ineligible, {}};
    }
    auto failure = [this]() -> ChangeScan {
        return {{}, error.isEmpty() ? tr("The changes could not be checked.") : error, {}};
    };
    QList<FileChange> changes;
    const Presence state = folderState();
    if (state == Presence::Unavailable) {
        return failure();
    }
    if (state == Presence::Missing) {
        const CmdResult result = git({QStringLiteral("ls-tree"), QStringLiteral("-r"), QStringLiteral("-z"),
                                      QStringLiteral("--name-only"), id});
        if (!result.ok()) {
            setError(result);
            return failure();
        }
        for (const QByteArray &path : result.out.split('\0')) {
            if (!path.isEmpty()) {
                changes.append({FileChange::Kind::Deleted, QString::fromUtf8(path)});
            }
        }
        return {changes, {}, {}};
    }

    QSet<QString> skipped;
    QSet<QByteArray> recreated;
    if (!id.isEmpty()) {
        const CmdResult result = git({QStringLiteral("diff"), QStringLiteral("--name-status"), QStringLiteral("-z"),
                                      QStringLiteral("--no-renames"), id});
        if (!result.ok()) {
            setError(result);
            return failure();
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
            case 'D': {
                const QByteArray &path = fields.at(i + 1);
                const auto state = checkDeletion(path, &skipped);
                if (state == DeletionCheck::Failed) {
                    return failure();
                }
                if (state == DeletionCheck::Present) {
                    recreated.insert(path);
                }
                if (state != DeletionCheck::Deleted) {
                    continue;
                }
                change.kind = FileChange::Kind::Deleted;
                break;
            }
            default:
                change.kind = FileChange::Kind::Modified;
            }
            changes.append(change);
        }
    }

    QSet<QByteArray> pendingExclusions;
    if (forNextCheckpoint && !recreated.isEmpty()) {
        // A staged removal whose working copy is ignored leaves the next full checkpoint.
        // Historical comparisons still compare that working copy against the saved bytes.
        QByteArray names;
        for (const QByteArray &path : std::as_const(recreated)) {
            names += "./" + path + '\0'; // a leading colon in a name is literal
        }
        const CmdResult ignored = git({QStringLiteral("--no-literal-pathspecs"), QStringLiteral("check-ignore"),
                                       QStringLiteral("--no-index"), QStringLiteral("-z"), QStringLiteral("--stdin")}, names);
        if (!ignored.ok() && ignored.exitCode != 1) {
            setError(ignored);
            return failure();
        }
        for (const QByteArray &name : ignored.out.split('\0')) {
            if (name.startsWith("./") && recreated.remove(name.mid(2))) {
                pendingExclusions.insert(name.mid(2));
            }
        }
    }
    if (!recreated.isEmpty()) {
        const CmdResult compared = compareSaved(id, {}, recreated.values().join('\0') + '\0');
        if (!compared.ok()) {
            setError(compared);
            return failure();
        }
        // --numstat -z gives added-count TAB removed-count TAB path NUL, including for binaries.
        // It compares contents, reporting a read error if the bytes cannot be compared.
        for (const QByteArray &record : compared.out.split('\0')) {
            if (!record.isEmpty()) {
                const qsizetype countsEnd = record.indexOf('\t', record.indexOf('\t') + 1);
                const QByteArray path = record.mid(countsEnd + 1);
                if (recreated.contains(path)) {
                    changes.append({FileChange::Kind::Modified, QString::fromUtf8(path)});
                }
            }
        }
    }
    const CmdResult untracked = git({QStringLiteral("ls-files"), QStringLiteral("-z"), QStringLiteral("--others"),
                                     QStringLiteral("--exclude-standard")});
    if (!untracked.ok()) {
        setError(untracked);
        return failure();
    }
    for (const QByteArray &path : untracked.out.split('\0')) {
        if (!path.isEmpty() && !recreated.contains(path)) {
            changes.append({FileChange::Kind::Added, QString::fromUtf8(path)});
        }
    }

    if (!addPermissionChanges(id, &changes, skipped, pendingExclusions)) {
        return failure();
    }
    std::sort(changes.begin(), changes.end(),
              [](const FileChange &a, const FileChange &b) { return a.path.localeAwareCompare(b.path) < 0; });
    for (const auto &match : unreadableDirectoryWarnings(untracked.err)) {
        skipped.insert(match.captured(1));
    }
    QStringList skippedFolders = skipped.values();
    skippedFolders.sort();
    const QString note = skipped.isEmpty() ? QString()
        : tr("Some folders could not be read, so changes in them are not shown:") + '\n' + skippedFolders.join('\n');
    QStringList excludedNames;
    for (const QByteArray &path : std::as_const(pendingExclusions)) {
        excludedNames << QString::fromUtf8(path);
    }
    excludedNames.sort();
    return {changes, {}, note, excludedNames};
}

// Files whose contents are the same as in checkpoint id but whose permissions or owner differ
bool Git::addPermissionChanges(const QString &id, QList<FileChange> *changes, const QSet<QString> &inaccessible,
                               const QSet<QByteArray> &excluded)
{
    Metadata saved;
    const auto status = id.isEmpty() ? MetaStatus::None : readMetadata(id, &saved);
    if (status != MetaStatus::Ok) {
        return status == MetaStatus::None; // older checkpoints have no permissions to compare
    }
    QSet<QByteArray> listed;
    for (const FileChange &change : std::as_const(*changes)) {
        listed.insert(change.path.toUtf8());
    }
    QSet<QByteArray> needed;
    for (auto it = saved.cbegin(); it != saved.cend(); ++it) {
        if (!listed.contains(it.key()) && !excluded.contains(it.key())) {
            needed.insert(it.key());
        }
    }
    Metadata now;
    if (!scanMetadataFor(needed, &now, inaccessible)) {
        return false;
    }
    for (const QByteArray &path : std::as_const(needed)) {
        const FileMeta before = saved.value(path);
        const FileMeta after = now.value(path);
        if (now.contains(path) && after.type == before.type
            && ((after.type != 'l' && (after.mode & 07777) != (before.mode & 07777)) || after.uid != before.uid
                || after.gid != before.gid)) {
            FileChange change;
            change.kind = FileChange::Kind::Modified;
            change.path = path == "." ? QString() : QString::fromUtf8(path);
            change.permissionsOnly = true;
            change.folder = after.type == 'd'; // only restored together with the whole folder
            changes->append(change);
        }
    }
    return true;
}

namespace
{
QStringList patchOptions()
{
    return {QStringLiteral("diff"), QStringLiteral("--no-color"), QStringLiteral("--no-ext-diff"),
            QStringLiteral("--no-textconv"), QStringLiteral("--no-renames"), QStringLiteral("--src-prefix=a/"),
            QStringLiteral("--dst-prefix=b/")};
}
} // namespace

// Compare the checkpoint's entries with the live files even if they have since left
// the real index. read-tree populates only the private index and never checks out files.
CmdResult Git::compareSaved(const QString &id, const QStringList &files, const QByteArray &pathsForStats)
{
    const bool stats = !pathsForStats.isEmpty();
    if (elevate) {
        const CmdResult result = Cmd::runHelper(QStringList {QStringLiteral("compare"), repoDir, workTree, id,
                                                             stats ? QStringLiteral("stats") : QStringLiteral("patch"),
                                                             QStringLiteral("--")} + files, pathsForStats);
        authCancelled = result.authCancelled;
        return result;
    }
    QTemporaryDir scratch;
    if (!scratch.isValid()) {
        CmdResult failed;
        failed.err = scratch.errorString().toUtf8();
        return failed;
    }
    const QString index = scratch.filePath(QStringLiteral("index"));
    const CmdResult prepared = git({QStringLiteral("read-tree"), id}, {}, index);
    if (!prepared.ok()) {
        return prepared;
    }
    QStringList args = patchOptions();
    if (stats) {
        args << QStringLiteral("--numstat") << QStringLiteral("-z");
    }
    return git(args + QStringList {id, QStringLiteral("--")} + files, pathsForStats, index, stats);
}

QString Git::diff(const QString &id, const QStringList &files, bool *ok)
{
    if (ok) {
        *ok = false;
    }
    const CmdResult saved = compareSaved(id, files);
    if (!saved.ok()) {
        setError(saved);
        return {};
    }
    // Files newly tracked since this checkpoint exist only on the current side.
    const CmdResult added = git(patchOptions() + QStringList {QStringLiteral("--diff-filter=A"), id, QStringLiteral("--")}
                                + files);
    if (!added.ok()) {
        setError(added);
        return {};
    }
    if (ok) {
        *ok = true;
    }
    return QString::fromUtf8(saved.out + added.out);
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

bool Git::exportVersion(const QString &id, const QString &path, const QString &destination)
{
    error.clear();
    bool ok = false;
    const QByteArray content = fileContent(id, path, &ok);
    if (!ok) {
        return false;
    }

    QSaveFile out(destination);
    if (!out.open(QIODevice::WriteOnly) || out.write(content) != content.size() || !out.commit()) {
        error = destination + QStringLiteral(": ") + out.errorString();
        return false;
    }
    return true;
}

bool Git::exportReadOnlyPreview(const QString &id, const QString &path, const QString &destination)
{
    authCancelled = false;
    // QSaveFile refuses a read-only destination. Prepare the replacement beside the old
    // preview, which can still be open in a viewer, and publish it already read-only.
    const QFileInfo target(destination);
    QTemporaryDir staging(target.absolutePath() + QStringLiteral("/.preview-XXXXXX"));
    if (!staging.isValid()) {
        error = destination + QStringLiteral(": ") + staging.errorString();
        return false;
    }
    QFile preview(staging.filePath(target.fileName()));
    if (!exportVersion(id, path, preview.fileName())) {
        error.prepend(destination + QStringLiteral(": "));
        return false;
    }
    if (!preview.setPermissions(QFile::ReadOwner)) {
        error = destination + QStringLiteral(": ") + preview.errorString();
        return false;
    }
    if (::rename(QFile::encodeName(preview.fileName()).constData(), QFile::encodeName(destination).constData()) != 0) {
        error = destination + QStringLiteral(": ") + QString::fromLocal8Bit(std::strerror(errno));
        return false;
    }
    return true;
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

namespace
{
QList<QByteArray> parents(const QByteArray &path);
bool parseMetadata(const QByteArray &data, Git::Metadata *map); // below, with the other metadata code
} // namespace

// Folders inside the checked scope (the whole folder, or the selected paths) that are Git projects of
// their own: they hold a ".git". git keeps such a folder only as a reference to that project (or,
// before its first commit, not at all), so its files are never in a checkpoint. Found on disk, by
// NUL-separated listings, whatever the ignore rules say. *complete is false if some folder could
// not be looked into.
bool Git::projectRoots(const QStringList &files, QStringList *roots, QStringList *uncertain, bool *complete, bool walk)
{
    roots->clear();
    uncertain->clear();
    *complete = true;
    QHash<QByteArray, char> known;      // entries seen (relative path -> find's type letter)
    QHash<QByteArray, char> candidates; // folder -> type of the ".git" in it
    QHash<QByteArray, int> kinds;       // candidate folder -> 1 a repository, 0 not, -1 can't tell

    // A real repository: a .git folder with HEAD, objects/ and refs/, or a .git file that points to
    // one ("gitdir: ..."). Anything else named .git is ordinary content. A link named .git (not
    // followed), or a .git file this program can't read (root's folders), can't be told.
    auto classify = [&](const QByteArray &folder, char gitType) {
        const QByteArray git = folder + "/.git";
        if (gitType == 'd') {
            const char head = known.value(git + "/HEAD");
            return (head == 'f' || head == 'l') && known.value(git + "/objects") == 'd'
                           && known.value(git + "/refs") == 'd'
                       ? 1
                       : 0;
        }
        if (gitType != 'f' || elevate) {
            return gitType == 'f' || gitType == 'l' ? -1 : 0;
        }
        QByteArray leaf;
        const int dir = openParent(QFile::encodeName(workTree), git, &leaf);
        const int fd = dir < 0 ? -1 : ::openat(dir, leaf.constData(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        char start[8] = {};
        const ssize_t n = fd < 0 ? -1 : ::read(fd, start, sizeof start);
        if (fd >= 0) {
            ::close(fd);
        }
        if (dir >= 0) {
            ::close(dir);
        }
        return n < 0 ? -1 : (n == sizeof start && QByteArray(start, sizeof start) == "gitdir: " ? 1 : 0);
    };
    auto noteListing = [&](const QByteArray &prefix, const QList<QPair<char, QByteArray>> &entries) {
        for (const auto &[type, inside] : entries) {
            const QByteArray path = prefix.isEmpty() ? inside : prefix + '/' + inside;
            known.insert(path, type);
            if (path.endsWith("/.git")) {
                candidates.insert(path.chopped(5), type);
            }
        }
    };
    // Looks up entries by exact name; those that can't be looked at are returned in *failed
    // (a cancelled password prompt fails the whole search)
    auto probeEach = [&](const QList<QByteArray> &paths, QHash<QByteArray, char> *types, QList<QByteArray> *failed) {
        if (paths.isEmpty() || probePaths(paths, types)) {
            return true;
        }
        if (authCancelled) {
            return false;
        }
        for (const QByteArray &path : paths) {
            if (!probePaths({path}, types)) {
                if (authCancelled) {
                    return false;
                }
                *failed << path;
            }
        }
        error.clear();
        return true;
    };
    QSet<QByteArray> unprobed; // .git folders whose contents can't be looked at even by name
    auto classifyAll = [&]() {
        // A .git folder that could be entered but not listed: what makes it a repository is looked
        // up by exact name
        QList<QByteArray> missing;
        for (auto it = candidates.cbegin(); it != candidates.cend(); ++it) {
            const QByteArray git = it.key() + "/.git";
            if (it.value() == 'd' && !kinds.contains(it.key())
                && !(known.contains(git + "/HEAD") && known.contains(git + "/objects") && known.contains(git + "/refs"))) {
                missing << git + "/HEAD" << git + "/objects" << git + "/refs";
            }
        }
        QHash<QByteArray, char> found;
        QList<QByteArray> failed;
        if (!probeEach(missing, &found, &failed)) {
            return false;
        }
        known.insert(found);
        for (const QByteArray &path : std::as_const(failed)) { // "<folder>/.git/<name>": undecided
            unprobed.insert(path.left(path.lastIndexOf("/.git/")));
        }
        for (auto it = candidates.cbegin(); it != candidates.cend(); ++it) {
            if (!kinds.contains(it.key())) {
                kinds.insert(it.key(), unprobed.contains(it.key()) ? -1 : classify(it.key(), it.value()));
            }
        }
        return true;
    };
    // Real or undecided: the folder is (or may be) another project, so nothing below it counts
    auto isBoundary = [&](const QByteArray &folder) { return kinds.value(folder, 0) != 0; };

    if (files.isEmpty()) {
        CmdResult result;
        if (elevate) {
            result = Cmd::runHelper({QStringLiteral("metadata"), repoDir, workTree});
        } else {
            result = Cmd::run(QStringLiteral("/usr/bin/env"),
                              {QStringLiteral("LC_ALL=C"), QStringLiteral("/usr/bin/find"), QStringLiteral("-P"),
                               QStringLiteral("."), QStringLiteral("("), QStringLiteral("-path"),
                               QStringLiteral("./.git"), QStringLiteral("-prune"), QStringLiteral(")"),
                               QStringLiteral("-o"), QStringLiteral("-printf"), QStringLiteral("%m %U %G %y %P\\0")},
                              {}, workTree);
        }
        Metadata listed;
        if (result.authCancelled || (result.exitCode != 0 && result.exitCode != 1) || !parseMetadata(result.out, &listed)) {
            setError(result);
            return false;
        }
        *complete = result.exitCode == 0;
        QList<QPair<char, QByteArray>> entries;
        for (auto it = listed.cbegin(); it != listed.cend(); ++it) {
            entries.append({it.value().type, it.key()});
        }
        noteListing({}, entries);
        if (!classifyAll()) {
            return false;
        }
    } else {
        // Each selected path and the folders above it, shallowest first, one level at a time
        // without following links. A ".git" is only looked for in a real folder; the descent
        // stops at a file, a link, or a folder that is (or may be) another project, and goes on
        // past anything named .git that is not a repository.
        QList<QByteArray> selected;
        for (const QString &file : files) {
            QByteArray path = file.toUtf8();
            while (path.endsWith('/')) {
                path.chop(1);
            }
            selected << path;
        }
        for (int depth = 1;; ++depth) {
            QList<QByteArray> level;
            for (const QByteArray &path : std::as_const(selected)) {
                const QList<QByteArray> parts = path.split('/');
                if (parts.size() < depth) {
                    continue;
                }
                const QByteArray prefix = parts.mid(0, depth).join('/');
                const QByteArray parent = parts.mid(0, depth - 1).join('/');
                const bool reachable = depth == 1 || (known.value(parent) == 'd' && !isBoundary(parent));
                if (reachable && !known.contains(prefix) && !level.contains(prefix)) {
                    level << prefix;
                }
            }
            if (level.isEmpty()) {
                break;
            }
            QHash<QByteArray, char> probed;
            if (!probePaths(level, &probed)) {
                return false;
            }
            QList<QByteArray> gits;
            for (const QByteArray &prefix : std::as_const(level)) {
                known.insert(prefix, probed.value(prefix, 0));
                if (probed.value(prefix) == 'd') {
                    gits << prefix + "/.git";
                }
            }
            QHash<QByteArray, char> gitTypes;
            QList<QByteArray> failed;
            if (!probeEach(gits, &gitTypes, &failed)) {
                return false;
            }
            for (const QByteArray &git : std::as_const(failed)) { // a folder that can't be searched
                kinds.insert(git.chopped(5), -1);
            }
            QList<QByteArray> inside; // what makes a .git folder a repository
            for (auto it = gitTypes.cbegin(); it != gitTypes.cend(); ++it) {
                known.insert(it.key(), it.value());
                candidates.insert(it.key().chopped(5), it.value());
                if (it.value() == 'd') {
                    inside << it.key() + "/HEAD" << it.key() + "/objects" << it.key() + "/refs";
                }
            }
            QHash<QByteArray, char> insideTypes;
            failed.clear();
            if (!probeEach(inside, &insideTypes, &failed)) {
                return false;
            }
            known.insert(insideTypes);
            for (const QByteArray &path : std::as_const(failed)) { // "<folder>/.git/<name>"
                const QByteArray folder = path.left(path.lastIndexOf("/.git/"));
                if (!kinds.contains(folder)) {
                    kinds.insert(folder, -1);
                }
            }
            if (!classifyAll()) { // before the next level: it decides how far to go
                return false;
            }
        }
        for (const QByteArray &path : std::as_const(selected)) {
            const QList<QByteArray> parts = path.split('/');
            bool stop = false;
            for (int depth = 1; depth <= parts.size() && !stop; ++depth) {
                const QByteArray prefix = parts.mid(0, depth).join('/');
                stop = known.value(prefix) != 'd' || isBoundary(prefix);
            }
            if (!stop && walk) { // a selected real folder: projects inside it
                const CmdResult walked = findWalk(QString::fromUtf8(path));
                if (walked.authCancelled || (walked.exitCode != 0 && walked.exitCode != 1)) {
                    setError(walked);
                    return false;
                }
                *complete = *complete && walked.exitCode == 0;
                const QList<QByteArray> fields = walked.out.split('\0'); // type, path inside
                QList<QPair<char, QByteArray>> entries;
                for (qsizetype f = 0; f + 1 < fields.size(); f += 2) {
                    entries.append({fields.at(f).isEmpty() ? '\0' : fields.at(f).at(0), fields.at(f + 1)});
                }
                noteListing(path, entries);
                if (!classifyAll()) {
                    return false;
                }
            }
        }
    }

    // Only the outermost (anything inside a real or undecided project is part of it)
    for (auto it = kinds.cbegin(); it != kinds.cend(); ++it) {
        if (it.value() == 0) {
            continue;
        }
        bool inside = false;
        for (auto other = kinds.cbegin(); other != kinds.cend() && !inside; ++other) {
            inside = other.value() != 0 && other.key() != it.key() && it.key().startsWith(other.key() + '/');
        }
        if (!inside) {
            (it.value() > 0 ? roots : uncertain)->append(QString::fromUtf8(it.key()));
        }
    }
    roots->sort();
    uncertain->sort();
    *complete = *complete && uncertain->isEmpty();
    return true;
}

// A restore never writes into, or removes from, a folder that is now a separate Git project: its
// files are in no checkpoint (the safety checkpoint can't save them), so that couldn't be undone.
// Touched are the entries of the target and of the index (what git compares and removes) that are
// both in the restore's scope and inside such a folder.
bool Git::checkNestedProjects(const Checkpoint &target, const QStringList &files)
{
    QStringList roots;
    QStringList uncertain;
    bool complete = true;
    if (!projectRoots(files, &roots, &uncertain, &complete)) {
        return false;
    }
    roots += uncertain; // until they can be told apart, treated as projects
    auto inScope = [&](const QByteArray &path) {
        if (files.isEmpty()) {
            return true;
        }
        for (const QString &file : files) {
            QByteArray selected = file.toUtf8();
            while (selected.endsWith('/')) {
                selected.chop(1);
            }
            if (path == selected || path.startsWith(selected + '/')) {
                return true;
            }
        }
        return false;
    };
    bool ok = false;
    const QHash<QByteArray, char> targetEntries = treeTypes(target.id, files, &ok);
    if (!ok) {
        return false;
    }
    const CmdResult tracked = git({QStringLiteral("ls-files"), QStringLiteral("-z"), QStringLiteral("--cached")});
    if (!tracked.ok()) {
        setError(tracked);
        return false;
    }
    QList<QByteArray> touched = targetEntries.keys();
    touched += tracked.out.split('\0');
    if (!complete) {
        // Some folders could not be listed: every folder on the way to what the restore touches is
        // looked up by exact name; one that can't be looked at stops the restore
        QSet<QByteArray> folders;
        for (const QByteArray &path : std::as_const(touched)) {
            const qsizetype slash = path.lastIndexOf('/');
            if (slash > 0 && inScope(path)) {
                folders.insert(path.left(slash));
            }
        }
        QStringList paths;
        for (const QByteArray &folder : std::as_const(folders)) {
            paths << QString::fromUtf8(folder);
        }
        QStringList more;
        QStringList moreUncertain;
        bool moreComplete = true;
        if (!paths.isEmpty() && !projectRoots(paths, &more, &moreUncertain, &moreComplete, false)) {
            return false;
        }
        for (const QString &root : more + moreUncertain) {
            if (!roots.contains(root)) {
                roots << root;
            }
        }
    }
    if (roots.isEmpty()) {
        return true;
    }
    QStringList blocked;
    for (const QString &root : std::as_const(roots)) {
        const QByteArray folder = root.toUtf8();
        bool hit = false;
        // anything the restore writes, compares or removes inside it
        for (const QByteArray &path : std::as_const(touched)) {
            hit = hit || (path.startsWith(folder + '/') && inScope(path));
        }
        // a file or link of the checkpoint where it, or a folder above it, is (that replaces it)
        for (auto it = targetEntries.cbegin(); it != targetEntries.cend() && !hit; ++it) {
            hit = inScope(it.key())
                  && ((it.key() == folder && it.value() != 'g') || folder.startsWith(it.key() + '/'));
        }
        if (hit) {
            blocked << root;
        }
    }
    if (!blocked.isEmpty()) {
        error = tr("Nothing was restored, because these folders are (or may be) separate Git projects, and the "
                   "restore would change files in them that no checkpoint holds (so it could not be undone):")
                + '\n' + blocked.join('\n');
        return false;
    }
    return true;
}

// After a search for projects that couldn't look everywhere: the projects git itself recorded in
// the checkpoint (gitlinks), found without listing their parent folder, are confirmed by exact
// name and counted as left out
bool Git::checkGitlinks(bool scanComplete, const QStringList &selection)
{
    if (scanComplete) {
        return true;
    }
    if (testFailGitlinkCheck) {
        testFailGitlinkCheck = false; // once
        error = QStringLiteral("test: reading the checkpoint failed");
        return false;
    }
    bool ok = false;
    const QHash<QByteArray, char> types = treeTypes(QStringLiteral("HEAD"), selection, &ok);
    if (!ok) {
        return false;
    }
    QStringList links;
    for (auto it = types.cbegin(); it != types.cend(); ++it) {
        const QString path = QString::fromUtf8(it.key());
        if (it.value() == 'g' && !excludedProjects.contains(path) && !uncertainProjects.contains(path)) {
            links << path;
        }
    }
    if (links.isEmpty()) {
        return true;
    }
    QStringList roots;
    QStringList undecided;
    bool complete = true;
    if (!projectRoots(links, &roots, &undecided, &complete, false)) {
        return false;
    }
    excludedProjects += roots;
    uncertainProjects += undecided;
    excludedProjects.sort();
    uncertainProjects.sort();
    incompleteSave = incompleteSave || !roots.isEmpty() || !undecided.isEmpty();
    return true;
}

// The separate projects the last save left out, in words
QString Git::projectNotes() const
{
    QStringList notes;
    if (!excludedProjects.isEmpty()) {
        notes << tr("These folders are separate Git projects, so their files are not saved in checkpoints "
                    "(save them in their own project, or move them out of this folder):")
                     + '\n' + excludedProjects.join('\n');
    }
    if (!uncertainProjects.isEmpty()) {
        notes << tr("These folders may be separate Git projects (File Rewind could not check), whose files "
                    "would not be saved:")
                     + '\n' + uncertainProjects.join('\n');
    } else if (!projectsChecked) {
        notes << tr("Some folders could not be looked into, so separate Git projects in them (whose files "
                    "are not saved) may not be listed.");
    }
    return notes.join(QStringLiteral("\n\n"));
}

Git::Result Git::createCheckpoint(const QString &label, Checkpoint::Kind kind, const QStringList &files)
{
    const Result result = saveCheckpoint(label, kind, files);
    warning = result == Result::Failed ? QString() : projectNotes();
    return result;
}

// A strict add aborts the entire index update at the first untracked project without a
// commit. Retry only for that exact error, and only for a project found under our lock.
CmdResult Git::stageSafetyCheckpoint()
{
    const QStringList add {QStringLiteral("add"), QStringLiteral("-A"), QStringLiteral("--no-ignore-errors"),
                           QStringLiteral("--")};
    CmdResult result = git(add + QStringList {QStringLiteral(".")});
    if (result.exitCode != 128 || result.authCancelled || excludedProjects.isEmpty()) {
        return result;
    }
    const CmdResult others = git({QStringLiteral("ls-files"), QStringLiteral("-z"), QStringLiteral("--others"),
                                  QStringLiteral("--exclude-standard")});
    if (!others.ok()) {
        return others;
    }
    const QByteArrayList untracked = others.out.split('\0');
    QStringList retry {QStringLiteral("--no-literal-pathspecs")};
    retry += add;
    retry << QStringLiteral(":(literal).");
    while (result.exitCode == 128 && !result.authCancelled) {
        const auto root = std::find_if(excludedProjects.cbegin(), excludedProjects.cend(), [&](const QString &path) {
            const QByteArray name = path.toUtf8() + '/';
            return result.err == "error: '" + name + "' does not have a commit checked out\nfatal: adding files failed\n"
                   && untracked.contains(name);
        });
        if (root == excludedProjects.cend()) {
            break;
        }
        const QString exclude = QStringLiteral(":(exclude,literal)") + *root;
        if (retry.contains(exclude)) {
            break;
        }
        retry << exclude;
        result = git(retry);
    }
    return result;
}

Git::Result Git::saveCheckpoint(const QString &label, Checkpoint::Kind kind, const QStringList &files)
{
    error = folderEligibilityError(workTree);
    incompleteSave = false;
    if (!error.isEmpty()) {
        return Result::Failed;
    }
    const Presence state = folderState();
    if (state == Presence::Unavailable) {
        return Result::Failed;
    }
    if (state == Presence::Missing) {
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

    // Separate Git projects in the scope, found under this lock for this very checkpoint; a
    // selection never includes them (and is never widened to the whole folder without them)
    excludedProjects.clear();
    uncertainProjects.clear();
    if (!projectRoots(files, &excludedProjects, &uncertainProjects, &projectsChecked)) {
        return Result::Failed;
    }
    const bool scanComplete = projectsChecked;
    QStringList selection;
    for (const QString &file : files) {
        QString path = file;
        while (path.endsWith('/')) {
            path.chop(1);
        }
        bool excluded = false;
        for (const QString &root : excludedProjects + uncertainProjects) {
            excluded = excluded || path == root || path.startsWith(root + '/');
        }
        if (!excluded) {
            selection << file;
        }
    }
    // A selected folder with separate projects below it: everything in it except them (git would
    // otherwise commit the working copy of every file it tracks there)
    QStringList expanded;
    QByteArrayList tracked;
    QByteArrayList untracked;
    bool listed = false;
    for (const QString &file : std::as_const(selection)) {
        QString path = file;
        while (path.endsWith('/')) {
            path.chop(1);
        }
        QStringList inner;
        for (const QString &root : excludedProjects + uncertainProjects) {
            if (root.startsWith(path + '/')) {
                inner << root;
            }
        }
        if (inner.isEmpty()) {
            expanded << file;
            continue;
        }
        if (!listed) {
            const CmdResult cached = git({QStringLiteral("ls-files"), QStringLiteral("-z"), QStringLiteral("--cached")});
            const CmdResult others = git({QStringLiteral("ls-files"), QStringLiteral("-z"), QStringLiteral("--others"),
                                          QStringLiteral("--exclude-standard")});
            if (!cached.ok() || !others.ok()) {
                setError(cached.ok() ? others : cached);
                return Result::Failed;
            }
            tracked = cached.out.split('\0');
            untracked = others.out.split('\0');
            listed = true;
        }
        QByteArrayList candidates = tracked + untracked;
        if (!firstCheckpoint) { // also what the latest checkpoint has there (removals)
            bool ok = false;
            candidates += treeTypes(QStringLiteral("HEAD"), {path}, &ok).keys();
            if (!ok) {
                return Result::Failed;
            }
        }
        const QByteArray prefix = path.toUtf8() + '/';
        for (const QByteArray &candidate : std::as_const(candidates)) {
            bool outside = candidate.startsWith(prefix);
            for (const QString &root : std::as_const(inner)) {
                outside = outside && candidate != root.toUtf8() && !candidate.startsWith(root.toUtf8() + '/');
            }
            const QString name = QString::fromUtf8(candidate);
            if (outside && !expanded.contains(name)) {
                expanded << name;
            }
        }
    }
    selection = expanded;
    // Separate projects in scope are never saved (the rest is known once git has added it)
    incompleteSave = !excludedProjects.isEmpty() || !uncertainProjects.isEmpty();
    if (!files.isEmpty() && selection.isEmpty()) {
        return Result::NothingToSave;
    }

    // Files tracked inside a folder that has since become a separate project would otherwise keep
    // being saved (only some of them): they leave the index, so git records the project the way it
    // records any other (older checkpoints keep their copies). Only for the whole folder (a
    // selection leaves them out above and keeps their earlier copies), and not for the safety
    // checkpoint before a restore: it saves all it can, and such a restore is refused anyway.
    if (files.isEmpty() && kind != Checkpoint::Kind::Safety && !excludedProjects.isEmpty()) {
        const CmdResult tracked = git({QStringLiteral("ls-files"), QStringLiteral("-z"), QStringLiteral("--cached")});
        if (!tracked.ok()) {
            setError(tracked);
            return Result::Failed;
        }
        QByteArray inside;
        for (const QByteArray &path : tracked.out.split('\0')) {
            for (const QString &root : std::as_const(excludedProjects)) {
                if (path.startsWith(root.toUtf8() + '/')) {
                    inside += path + '\0';
                    break;
                }
            }
        }
        if (!inside.isEmpty()) {
            const CmdResult removed = git({QStringLiteral("update-index"), QStringLiteral("--force-remove"),
                                           QStringLiteral("-z"), QStringLiteral("--stdin")},
                                          inside);
            if (!removed.ok()) {
                setError(removed);
                return Result::Failed;
            }
        }
    }

    // A safety checkpoint must be complete; a normal one saves what it can and reports the rest
    const bool safety = kind == Checkpoint::Kind::Safety;
    const QStringList addArgs {QStringLiteral("add"), QStringLiteral("-A"),
                               safety ? QStringLiteral("--no-ignore-errors") : QStringLiteral("--ignore-errors"),
                               QStringLiteral("--")};
    CmdResult added = safety && selection.isEmpty()
                          ? stageSafetyCheckpoint()
                          : git(addArgs + (selection.isEmpty() ? QStringList {QStringLiteral(".")} : selection));
    // A project with nothing committed yet can't even be referenced; git says so for each one (and
    // adds everything else). When those exact messages are all it reports, nothing failed to be
    // read. Anything else (also a failure without a message, or a cancelled password prompt) stays.
    if (!added.ok() && !added.authCancelled && kind != Checkpoint::Kind::Safety) {
        QByteArray rest = added.err;
        bool matched = false;
        for (const QString &root : std::as_const(excludedProjects)) {
            const QByteArray message = "error: '" + root.toUtf8() + "/' does not have a commit checked out\n";
            matched = matched || rest.contains(message);
            rest.replace(message, "");
            rest.replace("warning: adding embedded git repository: " + root.toUtf8() + '\n', "");
        }
        if (matched) {
            rest.replace("fatal: adding files failed\n", "");
            added.err = rest; // what is left: real read failures
            if (rest.isEmpty()) {
                added.exitCode = 0;
            }
        }
    }
    // Folders git could not list are skipped with only a warning (and success): their new files
    // are left out. (Not a failure for the safety checkpoint before a restore: git still saves the
    // files it tracks there, and a restore never touches files it doesn't track.)
    QByteArrayList closedFolders;
    for (const auto &match : unreadableDirectoryWarnings(added.err)) {
        closedFolders << match.captured().toUtf8();
    }
    // Folders the search for projects couldn't look into matter only where git couldn't either:
    // git skips ignored folders, so an unreadable one there leaves nothing out
    if (closedFolders.isEmpty()) {
        projectsChecked = true;
    }
    if (added.ok() && !closedFolders.isEmpty() && kind != Checkpoint::Kind::Safety) {
        added.exitCode = 1;
        added.err = closedFolders.join('\n');
    }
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
    const bool unreadable = !added.ok();
    // Anything in the requested scope that this save leaves out: unreadable files and folders,
    // separate projects, folders that could not be looked into
    incompleteSave = incompleteSave || unreadable || !projectsChecked;

    bool onlyMetadata = false;
    if (!firstCheckpoint) {
        QStringList diffArgs {QStringLiteral("diff"), QStringLiteral("--cached"), QStringLiteral("--quiet"),
                              QStringLiteral("--")};
        diffArgs += selection;
        if (git(diffArgs).ok()) {
            // Same contents: still a checkpoint if permissions or owners changed
            bool changed = false;
            if (!metadataChanged(selection, &changed)) {
                return Result::Failed;
            }
            if (!changed) {
                if (!checkGitlinks(scanComplete, selection)) {
                    return Result::Failed;
                }
                return Result::NothingToSave; // (incomplete() tells whether something was left out)
            }
            onlyMetadata = true;
        }
    }

    QStringList commitArgs {QStringLiteral("commit"), QStringLiteral("-q"), QStringLiteral("--no-verify"),
                            QStringLiteral("--cleanup=whitespace"), QStringLiteral("-F"), QStringLiteral("-")};
    if (firstCheckpoint || onlyMetadata) {
        commitArgs << QStringLiteral("--allow-empty");
    }
    if (!selection.isEmpty()) {
        commitArgs << QStringLiteral("--") << selection;
    }
    const CmdResult committed = git(commitArgs, commitMessage(label, kind).toUtf8());
    if (!committed.ok()) {
        setError(committed);
        return Result::Failed;
    }
    // The checkpoint exists now: each further problem only makes it incomplete, and every reason
    // is reported (a safety checkpoint must be complete)
    QStringList reasons;
    if (unreadable) {
        reasons << error; // what git could not read
    }
    if (!checkGitlinks(scanComplete, selection)) {
        if (kind == Checkpoint::Kind::Safety) {
            return Result::Failed;
        }
        reasons << tr("File Rewind could not check whether some folders are separate Git projects:") + '\n' + error;
        incompleteSave = true;
    }
    if (!recordMetadata(selection)) {
        // The checkpoint exists but without permissions: the next one records them (a checkpoint
        // without them counts as changed), and a restore can't rely on this one
        if (kind == Checkpoint::Kind::Safety) {
            return Result::Failed;
        }
        reasons << tr("The permissions of the files could not be saved:") + '\n' + error;
        incompleteSave = true;
    }
    reasons.removeAll(QString());
    error = reasons.join(QStringLiteral("\n\n"));
    // Saved, but not everything: lastError() and lastWarning() say what is missing
    return incompleteSave ? Result::Partial : Result::Created;
}

bool Git::restoreFolder(const Checkpoint &target, QString *safetyId)
{
    warning.clear();
    error = folderEligibilityError(workTree);
    if (!error.isEmpty()) {
        return false;
    }
    // Locked before anything is checked or created, and held through the whole restore
    const StoreLock lock(this);
    if (!lock.locked) {
        return false;
    }
    const Presence state = folderState();
    if (state == Presence::Unavailable || (state == Presence::Present && !checkNestedProjects(target, {}))) {
        return false;
    }
    if (state == Presence::Missing) {
        // The folder was deleted or moved: recreate it so the checkpoint can be put back, but only
        // after checking (against the latest checkpoint) that the restore can be done exactly
        if (!checkPrivateCreation(target.id, headId(), {}, true)) {
            return false;
        }
        bool made = false;
        if (elevate) {
            made = Cmd::runHelper({QStringLiteral("mkdir"), repoDir, workTree}).ok();
        } else if (rootMode) {
            // Only for the existing, bound store this folder belongs to (as the helper requires)
            checkRootTrust();
            made = untrusted.isEmpty() && QFileInfo(repoDir).isDir() && createFolderSafely(workTree);
        } else {
            // Private until the folder's recorded permissions are applied
            made = privately([this] {
                       CmdResult result;
                       result.exitCode = QDir().mkpath(workTree) ? 0 : 1;
                       return result;
                   }).ok();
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

    Metadata targetMeta;
    if (readMetadata(target.id, &targetMeta) == MetaStatus::Failed) { // checked before anything changes
        return false;
    }
    const QString safety = headId();
    if (!checkPrivateCreation(target.id, safety, {}, true)) {
        return false;
    }
    if (!restoreCheckout(target.id, safety, {}, true) || !applyMetadata(target, safety, {}, true)) {
        return false;
    }
    const Result closed = saveCheckpoint(tr("Restored to ‘%1’").arg(referenceName(target)), Checkpoint::Kind::Restore);
    if (closed == Result::Failed) {
        return false;
    }
    if (closed == Result::Partial) { // the files are restored; its checkpoint misses something
        QStringList details {error, projectNotes()};
        details.removeAll(QString());
        warning = tr("The restore is done, but its checkpoint is not complete:") + '\n'
                  + details.join(QStringLiteral("\n\n"));
        error.clear();
    }
    return true;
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
                                 QByteArray *staged, QByteArray *excluded)
{
    const QString unsafeNames
        = tr("Some file names here are not valid text, so File Rewind can't restore them safely.");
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
    const Presence state = folderState();
    if (state == Presence::Unavailable) {
        return false;
    }
    if (state == Presence::Present) {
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
        // A folder the checkpoint has as a separate project (a gitlink) is left as it is by the
        // restore: nothing in it is in the way
        bool treeOk = false;
        const QHash<QByteArray, char> kinds = treeTypes(target.id, files, &treeOk);
        if (!treeOk) {
            return false;
        }
        for (auto it = targetTypes.cbegin(); it != targetTypes.cend(); ++it) {
            if (it.value() == 'd' && kinds.value(it.key()) == 'g') {
                continue;
            }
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
    if (excluded && storageMode == Storage::Central) {
        // Safety staging can make ignored files tracked. Include missing targets too, since
        // checkout stages them, but never probe through a blocking file or symlink.
        QByteArray names;
        for (const QByteArray &path : targets - tracked) {
            bool blocked = false;
            for (const QByteArray &parent : parents(path)) {
                if (blockers.contains(parent)) {
                    blocked = true;
                    break;
                }
            }
            if (!blocked) {
                names += "./" + path + '\0';
            }
        }
        if (!names.isEmpty()) {
            const CmdResult ignored = git({QStringLiteral("--no-literal-pathspecs"), QStringLiteral("check-ignore"),
                                           QStringLiteral("--no-index"), QStringLiteral("-z"), QStringLiteral("--stdin")},
                                          names);
            if (!ignored.ok() && ignored.exitCode != 1) {
                setError(ignored);
                return false;
            }
            for (const QByteArray &name : ignored.out.split('\0')) {
                if (name.startsWith("./")) {
                    *excluded += name.mid(2) + '\0';
                }
            }
        }
    }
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
        if (result.authCancelled || (result.exitCode != 0 && result.exitCode != 1)
            || (result.exitCode == 1 && result.err.isEmpty())) {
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
                            QStringList *affected, QString *safetyId, QByteArray *excluded)
{
    QByteArray staged;
    const QString headBefore = headId();
    bool ok = stageRestoreCollisions(target, files, affected, &staged, excluded);
    if (ok && saveCheckpoint(label, Checkpoint::Kind::Safety) == Result::Failed) {
        ok = false;
        // Take back only what this operation staged, and only if it wasn't committed after all
        if (!staged.isEmpty() && headId() == headBefore) {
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
    if (ok) {
        // The checkpoint the restore can be undone to must describe every file's permissions
        Metadata saved;
        if (readMetadata(headId(), &saved) != MetaStatus::Ok) {
            if (error.isEmpty()) {
                error = tr("The permissions of the current files could not be saved.");
            }
            ok = false;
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
    warning.clear();
    error = folderEligibilityError(workTree);
    if (!error.isEmpty()) {
        return false;
    }
    if (files.isEmpty()) {
        return true;
    }
    const StoreLock lock(this);
    if (!lock.locked) {
        return false;
    }
    if (!checkNestedProjects(target, files)) {
        return false;
    }
    QByteArray excluded;
    const bool restored = restoreSelected(target, files, safetyId, affected, &excluded);
    // Keep the safety and restore commits intact, but leave exclusions pending in the index
    // even on a no-op restore or an error after safety staging.
    if (!excluded.isEmpty()) {
        const CmdResult removed = git({QStringLiteral("update-index"), QStringLiteral("--force-remove"),
                                       QStringLiteral("-z"), QStringLiteral("--stdin")}, excluded);
        if (!removed.ok()) {
            error += tr("Also, some files could not be unstaged again:") + ' ' + removed.errText();
            return false;
        }
    }
    return restored;
}

bool Git::restoreSelected(const Checkpoint &target, const QStringList &files, QString *safetyId, QStringList *affected,
                          QByteArray *excluded)
{
    QStringList changed;
    if (!saveBeforeRestore(target, files, tr("Before restoring files from ‘%1’").arg(referenceName(target)), &changed,
                           safetyId, excluded)) {
        return false;
    }
    if (affected) {
        *affected = changed;
    }

    // Only what was asked for is restored; "changed" (with blocking entries) is for Undo
    Metadata targetMeta;
    if (readMetadata(target.id, &targetMeta) == MetaStatus::Failed) { // checked before anything changes
        return false;
    }
    const QString safety = headId();
    if (!checkPrivateCreation(target.id, safety, files, false)) {
        return false;
    }
    if (!restoreCheckout(target.id, safety, files, false) || !applyMetadata(target, safety, files, false)) {
        return false;
    }
    const QString label = files.size() == 1
                              ? tr("Restored %1 from ‘%2’").arg(QFileInfo(files.first()).fileName(), referenceName(target))
                              : tr("Restored %n file(s) from ‘%1’", nullptr, int(files.size())).arg(referenceName(target));
    // The safety checkpoint left the index equal to it, and git restore --staged staged exactly
    // the restored paths (including removals and file/folder swaps), so commit the index as it is
    // (a restore that changed only permissions is still recorded)
    bool metadataOnly = false;
    if (git({QStringLiteral("diff"), QStringLiteral("--cached"), QStringLiteral("--quiet")}).ok()) {
        if (!metadataChanged({}, &metadataOnly)) {
            return false;
        }
        if (!metadataOnly) {
            return true; // nothing at all changed
        }
    }
    QStringList commitArgs {QStringLiteral("commit"), QStringLiteral("-q"), QStringLiteral("--no-verify"),
                            QStringLiteral("--cleanup=whitespace"), QStringLiteral("-F"), QStringLiteral("-")};
    if (metadataOnly) {
        commitArgs << QStringLiteral("--allow-empty");
    }
    const CmdResult committed = git(commitArgs, commitMessage(label, Checkpoint::Kind::Restore).toUtf8());
    if (!committed.ok()) {
        setError(committed);
        return false;
    }
    if (!recordMetadata({})) { // the files are restored (and Undo works); its checkpoint misses this
        warning = tr("The restore is done, but its checkpoint is not complete:") + '\n'
                  + tr("The permissions of the files could not be saved:") + '\n' + error;
        error.clear();
    }
    return true;
}

// Runs a restore with umask 077: whatever git creates starts private, and is opened up only when
// the recorded metadata is applied (an interrupted restore never exposes a private file)
CmdResult Git::privately(const std::function<CmdResult()> &operation)
{
    const mode_t previous = ::umask(077);
    const CmdResult result = operation();
    ::umask(previous);
    return result;
}

// ---- File metadata (permissions, owner, group) ------------------------------------------------
// Git records only whether a file is executable. So each checkpoint also gets a note (in
// refs/notes/file-rewind-meta) of "mode uid gid type path" records for every entry of its tree,
// the folders above them and the folder itself ("."). Restores create everything private
// (umask 077) and then give each restored entry its recorded metadata.
// For system folders, recording and applying run as the installed program as root (started by the
// helper), so the metadata always comes from the trusted store and the folder, never the caller.

namespace
{
const QString metadataRef = QStringLiteral("--ref=file-rewind-meta");

bool parseMetadata(const QByteArray &data, Git::Metadata *map)
{
    map->clear();
    if (!data.isEmpty() && !data.endsWith('\0')) {
        return false; // cut short
    }
    for (const QByteArray &record : data.split('\0')) {
        if (record.isEmpty()) {
            continue;
        }
        // "mode uid gid type path"; the path may contain anything but NUL ("" or "." is the folder)
        const QList<QByteArray> fields = record.split(' ');
        if (fields.size() < 5 || fields.at(3).size() != 1) {
            return false;
        }
        bool okMode = false;
        bool okUid = false;
        bool okGid = false;
        Git::FileMeta meta;
        meta.mode = fields.at(0).toUInt(&okMode, 8);
        meta.uid = fields.at(1).toUInt(&okUid);
        meta.gid = fields.at(2).toUInt(&okGid);
        meta.type = fields.at(3).at(0);
        QByteArray path = record.mid(fields.at(0).size() + fields.at(1).size() + fields.at(2).size() + fields.at(3).size() + 4);
        if (path.isEmpty()) {
            path = ".";
        }
        if (!okMode || !okUid || !okGid || meta.mode > 07777) {
            return false;
        }
        map->insert(path, meta);
    }
    return true;
}

QByteArray formatMetadata(const QByteArray &path, const Git::FileMeta &meta)
{
    return QByteArray::number(meta.mode & 07777, 8) + ' ' + QByteArray::number(meta.uid) + ' '
           + QByteArray::number(meta.gid) + ' ' + meta.type + ' ' + path + '\0';
}

QList<QByteArray> parents(const QByteArray &path)
{
    QList<QByteArray> list;
    for (qsizetype slash = path.indexOf('/'); slash > 0; slash = path.indexOf('/', slash + 1)) {
        list.append(path.left(slash));
    }
    return list;
}

bool sameType(const Git::Metadata &map, const QByteArray &path, char type)
{
    return map.contains(path) && map.value(path).type == type;
}

// Opens the folder that holds rel (relative to root) without following any symlink on the way.
// O_PATH: passing through a folder needs only permission to enter it, not to list it.
int openParent(const QByteArray &root, const QByteArray &rel, QByteArray *leaf, qsizetype *parentLength)
{
    const QList<QByteArray> parts = rel.split('/');
    *leaf = parts.last();
    qsizetype length = 0;
    int dir = ::open(root.constData(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    for (qsizetype i = 0; dir >= 0 && i + 1 < parts.size(); ++i) {
        const int next = ::openat(dir, parts.at(i).constData(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        const int lookupError = errno;
        ::close(dir);
        dir = next;
        if (dir < 0) {
            errno = lookupError;
            break;
        }
        length += parts.at(i).size() + 1;
    }
    if (parentLength) {
        *parentLength = length;
    }
    return dir;
}
} // namespace

// Mode, owner and type of the folder and everything in it, as the same user as the restore
bool Git::scanMetadata(Metadata *out)
{
    out->clear();
    const Presence state = folderState();
    if (state != Presence::Present) {
        return state == Presence::Missing;
    }
    CmdResult result;
    if (elevate) {
        result = Cmd::runHelper({QStringLiteral("metadata"), repoDir, workTree});
    } else {
        result = Cmd::run(QStringLiteral("/usr/bin/env"),
                          {QStringLiteral("LC_ALL=C"), QStringLiteral("/usr/bin/find"), QStringLiteral("-P"),
                           QStringLiteral("."), QStringLiteral("("), QStringLiteral("-path"), QStringLiteral("./.git"),
                           QStringLiteral("-prune"), QStringLiteral(")"), QStringLiteral("-o"),
                           QStringLiteral("-printf"), QStringLiteral("%m %U %G %y %P\\0")},
                          {}, workTree);
    }
    // find exits with 1 when some folders could not be read: what it saw is still right, and callers
    // check that everything they need was seen. Anything else (or a damaged listing) is a failure.
    if ((result.exitCode != 0 && result.exitCode != 1) || result.authCancelled || !parseMetadata(result.out, out)) {
        setError(result);
        error = tr("The permissions of some files could not be read.") + '\n' + error;
        return false;
    }
    return true;
}

// Metadata of named entries, looked up by exact path (a folder that can be entered but not listed
// still lets them be seen), never through a symlink
bool Git::statPaths(const QList<QByteArray> &paths, Metadata *out)
{
    if (paths.isEmpty()) {
        return true;
    }
    const Presence state = folderState();
    if (state != Presence::Present) {
        return state == Presence::Missing;
    }
    if (elevate) {
        QStringList args {QStringLiteral("metadata"), repoDir, workTree, QStringLiteral("--")};
        for (const QByteArray &path : paths) {
            args << QString::fromUtf8(path);
        }
        const CmdResult result = Cmd::runHelper(args);
        Metadata found;
        if ((result.exitCode != 0 && result.exitCode != 1) || !parseMetadata(result.out, &found)) {
            setError(result);
            return false;
        }
        for (auto it = found.cbegin(); it != found.cend(); ++it) {
            out->insert(it.key().startsWith("./") ? it.key().mid(2) : it.key(), it.value());
        }
        return true;
    }
    const QByteArray root = QFile::encodeName(workTree);
    for (const QByteArray &path : paths) {
        QByteArray leaf;
        const int dir = openParent(root, path, &leaf);
        struct stat st {};
        if (dir >= 0 && ::fstatat(dir, leaf.constData(), &st, AT_SYMLINK_NOFOLLOW) == 0) {
            FileMeta meta;
            meta.mode = st.st_mode & 07777;
            meta.uid = st.st_uid;
            meta.gid = st.st_gid;
            meta.type = S_ISDIR(st.st_mode) ? 'd' : S_ISLNK(st.st_mode) ? 'l' : S_ISREG(st.st_mode) ? 'f' : '?';
            out->insert(path, meta);
        }
        if (dir >= 0) {
            ::close(dir);
        }
    }
    return true;
}

// The scan, completed by exact lookups for needed entries it couldn't reach
bool Git::scanMetadataFor(const QSet<QByteArray> &needed, Metadata *out, const QSet<QString> &inaccessible)
{
    if (!scanMetadata(out)) {
        return false;
    }
    QList<QByteArray> missing;
    for (const QByteArray &path : needed) {
        if (path == "." || out->contains(path)) {
            continue;
        }
        // A change scan may already have reported a directory it could not search.
        if (!inaccessible.isEmpty()) {
            const auto ancestors = parents(path);
            if (inaccessible.contains(QStringLiteral("./"))
                || std::any_of(ancestors.cbegin(), ancestors.cend(), [&](const QByteArray &parent) {
                       return inaccessible.contains(QString::fromUtf8(parent) + '/');
                   })) {
                continue;
            }
        }
        missing.append(path);
    }
    std::sort(missing.begin(), missing.end());
    return statPaths(missing, out);
}

// None: the checkpoint has no metadata (made by an older version); Failed: it couldn't be read
Git::MetaStatus Git::readMetadata(const QString &id, Metadata *out)
{
    out->clear();
    const CmdResult result = git({QStringLiteral("notes"), metadataRef, QStringLiteral("show"), id});
    if (result.ok()) {
        // Complete: well-formed, terminated, and covering every entry of the checkpoint
        bool treeOk = false;
        const QHash<QByteArray, char> types = treeTypes(id, {}, &treeOk);
        bool complete = treeOk && parseMetadata(result.out, out) && sameType(*out, ".", 'd');
        for (auto it = types.cbegin(); complete && it != types.cend(); ++it) {
            // every entry recorded, with the type git has for it, below recorded folders
            complete = it.value() == 'g' || sameType(*out, it.key(), it.value());
            for (const QByteArray &parent : parents(it.key())) {
                complete = complete && sameType(*out, parent, 'd');
            }
        }
        if (complete) {
            return MetaStatus::Ok;
        }
        out->clear();
        error = tr("The saved permissions of a checkpoint are damaged.");
        return MetaStatus::Failed;
    }
    if (result.exitCode == 1 && result.err.contains("no note found")) {
        return MetaStatus::None;
    }
    setError(result);
    return MetaStatus::Failed;
}

// Live metadata for the entries of the latest checkpoint (limited to a selection, if any)
bool Git::currentMetadata(const QStringList &selection, Metadata *out, Metadata *previous)
{
    out->clear();
    const CmdResult tree = git({QStringLiteral("ls-tree"), QStringLiteral("-r"), QStringLiteral("-z"),
                                QStringLiteral("--name-only"), QStringLiteral("HEAD")});
    if (!tree.ok()) {
        setError(tree);
        return false;
    }
    QSet<QByteArray> needed;
    for (const QByteArray &path : tree.out.split('\0')) {
        if (!path.isEmpty()) {
            needed.insert(path);
            for (const QByteArray &parent : parents(path)) {
                needed.insert(parent);
            }
        }
    }
    Metadata live;
    if (!scanMetadataFor(needed, &live)) {
        return false;
    }
    QSet<QByteArray> selected;
    for (const QString &path : selection) {
        selected.insert(path.toUtf8());
    }
    auto inSelection = [&](const QByteArray &path) {
        if (selected.isEmpty() || selected.contains(path)) {
            return true;
        }
        for (const QByteArray &parent : parents(path)) {
            if (selected.contains(parent)) {
                return true;
            }
        }
        return false;
    };
    QSet<QByteArray> wanted {QByteArrayLiteral(".")};
    for (const QByteArray &path : tree.out.split('\0')) {
        if (!path.isEmpty()) {
            wanted.insert(path);
            for (const QByteArray &parent : parents(path)) {
                wanted.insert(parent);
            }
        }
    }
    QStringList missing;
    for (const QByteArray &path : std::as_const(wanted)) {
        // Outside a selection, the previous checkpoint's metadata still describes the commit
        if (!inSelection(path) && previous && previous->contains(path)) {
            out->insert(path, previous->value(path));
        } else if (live.contains(path)) {
            out->insert(path, live.value(path));
        } else if (inSelection(path)) {
            missing << QString::fromUtf8(path); // in the checkpoint but couldn't be looked at
        }
    }
    if (!missing.isEmpty()) {
        error = tr("The permissions of some files could not be read:") + '\n' + missing.mid(0, 5).join('\n');
        return false;
    }
    return true;
}

// Has the metadata changed since the latest checkpoint? (A mode change alone is worth a checkpoint.)
bool Git::metadataChanged(const QStringList &selection, bool *changed)
{
    *changed = false;
    Metadata saved;
    const MetaStatus status = readMetadata(QStringLiteral("HEAD"), &saved);
    if (status == MetaStatus::Failed) {
        return false;
    }
    if (status == MetaStatus::None) {
        *changed = true; // no permissions saved yet (older version, or saving them failed): save them now
        return true;
    }
    Metadata now;
    if (!currentMetadata(selection, &now, &saved)) {
        return false;
    }
    *changed = now != saved;
    return true;
}

bool Git::recordMetadata(const QStringList &selection)
{
    if (elevate) {
        const CmdResult result = Cmd::runHelper(QStringList {QStringLiteral("record-metadata"), repoDir, workTree,
                                                             QStringLiteral("--")}
                                                + selection);
        if (!result.ok()) {
            setError(result);
            return false;
        }
        return true;
    }
    return recordMetadataHere(selection);
}

// Writes the note for the latest checkpoint (as the program itself, or as root for the helper)
bool Git::recordMetadataHere(const QStringList &selection)
{
    Metadata previous;
    const CmdResult parent = git({QStringLiteral("rev-parse"), QStringLiteral("-q"), QStringLiteral("--verify"),
                                  QStringLiteral("HEAD^")});
    if (!selection.isEmpty() && parent.ok() && readMetadata(parent.outText(), &previous) == MetaStatus::Failed) {
        return false;
    }
    Metadata meta;
    if (!currentMetadata(selection, &meta, selection.isEmpty() ? nullptr : &previous)) {
        return false;
    }
    QList<QByteArray> paths = meta.keys();
    std::sort(paths.begin(), paths.end());
    QByteArray note;
    for (const QByteArray &path : std::as_const(paths)) {
        note += formatMetadata(path, meta.value(path));
    }
    // Stored as a raw blob, so nothing reformats the NUL-separated records
    const CmdResult blob = git({QStringLiteral("hash-object"), QStringLiteral("-w"), QStringLiteral("--stdin")}, note);
    // Never replaces an existing note: a checkpoint's permissions are written once, when it is made
    const CmdResult added = testFailRecord ? CmdResult {}
                            : blob.ok()    ? git({QStringLiteral("notes"), metadataRef, QStringLiteral("add"),
                                                  QStringLiteral("-C"), blob.outText(), QStringLiteral("HEAD")})
                                           : blob;
    if (!added.ok()) {
        setError(added);
        error = tr("The permissions of the files could not be saved with the checkpoint.") + '\n' + error;
        return false;
    }
    return true;
}

namespace
{
// May this process give an entry this owner and group? (root: any; others: their own uid, and
// groups they belong to)
bool mayOwn(uint uid)
{
    return ::geteuid() == 0 || uid == ::geteuid();
}

bool mayGroup(uint gid)
{
    if (::geteuid() == 0 || gid == ::getegid()) {
        return true;
    }
    gid_t groups[256];
    const int count = ::getgroups(256, groups);
    for (int i = 0; i < count; ++i) {
        if (groups[i] == gid) {
            return true;
        }
    }
    return false;
}

QByteArray sha1(const QByteArray &data)
{
    return QCryptographicHash::hash(data, QCryptographicHash::Sha1);
}

// SHA-1 of everything an open file holds
bool hashOpenFile(int fd, QByteArray *digest)
{
    QCryptographicHash hash(QCryptographicHash::Sha1);
    char buffer[65536];
    for (;;) {
        const ssize_t n = ::read(fd, buffer, sizeof buffer);
        if (n < 0) {
            return false;
        }
        if (n == 0) {
            break;
        }
        hash.addData(QByteArrayView(buffer, n));
    }
    *digest = hash.result();
    return true;
}
} // namespace

bool Git::applyMetadata(const Checkpoint &target, const QString &safetyId, const QStringList &files, bool whole)
{
    if (elevate) {
        const CmdResult result = Cmd::runHelper(QStringList {QStringLiteral("apply-metadata"), repoDir, workTree,
                                                             target.id, safetyId,
                                                             whole ? QStringLiteral("whole") : QStringLiteral("files"),
                                                             QStringLiteral("--")}
                                                + files);
        if (!result.ok()) {
            setError(result);
            return false;
        }
        return true;
    }
    return applyMetadataHere(target.id, safetyId, files, whole);
}

// The entries of a checkpoint (for a pathspec): type 'f' file, 'l' symlink, 'g' nested repository,
// with their git object ids
QHash<QByteArray, char> Git::treeTypes(const QString &id, const QStringList &files, bool *ok,
                                       QHash<QByteArray, QByteArray> *objects)
{
    QStringList args {QStringLiteral("ls-tree"), QStringLiteral("-r"), QStringLiteral("-z"), id, QStringLiteral("--")};
    const CmdResult result = git(args + files);
    *ok = result.ok();
    QHash<QByteArray, char> types;
    for (const QByteArray &entry : result.out.split('\0')) {
        const qsizetype tab = entry.indexOf('\t');
        if (tab > 0) { // "mode type object<TAB>path"
            const QList<QByteArray> fields = entry.left(tab).split(' ');
            const QByteArray path = entry.mid(tab + 1);
            types.insert(path, fields.at(0) == "120000" ? 'l' : fields.at(0) == "160000" ? 'g' : 'f');
            if (objects && fields.size() == 3) {
                objects->insert(path, fields.at(2));
            }
        }
    }
    if (!*ok) {
        setError(result);
    }
    return types;
}

// What a restore will do to permissions and owners: one plan, used both to check before anything
// is written and to apply afterwards.
//  - Restored files and links get the target's recorded metadata; for a target recorded by an older
//    version (no metadata), what they had before (the safety checkpoint); otherwise none.
//  - Folders: on a whole restore all of them and the folder itself; otherwise only folders the
//    restore creates (not folders in the safety checkpoint).
bool Git::buildPlan(const QString &targetId, const QString &safetyId, const QStringList &files, bool whole,
                    QList<PlanEntry> *plan)
{
    plan->clear();
    Metadata target;
    Metadata safety;
    const MetaStatus targetStatus = readMetadata(targetId, &target);
    if (targetStatus == MetaStatus::Failed || readMetadata(safetyId, &safety) == MetaStatus::Failed) {
        return false;
    }
    bool ok = false;
    QHash<QByteArray, QByteArray> objects;
    const QHash<QByteArray, char> types = treeTypes(targetId, files, &ok, &objects);
    if (!ok) {
        return false;
    }
    auto recorded = [&](const QByteArray &path, char type, FileMeta *meta) {
        if (targetStatus == MetaStatus::Ok) {
            if (!sameType(target, path, type)) {
                return false;
            }
            *meta = target.value(path);
        } else if (sameType(safety, path, type)) {
            *meta = safety.value(path);
        } else {
            return false;
        }
        return true;
    };
    QSet<QByteArray> folders;
    for (auto it = types.cbegin(); it != types.cend(); ++it) {
        if (it.value() == 'g') {
            continue;
        }
        for (const QByteArray &parent : parents(it.key())) {
            if (whole || !sameType(safety, parent, 'd')) {
                folders.insert(parent);
            }
        }
        PlanEntry entry {it.key(), it.value(), {}, objects.value(it.key()), false};
        entry.hasMeta = recorded(it.key(), it.value(), &entry.wanted);
        plan->append(entry);
    }
    if (whole || !sameType(safety, ".", 'd')) {
        folders.insert(".");
    }
    QList<QByteArray> folderList(folders.cbegin(), folders.cend());
    std::sort(folderList.begin(), folderList.end(), [](const QByteArray &a, const QByteArray &b) {
        const int depthA = a == "." ? -1 : int(a.count('/'));
        const int depthB = b == "." ? -1 : int(b.count('/'));
        return depthA != depthB ? depthA > depthB : a < b;
    });
    for (const QByteArray &folder : std::as_const(folderList)) {
        PlanEntry entry {folder, 'd', {}, {}, false};
        entry.hasMeta = recorded(folder, 'd', &entry.wanted);
        plan->append(entry); // files and links first, then folders deepest first, the folder itself last
    }
    return true;
}

// The mode an entry should end with: files never get set-ID or sticky bits (the check refuses them)
static uint finalMode(const Git::PlanEntry &entry)
{
    return entry.type == 'd' ? (entry.wanted.mode & 07777) : (entry.wanted.mode & 0777);
}

// ---- The checked plan ---------------------------------------------------------------------------
// The check writes the plan it verified to a private file in the store: who holds the folder's
// lock, the restore (target, safety checkpoint, selection), and for every entry what was found on
// disk (inode identity) and what its contents must be afterwards. Each step needs the plan in the
// state the previous step left: the restore itself only follows its check, and permissions are
// only applied after that restore succeeded, by the same lock holder, once. Any failure, and any
// new check, drops the plan.


// Who the restore belongs to: the lock holder the helper verified (its holder process), or this
// object's current holding of the lock
QString Git::holderToken() const
{
    if (!testLockHolder.isEmpty()) {
        return testLockHolder;
    }
    if (!lockHolder.isEmpty()) {
        return lockHolder;
    }
    return lockDepth > 0 ? acquisition : QString();
}

// A whole-folder restore names no paths; a restore of files names at least one
bool Git::validScope(const QStringList &files, bool whole)
{
    if (whole != files.isEmpty()) {
        error = tr("The restore could not be prepared.");
        return false;
    }
    return true;
}

// The safety checkpoint is still the latest one, and the target is part of the folder's history
bool Git::restoreInProgress(const QString &targetId, const QString &safetyId)
{
    return !safetyId.isEmpty() && headId() == safetyId
           && git({QStringLiteral("merge-base"), QStringLiteral("--is-ancestor"), targetId, QStringLiteral("HEAD")}).ok();
}

QString Git::planPath() const
{
    return repoDir + QStringLiteral("/file-rewind-plan");
}

bool Git::savePlan(const QString &targetId, const QString &safetyId, const QStringList &files, bool whole,
                   PlanState state, const QList<PlanEntry> &plan)
{
    const QString holder = holderToken();
    if (holder.isEmpty()) {
        error = tr("The restore could not be prepared.");
        return false;
    }
    QByteArray data;
    QDataStream out(&data, QIODevice::WriteOnly);
    out << QStringLiteral("file-rewind-plan-3") << holder << qint8(state)
        << qint8(objectHash == QCryptographicHash::Sha256 ? 2 : 1) << targetId << safetyId << files << whole
        << qint64(plan.size());
    for (const PlanEntry &entry : plan) {
        out << entry.path << qint8(entry.type) << entry.hasMeta << entry.wanted.mode << entry.wanted.uid
            << entry.wanted.gid << qint8(entry.wanted.type) << entry.object << entry.existed << entry.rewritten
            << quint64(entry.dev) << quint64(entry.ino) << entry.expectBlob << entry.expected;
    }
    QSaveFile file(planPath());
    const mode_t previous = ::umask(077);
    const bool ok = file.open(QIODevice::WriteOnly) && file.write(data) == data.size() && file.commit();
    ::umask(previous);
    if (!ok) {
        error = tr("The restore could not be prepared.");
    }
    return ok;
}

bool Git::loadPlan(const QString &targetId, const QString &safetyId, const QStringList &files, bool whole,
                   PlanState state, QList<PlanEntry> *plan)
{
    plan->clear();
    // Claimed first: of two attempts only one can rename it, and once read it is gone
    const QByteArray claimed = QFile::encodeName(planPath() + QStringLiteral(".claimed-") + newAcquisition().mid(5));
    if (::rename(QFile::encodeName(planPath()).constData(), claimed.constData()) != 0) {
        error = tr("Only a restore that was checked first can be done.");
        return false;
    }
    const int fd = ::open(claimed.constData(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    struct stat st {};
    const bool own = fd >= 0 && ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == ::geteuid()
                     && (st.st_mode & 077) == 0;
    QFile file;
    const bool read = own && file.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle);
    if (fd >= 0 && !read) {
        ::close(fd);
    }
    const QByteArray data = read ? file.readAll() : QByteArray();
    file.close();
    if (::unlink(claimed.constData()) != 0 || !read) {
        error = tr("Only a restore that was checked first can be done.");
        return false;
    }
    QDataStream in(data);
    QString magic;
    QString holder;
    qint8 planState = 0;
    qint8 format = 0;
    QString target;
    QString safety;
    QStringList selection;
    bool scope = false;
    qint64 count = 0;
    in >> magic >> holder >> planState >> format >> target >> safety >> selection >> scope >> count;
    objectHash = format == 2 ? QCryptographicHash::Sha256 : QCryptographicHash::Sha1;
    const QString me = holderToken();
    if (magic != QLatin1String("file-rewind-plan-3") || me.isEmpty() || holder != me || planState != qint8(state)
        || (format != 1 && format != 2)
        || target != targetId || safety != safetyId || selection != files || scope != whole || count < 0) {
        error = tr("Permissions can only be applied by a restore that was checked first.");
        return false;
    }
    for (qint64 i = 0; i < count && in.status() == QDataStream::Ok; ++i) {
        PlanEntry entry;
        qint8 type = 0;
        qint8 metaType = 0;
        quint64 dev = 0;
        quint64 ino = 0;
        in >> entry.path >> type >> entry.hasMeta >> entry.wanted.mode >> entry.wanted.uid >> entry.wanted.gid
            >> metaType >> entry.object >> entry.existed >> entry.rewritten >> dev >> ino >> entry.expectBlob
            >> entry.expected;
        entry.type = char(type);
        entry.wanted.type = char(metaType);
        entry.dev = dev_t(dev);
        entry.ino = ino_t(ino);
        plan->append(entry);
    }
    if (in.status() != QDataStream::Ok || plan->size() != count) {
        error = tr("Permissions can only be applied by a restore that was checked first.");
        return false;
    }
    return true;
}

bool Git::removePlan()
{
    return ::unlink(QFile::encodeName(planPath()).constData()) == 0 || errno == ENOENT;
}

// Contents check: as a git blob id when git stores the bytes unchanged, otherwise the SHA-1 of the
// bytes git writes for that path (its content filters applied), read with one git call per file
bool Git::expectedContents(QList<PlanEntry> *plan)
{
    const CmdResult format = git({QStringLiteral("rev-parse"), QStringLiteral("--show-object-format")});
    if (format.outText() == QLatin1String("sha1")) {
        objectHash = QCryptographicHash::Sha1;
    } else if (format.outText() == QLatin1String("sha256")) {
        objectHash = QCryptographicHash::Sha256;
    } else {
        error = tr("The checkpoints of this folder are stored in a format File Rewind can't check.");
        return false;
    }
    QByteArray request;
    for (const PlanEntry &entry : std::as_const(*plan)) {
        if (entry.hasMeta && entry.type == 'f') {
            request += entry.path + '\0';
        }
    }
    QSet<QByteArray> converted;
    bool convertAll = false;
    if (!request.isEmpty()) {
        const CmdResult attrs = git({QStringLiteral("check-attr"), QStringLiteral("-z"), QStringLiteral("--stdin"),
                                     QStringLiteral("text"), QStringLiteral("eol"), QStringLiteral("crlf"),
                                     QStringLiteral("filter"), QStringLiteral("ident"),
                                     QStringLiteral("working-tree-encoding")},
                                    request);
        if (!attrs.ok()) {
            setError(attrs);
            return false;
        }
        const QList<QByteArray> fields = attrs.out.split('\0'); // path, attribute, value
        for (qsizetype i = 0; i + 2 < fields.size(); i += 3) {
            if (fields.at(i + 2) != "unspecified") {
                converted.insert(fields.at(i));
            }
        }
        for (const QString &key : {QStringLiteral("core.autocrlf"), QStringLiteral("core.eol")}) {
            const CmdResult value = git({QStringLiteral("config"), QStringLiteral("--get"), key});
            const QString text = value.outText();
            convertAll = convertAll || (value.ok() && !text.isEmpty() && text != QLatin1String("false"));
        }
    }
    for (PlanEntry &entry : *plan) {
        if (!entry.hasMeta || entry.type == 'd') {
            continue;
        }
        if (entry.type == 'l' || (!convertAll && !converted.contains(entry.path))) {
            entry.expectBlob = true; // the bytes on disk are the blob's: compare blob ids
            entry.expected = entry.object;
            continue;
        }
        const CmdResult rendered = git({QStringLiteral("cat-file"), QStringLiteral("--filters"),
                                        QStringLiteral("--path=") + QString::fromUtf8(entry.path),
                                        QString::fromLatin1(entry.object)});
        if (!rendered.ok()) {
            setError(rendered);
            return false;
        }
        entry.expectBlob = false;
        entry.expected = sha1(rendered.out);
    }
    return true;
}

// Does an opened file (or a link's target) hold what the plan expects?
static bool holdsExpected(int fd, const Git::PlanEntry &entry, QCryptographicHash::Algorithm objectHash)
{
    if (entry.type == 'l') {
        char target[4096];
        const ssize_t n = ::readlinkat(fd, "", target, sizeof target);
        return n >= 0
               && QCryptographicHash::hash("blob " + QByteArray::number(qint64(n)) + '\0' + QByteArray(target, n),
                                           objectHash)
                          .toHex()
                      == entry.expected;
    }
    struct stat st {};
    if (::fstat(fd, &st) != 0) {
        return false;
    }
    // a blob id (in the store's object format), or our own SHA-1 of the bytes git writes
    QCryptographicHash hash(entry.expectBlob ? objectHash : QCryptographicHash::Sha1);
    if (entry.expectBlob) {
        hash.addData("blob " + QByteArray::number(qint64(st.st_size)) + '\0');
    }
    char buffer[65536];
    qint64 total = 0;
    for (;;) {
        const ssize_t n = ::read(fd, buffer, sizeof buffer);
        if (n < 0) {
            return false;
        }
        if (n == 0) {
            break;
        }
        total += n;
        hash.addData(QByteArrayView(buffer, n));
    }
    return (!entry.expectBlob || total == st.st_size)
           && (entry.expectBlob ? hash.result().toHex() == entry.expected : hash.result() == entry.expected);
}

// After the restore: put the checked plan's metadata on the restored entries. Entries already
// right are not touched. Existing entries must still be the very objects the check saw; files and
// links must hold exactly the checkpoint's contents. Owner and group are set before the mode.
bool Git::applyMetadataHere(const QString &targetId, const QString &safetyId, const QStringList &files, bool whole)
{
    warning.clear();
    if (testFailMetadata) {
        error = QStringLiteral("test: applying permissions failed");
        return false;
    }
    QList<PlanEntry> plan;
    const bool inProgress = validScope(files, whole)
                            && loadPlan(targetId, safetyId, files, whole, PlanState::Restored, &plan) // used once
                            && restoreInProgress(targetId, safetyId);
    if (!inProgress) {
        if (error.isEmpty()) {
            error = tr("Permissions can only be applied by the restore that is in progress.");
        }
        return false;
    }

    const QByteArray root = QFile::encodeName(workTree);
    QStringList problems;
    for (const PlanEntry &entry : std::as_const(plan)) {
        if (!entry.hasMeta) {
            continue; // nothing recorded: stays as created (private, owned by whoever restored it)
        }
        const uint mode = finalMode(entry);
        QByteArray leaf;
        const int dir = entry.path == "." ? -1 : openParent(root, entry.path, &leaf);
        struct stat st {};
        const bool found = entry.path == "." ? ::lstat(root.constData(), &st) == 0
                                             : dir >= 0 && ::fstatat(dir, leaf.constData(), &st, AT_SYMLINK_NOFOLLOW) == 0;
        const bool rightType = found
                               && (entry.type == 'd' ? S_ISDIR(st.st_mode)
                                   : entry.type == 'l' ? S_ISLNK(st.st_mode)
                                                       : S_ISREG(st.st_mode));
        // The very object the restore left there (recorded right after git wrote it)
        const bool sameObject = st.st_dev == entry.dev && st.st_ino == entry.ino;
        const bool uidRight = st.st_uid == entry.wanted.uid;
        const bool gidRight = st.st_gid == entry.wanted.gid;
        const bool modeRight = entry.type == 'l' || (st.st_mode & 07777) == mode;
        bool done = rightType && sameObject && uidRight && gidRight && modeRight; // already right
        if (rightType && sameObject && !done) {
            const int flags = entry.type == 'l'   ? (O_PATH | O_NOFOLLOW | O_CLOEXEC)
                              : entry.type == 'd' ? (O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)
                                                  : (O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
            const int fd = entry.path == "." ? ::open(root.constData(), flags) : ::openat(dir, leaf.constData(), flags);
            struct stat opened {};
            bool same = fd >= 0 && ::fstat(fd, &opened) == 0 && opened.st_dev == st.st_dev && opened.st_ino == st.st_ino
                        && (entry.type == 'd' || opened.st_nlink == 1); // no other names share the change
            if (same && entry.type != 'd') {
                same = holdsExpected(fd, entry, objectHash);
            }
            bool owned = uidRight && gidRight;
            if (same && !owned) {
                const uid_t uid = uidRight ? uid_t(-1) : entry.wanted.uid;
                const gid_t gid = gidRight ? gid_t(-1) : entry.wanted.gid;
                owned = entry.type == 'l' ? ::fchownat(fd, "", uid, gid, AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW) == 0
                                          : ::fchown(fd, uid, gid) == 0;
            }
            // (a changed owner clears set-ID bits, so the mode is set again after it)
            done = same && owned && (entry.type == 'l' || (modeRight && uidRight && gidRight) || ::fchmod(fd, mode) == 0);
            // What the object really has now (the system may quietly drop a set-group-ID bit)
            struct stat after {};
            done = done && ::fstat(fd, &after) == 0 && after.st_uid == entry.wanted.uid
                   && after.st_gid == entry.wanted.gid && (entry.type == 'l' || (after.st_mode & 07777) == mode);
            if (fd >= 0) {
                ::close(fd);
            }
        }
        if (dir >= 0) {
            ::close(dir);
        }
        if (!done) {
            problems << (entry.path == "." ? workTree : QString::fromUtf8(entry.path));
        }
    }
    if (!problems.isEmpty()) {
        error = tr("The permissions of some restored files could not be set:") + '\n' + problems.mid(0, 5).join('\n');
        return false;
    }
    return true;
}

bool Git::checkPrivateCreation(const QString &targetId, const QString &safetyId, const QStringList &files, bool whole)
{
    if (elevate) {
        const CmdResult result = Cmd::runHelper(QStringList {QStringLiteral("check-restore"), repoDir, workTree,
                                                             targetId, safetyId,
                                                             whole ? QStringLiteral("whole") : QStringLiteral("files"),
                                                             QStringLiteral("--")}
                                                + files);
        if (!result.ok()) {
            setError(result);
            return false;
        }
        return true;
    }
    return checkPrivateCreationHere(targetId, safetyId, files, whole);
}

// Before anything is written (also before a deleted folder is recreated), refuse a restore whose
// plan can't be carried out exactly, then save the plan for the apply:
// - set-user/group-ID or sticky bits on a file,
// - for each entry, each change it needs, checked on its own: a different owner (root only), a
//   different group (a group the process belongs to, on an entry it owns), a different mode (on an
//   entry it owns), and reading an existing file to verify it,
// - anything created in a folder with a default ACL (the ACL, not the private umask, would decide
//   who can read or write it until its permissions are set), or whose ACL can't be read,
// - contents that can't be rendered for verifying.
bool Git::checkPrivateCreationHere(const QString &targetId, const QString &safetyId, const QStringList &files,
                                   bool whole)
{
    if (!validScope(files, whole)) {
        return false;
    }
    if (!removePlan() || holderToken().isEmpty() || !restoreInProgress(targetId, safetyId)) {
        error = tr("The restore could not be prepared.");
        return false;
    }
    const Presence state = folderState();
    if (state == Presence::Unavailable) {
        return false;
    }
    // Rules for how files are stored (.gitattributes) decide what git writes, and so what the
    // restored files are checked against: a restore that changes them is refused. For a deleted
    // folder, every rule file of the checkpoint would be created.
    {
        QList<QByteArray> touched;
        if (state == Presence::Present) {
            QStringList args {QStringLiteral("diff"), QStringLiteral("--cached"), QStringLiteral("--name-only"),
                              QStringLiteral("-z"), QStringLiteral("--no-renames"), targetId, QStringLiteral("--")};
            const CmdResult rules = git(args + files);
            if (!rules.ok()) {
                setError(rules);
                return false;
            }
            touched = rules.out.split('\0');
        } else {
            bool ok = false;
            touched = treeTypes(targetId, files, &ok).keys();
            if (!ok) {
                return false;
            }
        }
        QStringList changedRules;
        for (const QByteArray &path : std::as_const(touched)) {
            if (path == ".gitattributes" || path.endsWith("/.gitattributes")) {
                changedRules << QString::fromUtf8(path);
            }
        }
        if (!changedRules.isEmpty()) {
            error = tr("Nothing was restored, because the restore would change git's rules for storing files "
                       "(.gitattributes). Restore the other files without them:")
                    + '\n' + changedRules.mid(0, 5).join('\n');
            return false;
        }
    }
    QList<PlanEntry> plan;
    if (!buildPlan(targetId, safetyId, files, whole, &plan) || !expectedContents(&plan)) {
        return false;
    }
    // Where the store says symlinks aren't supported, git writes a link as a small file instead
    const CmdResult symlinks = git({QStringLiteral("config"), QStringLiteral("--type=bool"), QStringLiteral("--get"),
                                    QStringLiteral("core.symlinks")});
    if (!symlinks.ok() && symlinks.exitCode != 1) { // 1: not set (links are made)
        setError(symlinks);
        return false;
    }
    const bool makesLinks = symlinks.outText() != QLatin1String("false");
    // Which restored files git will rewrite (contents differ from the target's, or missing)
    QSet<QByteArray> rewritten;
    if (state == Presence::Present) {
        QStringList args {QStringLiteral("diff"), QStringLiteral("--name-only"), QStringLiteral("-z"),
                          QStringLiteral("--no-renames"), targetId, QStringLiteral("--")};
        const CmdResult diff = git(args + files);
        if (!diff.ok()) {
            setError(diff);
            return false;
        }
        for (const QByteArray &path : diff.out.split('\0')) {
            rewritten.insert(path);
        }
    }
    const QByteArray root = QFile::encodeName(workTree);
    QHash<QByteArray, int> aclCache; // 1 has a default ACL, 0 none, -1 couldn't tell
    auto defaultAcl = [&](const QByteArray &absolute) {
        if (!aclCache.contains(absolute)) {
            int state = 0;
            if (::lgetxattr(absolute.constData(), "system.posix_acl_default", nullptr, 0) > 0) {
                state = 1;
            } else if (errno != ENODATA && errno != ENOTSUP && errno != EOPNOTSUPP) {
                state = -1;
            }
            aclCache.insert(absolute, state);
        }
        return aclCache.value(absolute);
    };
    // The folder an entry is created in: the deepest existing real folder on its way (an existing
    // file or symlink is replaced by a folder made in its parent); for a deleted protected folder,
    // the deepest existing folder above it
    auto creationParent = [&](const QByteArray &path) {
        struct stat st {};
        if (::lstat(root.constData(), &st) != 0 || !S_ISDIR(st.st_mode)) {
            return QFile::encodeName(existingAncestor(workTree));
        }
        QByteArray parent = root;
        for (const QByteArray &folder : parents(path)) {
            if (::lstat((root + '/' + folder).constData(), &st) != 0 || !S_ISDIR(st.st_mode)) {
                break;
            }
            parent = root + '/' + folder;
        }
        return parent;
    };

    QStringList refused;
    auto refuse = [&](const PlanEntry &entry, const QString &why) {
        refused << why.arg(entry.path == "." ? workTree : QString::fromUtf8(entry.path));
    };
    const uid_t me = ::geteuid();
    for (PlanEntry &entry : plan) {
        struct stat st {};
        QByteArray leaf;
        const int dir = entry.path == "." ? -1 : openParent(root, entry.path, &leaf);
        const bool exists = entry.path == "." ? ::lstat(root.constData(), &st) == 0
                                              : dir >= 0 && ::fstatat(dir, leaf.constData(), &st, AT_SYMLINK_NOFOLLOW) == 0;
        if (dir >= 0) {
            ::close(dir);
        }
        entry.existed = exists && (entry.type == 'd' ? S_ISDIR(st.st_mode)
                                   : entry.type == 'l' ? S_ISLNK(st.st_mode)
                                                       : S_ISREG(st.st_mode));
        // An empty parent can exist even though the safety tree has no entry below it.
        if (!whole && entry.type == 'd' && entry.existed) {
            entry.hasMeta = false;
        }
        entry.rewritten = entry.type != 'd' && (!entry.existed || rewritten.contains(entry.path));
        entry.dev = st.st_dev;
        entry.ino = st.st_ino;
        const bool created = entry.type == 'd' ? !entry.existed : entry.rewritten;
        if (created && entry.type == 'l' && !makesLinks) {
            refuse(entry, tr("%1: is a symbolic link, which this checkpoint store would restore as a plain file"));
            continue;
        }
        if (created) {
            const int acl = defaultAcl(entry.path == "." ? creationParent(".") : creationParent(entry.path));
            if (acl != 0) {
                refuse(entry, acl < 0 ? tr("%1: its folder's access rules could not be read")
                                      : tr("%1: its folder gives new files extra access (a default ACL)"));
                continue;
            }
        }
        if (!entry.hasMeta) {
            continue;
        }
        if (entry.type == 'f' && (entry.wanted.mode & 07000)) {
            refuse(entry, tr("%1: special permissions (set-ID or sticky) can't be restored on a file"));
            continue;
        }
        // Who owns it when the permissions are applied: this process for anything (re)created
        const uid_t owner = created ? me : st.st_uid;
        const gid_t group = created ? ::getegid() : st.st_gid;
        const bool uidChange = owner != entry.wanted.uid;
        const bool gidChange = group != entry.wanted.gid;
        const bool modeChange = created || (entry.type != 'l' && (st.st_mode & 07777) != finalMode(entry));
        if (uidChange && me != 0) {
            refuse(entry, tr("%1: its owner can't be restored"));
        } else if (gidChange && (!mayGroup(entry.wanted.gid) || (me != 0 && owner != me))) {
            refuse(entry, tr("%1: its group can't be restored"));
        } else if (modeChange && entry.type != 'l' && me != 0 && entry.wanted.uid != me) {
            refuse(entry, tr("%1: its permissions can't be changed"));
        } else if (modeChange && entry.type == 'd' && (entry.wanted.mode & S_ISGID) && !mayGroup(entry.wanted.gid)) {
            // only a member of the folder's group can set it (otherwise the system silently drops it)
            refuse(entry, tr("%1: its group can't be restored"));
        } else if (!created && entry.type != 'd' && (uidChange || gidChange || modeChange) && st.st_nlink != 1) {
            // other names (hard links) for the same file would get the same owner and permissions
            refuse(entry, tr("%1: has other names (hard links), so its permissions can't be changed on their own"));
        } else if (!created && entry.type != 'd' && (uidChange || gidChange || modeChange)
                   && !checkUnchanged(&entry, st)) {
            // git leaves it in place: what it holds now must be the checkpoint's contents
            refuse(entry, tr("%1: can't be checked before its permissions are changed"));
        } else if (!created && entry.type == 'd' && (uidChange || gidChange || modeChange) && me != 0
                   && ::access((entry.path == "." ? root : root + '/' + entry.path).constData(), R_OK | X_OK) != 0) {
            refuse(entry, tr("%1: its permissions can't be changed"));
        }
    }
    if (!refused.isEmpty()) {
        error = tr("Nothing was restored, because some files could not be put back exactly as they were:")
                + '\n' + refused.mid(0, 5).join('\n');
        return false;
    }
    return savePlan(targetId, safetyId, files, whole, PlanState::Checked, plan);
}

// For a file or link git will leave in place: does it hold the checkpoint's contents? Its bytes are
// read through the opened object (the one the check found); when git converts this path's
// contents, they must clean to the checkpoint's blob, and then exactly these bytes are expected.
bool Git::checkUnchanged(PlanEntry *entry, const struct stat &found)
{
    QByteArray leaf;
    const QByteArray root = QFile::encodeName(workTree);
    const int dir = openParent(root, entry->path, &leaf);
    const int fd = dir < 0 ? -1
                           : ::openat(dir, leaf.constData(),
                                      entry->type == 'l' ? (O_PATH | O_NOFOLLOW | O_CLOEXEC)
                                                         : (O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (dir >= 0) {
        ::close(dir);
    }
    struct stat st {};
    bool ok = fd >= 0 && ::fstat(fd, &st) == 0 && st.st_dev == found.st_dev && st.st_ino == found.st_ino
              && st.st_nlink == 1;
    if (ok && (entry->type == 'l' || entry->expectBlob)) {
        ok = holdsExpected(fd, *entry, objectHash);
    } else if (ok) {
        QByteArray bytes;
        char buffer[65536];
        for (;;) {
            const ssize_t n = ::read(fd, buffer, sizeof buffer);
            if (n <= 0) {
                ok = n == 0;
                break;
            }
            bytes.append(buffer, n);
        }
        if (ok) {
            const CmdResult cleaned = git({QStringLiteral("hash-object"), QStringLiteral("--stdin"),
                                           QStringLiteral("--path=") + QString::fromUtf8(entry->path)},
                                          bytes);
            ok = cleaned.ok() && cleaned.out.trimmed() == entry->object;
            entry->expected = sha1(bytes);
        }
    }
    if (fd >= 0) {
        ::close(fd);
    }
    return ok;
}

bool Git::restoreCheckout(const QString &targetId, const QString &safetyId, const QStringList &files, bool whole)
{
    if (elevate) {
        const CmdResult result = Cmd::runHelper(QStringList {QStringLiteral("restore"), repoDir, workTree, targetId,
                                                             safetyId,
                                                             whole ? QStringLiteral("whole") : QStringLiteral("files"),
                                                             QStringLiteral("--")}
                                                + files);
        if (!result.ok()) {
            setError(result);
            return false;
        }
        return true;
    }
    return restoreCheckoutHere(targetId, safetyId, files, whole);
}

// The restore itself (git writes the checkpoint's files, private at first): only the one the check
// just approved, by the same lock holder. On success the plan is kept for applying permissions;
// otherwise it is dropped.
bool Git::restoreCheckoutHere(const QString &targetId, const QString &safetyId, const QStringList &files, bool whole)
{
    QList<PlanEntry> plan;
    const bool checked = validScope(files, whole)
                         && loadPlan(targetId, safetyId, files, whole, PlanState::Checked, &plan) // used once
                         && restoreInProgress(targetId, safetyId);
    if (!checked) {
        error = tr("Only a restore that was checked first can be done.");
        return false;
    }
    // Git rejects "." when neither side has files. A root-only plan can also
    // represent gitlinks, and a nonempty index still needs its removals.
    bool metadataOnly = false;
    if (whole && plan.size() == 1 && plan.first().path == ".") {
        const CmdResult tree = git({QStringLiteral("ls-tree"), QStringLiteral("-z"), targetId});
        if (!tree.ok()) {
            setError(tree);
            return false;
        }
        if (tree.out.isEmpty()) {
            const CmdResult index = git({QStringLiteral("ls-files"), QStringLiteral("-z"), QStringLiteral("--cached")});
            if (!index.ok()) {
                setError(index);
                return false;
            }
            metadataOnly = index.out.isEmpty();
        }
    }
    if (!metadataOnly) {
        QStringList args {QStringLiteral("restore"), QStringLiteral("--source=") + targetId, QStringLiteral("--staged"),
                          QStringLiteral("--worktree"), QStringLiteral("--")};
        args += whole ? QStringList {QStringLiteral(".")} : files; // files the checkpoint lacks are removed
        const CmdResult restored = privately([&] { return git(args); });
        if (!restored.ok()) {
            setError(restored);
            return false;
        }
    }
    // What git left, by identity: permissions are only ever given to these objects. Entries the
    // check found and git keeps must still be those; everything must be there, of its type.
    const QByteArray root = QFile::encodeName(workTree);
    QStringList problems;
    for (PlanEntry &entry : plan) {
        if (!entry.hasMeta) {
            continue;
        }
        QByteArray leaf;
        const int dir = entry.path == "." ? -1 : openParent(root, entry.path, &leaf);
        struct stat st {};
        const bool found = entry.path == "." ? ::lstat(root.constData(), &st) == 0
                                             : dir >= 0 && ::fstatat(dir, leaf.constData(), &st, AT_SYMLINK_NOFOLLOW) == 0;
        if (dir >= 0) {
            ::close(dir);
        }
        const bool rightType = found
                               && (entry.type == 'd' ? S_ISDIR(st.st_mode)
                                   : entry.type == 'l' ? S_ISLNK(st.st_mode)
                                                       : S_ISREG(st.st_mode));
        // Entries the plan expects git to keep must still be the objects the check verified
        const bool kept = entry.existed && (entry.type == 'd' || !entry.rewritten);
        if (!rightType || (kept && (st.st_dev != entry.dev || st.st_ino != entry.ino))) {
            problems << (entry.path == "." ? workTree : QString::fromUtf8(entry.path));
            continue;
        }
        entry.dev = st.st_dev;
        entry.ino = st.st_ino;
    }
    if (!problems.isEmpty()) {
        error = tr("The permissions of some restored files could not be set:") + '\n' + problems.mid(0, 5).join('\n');
        return false;
    }
    return savePlan(targetId, safetyId, files, whole, PlanState::Restored, plan);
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
    // Only a real folder of this user's own (root: root's), never through a symlink; the user's
    // own is made private first (older versions left it readable by everyone)
    const int rootFd = openOwnFolder(QFile::encodeName(root));
    const bool usable = rootFd >= 0 && (Cmd::isRoot() || makePrivate(rootFd));
    if (!usable) {
        if (rootFd >= 0) {
            ::close(rootFd);
        }
        return folders;
    }
    // Stores of hidden folders have hidden names too ("…/.config" -> ".config-<hash>.git")
    QDirIterator it(root, {QStringLiteral("*.git")},
                    QDir::Dirs | QDir::Hidden | QDir::NoSymLinks | QDir::NoDotAndDotDot);
    while (it.hasNext()) {
        it.next();
        // A store of this program: a folder of this user's own, whose own regular config file binds
        // it to a folder whose store has exactly this name. Only then is it made private.
        const int repoFd = openOwnFolder(QFile::encodeName(it.fileName()), rootFd); // in that very root
        if (repoFd < 0) {
            continue;
        }
        QByteArray config;
        const int configFd = ::openat(repoFd, "config", O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        struct stat st {};
        if (configFd >= 0 && ::fstat(configFd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == ::getuid()) {
            char buffer[65536];
            for (;;) { // all of it, every read checked
                const ssize_t n = ::read(configFd, buffer, sizeof buffer);
                if (n <= 0) {
                    if (n < 0) {
                        config.clear();
                    }
                    break;
                }
                config.append(buffer, n);
            }
        }
        if (configFd >= 0) {
            ::close(configFd);
        }
        const CmdResult result
            = config.isEmpty() ? CmdResult {}
                               : Cmd::run(gitProgram(), {QStringLiteral("config"), QStringLiteral("--file"),
                                                         QStringLiteral("-"), QStringLiteral("-z"),
                                                         QStringLiteral("--get"), configKey},
                                          config);
        const QString folder = result.ok() && result.out.endsWith('\0') ? QString::fromUtf8(result.out.chopped(1))
                                                                        : QString();
        if (!folder.isEmpty() && storeName(folder) == it.fileName() && (Cmd::isRoot() || makePrivate(repoFd))) {
            folders << folder;
        }
        ::close(repoFd);
    }
    ::close(rootFd);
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

Git::Result Git::autoCheckpoint(const QString &folder, const QString &store, QString *message, bool *incomplete)
{
    if (incomplete) {
        *incomplete = false;
    }
    *message = folderEligibilityError(folder);
    if (!message->isEmpty()) {
        return Result::Failed;
    }
    Git git(folder);
    if (git.elevate && git.storeNeedsInspection && git.folderState() == Presence::Unavailable) {
        *message = git.lastError();
        return Result::Failed;
    }
    if (!store.isEmpty() && git.gitDir() != store) {
        *message = tr("The folder %1 no longer uses the checkpoints the job was made for.").arg(folder);
        return Result::Failed;
    }
    if (git.rootMode && store.isEmpty()) {
        *message = tr("Scheduled checkpoints run by the administrator must name their store (--store).");
        return Result::Failed;
    }
    // A job already dispatched when its schedule is removed must not recreate a deleted store.
    git.requireExistingStore = !store.isEmpty();
    const Result result = git.createCheckpoint(tr("Automatic checkpoint"), Checkpoint::Kind::Scheduled);
    // What went wrong, or what was left out (unreadable files and folders, separate projects)
    QStringList parts;
    if (result == Result::Partial) {
        parts << tr("A checkpoint of %1 was saved, but not everything in it:").arg(folder);
    } else if (result == Result::NothingToSave && git.incomplete()) {
        parts << tr("No new checkpoint of %1 was needed, but not everything in it could be saved:").arg(folder);
    }
    if (result == Result::Failed || git.incomplete()) {
        parts << git.lastError() << git.lastWarning();
    }
    parts.removeAll(QString());
    *message = parts.join(QStringLiteral("\n\n"));
    if (incomplete) {
        *incomplete = result != Result::Failed && git.incomplete();
    }
    return result;
}

QString Git::displayLabel(const Checkpoint &checkpoint)
{
    return checkpoint.label.isEmpty() ? tr("Checkpoint") : checkpoint.label;
}
