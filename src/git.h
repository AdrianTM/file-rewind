/**********************************************************************
 *  git.h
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
#ifndef GIT_H
#define GIT_H

#include <QCoreApplication>
#include <QDateTime>
#include <QHash>
#include <QSet>
#include <QList>
#include <QCryptographicHash>
#include <QString>
#include <QStringList>

#include <sys/types.h>

#include <functional>
#include <memory>


#include "cmd.h"

struct Checkpoint {
    enum class Kind { Manual, Scheduled, Safety, Restore };
    QString id; // full commit hash
    QString label;
    QDateTime when;
    Kind kind {Kind::Manual};
};

// A difference between a checkpoint and the folder as it is now
struct FileChange {
    enum class Kind {
        Modified, // file exists in both, content differs
        Added,    // file exists now but not in the checkpoint
        Deleted   // file existed in the checkpoint but is gone now
    };
    Kind kind {Kind::Modified};
    QString path; // relative to the folder
    bool permissionsOnly {false}; // same contents; permissions or owner differ
    bool folder {false};          // a folder (empty path: the protected folder itself)
};

struct ChangeScan {
    QList<FileChange> changes;
    QString error;
    QString incompleteNote; // readable entries are still in changes
    QStringList pendingExclusions; // tracked files leaving the next whole-folder checkpoint
    [[nodiscard]] qsizetype changeCount() const { return changes.size() + pendingExclusions.size(); }
    [[nodiscard]] bool ok() const { return error.isEmpty(); }
};

// A checkpoint in which one particular file changed
struct FileVersion {
    Checkpoint checkpoint;
    FileChange::Kind change {FileChange::Kind::Modified}; // Added = file created, Deleted = file removed
};

// Keeps checkpoints of one folder in a git repository.
//
// New folders use a repository in a central store outside the folder:
//   ~/.local/share/file-rewind/<name>-<hash>.git   (folders the user can write)
//   /var/lib/file-rewind/<name>-<hash>.git         (system folders, run through pkexec)
// Folders that already contain a .git directory (made by older versions of
// this program, or a Git project) use that repository and its current branch.
class QFile;
class TestGit;

class Git
{
    Q_DECLARE_TR_FUNCTIONS(Git)

public:
    enum class Storage { Central, InFolder };
    struct FileMeta {
        uint mode {0}; // permission bits (as find's %m prints them)
        uint uid {0};
        uint gid {0};
        char type {'f'}; // find's %y: f, d, l, ...
        bool operator==(const FileMeta &) const = default;
    };
    using Metadata = QHash<QByteArray, FileMeta>; // by path relative to the folder
    struct PlanEntry {
        QByteArray path; // "." for the folder itself
        char type {'f'};
        FileMeta wanted;
        QByteArray object; // git object id of a file or link
        bool hasMeta {false};
        // Filled in by the check:
        bool existed {false};    // found on disk (right type) before the restore
        bool rewritten {false};  // a file or link the restore (re)creates
        dev_t dev {0};           // identity of what existed
        ino_t ino {0};
        bool expectBlob {false}; // expected: a git blob id (hex) of the bytes, or the SHA-1 of them
        QByteArray expected;
    };

    Git() = default;
    explicit Git(const QString &folder);

    void setFolder(const QString &folder);
    [[nodiscard]] static QString folderEligibilityError(const QString &folder);
    [[nodiscard]] QString folder() const { return workTree; }
    [[nodiscard]] QString gitDir() const { return repoDir; }
    [[nodiscard]] Storage storage() const { return storageMode; }
    [[nodiscard]] bool needsElevation() const { return elevate; }
    enum class Presence { Present, Missing, Unavailable };
    [[nodiscard]] static Presence localFolderState(const QString &path, QString *problem = nullptr);
    [[nodiscard]] Presence folderState(); // reports inspection failures in lastError()
    [[nodiscard]] QHash<QString, Presence> fileStates(const QStringList &paths);
    [[nodiscard]] QString lastError() const { return error; }
    [[nodiscard]] QString lastWarning() const { return warning; } // e.g. owners a restore did not set
    [[nodiscard]] bool lastAuthCancelled() const { return authCancelled; }
    // The last checkpoint (saved or not) left something in its scope out: lastError()/lastWarning()
    [[nodiscard]] bool incomplete() const { return incompleteSave; }

    [[nodiscard]] bool isProtected(); // has at least one checkpoint
    [[nodiscard]] QList<Checkpoint> checkpoints();
    bool readCheckpoints(QList<Checkpoint> &list); // empty on success means there is no history
    [[nodiscard]] ChangeScan changesSince(const QString &id, bool forNextCheckpoint = false);
    bool excludeFile(const QString &path);
    bool undoExclusion(const QString &path); // only the latest exclusion, while nothing it changed has changed since
    [[nodiscard]] QString diff(const QString &id, const QStringList &files, bool *ok = nullptr);
    [[nodiscard]] QList<FileVersion> fileHistory(const QString &path); // newest first
    [[nodiscard]] QStringList filesEverSaved(); // every path that appears in any checkpoint
    [[nodiscard]] QByteArray fileContent(const QString &id, const QString &path, bool *ok = nullptr);
    [[nodiscard]] bool exportVersion(const QString &id, const QString &path, const QString &destination);
    [[nodiscard]] bool exportReadOnlyPreview(const QString &id, const QString &path, const QString &destination);
    [[nodiscard]] qint64 storageSize();

    // Partial: a checkpoint was saved, but without some files or their permissions (lastError())
    enum class Result { Created, Partial, NothingToSave, Failed };
    Result createCheckpoint(const QString &label, Checkpoint::Kind kind = Checkpoint::Kind::Manual,
                            const QStringList &files = {});
    // Both restore functions first save unsaved work as a safety checkpoint, so
    // a restore can always be undone. safetyId receives that checkpoint (or the
    // latest checkpoint if nothing needed saving).
    bool restoreFolder(const Checkpoint &target, QString *safetyId = nullptr);
    // affected receives every path that was changed (the files plus entries that stood where the
    // checkpoint needs a folder); restoring those from the safety checkpoint undoes the restore
    bool restoreFiles(const Checkpoint &target, const QStringList &files, QString *safetyId = nullptr,
                      QStringList *affected = nullptr);
    bool deleteAllCheckpoints();

    static void setStoreRootsForTesting(const QString &user, const QString &system);
    static void setForceElevationForTesting(bool on); // treat new folders as system folders
    static void setActAsRootForTesting(int uid);      // behave as root (system store), trusting uid
    static void setFailMetadataForTesting(bool on);   // make applying metadata fail
    static void setFailRecordForTesting(bool on);     // make recording metadata fail
    static void setFailExclusionForTesting(bool on);  // make an exclusion fail at its last step
    static void setShortAppendForTesting(int bytes);  // append only this much of a rule, then fail (-1: off)
    // Used as root for the helper: metadata derived from the trusted store and the folder only
    bool excludeFileHere(const QString &path);
    bool undoExclusionHere(const QString &path);
    bool recordMetadataHere(const QStringList &selection);
    bool applyMetadataHere(const QString &targetId, const QString &safetyId, const QStringList &files, bool whole);
    bool checkPrivateCreationHere(const QString &targetId, const QString &safetyId, const QStringList &files,
                                  bool whole);
    bool restoreCheckoutHere(const QString &targetId, const QString &safetyId, const QStringList &files, bool whole);
    // The lock holder a privileged restore belongs to (given by the helper, which verified it)
    void setLockHolder(const QString &token) { lockHolder = token; }
    static void setLockHolderForTesting(const QString &token); // pretend to be a later lock holder
    static void setFailGitlinkCheckOnceForTesting(); // the next check of recorded projects fails
    static void setLockWaitForTesting(int milliseconds);
    static void setRootTrustCheckForTesting(int uid);  // apply the root-only checks, trusting uid (-1: off)
    // Nobody but root (or uid) can change any part of the path: no symlinks, no group/other write
    [[nodiscard]] static bool isTrustedPath(const QString &path, uint uid);
    [[nodiscard]] QString untrustedReason() const { return untrusted; }
    [[nodiscard]] bool runsAsRoot() const { return rootMode; }
    [[nodiscard]] static QString userStoreRoot();
    [[nodiscard]] static QString systemStoreRoot();
    [[nodiscard]] static QStringList protectedFolders(); // folders with a store in the user's central store
    [[nodiscard]] static QString displayLabel(const Checkpoint &checkpoint);
    [[nodiscard]] static QString protectingFolder(const QString &path);
    // Scheduled job: checkpoint folder if it still uses store (as root, store is required)
    // incomplete: something in the folder was left out (also when no new checkpoint was needed)
    static Result autoCheckpoint(const QString &folder, const QString &store, QString *message,
                                 bool *incomplete = nullptr);
    [[nodiscard]] static QString referenceName(const Checkpoint &checkpoint);

private:
    friend class ::TestGit; // takes and gives up the lock around single restore steps
    bool exclusionRule(const QString &path, QString *rulesPath, QByteArray *rule);
    bool openRules(const QString &rulesPath, bool append, QFile *rules, bool *created = nullptr);
    [[nodiscard]] QString exclusionRecordPath() const;
    bool withIndexLocked(const std::function<bool(const QString &index, bool *write)> &change);
    QString workTree;
    QString repoDir;
    Storage storageMode {Storage::Central};
    bool elevate {false};
    bool storeNeedsInspection {false}; // the GUI could not see whether the folder has a legacy store
    QString error;
    QString warning;
    QString untrusted; // why root must not use this folder's checkpoints
    QString suppliedPath; // the folder as given, before resolving symlinks
    bool rootMode {false};
    uint trustUid {0}; // owner accepted besides root by the root-mode checks (tests)
    bool requireExistingStore {false}; // a scheduled job bound to an existing store
    bool authCancelled {false};

    std::shared_ptr<int> lockFd; // flock()ed lock file descriptor
    int lockDepth {0};
    QString lockHolder; // set: running for the helper on behalf of this lock holder
    QString acquisition; // names this object's current holding of the lock
    QStringList excludedProjects; // separate Git projects in the last checkpoint's scope
    QStringList uncertainProjects; // folders with a .git that could not be told apart
    bool projectsChecked {true};  // false: some folders could not be looked into for them
    bool incompleteSave {false};
    QCryptographicHash::Algorithm objectHash {QCryptographicHash::Sha1}; // the store's object ids

    CmdResult git(const QStringList &args, const QByteArray &input = {}, const QString &temporaryIndex = {},
                  bool appendInputPaths = false);
    CmdResult compareSaved(const QString &id, const QStringList &files, const QByteArray &pathsForStats = {});
    // Only one File Rewind process (window, scheduled job, reminder) writes to a store at a time
    bool lockStore();
    void unlockStore();
    struct StoreLock {
        Git *owner;
        bool locked;
        explicit StoreLock(Git *git) : owner(git), locked(git->lockStore()) { }
        ~StoreLock() { if (locked) owner->unlockStore(); }
        StoreLock(const StoreLock &) = delete;
        StoreLock &operator=(const StoreLock &) = delete;
    };
    CmdResult stageSafetyCheckpoint();
    bool ensureRepo();
    bool initializeStore(const QByteArray &excludes, bool initialized);
    Result saveCheckpoint(const QString &label, Checkpoint::Kind kind, const QStringList &files = {});
    bool projectRoots(const QStringList &files, QStringList *roots, QStringList *uncertain, bool *complete,
                      bool walk = true);
    bool checkNestedProjects(const Checkpoint &target, const QStringList &files);
    [[nodiscard]] QString projectNotes() const;
    bool checkGitlinks(bool scanComplete, const QStringList &selection);
    enum class MetaStatus { None, Ok, Failed };
    bool scanMetadata(Metadata *out);
    bool statPaths(const QList<QByteArray> &paths, Metadata *out);
    bool scanMetadataFor(const QSet<QByteArray> &needed, Metadata *out, const QSet<QString> &inaccessible = {});
    bool addPermissionChanges(const QString &id, QList<FileChange> *changes, const QSet<QString> &inaccessible,
                              const QSet<QByteArray> &excluded);
    enum class DeletionCheck { Deleted, Present, Unknown, Failed };
    DeletionCheck checkDeletion(const QByteArray &path, QSet<QString> *skipped);
    MetaStatus readMetadata(const QString &id, Metadata *out);
    bool currentMetadata(const QStringList &selection, Metadata *out, Metadata *previous);
    bool metadataChanged(const QStringList &selection, bool *changed);
    bool recordMetadata(const QStringList &selection);
    bool applyMetadata(const Checkpoint &target, const QString &safetyId, const QStringList &files, bool whole);
    bool checkPrivateCreation(const QString &targetId, const QString &safetyId, const QStringList &files, bool whole);
    bool restoreCheckout(const QString &targetId, const QString &safetyId, const QStringList &files, bool whole);
    [[nodiscard]] QString holderToken() const;
    bool validScope(const QStringList &files, bool whole);
    bool checkUnchanged(PlanEntry *entry, const struct stat &found);
    bool restoreInProgress(const QString &targetId, const QString &safetyId);
    QHash<QByteArray, char> treeTypes(const QString &id, const QStringList &files, bool *ok,
                                      QHash<QByteArray, QByteArray> *objects = nullptr);
    bool buildPlan(const QString &targetId, const QString &safetyId, const QStringList &files, bool whole,
                   QList<PlanEntry> *plan);
    bool expectedContents(QList<PlanEntry> *plan);
    [[nodiscard]] QString planPath() const;
    // A plan is checked, then its restore is done, then its permissions are applied
    enum class PlanState : qint8 { Checked = 1, Restored = 2 };
    bool savePlan(const QString &targetId, const QString &safetyId, const QStringList &files, bool whole,
                  PlanState state, const QList<PlanEntry> &plan);
    bool loadPlan(const QString &targetId, const QString &safetyId, const QStringList &files, bool whole,
                  PlanState state, QList<PlanEntry> *plan);
    bool removePlan();
    static CmdResult privately(const std::function<CmdResult()> &operation);
    void checkRootTrust();
    bool createFolderSafely(const QString &path);
    bool stageRestoreCollisions(const Checkpoint &target, const QStringList &files, QStringList *affected,
                                QByteArray *staged, QByteArray *excluded);
    CmdResult findProbe(const QStringList &relativePaths);
    CmdResult findWalk(const QString &relativePath);
    [[nodiscard]] QString lockName() const;
    bool probePaths(const QList<QByteArray> &paths, QHash<QByteArray, char> *types);
    bool listInside(const QByteArray &folder, QList<QByteArray> *entries);
    bool restoreSelected(const Checkpoint &target, const QStringList &files, QString *safetyId, QStringList *affected,
                         QByteArray *excluded);
    bool saveBeforeRestore(const Checkpoint &target, const QStringList &files, const QString &label,
                           QStringList *affected, QString *safetyId, QByteArray *excluded = nullptr);
    [[nodiscard]] bool repoExists();
    [[nodiscard]] QString headId();
    [[nodiscard]] static QString storeName(const QString &folder);
    [[nodiscard]] static QString commitMessage(const QString &label, Checkpoint::Kind kind);
    [[nodiscard]] static QString logFormat();
    [[nodiscard]] static Checkpoint parseCheckpoint(const QList<QByteArray> &fields);
    void setError(const CmdResult &result);
};

#endif // GIT_H
