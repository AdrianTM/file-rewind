/**********************************************************************
 *  mainwindow.h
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
#ifndef MAINWINDOW_H
#define MAINWINDOW_H

#include <QDateTime>
#include <QMainWindow>
#include <QSettings>
#include <QTemporaryDir>
#include <optional>

#include "git.h"
#include "widgets.h"

class ElidedLabel;
class QCheckBox;
class QComboBox;
class QCommandLineParser;
class QLabel;
class QListWidget;
class QPushButton;
class QSplitter;
class QStackedWidget;
class QToolButton;
class QTreeWidget;
class QTreeWidgetItem;

// Main window. Pages, top to bottom:
//   header        – which folder is shown, and a button to pick another one
//   notification  – results of the last action ("Restored… [Undo]")
//   page stack    – welcome (no folder yet) / not protected yet / history
//   footer        – automatic checkpoints, help, about, close
class MainWindow : public QMainWindow
{
    Q_OBJECT

public:
    explicit MainWindow(const QCommandLineParser &argParser, QWidget *parent = nullptr);
    ~MainWindow() override;

protected:
    void changeEvent(QEvent *event) override;

private:
    friend class ::TestGit;
    enum Page { WelcomePage, UnprotectedPage, HistoryPage };

    Git git;
    Git::Presence folderState {Git::Presence::Unavailable}; // snapshot for the current display
    QList<Checkpoint> checkpointList;
    ChangeScan unsaved;
    QList<FileChange> shownChanges;
    QString shownKey; // what the change list shows: "now" or a checkpoint id
    QSettings settings;
    QTemporaryDir tempDir;
    QDateTime lastRefresh;
    bool busy {false};

    // Widgets
    QWidget *header {};
    QLabel *folderIcon {};
    QLabel *folderName {};
    ElidedLabel *folderPath {};
    QPushButton *pushChangeFolder {};
    QToolButton *pushMore {};
    NotificationBar *notification {};
    QStackedWidget *pages {};
    QListWidget *listRecent {};
    QLabel *labelUnprotectedTitle {};
    QLabel *labelFolderStats {};
    QCheckBox *checkDaily {};
    QPushButton *pushFirstCheckpoint {};
    QLabel *statusDot {};
    QLabel *statusText {};
    QPushButton *pushCreate {};
    QSplitter *splitter {};
    QListWidget *timeline {};
    QCheckBox *checkShowAutomatic {};
    QLabel *changesTitle {};
    QTreeWidget *changesTree {};
    QPushButton *pushCompare {};
    QPushButton *pushOpenOld {};
    QPushButton *pushRestoreFiles {};
    QPushButton *pushRestoreFolder {};
    QComboBox *comboSchedule {};
    QLabel *labelSchedule {};
    QLabel *labelRecent {};
    QWidget *scheduleBox {};

    // Building the interface
    void buildUi();
    QWidget *buildHeader();
    QWidget *buildWelcomePage();
    QWidget *buildUnprotectedPage();
    QWidget *buildHistoryPage();
    QWidget *buildFooter();
    void setupShortcuts();

    // Showing state
    enum class FolderSource { Choice, LastUsed, Argument };
    bool openFolder(const QString &path, FolderSource source = FolderSource::Choice);
    void refresh();
    void populateTimeline(const QString &selectId);
    void showChangesForSelection();
    void updateActions();
    void updateStatus();
    void updateSchedule();
    void populateFolderMenu();
    void populateRecentList();
    void showUnprotectedPage();

    // Actions
    void chooseFolder();
    void createCheckpoint();
    void createFirstCheckpoint();
    void restoreCheckedFiles();
    void restoreWholeFolder();
    bool canCompare(const FileChange &change) const;
    void compareSelected();
    void openCheckpointVersion();
    void saveCheckpointVersion();
    void openCurrentFile();
    void showInFileManager();
    void scheduleChanged(int index);
    void deleteAllCheckpoints();
    void showHelp();
    void showAbout();
    void changesContextMenu(const QPoint &pos);
    void changeActivated(QTreeWidgetItem *item);

    // Helpers
    [[nodiscard]] bool nowSelected() const;
    [[nodiscard]] std::optional<Checkpoint> targetCheckpoint() const;
    [[nodiscard]] QStringList checkedFiles() const;
    [[nodiscard]] QList<FileChange> checkedChanges() const;
    [[nodiscard]] std::optional<FileChange> currentChange() const;
    [[nodiscard]] QString relativeTime(const QDateTime &when) const;
    [[nodiscard]] QString checkpointSubtitle(const Checkpoint &checkpoint) const;
    [[nodiscard]] QString dayHeading(const QDate &date) const;
    [[nodiscard]] bool systemFolder() const;
    [[nodiscard]] bool validFolderChoice(const QString &path);
    [[nodiscard]] bool confirmLargeFolder();
    [[nodiscard]] QString extractVersion(const Checkpoint &checkpoint, const QString &file);
    void openVersion(const Checkpoint &checkpoint, const QString &file);
    void saveVersion(const Checkpoint &checkpoint, const QString &file, QWidget *parent);
    void compareVersion(const Checkpoint &checkpoint, const QString &file, QWidget *parent);
    [[nodiscard]] bool confirmRestoreFiles(const Checkpoint &target, const QList<FileChange> &changes, QWidget *parent);
    void runRestoreFiles(const Checkpoint &target, const QStringList &files);
    void showFileHistory(const QString &file);
    void findFile();
    [[nodiscard]] QString formatSize(qint64 bytes) const;
    [[nodiscard]] QString restoreWarning(const QString &warning) const;
    struct CheckpointReport {
        QString error;   // unreadable files, permissions not saved
        QString warning; // separate projects left out
    };
    void showCheckpointNotice(NotificationBar::Type type, const QString &text, const CheckpointReport &report);
    [[nodiscard]] QString describeChanges(const QList<FileChange> &changes) const;
    void addRecentFolder(const QString &path);
    void showFailure(const QString &what);
    void showRestoreFailure(const QString &what);
    void showExcluded(const QString &path); // with Undo
    void setBusy(bool on, bool blockWindow = true);
};

#endif // MAINWINDOW_H
