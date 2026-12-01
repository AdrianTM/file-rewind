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
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QLocale>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QSysInfo>

#include <algorithm>
#include <pwd.h>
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

QString Git::userStoreRoot()
{
    return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + QStringLiteral("/restore-gui");
}

QString Git::systemStoreRoot()
{
    return QStringLiteral("/var/lib/restore-gui");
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

    // Folders with checkpoints from older versions keep them inside the folder
    if (QFileInfo(workTree + QStringLiteral("/.git")).isDir()) {
        storageMode = Storage::InFolder;
        repoDir = workTree + QStringLiteral("/.git");
        elevate = !Cmd::isRoot() && !QFileInfo(workTree).isWritable();
        return;
    }

    storageMode = Storage::Central;
    const QString userRepo = userStoreRoot() + '/' + storeName(workTree);
    const bool writable = QFileInfo(existingAncestor(workTree)).isWritable();
    if (!Cmd::isRoot() && (writable || QFileInfo(userRepo).isDir())) {
        repoDir = userRepo;
        elevate = false;
    } else {
        // System folders: kept by root in a private (0700) store
        repoDir = systemStoreRoot() + '/' + storeName(workTree);
        elevate = !Cmd::isRoot();
    }
}

bool Git::folderExists() const
{
    return QFileInfo(workTree).isDir();
}

CmdResult Git::git(const QStringList &args, const QByteArray &input)
{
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
    const CmdResult result = Cmd::run(gitProgram(), fullArgs, elevate, input);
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

    const QString storeRoot = QFileInfo(repoDir).path();
    if (elevate) {
        const CmdResult result = Cmd::run(QStringLiteral("/bin/mkdir"),
                                          {QStringLiteral("-p"), QStringLiteral("-m"), QStringLiteral("0700"),
                                           QStringLiteral("--"), storeRoot},
                                          true);
        if (!result.ok()) {
            setError(result);
            return false;
        }
    } else if (!QDir().mkpath(storeRoot)) {
        error = tr("Could not create the folder %1").arg(storeRoot);
        return false;
    } else if (storeRoot == systemStoreRoot()) {
        QFile::setPermissions(storeRoot, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    }

    CmdResult result = git({QStringLiteral("init"), QStringLiteral("-q")});
    if (!result.ok()) {
        setError(result);
        return false;
    }
    git({QStringLiteral("config"), configKey, workTree});

    // Never put checkpoint stores inside checkpoints (e.g. when protecting the home folder)
    QString excludes = defaultExcludes;
    for (const QString &root : {userStoreRoot(), systemStoreRoot()}) {
        if (root.startsWith(workTree + '/')) {
            excludes += root.mid(workTree.length()) + QStringLiteral("/\n");
        }
    }
    const QString excludeFile = repoDir + QStringLiteral("/info/exclude");
    if (elevate) {
        Cmd::run(QStringLiteral("/bin/sh"),
                 {QStringLiteral("-c"), QStringLiteral("mkdir -p \"$(dirname \"$1\")\" && cat > \"$1\""),
                  QStringLiteral("sh"), excludeFile},
                 true, excludes.toUtf8());
    } else {
        QDir().mkpath(QFileInfo(excludeFile).path());
        QFile file(excludeFile);
        if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            file.write(excludes.toUtf8());
        }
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
            // A restore must never run unless everything it may overwrite is saved first. The strict
            // "git add" wrote nothing, so the index (which may hold the user's own staged work in an
            // in-folder repository) is left exactly as it was.
            error = tr("Some of your current files could not be saved first, so nothing was restored.") + "\n\n"
                    + error;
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
    if (!folderExists()) {
        // The folder was deleted or moved: recreate it so the checkpoint can be put back
        const bool made = elevate ? Cmd::run(QStringLiteral("/bin/mkdir"), {QStringLiteral("-p"), QStringLiteral("--"), workTree},
                                             true)
                                        .ok()
                                  : QDir().mkpath(workTree);
        if (!made) {
            error = tr("Could not create the folder %1").arg(workTree);
            return false;
        }
    }

    if (createCheckpoint(tr("Before restoring to ‘%1’").arg(referenceName(target)), Checkpoint::Kind::Safety)
        == Result::Failed) {
        return false;
    }
    if (safetyId) {
        *safetyId = headId();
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

bool Git::restoreFiles(const Checkpoint &target, const QStringList &files, QString *safetyId)
{
    error.clear();
    if (files.isEmpty()) {
        return true;
    }
    if (createCheckpoint(tr("Before restoring files from ‘%1’").arg(referenceName(target)), Checkpoint::Kind::Safety)
        == Result::Failed) {
        return false;
    }
    if (safetyId) {
        *safetyId = headId();
    }

    // Files that did not exist in the checkpoint are removed by git restore
    QStringList args {QStringLiteral("restore"), QStringLiteral("--source=") + target.id, QStringLiteral("--staged"),
                      QStringLiteral("--worktree"), QStringLiteral("--")};
    args += files;
    const CmdResult restored = git(args);
    if (!restored.ok()) {
        setError(restored);
        return false;
    }
    const QString label = files.size() == 1
                              ? tr("Restored %1 from ‘%2’").arg(QFileInfo(files.first()).fileName(), referenceName(target))
                              : tr("Restored %n file(s) from ‘%1’", nullptr, int(files.size())).arg(referenceName(target));
    // git restore already staged the files (and removed the ones that did not exist then);
    // "git add" would fail on those removed paths, so commit just these paths directly
    QStringList commitArgs {QStringLiteral("commit"), QStringLiteral("-q"), QStringLiteral("--no-verify"),
                            QStringLiteral("--cleanup=whitespace"), QStringLiteral("-F"), QStringLiteral("-"), QStringLiteral("--")};
    commitArgs += files;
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
    if (elevate) {
        const CmdResult result
            = Cmd::run(QStringLiteral("/bin/rm"), {QStringLiteral("-rf"), QStringLiteral("--"), repoDir}, true);
        if (!result.ok()) {
            setError(result);
            return false;
        }
        return true;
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

QString Git::displayLabel(const Checkpoint &checkpoint)
{
    return checkpoint.label.isEmpty() ? tr("Checkpoint") : checkpoint.label;
}
