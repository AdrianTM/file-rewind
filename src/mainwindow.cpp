/**********************************************************************
 *  mainwindow.cpp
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
#include "mainwindow.h"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QCommandLineParser>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QMimeDatabase>
#include <QPainter>
#include <QPushButton>
#include <QScreen>
#include <QSet>
#include <QShortcut>
#include <QSplitter>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QToolButton>
#include <QTimer>
#include <QTreeWidget>
#include <QUrl>
#include <QVBoxLayout>

#include "about.h"
#include "reminder.h"
#include "schedule.h"
#include "widgets.h"

namespace
{
enum ChangeRole : int { PathRole = Qt::UserRole, IndexRole };

constexpr int maxRecentFolders = 12;
constexpr qint64 largeFolderFiles = 5000;
constexpr qint64 largeFolderBytes = 2LL * 1024 * 1024 * 1024;

QColor kindColor(FileChange::Kind kind)
{
    const bool dark = isDarkPalette();
    switch (kind) {
    case FileChange::Kind::Added:
        return dark ? QColor(0x57, 0xe3, 0x89) : QColor(0x1a, 0x7f, 0x37);
    case FileChange::Kind::Deleted:
        return dark ? QColor(0xff, 0x7b, 0x72) : QColor(0xc0, 0x1c, 0x28);
    case FileChange::Kind::Modified:
        break;
    }
    return dark ? QColor(0x78, 0xae, 0xed) : QColor(0x1c, 0x71, 0xd8);
}

QPixmap dotPixmap(const QColor &color, int size = 12)
{
    const qreal ratio = qApp->devicePixelRatio();
    QPixmap pixmap(QSize(size, size) * ratio);
    pixmap.setDevicePixelRatio(ratio);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    painter.setBrush(color);
    painter.drawEllipse(QRectF(1, 1, size - 2, size - 2));
    return pixmap;
}

QIcon iconForFile(const QString &path)
{
    static QMimeDatabase db;
    const QMimeType type = db.mimeTypeForFile(path, QMimeDatabase::MatchExtension);
    QIcon icon = QIcon::fromTheme(type.iconName());
    if (icon.isNull()) {
        icon = QIcon::fromTheme(type.genericIconName());
    }
    if (icon.isNull()) {
        icon = QApplication::style()->standardIcon(QStyle::SP_FileIcon);
    }
    return icon;
}

QIcon folderThemeIcon()
{
    return QIcon::fromTheme(QStringLiteral("folder"), QApplication::style()->standardIcon(QStyle::SP_DirIcon));
}

// /home/me/Documents -> ~/Documents
QString prettyPath(const QString &path)
{
    const QString home = QDir::homePath();
    if (path == home) {
        return QStringLiteral("~");
    }
    return path.startsWith(home + '/') ? '~' + path.mid(home.length()) : path;
}

QString folderLabel(const QString &path)
{
    const QString name = QFileInfo(path).fileName();
    return (name.isEmpty() ? path : name) + QStringLiteral("  —  ") + prettyPath(path);
}

QString htmlEscape(const QString &text)
{
    return text.toHtmlEscaped();
}

struct FolderStats {
    qint64 files {0};
    qint64 bytes {0};
    bool incomplete {false};
};

// Quick look at how big a folder is, giving up after a moment on huge trees
FolderStats scanFolder(const QString &path, int maxMs = 1500)
{
    FolderStats stats;
    QElapsedTimer timer;
    timer.start();
    QDirIterator it(path, QDir::Files | QDir::Hidden | QDir::NoSymLinks, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        ++stats.files;
        stats.bytes += it.fileInfo().size();
        if ((stats.files & 0xff) == 0 && timer.elapsed() > maxMs) {
            stats.incomplete = true;
            break;
        }
    }
    return stats;
}

QPushButton *primaryButton(const QString &text, QWidget *parent)
{
    auto *button = new QPushButton(text, parent);
    button->setObjectName(QStringLiteral("primary"));
    button->setCursor(Qt::PointingHandCursor);
    return button;
}

// The highlighted main action of each page. Colours come from the palette, so
// it follows light and dark themes (disabled colours need enough contrast in both).
QString primaryStyle()
{
    const QPalette pal = QApplication::palette();
    const QColor window = pal.color(QPalette::Window);
    const QColor text = pal.color(QPalette::WindowText);
    const QColor accent = pal.color(QPalette::Highlight);
    return QStringLiteral(
               "QPushButton#primary { background: %1; color: %2; border: 1px solid %1; border-radius: 5px;"
               " padding: 6px 18px; font-weight: bold; }"
               "QPushButton#primary:hover { background: %3; border-color: %3; }"
               "QPushButton#primary:disabled { background: %4; color: %5; border-color: %6; }")
        .arg(accent.name(), pal.color(QPalette::HighlightedText).name(),
             mixColors(accent, isDarkPalette() ? QColor(Qt::white) : QColor(Qt::black), 0.15).name(),
             mixColors(window, text, 0.10).name(), mixColors(window, text, 0.50).name(),
             mixColors(window, text, 0.20).name());
}
} // namespace

MainWindow::MainWindow(const QCommandLineParser &argParser, QWidget *parent)
    : QMainWindow(parent)
{
    setWindowTitle(tr("File Rewind"));
    buildUi();
    setupShortcuts();

    if (settings.contains(QStringLiteral("geometry"))) {
        restoreGeometry(settings.value(QStringLiteral("geometry")).toByteArray());
    } else {
        resize(1000, 680);
        if (const QScreen *screen = QApplication::primaryScreen()) {
            move(screen->availableGeometry().center() - rect().center());
        }
    }
    if (settings.contains(QStringLiteral("splitter"))) {
        splitter->restoreState(settings.value(QStringLiteral("splitter")).toByteArray());
    }

    const QStringList args = argParser.positionalArguments();
    const QString start = args.isEmpty() ? settings.value(QStringLiteral("lastFolder")).toString() : args.first();
    if (start.isEmpty() || !openFolder(start, args.isEmpty() ? FolderSource::LastUsed : FolderSource::Argument)) {
        header->hide();
        pages->setCurrentIndex(WelcomePage);
        populateRecentList();
    }
}

MainWindow::~MainWindow()
{
    settings.setValue(QStringLiteral("geometry"), saveGeometry());
    settings.setValue(QStringLiteral("splitter"), splitter->saveState());
}

// ---------------------------------------------------------------------------
// Building the interface

void MainWindow::buildUi()
{
    setStyleSheet(primaryStyle());
    auto *central = new QWidget(this);
    auto *layout = new QVBoxLayout(central);
    layout->setContentsMargins(12, 12, 12, 10);
    layout->setSpacing(10);

    header = buildHeader();
    layout->addWidget(header);

    notification = new NotificationBar(central);
    layout->addWidget(notification);

    pages = new QStackedWidget(central);
    pages->addWidget(buildWelcomePage());
    pages->addWidget(buildUnprotectedPage());
    pages->addWidget(buildHistoryPage());
    layout->addWidget(pages, 1);

    layout->addWidget(buildFooter());
    setCentralWidget(central);
}

QWidget *MainWindow::buildHeader()
{
    auto *frame = new QWidget(this);
    auto *layout = new QHBoxLayout(frame);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(12);

    folderIcon = new QLabel(frame);
    folderIcon->setPixmap(folderThemeIcon().pixmap(40, 40));
    layout->addWidget(folderIcon);

    auto *names = new QVBoxLayout;
    names->setSpacing(0);
    folderName = new QLabel(frame);
    folderName->setTextFormat(Qt::PlainText);
    QFont big = folderName->font();
    big.setPointSizeF(big.pointSizeF() * 1.45);
    big.setBold(true);
    folderName->setFont(big);
    folderPath = new ElidedLabel(frame);
    QPalette dim = folderPath->palette();
    dim.setColor(QPalette::WindowText, dim.color(QPalette::PlaceholderText));
    folderPath->setPalette(dim);
    names->addWidget(folderName);
    names->addWidget(folderPath);
    layout->addLayout(names, 1);

    pushChangeFolder = new QPushButton(folderThemeIcon(), tr("Change folder"), frame);
    auto *folderMenu = new QMenu(pushChangeFolder);
    connect(folderMenu, &QMenu::aboutToShow, this, &MainWindow::populateFolderMenu);
    pushChangeFolder->setMenu(folderMenu);
    layout->addWidget(pushChangeFolder);

    pushMore = new QToolButton(frame);
    pushMore->setText(QStringLiteral("⋮"));
    pushMore->setToolTip(tr("More options"));
    pushMore->setPopupMode(QToolButton::InstantPopup);
    pushMore->setAutoRaise(true);
    pushMore->setStyleSheet(QStringLiteral("QToolButton::menu-indicator { image: none; width: 0; }"));
    QFont moreFont = pushMore->font();
    moreFont.setPointSizeF(moreFont.pointSizeF() * 1.4);
    moreFont.setBold(true);
    pushMore->setFont(moreFont);
    auto *moreMenu = new QMenu(pushMore);
    moreMenu->addAction(QIcon::fromTheme(QStringLiteral("edit-find")), tr("Find a file…"), this, &MainWindow::findFile);
    moreMenu->addAction(QIcon::fromTheme(QStringLiteral("view-refresh")), tr("Refresh"), this, &MainWindow::refresh);
    moreMenu->addAction(folderThemeIcon(), tr("Open folder in file manager"), this, [this] {
        QDesktopServices::openUrl(QUrl::fromLocalFile(git.folder()));
    });
    QAction *remind = moreMenu->addAction(tr("Remind me about unsaved changes"));
    remind->setCheckable(true);
    remind->setChecked(Reminder::enabled());
    remind->setToolTip(tr("At login, remind me if a folder has unsaved changes and its last checkpoint is at least "
                          "a week old"));
    connect(remind, &QAction::toggled, this, [](bool on) { Reminder::setEnabled(on); });
    moreMenu->setToolTipsVisible(true);
    moreMenu->addSeparator();
    moreMenu->addAction(QIcon::fromTheme(QStringLiteral("edit-delete")), tr("Delete all checkpoints of this folder…"),
                        this, &MainWindow::deleteAllCheckpoints);
    pushMore->setMenu(moreMenu);
    layout->addWidget(pushMore);
    return frame;
}

QWidget *MainWindow::buildWelcomePage()
{
    auto *page = new QWidget(this);
    auto *outer = new QVBoxLayout(page);
    outer->addStretch(1);

    auto *box = new QWidget(page);
    box->setMaximumWidth(620);
    auto *layout = new QVBoxLayout(box);
    layout->setSpacing(14);

    auto *logo = new QLabel(box);
    logo->setPixmap(QIcon(QStringLiteral(":/icons/images/logo.svg")).pixmap(72, 72));
    logo->setAlignment(Qt::AlignCenter);
    layout->addWidget(logo);

    auto *title = new QLabel(tr("Keep earlier versions of your files"), box);
    QFont big = title->font();
    big.setPointSizeF(big.pointSizeF() * 1.6);
    big.setBold(true);
    title->setFont(big);
    title->setAlignment(Qt::AlignCenter);
    title->setWordWrap(true);
    layout->addWidget(title);

    auto *text = new QLabel(tr("Choose a folder, for example your Documents. File Rewind saves checkpoints of it: "
                               "copies of every file at a moment in time. Later you can see what changed and bring "
                               "back earlier versions, even of files you deleted."),
                            box);
    text->setWordWrap(true);
    text->setAlignment(Qt::AlignCenter);
    layout->addWidget(text);

    auto *choose = primaryButton(tr("Choose a folder…"), box);
    connect(choose, &QPushButton::clicked, this, &MainWindow::chooseFolder);
    auto *row = new QHBoxLayout;
    row->addStretch();
    row->addWidget(choose);
    row->addStretch();
    layout->addLayout(row);

    labelRecent = new QLabel(tr("Or pick one of these:"), box);
    layout->addWidget(labelRecent);
    listRecent = new QListWidget(box);
    listRecent->setIconSize(QSize(24, 24));
    listRecent->setMaximumHeight(200);
    listRecent->setTextElideMode(Qt::ElideMiddle);
    listRecent->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    listRecent->setCursor(Qt::PointingHandCursor);
    connect(listRecent, &QListWidget::itemActivated, this,
            [this](QListWidgetItem *item) { openFolder(item->data(Qt::UserRole).toString()); });
    connect(listRecent, &QListWidget::itemClicked, this,
            [this](QListWidgetItem *item) { openFolder(item->data(Qt::UserRole).toString()); });
    layout->addWidget(listRecent);

    auto *center = new QHBoxLayout;
    center->addStretch();
    center->addWidget(box, 3);
    center->addStretch();
    outer->addLayout(center);
    outer->addStretch(2);
    return page;
}

QWidget *MainWindow::buildUnprotectedPage()
{
    auto *page = new QWidget(this);
    auto *outer = new QVBoxLayout(page);
    outer->addStretch(1);

    auto *box = new QWidget(page);
    box->setMaximumWidth(620);
    auto *layout = new QVBoxLayout(box);
    layout->setSpacing(14);

    labelUnprotectedTitle = new QLabel(box);
    labelUnprotectedTitle->setTextFormat(Qt::PlainText);
    QFont big = labelUnprotectedTitle->font();
    big.setPointSizeF(big.pointSizeF() * 1.4);
    big.setBold(true);
    labelUnprotectedTitle->setFont(big);
    labelUnprotectedTitle->setWordWrap(true);
    labelUnprotectedTitle->setAlignment(Qt::AlignCenter);
    layout->addWidget(labelUnprotectedTitle);

    auto *text = new QLabel(tr("A checkpoint is a saved copy of all the files in this folder as they are right now. "
                               "After the first checkpoint you can see what changed, and bring back earlier "
                               "versions of files, even ones you deleted."),
                            box);
    text->setWordWrap(true);
    text->setAlignment(Qt::AlignCenter);
    layout->addWidget(text);

    labelFolderStats = new QLabel(box);
    labelFolderStats->setAlignment(Qt::AlignCenter);
    labelFolderStats->setWordWrap(true);
    layout->addWidget(labelFolderStats);

    checkDaily = new QCheckBox(tr("Save a checkpoint every day"), box);
    checkDaily->setChecked(true);
    layout->addWidget(checkDaily, 0, Qt::AlignHCenter);

    pushFirstCheckpoint = primaryButton(tr("Create the first checkpoint"), box);
    connect(pushFirstCheckpoint, &QPushButton::clicked, this, &MainWindow::createFirstCheckpoint);
    auto *row = new QHBoxLayout;
    row->addStretch();
    row->addWidget(pushFirstCheckpoint);
    row->addStretch();
    layout->addLayout(row);

    auto *note = new QLabel(tr("<small>Your files are not changed. Checkpoints are kept in a separate place on this "
                               "computer, so they don't protect against a broken disk: for that, also keep a copy "
                               "of your files on another drive.</small>"),
                            box);
    note->setWordWrap(true);
    note->setAlignment(Qt::AlignCenter);
    QPalette dim = note->palette();
    dim.setColor(QPalette::WindowText, dim.color(QPalette::PlaceholderText));
    note->setPalette(dim);
    layout->addWidget(note);

    auto *center = new QHBoxLayout;
    center->addStretch();
    center->addWidget(box, 3);
    center->addStretch();
    outer->addLayout(center);
    outer->addStretch(2);
    return page;
}

QWidget *MainWindow::buildHistoryPage()
{
    auto *page = new QWidget(this);
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(10);

    // Status row: are there unsaved changes?
    auto *statusRow = new QHBoxLayout;
    statusRow->setSpacing(10);
    statusDot = new QLabel(page);
    statusText = new QLabel(page);
    statusText->setTextFormat(Qt::RichText);
    statusText->setWordWrap(true);
    pushCreate = primaryButton(tr("Create checkpoint…"), page);
    pushCreate->setToolTip(tr("Save the current state of all files in this folder (Ctrl+S)"));
    connect(pushCreate, &QPushButton::clicked, this, &MainWindow::createCheckpoint);
    statusRow->addWidget(statusDot, 0, Qt::AlignVCenter);
    statusRow->addWidget(statusText, 1);
    statusRow->addWidget(pushCreate);
    layout->addLayout(statusRow);

    splitter = new QSplitter(Qt::Horizontal, page);
    splitter->setChildrenCollapsible(false);

    // Left: timeline
    auto *left = new QWidget(splitter);
    auto *leftLayout = new QVBoxLayout(left);
    leftLayout->setContentsMargins(0, 0, 0, 0);
    auto *historyRow = new QHBoxLayout;
    auto *historyLabel = new QLabel(tr("<b>History</b>"), left);
    auto *pushFind = new QPushButton(QIcon::fromTheme(QStringLiteral("edit-find")), tr("Find a file…"), left);
    pushFind->setToolTip(tr("Search all checkpoints for a file, including files that were deleted (Ctrl+F)"));
    connect(pushFind, &QPushButton::clicked, this, &MainWindow::findFile);
    historyRow->addWidget(historyLabel);
    historyRow->addStretch();
    historyRow->addWidget(pushFind);
    leftLayout->addLayout(historyRow);
    timeline = new QListWidget(left);
    timeline->setItemDelegate(new TimelineDelegate(timeline));
    timeline->setUniformItemSizes(false);
    timeline->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    timeline->setMinimumWidth(250);
    connect(timeline, &QListWidget::currentRowChanged, this, &MainWindow::showChangesForSelection);
    leftLayout->addWidget(timeline);
    checkShowAutomatic = new QCheckBox(tr("Show automatic checkpoints"), left);
    checkShowAutomatic->setChecked(settings.value(QStringLiteral("showAutomatic"), true).toBool());
    connect(checkShowAutomatic, &QCheckBox::toggled, this, [this](bool on) {
        settings.setValue(QStringLiteral("showAutomatic"), on);
        const auto target = targetCheckpoint();
        populateTimeline(nowSelected() || !target ? QString() : target->id);
    });
    leftLayout->addWidget(checkShowAutomatic);
    splitter->addWidget(left);

    // Right: what is different
    auto *right = new QWidget(splitter);
    auto *rightLayout = new QVBoxLayout(right);
    rightLayout->setContentsMargins(0, 0, 0, 0);
    changesTitle = new QLabel(right);
    changesTitle->setTextFormat(Qt::RichText);
    changesTitle->setWordWrap(true);
    rightLayout->addWidget(changesTitle);

    changesTree = new QTreeWidget(right);
    changesTree->setColumnCount(3);
    changesTree->setHeaderLabels({tr("File"), tr("What happened"), tr("In folder")});
    changesTree->setRootIsDecorated(false);
    changesTree->setUniformRowHeights(true);
    changesTree->setIconSize(QSize(20, 20));
    changesTree->setContextMenuPolicy(Qt::CustomContextMenu);
    changesTree->header()->setSortIndicator(-1, Qt::AscendingOrder); // keep folder order until a header is clicked
    changesTree->setSortingEnabled(true);
    changesTree->header()->setStretchLastSection(true);
    changesTree->header()->setSectionResizeMode(0, QHeaderView::Interactive);
    changesTree->setColumnWidth(0, 260);
    changesTree->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    connect(changesTree, &QTreeWidget::customContextMenuRequested, this, &MainWindow::changesContextMenu);
    connect(changesTree, &QTreeWidget::itemActivated, this, &MainWindow::changeActivated);
    connect(changesTree, &QTreeWidget::itemChanged, this, &MainWindow::updateActions);
    connect(changesTree, &QTreeWidget::currentItemChanged, this, &MainWindow::updateActions);
    rightLayout->addWidget(changesTree, 1);

    auto *actions = new QHBoxLayout;
    pushCompare = new QPushButton(QIcon::fromTheme(QStringLiteral("document-preview")), tr("Compare…"), right);
    pushCompare->setToolTip(tr("Show what is different in the selected file"));
    pushOpenOld = new QPushButton(QIcon::fromTheme(QStringLiteral("document-open")), tr("Open checkpoint version"),
                                  right);
    pushOpenOld->setToolTip(tr("Look at the selected file as it was in the checkpoint, without restoring it"));
    pushRestoreFiles = new QPushButton(QIcon::fromTheme(QStringLiteral("edit-undo")), tr("Restore checked files"),
                                       right);
    pushRestoreFolder = new QPushButton(QIcon::fromTheme(QStringLiteral("document-revert")),
                                        tr("Restore whole folder…"), right);
    connect(pushCompare, &QPushButton::clicked, this, &MainWindow::compareSelected);
    connect(pushOpenOld, &QPushButton::clicked, this, &MainWindow::openCheckpointVersion);
    connect(pushRestoreFiles, &QPushButton::clicked, this, &MainWindow::restoreCheckedFiles);
    connect(pushRestoreFolder, &QPushButton::clicked, this, &MainWindow::restoreWholeFolder);
    actions->addWidget(pushCompare);
    actions->addWidget(pushOpenOld);
    actions->addStretch();
    actions->addWidget(pushRestoreFiles);
    actions->addWidget(pushRestoreFolder);
    rightLayout->addLayout(actions);
    splitter->addWidget(right);

    splitter->setStretchFactor(0, 2);
    splitter->setStretchFactor(1, 3);
    layout->addWidget(splitter, 1);
    return page;
}

QWidget *MainWindow::buildFooter()
{
    auto *footer = new QWidget(this);
    auto *layout = new QHBoxLayout(footer);
    layout->setContentsMargins(0, 0, 0, 0);

    labelSchedule = new QLabel(tr("Automatic checkpoints:"), footer);
    comboSchedule = new QComboBox(footer);
    comboSchedule->addItem(tr("Off"), int(Schedule::Frequency::Off));
    comboSchedule->addItem(tr("Every hour"), int(Schedule::Frequency::Hourly));
    comboSchedule->addItem(tr("Every day"), int(Schedule::Frequency::Daily));
    comboSchedule->addItem(tr("Every week"), int(Schedule::Frequency::Weekly));
    comboSchedule->addItem(tr("When the computer starts"), int(Schedule::Frequency::AtStartup));
    comboSchedule->setPlaceholderText(tr("Unknown"));
    labelSchedule->setBuddy(comboSchedule);
    connect(comboSchedule, &QComboBox::activated, this, &MainWindow::scheduleChanged);
    scheduleBox = new QWidget(footer);
    auto *scheduleLayout = new QHBoxLayout(scheduleBox);
    scheduleLayout->setContentsMargins(0, 0, 0, 0);
    scheduleLayout->addWidget(labelSchedule);
    scheduleLayout->addWidget(comboSchedule);
    scheduleBox->hide();
    layout->addWidget(scheduleBox);
    layout->addStretch();

    auto *pushHelp = new QPushButton(QIcon::fromTheme(QStringLiteral("help-contents")), tr("Help"), footer);
    auto *pushAbout = new QPushButton(QIcon::fromTheme(QStringLiteral("help-about")), tr("About…"), footer);
    auto *pushClose = new QPushButton(QIcon::fromTheme(QStringLiteral("window-close")), tr("Close"), footer);
    connect(pushHelp, &QPushButton::clicked, this, &MainWindow::showHelp);
    connect(pushAbout, &QPushButton::clicked, this, &MainWindow::showAbout);
    connect(pushClose, &QPushButton::clicked, this, &MainWindow::close);
    layout->addWidget(pushHelp);
    layout->addWidget(pushAbout);
    layout->addWidget(pushClose);
    return footer;
}

void MainWindow::setupShortcuts()
{
    connect(new QShortcut(QKeySequence::Save, this), &QShortcut::activated, this, [this] {
        if (pages->currentIndex() == HistoryPage && pushCreate->isEnabled()) {
            createCheckpoint();
        }
    });
    connect(new QShortcut(QKeySequence::Refresh, this), &QShortcut::activated, this, &MainWindow::refresh);
    connect(new QShortcut(QKeySequence::Find, this), &QShortcut::activated, this, [this] {
        if (pages->currentIndex() == HistoryPage) {
            findFile();
        }
    });
    connect(new QShortcut(QKeySequence::Open, this), &QShortcut::activated, this, &MainWindow::chooseFolder);
    connect(new QShortcut(QKeySequence::HelpContents, this), &QShortcut::activated, this, &MainWindow::showHelp);
    connect(new QShortcut(QKeySequence::Quit, this), &QShortcut::activated, this, &MainWindow::close);
}

// ---------------------------------------------------------------------------
// Showing state

bool MainWindow::openFolder(const QString &path, FolderSource source)
{
    QString folder = path;
    QString file;
    if (source == FolderSource::Argument) {
        const QFileInfo info(path);
        if (info.exists() && !info.isDir()) {
            file = info.canonicalFilePath();
            folder = QFileInfo(file).path();
        }
    }
    if (!validFolderChoice(folder)) {
        return false;
    }
    if (source == FolderSource::Argument) {
        // A file or subfolder opened from the file manager may belong to a protected parent.
        Git start(folder);
        if (!start.needsElevation() && start.untrustedReason().isEmpty() && !start.isProtected()) {
            const QString owner = Git::protectingFolder(folder);
            if (!owner.isEmpty()) {
                folder = owner;
            }
        }
    }
    if (source != FolderSource::Choice && Git::localFolderState(folder) == Git::Presence::Missing
        && !Git(folder).isProtected()) {
        return false;
    }
    notification->clear();
    const QString previousFolder = git.folder();
    git.setFolder(folder);
    if (git.folder() != previousFolder) {
        checkDaily->setChecked(true);
        shownKey.clear(); // ticks and the current file belong to the folder that was on screen
    }
    settings.setValue(QStringLiteral("lastFolder"), git.folder());
    addRecentFolder(git.folder());

    header->show();
    const QString name = QFileInfo(git.folder()).fileName();
    folderName->setText(name.isEmpty() ? git.folder() : name);
    folderPath->setFullText(prettyPath(git.folder()));
    folderIcon->setPixmap(folderThemeIcon().pixmap(40, 40));

    if (git.needsElevation()) {
        notification->showMessage(NotificationBar::Type::Info,
                                  tr("This is a system folder. You will be asked for the administrator password."));
    }
    lastRefresh = {};
    refresh();
    if (!file.isEmpty() && !checkpointList.isEmpty()) {
        const QString relative = QDir(git.folder()).relativeFilePath(file);
        QTimer::singleShot(0, this, [this, relative] { showFileHistory(relative); });
    }
    return true;
}

void MainWindow::refresh()
{
    if (git.folder().isEmpty() || busy) {
        return;
    }
    // A folder already on screen may have been replaced by a link since the last scan.
    const QString refusal = Git::folderEligibilityError(git.folder());
    if (!refusal.isEmpty()) {
        git = Git();
        checkpointList.clear();
        header->hide();
        scheduleBox->hide();
        pages->setCurrentIndex(WelcomePage);
        populateRecentList();
        notification->showMessage(NotificationBar::Type::Warning, htmlEscape(refusal));
        return;
    }
    const QString selectedId = nowSelected() ? QString() : (targetCheckpoint() ? targetCheckpoint()->id : QString());
    if (lastRefresh.isValid() && folderState == Git::Presence::Unavailable) {
        notification->clear(); // retrying the inspection that produced this notice
    }
    setBusy(true, false);
    folderState = git.folderState();
    if (folderState != Git::Presence::Unavailable && !git.readCheckpoints(checkpointList)) {
        folderState = Git::Presence::Unavailable;
    }
    if (folderState == Git::Presence::Unavailable) {
        setBusy(false, false);
        lastRefresh = QDateTime::currentDateTime();
        checkpointList.clear();
        scheduleBox->hide();
        pages->setCurrentIndex(UnprotectedPage);
        labelUnprotectedTitle->setText(tr("The folder could not be checked."));
        labelFolderStats->clear();
        pushFirstCheckpoint->setEnabled(false);
        notification->showMessage(NotificationBar::Type::Warning, htmlEscape(git.lastError()),
                                  tr("Try again"), [this] { refresh(); });
        return;
    }
    unsaved = checkpointList.isEmpty() ? ChangeScan() : git.changesSince(checkpointList.first().id, true);
    setBusy(false, false);
    lastRefresh = QDateTime::currentDateTime();

    if (git.lastAuthCancelled()) {
        notification->showMessage(NotificationBar::Type::Warning,
                                  tr("This folder belongs to the system, so the administrator password is needed "
                                     "to see its checkpoints."),
                                  tr("Try again"), [this] { refresh(); });
    }

    updateSchedule();
    scheduleBox->setVisible(!checkpointList.isEmpty());
    if (checkpointList.isEmpty()) {
        showUnprotectedPage();
        return;
    }
    pages->setCurrentIndex(HistoryPage);
    if (folderState == Git::Presence::Missing) {
        notification->showMessage(NotificationBar::Type::Warning,
                                  tr("<b>This folder no longer exists.</b> It was deleted or moved. Select a "
                                     "checkpoint and click “Restore whole folder” to bring it back."));
    }
    updateStatus();
    populateTimeline(selectedId);
}

void MainWindow::showUnprotectedPage()
{
    pages->setCurrentIndex(UnprotectedPage);
    labelUnprotectedTitle->setText(tr("“%1” is not protected yet").arg(folderName->text()));
    if (folderState == Git::Presence::Missing) {
        labelFolderStats->setText(tr("This folder does not exist."));
        pushFirstCheckpoint->setEnabled(false);
        return;
    }
    pushFirstCheckpoint->setEnabled(true);
    if (!QFileInfo(git.folder()).isReadable()) {
        labelFolderStats->setText(tr("The size of this folder could not be checked."));
        return;
    }
    QApplication::setOverrideCursor(Qt::BusyCursor);
    const FolderStats stats = scanFolder(git.folder());
    QApplication::restoreOverrideCursor();
    const QString size = formatSize(stats.bytes);
    if (stats.incomplete) {
        labelFolderStats->setText(tr("This folder is large: more than %1 files (%2).")
                                      .arg(locale().toString(stats.files), size));
    } else {
        labelFolderStats->setText(tr("This folder has %n file(s) (%1).", nullptr, int(stats.files)).arg(size));
    }
}

void MainWindow::updateStatus()
{
    const Checkpoint &latest = checkpointList.first();
    const QString last = tr("Last checkpoint: “%1”, %2")
                             .arg(htmlEscape(Git::displayLabel(latest)), relativeTime(latest.when));
    const QString size = formatSize(git.storageSize());
    const QString details = QStringLiteral("<br><small>%1 · %2</small>")
                                .arg(last, tr("checkpoints use %1 of disk space").arg(size));
    if (!unsaved.ok()) {
        statusDot->setPixmap(dotPixmap(palette().color(QPalette::WindowText)));
        statusText->setText(QStringLiteral("<b>%1</b><br><small>%2</small>")
                                .arg(tr("Changes could not be checked"), htmlEscape(unsaved.error)) + details);
        pushCreate->setEnabled(folderState == Git::Presence::Present);
        pushCreate->setToolTip(tr("Save the current state of all files in this folder (Ctrl+S)"));
    } else if (folderState == Git::Presence::Missing) {
        statusDot->setPixmap(dotPixmap(kindColor(FileChange::Kind::Deleted)));
        statusText->setText(QStringLiteral("<b>%1</b>").arg(tr("Folder not found")) + details);
        pushCreate->setEnabled(false);
        pushCreate->setToolTip(tr("The folder does not exist"));
    } else if (unsaved.changeCount() > 0 || !unsaved.incompleteNote.isEmpty()) {
        statusDot->setPixmap(dotPixmap(QColor(0xe5, 0xa5, 0x0a)));
        QStringList status;
        if (unsaved.changeCount() > 0) {
            status << tr("%n change(s) not saved in a checkpoint yet", nullptr, int(unsaved.changeCount()));
        }
        if (!unsaved.incompleteNote.isEmpty()) {
            status << tr("Some folders could not be checked");
        }
        statusText->setText(QStringLiteral("<b>%1</b>").arg(status.join(QStringLiteral(" · "))) + details);
        pushCreate->setEnabled(true);
        pushCreate->setToolTip(tr("Save the current state of all files in this folder (Ctrl+S)"));
    } else {
        statusDot->setPixmap(dotPixmap(QColor(0x2e, 0xc2, 0x7e)));
        statusText->setText(QStringLiteral("<b>%1</b>").arg(tr("Everything is saved")) + details);
        pushCreate->setEnabled(false);
        pushCreate->setToolTip(tr("Nothing changed since the last checkpoint"));
    }
}

QString MainWindow::dayHeading(const QDate &date) const
{
    const QDate today = QDate::currentDate();
    if (date == today) {
        return tr("Today");
    }
    if (date == today.addDays(-1)) {
        return tr("Yesterday");
    }
    if (date > today.addDays(-7)) {
        return tr("Earlier this week");
    }
    if (date.year() == today.year()) {
        return locale().standaloneMonthName(date.month());
    }
    return locale().standaloneMonthName(date.month()) + ' ' + QString::number(date.year());
}

QString MainWindow::relativeTime(const QDateTime &when) const
{
    const qint64 secs = when.secsTo(QDateTime::currentDateTime());
    if (secs < 60) {
        return tr("just now");
    }
    if (secs < 3600) {
        return tr("%n minute(s) ago", nullptr, int(secs / 60));
    }
    if (secs < 86400) {
        return tr("%n hour(s) ago", nullptr, int(secs / 3600));
    }
    const qint64 days = when.date().daysTo(QDate::currentDate());
    if (days < 31) {
        return tr("%n day(s) ago", nullptr, int(days));
    }
    return locale().toString(when.date(), QLocale::ShortFormat);
}

QString MainWindow::checkpointSubtitle(const Checkpoint &checkpoint) const
{
    const QDate date = checkpoint.when.date();
    QString text = locale().toString(checkpoint.when.time(), QLocale::ShortFormat);
    if (date.daysTo(QDate::currentDate()) >= 2) {
        text = locale().toString(date, QStringLiteral("ddd d MMM")) + QStringLiteral(", ") + text;
    } else {
        text += QStringLiteral(" · ") + relativeTime(checkpoint.when);
    }
    switch (checkpoint.kind) {
    case Checkpoint::Kind::Scheduled:
        text += QStringLiteral(" · ") + tr("automatic");
        break;
    case Checkpoint::Kind::Safety:
        text += QStringLiteral(" · ") + tr("saved before a restore");
        break;
    case Checkpoint::Kind::Restore:
        text += QStringLiteral(" · ") + tr("restore");
        break;
    case Checkpoint::Kind::Manual:
        break;
    }
    return text;
}

void MainWindow::populateTimeline(const QString &selectId)
{
    QSignalBlocker blocker(timeline);
    timeline->clear();

    auto *now = new QListWidgetItem(tr("Now"), timeline);
    now->setData(TimelineRole::Type, int(TimelineType::Now));
    now->setData(TimelineRole::IsFirst, true);
    now->setData(TimelineRole::Highlight, unsaved.changeCount() > 0);
    if (!unsaved.ok()) {
        now->setData(TimelineRole::Subtitle, tr("Changes could not be checked"));
    } else if (folderState == Git::Presence::Missing) {
        now->setData(TimelineRole::Subtitle, tr("Folder not found"));
    } else if (!unsaved.incompleteNote.isEmpty() && unsaved.changeCount() == 0) {
        now->setData(TimelineRole::Subtitle, tr("Some folders could not be checked"));
    } else {
        now->setData(TimelineRole::Subtitle, unsaved.changeCount() == 0
                                                 ? tr("Same as the last checkpoint")
                                                 : tr("%n unsaved change(s)", nullptr, int(unsaved.changeCount())));
    }

    QString lastHeading;
    int selectRow = 0;
    QListWidgetItem *lastItem = now;
    const bool showAutomatic = checkShowAutomatic->isChecked();
    int automatic = 0;
    for (int i = 0; i < checkpointList.size(); ++i) {
        const Checkpoint &checkpoint = checkpointList.at(i);
        if (checkpoint.kind == Checkpoint::Kind::Scheduled) {
            ++automatic;
            if (!showAutomatic) {
                continue;
            }
        }
        const QString heading = dayHeading(checkpoint.when.date());
        if (heading != lastHeading) {
            auto *item = new QListWidgetItem(heading, timeline);
            item->setData(TimelineRole::Type, int(TimelineType::Header));
            item->setFlags(Qt::NoItemFlags); // keyboard navigation skips headings
            lastHeading = heading;
        }
        auto *item = new QListWidgetItem(Git::displayLabel(checkpoint), timeline);
        item->setData(TimelineRole::Type, int(TimelineType::Checkpoint));
        item->setData(TimelineRole::Subtitle, checkpointSubtitle(checkpoint));
        item->setData(TimelineRole::Kind, int(checkpoint.kind));
        item->setData(TimelineRole::Index, i);
        item->setToolTip(locale().toString(checkpoint.when, QLocale::LongFormat));
        if (checkpoint.id == selectId) {
            selectRow = timeline->row(item);
        }
        lastItem = item;
    }
    lastItem->setData(TimelineRole::IsLast, true);
    checkShowAutomatic->setVisible(automatic > 0);
    checkShowAutomatic->setText(tr("Show automatic checkpoints (%1)").arg(automatic));
    timeline->setCurrentRow(selectRow);
    blocker.unblock();
    showChangesForSelection();
}

bool MainWindow::nowSelected() const
{
    const QListWidgetItem *item = timeline ? timeline->currentItem() : nullptr;
    return !item || TimelineType(item->data(TimelineRole::Type).toInt()) == TimelineType::Now;
}

// The checkpoint that "Restore" would bring back: the selected one, or the
// latest one when "Now" is selected
std::optional<Checkpoint> MainWindow::targetCheckpoint() const
{
    if (checkpointList.isEmpty()) {
        return std::nullopt;
    }
    const QListWidgetItem *item = timeline->currentItem();
    if (!item || TimelineType(item->data(TimelineRole::Type).toInt()) != TimelineType::Checkpoint) {
        return checkpointList.first();
    }
    const int index = item->data(TimelineRole::Index).toInt();
    if (index < 0 || index >= checkpointList.size()) {
        return std::nullopt;
    }
    return checkpointList.at(index);
}

void MainWindow::showChangesForSelection()
{
    const QListWidgetItem *item = timeline->currentItem();
    if (item && TimelineType(item->data(TimelineRole::Type).toInt()) == TimelineType::Header) {
        // Headings can't be selected; move to the checkpoint below
        timeline->setCurrentRow(timeline->currentRow() + 1);
        return;
    }
    const auto target = targetCheckpoint();
    if (!target) {
        return;
    }

    // Keep ticks and the selected file when the same list is shown again (e.g. after a refresh)
    const QString key = nowSelected() ? QStringLiteral("now") : target->id;
    QSet<QString> keepChecked;
    QString keepCurrent;
    if (key == shownKey) {
        for (int i = 0; i < changesTree->topLevelItemCount(); ++i) {
            const QTreeWidgetItem *row = changesTree->topLevelItem(i);
            if (row->checkState(0) == Qt::Checked) {
                keepChecked.insert(row->data(0, PathRole).toString());
            }
        }
        if (const QTreeWidgetItem *current = changesTree->currentItem()) {
            keepCurrent = current->data(0, PathRole).toString();
        }
    }
    shownKey = key;

    const QString label = htmlEscape(Git::displayLabel(*target));
    ChangeScan scan;
    if (nowSelected()) {
        scan = unsaved;
        changesTitle->setText(
            QStringLiteral("<b>%1</b><br><small>%2</small>")
                .arg(tr("Changes since the last checkpoint “%1”").arg(label),
                     tr("Check files to save or restore just those. Restoring brings back the version "
                        "from “%1”.")
                         .arg(label)));
    } else {
        setBusy(true, false);
        scan = git.changesSince(target->id);
        setBusy(false, false);
        changesTitle->setText(
            QStringLiteral("<b>%1</b><br><small>%2</small>")
                .arg(tr("Differences between “%1” and now").arg(label),
                     tr("Saved %1. Restoring brings back the files as they were then.")
                         .arg(tr("%1 at %2")
                                  .arg(locale().toString(target->when.date(), QLocale::LongFormat),
                                       locale().toString(target->when.time(), QLocale::ShortFormat)))));
    }

    shownChanges = scan.changes;
    QSignalBlocker blocker(changesTree);
    changesTree->setSortingEnabled(false);
    changesTree->clear();
    const QFont bold = [this] {
        QFont font = changesTree->font();
        font.setBold(true);
        return font;
    }();
    for (int i = 0; i < shownChanges.size(); ++i) {
        const FileChange &change = shownChanges.at(i);
        const QFileInfo info(change.path);
        auto *row = new QTreeWidgetItem(changesTree);
        row->setText(0, change.path.isEmpty() ? folderName->text() : info.fileName());
        row->setIcon(0, change.folder ? folderThemeIcon() : iconForFile(change.path));
        if (change.folder) {
            // A folder's permissions come back only with "Restore whole folder" (restoring it as a
            // selection would also restore everything inside it)
            row->setToolTip(0, tr("This folder's permissions changed. “Restore whole folder” puts them back."));
        } else {
            row->setCheckState(0, keepChecked.contains(change.path) ? Qt::Checked : Qt::Unchecked);
            row->setToolTip(0, change.path);
        }
        QString what;
        switch (change.kind) {
        case FileChange::Kind::Modified:
            if (change.permissionsOnly) {
                what = nowSelected() ? tr("Permissions changed") : tr("Permissions changed since then");
            } else {
                what = nowSelected() ? tr("Changed") : tr("Changed since then");
            }
            break;
        case FileChange::Kind::Added:
            what = nowSelected() ? tr("New") : tr("New since then");
            break;
        case FileChange::Kind::Deleted:
            what = nowSelected() ? tr("Deleted") : tr("Deleted since then");
            break;
        }
        row->setText(1, what);
        row->setForeground(1, kindColor(change.kind));
        row->setFont(1, bold);
        const QString dir = info.path() == QLatin1String(".") ? QString() : info.path();
        row->setText(2, dir);
        row->setData(0, PathRole, change.path);
        row->setData(0, IndexRole, i);
        if (change.path == keepCurrent) {
            changesTree->setCurrentItem(row);
        }
    }
    for (const QString &path : std::as_const(scan.pendingExclusions)) {
        const QFileInfo info(path);
        auto *row = new QTreeWidgetItem(changesTree);
        row->setText(0, info.fileName());
        row->setIcon(0, iconForFile(path));
        row->setText(1, tr("Exclusion pending"));
        row->setText(2, info.path() == QLatin1String(".") ? QString() : info.path());
        row->setToolTip(0, path);
        row->setToolTip(1, tr("The next checkpoint of the whole folder will exclude this file."));
        row->setFlags(Qt::ItemIsEnabled);
    }
    changesTree->setSortingEnabled(true);
    if ((scan.pendingExclusions.isEmpty() && shownChanges.isEmpty()) || !scan.incompleteNote.isEmpty()) {
        auto *row = new QTreeWidgetItem(changesTree);
        if (!scan.ok()) {
            row->setText(0, tr("The changes could not be checked.") + '\n' + scan.error);
        } else if (!scan.incompleteNote.isEmpty()) {
            row->setText(0, scan.incompleteNote);
        } else {
            row->setText(0, nowSelected() ? tr("Nothing changed since the last checkpoint.")
                                          : tr("Your files are the same as in this checkpoint."));
        }
        row->setFlags(Qt::NoItemFlags);
        row->setFirstColumnSpanned(true);
    }
    updateActions();
}

std::optional<FileChange> MainWindow::currentChange() const
{
    const QTreeWidgetItem *item = changesTree->currentItem();
    if (!item || !item->data(0, IndexRole).isValid()) {
        return std::nullopt;
    }
    const int index = item->data(0, IndexRole).toInt();
    if (index < 0 || index >= shownChanges.size()) {
        return std::nullopt;
    }
    return shownChanges.at(index);
}

QList<FileChange> MainWindow::checkedChanges() const
{
    QList<FileChange> list;
    for (int i = 0; i < changesTree->topLevelItemCount(); ++i) {
        const QTreeWidgetItem *item = changesTree->topLevelItem(i);
        if (item->checkState(0) == Qt::Checked && item->data(0, IndexRole).isValid()) {
            list << shownChanges.at(item->data(0, IndexRole).toInt());
        }
    }
    return list;
}

QStringList MainWindow::checkedFiles() const
{
    QStringList files;
    for (const FileChange &change : checkedChanges()) {
        files << change.path;
    }
    return files;
}

void MainWindow::updateActions()
{
    const auto change = currentChange();
    const int checked = int(checkedChanges().size());
    pushCompare->setEnabled(change && canCompare(*change));
    pushOpenOld->setEnabled(change && change->kind != FileChange::Kind::Added && !change->folder);
    pushRestoreFiles->setEnabled(checked > 0 && folderState == Git::Presence::Present);
    pushRestoreFiles->setText(checked > 0 ? tr("Restore %n checked file(s)", nullptr, checked)
                                          : tr("Restore checked files"));
    pushRestoreFiles->setToolTip(checked > 0 ? QString() : tr("Tick the box next to the files you want back"));
    pushRestoreFolder->setEnabled(!shownChanges.isEmpty());
}

void MainWindow::updateSchedule()
{
    const bool usable = folderState == Git::Presence::Present;
    comboSchedule->setEnabled(usable);
    labelSchedule->setEnabled(usable);
    QString error;
    const auto frequency = usable ? Schedule::current(git.folder(), systemFolder(), &error) : std::nullopt;
    comboSchedule->setCurrentIndex(frequency ? comboSchedule->findData(int(*frequency)) : -1);
    comboSchedule->setAccessibleDescription(error);
    comboSchedule->setToolTip(error.isEmpty() ? tr("Save a checkpoint regularly, but only when something changed")
                                               : error);
}

void MainWindow::populateFolderMenu()
{
    QMenu *menu = pushChangeFolder->menu();
    menu->clear();
    menu->addAction(QIcon::fromTheme(QStringLiteral("document-open-folder"), folderThemeIcon()), tr("Choose a folder…"),
                    this, &MainWindow::chooseFolder);

    QStringList folders = settings.value(QStringLiteral("recentFolders")).toStringList();
    for (const QString &folder : Git::protectedFolders()) {
        if (!folders.contains(folder)) {
            folders << folder;
        }
    }
    folders.removeAll(git.folder());
    if (folders.isEmpty()) {
        return;
    }
    menu->addSection(tr("Recent folders"));
    for (const QString &folder : std::as_const(folders)) {
        QString text = folderLabel(folder);
        if (Git::localFolderState(folder) == Git::Presence::Missing) {
            text += ' ' + tr("(missing)");
        }
        menu->addAction(folderThemeIcon(), QString(text).replace('&', QStringLiteral("&&")), this,
                        [this, folder] { openFolder(folder); });
    }
}

void MainWindow::populateRecentList()
{
    listRecent->clear();
    QStringList folders = settings.value(QStringLiteral("recentFolders")).toStringList();
    for (const QString &folder : Git::protectedFolders()) {
        if (!folders.contains(folder)) {
            folders << folder;
        }
    }
    for (const auto location : {QStandardPaths::DocumentsLocation, QStandardPaths::DesktopLocation}) {
        const QString path = QStandardPaths::writableLocation(location);
        if (!path.isEmpty() && QFileInfo(path).isDir() && path != QDir::homePath() && !folders.contains(path)) {
            folders << path;
        }
    }
    for (const QString &folder : std::as_const(folders)) {
        auto *item = new QListWidgetItem(folderThemeIcon(), folderLabel(folder), listRecent);
        item->setData(Qt::UserRole, folder);
    }
    labelRecent->setVisible(listRecent->count() > 0);
    listRecent->setVisible(listRecent->count() > 0);
}

// ---------------------------------------------------------------------------
// Actions

bool MainWindow::validFolderChoice(const QString &path)
{
    const QString refusal = Git::folderEligibilityError(path);
    if (!refusal.isEmpty()) {
        QMessageBox::information(this, tr("Choose another folder"), refusal);
        return false;
    }
    return true;
}

void MainWindow::chooseFolder()
{
    const QString start = git.folder().isEmpty() ? QDir::homePath() : git.folder();
    const QString selected = QFileDialog::getExistingDirectory(this, tr("Choose a folder to protect"), start,
                                                               QFileDialog::ShowDirsOnly);
    if (!selected.isEmpty()) {
        openFolder(selected);
    }
}

void MainWindow::addRecentFolder(const QString &path)
{
    QStringList recent = settings.value(QStringLiteral("recentFolders")).toStringList();
    recent.removeAll(path);
    recent.prepend(path);
    while (recent.size() > maxRecentFolders) {
        recent.removeLast();
    }
    settings.setValue(QStringLiteral("recentFolders"), recent);
}

bool MainWindow::systemFolder() const
{
    return Cmd::isRoot() || git.needsElevation();
}

void MainWindow::setBusy(bool on, bool blockWindow)
{
    busy = on;
    if (blockWindow) {
        centralWidget()->setEnabled(!on);
    }
    if (on) {
        QApplication::setOverrideCursor(Qt::BusyCursor);
    } else {
        QApplication::restoreOverrideCursor();
    }
}

void MainWindow::showFailure(const QString &what)
{
    if (git.lastAuthCancelled()) {
        notification->showMessage(NotificationBar::Type::Warning,
                                  what + ' ' + tr("The administrator password is needed for this folder."));
        return;
    }
    QMessageBox box(QMessageBox::Warning, tr("Something went wrong"), what, QMessageBox::Ok, this);
    box.setInformativeText(tr("Nothing was lost. Click “Show Details” for the technical explanation."));
    box.setDetailedText(git.lastError());
    box.exec();
}

void MainWindow::showExcluded(const QString &path)
{
    notification->showMessage(NotificationBar::Type::Success,
                              tr("Excluded “%1” from future checkpoints.").arg(htmlEscape(path)), tr("Undo"),
                              [this, path, folder = git.folder()] {
                                  if (git.folder() != folder) {
                                      return;
                                  }
                                  setBusy(true);
                                  const bool undone = git.undoExclusion(path);
                                  setBusy(false);
                                  if (!undone) {
                                      if (!git.lastAuthCancelled()) { // a cancelled password prompt changed nothing
                                          showFailure(tr("The exclusion could not be undone."));
                                          refresh(); // a partial undo shows as it is
                                      }
                                      showExcluded(path); // the undo can be tried again
                                      return;
                                  }
                                  refresh();
                                  notification->showMessage(
                                      NotificationBar::Type::Success,
                                      tr("“%1” is included in checkpoints again.").arg(htmlEscape(path)));
                              });
}

void MainWindow::showRestoreFailure(const QString &what)
{
    const bool cancelled = git.lastAuthCancelled();
    showFailure(what); // refresh reads Git again and can replace the original diagnostic
    if (!cancelled) {
        refresh();
    }
}

bool MainWindow::confirmLargeFolder()
{
    if (!validFolderChoice(git.folder())) {
        return false;
    }
    if (!QFileInfo(git.folder()).isReadable()) {
        return QMessageBox::question(this, tr("Create checkpoint"),
                                     tr("The size of this folder could not be checked. The first checkpoint may take "
                                        "a long time and needs about as much free space as the folder. Continue?"))
               == QMessageBox::Yes;
    }
    QApplication::setOverrideCursor(Qt::BusyCursor);
    const FolderStats stats = scanFolder(git.folder());
    QApplication::restoreOverrideCursor();
    if (!stats.incomplete && stats.files < largeFolderFiles && stats.bytes < largeFolderBytes) {
        return true;
    }
    const QString amount = stats.incomplete ? tr("more than %1 files").arg(locale().toString(stats.files))
                                            : tr("%1 files").arg(locale().toString(stats.files));
    return QMessageBox::question(
               this, tr("Large folder"),
               tr("This folder is large (%1, %2).\n\nThe first checkpoint can take a long time and needs about as "
                  "much free disk space as the folder itself. Continue?")
                   .arg(amount, formatSize(stats.bytes)))
           == QMessageBox::Yes;
}

void MainWindow::createFirstCheckpoint()
{
    if (!confirmLargeFolder()) {
        return;
    }
    setBusy(true);
    const auto result = git.createCheckpoint(tr("First checkpoint"));
    if (result == Git::Result::Failed) {
        setBusy(false);
        showFailure(tr("The checkpoint could not be created."));
        return;
    }
    CheckpointReport report {git.lastError(), git.lastWarning()};
    QString summary = tr("<b>“%1” is now protected.</b>").arg(htmlEscape(folderName->text()));
    if (result == Git::Result::Partial) {
        summary = tr("<b>“%1” is protected, but not everything could be saved.</b>").arg(htmlEscape(folderName->text()));
    }
    bool scheduleFailed = false;
    if (checkDaily->isChecked() && (result == Git::Result::Created || result == Git::Result::Partial)) {
        QString cause;
        if (Schedule::set(git.folder(), git.gitDir(), systemFolder(), Schedule::Frequency::Daily, &cause)) {
            summary += ' ' + tr("Daily checkpoints are on.");
        } else {
            scheduleFailed = true;
            summary += ' ' + tr("Daily checkpoints could not be turned on.");
            if (!report.warning.isEmpty()) {
                report.warning += '\n';
            }
            report.warning += cause;
        }
    }
    setBusy(false);
    refresh();
    showCheckpointNotice(result == Git::Result::Partial || scheduleFailed ? NotificationBar::Type::Warning
                                                                          : NotificationBar::Type::Success,
                         summary, report);
}

// A checkpoint's result with what it left out: the first lines in the notification, everything
// behind "Show all"
void MainWindow::showCheckpointNotice(NotificationBar::Type type, const QString &text, const CheckpointReport &report)
{
    constexpr int shownErrorLines = 3;
    constexpr int shownWarningLines = 4;
    const QStringList errorLines = report.error.isEmpty() ? QStringList() : report.error.split('\n');
    const QStringList warningLines = report.warning.isEmpty() ? QStringList() : report.warning.split('\n');
    QString details;
    for (const QStringList &lines : {errorLines.mid(0, shownErrorLines), warningLines.mid(0, shownWarningLines)}) {
        if (!lines.isEmpty()) {
            details += QStringLiteral("<br><small>%1</small>")
                           .arg(htmlEscape(lines.join('\n')).replace('\n', QStringLiteral("<br>")));
        }
    }
    if (errorLines.size() <= shownErrorLines && warningLines.size() <= shownWarningLines) {
        notification->showMessage(type, text + details);
        return;
    }
    QStringList all {report.error, report.warning};
    all.removeAll(QString());
    const QString full = all.join(QStringLiteral("\n\n"));
    notification->showMessage(type, text + details + QStringLiteral("<br>…"), tr("Show all"), [this, full] {
        QMessageBox box(QMessageBox::Information, tr("Not in the checkpoint"),
                        tr("These were not saved in the checkpoint."), QMessageBox::Ok, this);
        box.setDetailedText(full);
        box.exec();
    });
}

void MainWindow::createCheckpoint()
{
    const QList<FileChange> checked = nowSelected() ? checkedChanges() : QList<FileChange>();

    QDialog dialog(this);
    dialog.setWindowTitle(tr("Create checkpoint"));
    dialog.setMinimumWidth(460);
    auto *layout = new QVBoxLayout(&dialog);
    auto *prompt = new QLabel(tr("Give the checkpoint a name, so you can recognise it later:"), &dialog);
    prompt->setWordWrap(true);
    auto *edit = new QLineEdit(&dialog);
    edit->setPlaceholderText(tr("For example: Before reorganising my photos"));
    edit->setClearButtonEnabled(true);
    auto *onlyChecked = new QCheckBox(tr("Only save the %n checked file(s)", nullptr, int(checked.size())), &dialog);
    onlyChecked->setVisible(!checked.isEmpty());
    QString allChanges = unsaved.ok() ? describeChanges(unsaved.changes) : tr("The changes could not be checked.");
    if (!unsaved.pendingExclusions.isEmpty()) {
        const QString note = tr("The next checkpoint of the whole folder will exclude %n file(s).", nullptr,
                                int(unsaved.pendingExclusions.size()));
        allChanges = unsaved.changes.isEmpty() ? note : allChanges + QStringLiteral("<br>") + note;
    }
    if (!unsaved.incompleteNote.isEmpty()) {
        const QString note = htmlEscape(unsaved.incompleteNote).replace('\n', QStringLiteral("<br>"));
        allChanges = unsaved.changeCount() == 0 ? note : allChanges + QStringLiteral("<br>") + note;
    }
    auto *summary = new QLabel(QStringLiteral("<small>%1</small>").arg(allChanges), &dialog);
    summary->setWordWrap(true);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel, &dialog);
    buttons->addButton(tr("Create checkpoint"), QDialogButtonBox::AcceptRole);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    connect(onlyChecked, &QCheckBox::toggled, summary, [&](bool on) {
        summary->setText(QStringLiteral("<small>%1</small>").arg(on ? describeChanges(checked) : allChanges));
    });
    layout->addWidget(prompt);
    layout->addWidget(edit);
    layout->addWidget(onlyChecked);
    layout->addWidget(summary);
    layout->addWidget(buttons);
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }

    QStringList files;
    if (onlyChecked->isChecked()) {
        for (const FileChange &change : checked) {
            files << change.path;
        }
    }
    setBusy(true);
    const auto result = git.createCheckpoint(edit->text(), Checkpoint::Kind::Manual, files);
    setBusy(false);
    if (result == Git::Result::Failed) {
        showFailure(tr("The checkpoint could not be created."));
        return;
    }
    const CheckpointReport report {git.lastError(), git.lastWarning()}; // before anything else runs
    const bool incomplete = git.incomplete();
    shownKey.clear();
    timeline->setCurrentRow(0);
    refresh();
    if (result == Git::Result::NothingToSave) {
        if (incomplete) {
            showCheckpointNotice(NotificationBar::Type::Warning,
                                 tr("No new checkpoint was needed, but not everything could be saved:"), report);
        } else {
            notification->showMessage(NotificationBar::Type::Info, tr("Nothing changed, so no checkpoint was needed."));
        }
    } else if (result == Git::Result::Partial) {
        showCheckpointNotice(NotificationBar::Type::Warning,
                             tr("The checkpoint was created, but not everything could be saved:"), report);
    } else if (!checkpointList.isEmpty()) {
        notification->showMessage(NotificationBar::Type::Success,
                                  tr("Checkpoint “%1” created.").arg(htmlEscape(Git::displayLabel(checkpointList.first()))));
    }
}


// What a restore could not put back (owners, special permission bits), for the notification
QString MainWindow::restoreWarning(const QString &warning) const
{
    if (warning.isEmpty()) {
        return {};
    }
    return QStringLiteral("<br><small>%1</small>")
        .arg(htmlEscape(warning.section('\n', 0, 3)).replace('\n', QStringLiteral("<br>")));
}

QString MainWindow::formatSize(qint64 bytes) const
{
    return locale().formattedDataSize(bytes, 1, QLocale::DataSizeTraditionalFormat);
}

QString MainWindow::describeChanges(const QList<FileChange> &changes) const
{
    int modified = 0;
    int added = 0;
    int deleted = 0;
    for (const FileChange &change : changes) {
        switch (change.kind) {
        case FileChange::Kind::Modified:
            ++modified;
            break;
        case FileChange::Kind::Added:
            ++added;
            break;
        case FileChange::Kind::Deleted:
            ++deleted;
            break;
        }
    }
    QStringList parts;
    if (modified) {
        parts << tr("%n changed file(s)", nullptr, modified);
    }
    if (added) {
        parts << tr("%n new file(s)", nullptr, added);
    }
    if (deleted) {
        parts << tr("%n deleted file(s)", nullptr, deleted);
    }
    return parts.isEmpty() ? tr("No changes.") : tr("This saves: %1.").arg(parts.join(QStringLiteral(", ")));
}

void MainWindow::restoreWholeFolder()
{
    const auto targetPtr = targetCheckpoint();
    if (!targetPtr) {
        return;
    }
    const Checkpoint target = *targetPtr;
    int modified = 0;
    int added = 0;
    int deleted = 0;
    for (const FileChange &change : std::as_const(shownChanges)) {
        modified += change.kind == FileChange::Kind::Modified;
        added += change.kind == FileChange::Kind::Added;
        deleted += change.kind == FileChange::Kind::Deleted;
    }
    QStringList effects;
    if (modified) {
        effects << tr("%n file(s) will go back to the earlier version", nullptr, modified);
    }
    if (deleted) {
        effects << tr("%n deleted file(s) will come back", nullptr, deleted);
    }
    if (added) {
        effects << tr("%n file(s) that did not exist then will be removed", nullptr, added);
    }
    QMessageBox box(QMessageBox::Question, tr("Restore whole folder"),
                    QStringLiteral("<b>%1</b>")
                        .arg(tr("Put all files in “%1” back the way they were at “%2”?")
                                 .arg(htmlEscape(folderName->text()), htmlEscape(Git::displayLabel(target)))),
                    QMessageBox::Cancel, this);
    box.setInformativeText(QStringLiteral("<ul><li>%1</li></ul>").arg(effects.join(QStringLiteral("</li><li>")))
                           + tr("Nothing is lost: your files as they are now are saved in a checkpoint first, "
                                "so you can undo this."));
    QPushButton *restore = box.addButton(tr("Restore"), QMessageBox::AcceptRole);
    box.setDefaultButton(restore);
    box.exec();
    if (box.clickedButton() != restore) {
        return;
    }

    QString safetyId;
    setBusy(true);
    const bool ok = git.restoreFolder(target, &safetyId);
    const QString warning = git.lastWarning(); // before anything else runs
    setBusy(false);
    shownKey.clear();
    if (!ok) {
        showRestoreFailure(tr("The folder could not be restored."));
        return;
    }
    timeline->setCurrentRow(0);
    refresh();
    notification->showMessage(warning.isEmpty() ? NotificationBar::Type::Success : NotificationBar::Type::Warning,
                              tr("<b>Restored “%1”.</b> The files you had before were saved as a checkpoint.")
                                      .arg(htmlEscape(Git::displayLabel(target)))
                                  + restoreWarning(warning),
                              tr("Undo"), [this, safetyId] {
                                  for (const Checkpoint &checkpoint : std::as_const(checkpointList)) {
                                      if (checkpoint.id == safetyId) {
                                          setBusy(true);
                                          const bool undone = git.restoreFolder(checkpoint);
                                          const QString undoWarning = git.lastWarning();
                                          setBusy(false);
                                          if (!undone) {
                                              showRestoreFailure(tr("The restore could not be undone."));
                                          } else {
                                              refresh();
                                              notification->showMessage(undoWarning.isEmpty() ? NotificationBar::Type::Success
                                                                                              : NotificationBar::Type::Warning,
                                                                        tr("The restore was undone.")
                                                                            + restoreWarning(undoWarning));
                                          }
                                          return;
                                      }
                                  }
                              });
}

void MainWindow::restoreCheckedFiles()
{
    const auto target = targetCheckpoint();
    const QList<FileChange> checked = checkedChanges();
    if (!target || checked.isEmpty() || !confirmRestoreFiles(*target, checked, this)) {
        return;
    }
    QStringList files;
    for (const FileChange &change : checked) {
        files << change.path;
    }
    runRestoreFiles(*target, files);
}

bool MainWindow::confirmRestoreFiles(const Checkpoint &target, const QList<FileChange> &changes, QWidget *parent)
{
    int removed = 0;
    for (const FileChange &change : changes) {
        removed += change.kind == FileChange::Kind::Added;
    }
    const QString question = changes.size() == 1
                                 ? tr("Bring back “%1” as it was at “%2”?")
                                       .arg(htmlEscape(QFileInfo(changes.first().path).fileName()),
                                            htmlEscape(Git::displayLabel(target)))
                                 : tr("Bring back %n file(s) as they were at “%1”?", nullptr, int(changes.size()))
                                       .arg(htmlEscape(Git::displayLabel(target)));
    QString info;
    if (removed) {
        info = tr("%n of these file(s) did not exist then and will be removed.", nullptr, removed) + ' ';
    }
    info += tr("Nothing is lost: the current versions are saved in a checkpoint first, so you can undo this.");

    QMessageBox box(QMessageBox::Question, tr("Restore files"), QStringLiteral("<b>%1</b>").arg(question),
                    QMessageBox::Cancel, parent);
    box.setInformativeText(info);
    QPushButton *restore = box.addButton(tr("Restore"), QMessageBox::AcceptRole);
    box.setDefaultButton(restore);
    box.exec();
    return box.clickedButton() == restore;
}

void MainWindow::runRestoreFiles(const Checkpoint &target, const QStringList &files)
{
    QString safetyId;
    QStringList changed; // can be more than the files (a file that stood where a folder is needed)
    setBusy(true);
    const bool ok = git.restoreFiles(target, files, &safetyId, &changed);
    const QString warning = git.lastWarning(); // before anything else runs
    setBusy(false);
    shownKey.clear();
    if (!ok) {
        showRestoreFailure(tr("The files could not be restored."));
        return;
    }
    refresh();
    notification->showMessage(
        warning.isEmpty() ? NotificationBar::Type::Success : NotificationBar::Type::Warning,
        tr("<b>Restored %n file(s)</b> from “%1”.", nullptr, int(files.size())).arg(htmlEscape(Git::displayLabel(target)))
            + restoreWarning(warning),
        tr("Undo"), [this, safetyId, changed] {
            for (const Checkpoint &checkpoint : std::as_const(checkpointList)) {
                if (checkpoint.id == safetyId) {
                    setBusy(true);
                    const bool undone = git.restoreFiles(checkpoint, changed);
                    const QString undoWarning = git.lastWarning();
                    setBusy(false);
                    if (!undone) {
                        showRestoreFailure(tr("The restore could not be undone."));
                    } else {
                        refresh();
                        notification->showMessage(undoWarning.isEmpty() ? NotificationBar::Type::Success
                                                                        : NotificationBar::Type::Warning,
                                                  tr("The restore was undone.") + restoreWarning(undoWarning));
                    }
                    return;
                }
            }
        });
}

QString MainWindow::extractVersion(const Checkpoint &checkpoint, const QString &file)
{
    if (!tempDir.isValid()) {
        QMessageBox::warning(this, tr("Something went wrong"),
                             tr("The temporary copy could not be saved.") + '\n' + tempDir.errorString());
        return {};
    }
    // Mirror the checkpoint tree inside the window's private preview directory.
    QStringList parts = file.split('/');
    parts.prepend(checkpoint.id);
    if (parts.contains(QString()) || parts.contains(QStringLiteral(".")) || parts.contains(QStringLiteral(".."))
        || checkpoint.id.contains('/')) {
        QMessageBox::warning(this, tr("Something went wrong"), tr("The checkpoint version has an invalid path."));
        return {};
    }
    const QString name = parts.takeLast();
    QString dir = tempDir.path();
    for (const QString &part : std::as_const(parts)) {
        dir += '/' + part;
        const QFileInfo info(dir);
        if (info.isSymLink() || (!info.isDir() && !QDir().mkdir(dir))) {
            QMessageBox::warning(this, tr("Something went wrong"),
                                 tr("The folder for the temporary copy could not be created: %1").arg(dir));
            return {};
        }
    }
    const QString path = dir + '/' + name;
    if (!git.exportReadOnlyPreview(checkpoint.id, file, path)) {
        showFailure(tr("The temporary copy of this checkpoint version could not be saved."));
        return {};
    }
    return path;
}

void MainWindow::openVersion(const Checkpoint &checkpoint, const QString &file)
{
    const QString path = extractVersion(checkpoint, file);
    if (!path.isEmpty()) {
        QDesktopServices::openUrl(QUrl::fromLocalFile(path));
    }
}

void MainWindow::saveVersion(const Checkpoint &checkpoint, const QString &file, QWidget *parent)
{
    const QFileInfo info(file);
    const QString suggested
        = git.folder() + '/' + (info.path() == QLatin1String(".") ? QString() : info.path() + '/') + info.completeBaseName()
          + QStringLiteral(" (%1)").arg(locale().toString(checkpoint.when.date(), QLocale::ShortFormat).replace('/', '-'))
          + (info.suffix().isEmpty() ? QString() : '.' + info.suffix());
    const QString destination = QFileDialog::getSaveFileName(parent, tr("Save checkpoint version as"), suggested);
    if (destination.isEmpty()) {
        return;
    }
    if (!git.exportVersion(checkpoint.id, file, destination)) {
        showFailure(tr("The file could not be saved."));
        return;
    }
    notification->showMessage(NotificationBar::Type::Success,
                              tr("Saved a copy as “%1”.").arg(htmlEscape(QFileInfo(destination).fileName())));
    refresh();
}

void MainWindow::compareVersion(const Checkpoint &checkpoint, const QString &file, QWidget *parent)
{
    setBusy(true, false);
    bool ok = false;
    const QString diff = git.diff(checkpoint.id, {file}, &ok);
    setBusy(false, false);
    if (!ok) {
        showFailure(tr("The two versions could not be compared."));
        return;
    }
    const QString name = QFileInfo(file).fileName();
    CompareDialog dialog(tr("Compare %1").arg(name),
                         tr("<b>%1</b>: the version in “%2” compared with the file as it is now.")
                             .arg(htmlEscape(name), htmlEscape(Git::displayLabel(checkpoint))),
                         diff, parent);
    dialog.exec();
}

void MainWindow::openCheckpointVersion()
{
    const auto change = currentChange();
    const auto target = targetCheckpoint();
    if (change && target && change->kind != FileChange::Kind::Added) {
        openVersion(*target, change->path);
    }
}

void MainWindow::saveCheckpointVersion()
{
    const auto change = currentChange();
    const auto target = targetCheckpoint();
    if (change && target && change->kind != FileChange::Kind::Added) {
        saveVersion(*target, change->path, this);
    }
}

bool MainWindow::canCompare(const FileChange &change) const
{
    return change.kind == FileChange::Kind::Modified && !change.permissionsOnly && folderState == Git::Presence::Present;
}

void MainWindow::compareSelected()
{
    const auto change = currentChange();
    const auto target = targetCheckpoint();
    if (change && target && canCompare(*change)) {
        compareVersion(*target, change->path, this);
    }
}

void MainWindow::showFileHistory(const QString &file)
{
    setBusy(true, false);
    const QList<FileVersion> versions = git.fileHistory(file);
    setBusy(false, false);
    const QString name = QFileInfo(file).fileName();
    const Git::Presence state = git.fileStates({file}).value(file);
    const bool existsNow = state == Git::Presence::Present;

    QDialog dialog(this);
    dialog.setWindowTitle(tr("History of %1").arg(name));
    dialog.resize(760, 480);
    auto *layout = new QVBoxLayout(&dialog);
    auto *title = new QLabel(&dialog);
    title->setTextFormat(Qt::RichText);
    title->setWordWrap(true);
    title->setText(QStringLiteral("<b>%1</b><br><small>%2 · %3</small>")
                       .arg(tr("History of “%1”").arg(htmlEscape(name)),
                            tr("in %1").arg(htmlEscape(prettyPath(QFileInfo(git.folder() + '/' + file).path()))),
                            existsNow ? tr("the file exists now")
                            : state == Git::Presence::Missing ? tr("the file does not exist now")
                                                              : tr("the file could not be checked")));
    layout->addWidget(title);

    auto *list = new QTreeWidget(&dialog);
    list->setHeaderLabels({tr("Checkpoint"), tr("Saved"), tr("What happened to the file")});
    list->setRootIsDecorated(false);
    list->setColumnWidth(0, 300);
    list->setColumnWidth(1, 200);
    QFont bold = list->font();
    bold.setBold(true);
    for (int i = 0; i < versions.size(); ++i) {
        const FileVersion &version = versions.at(i);
        auto *item = new QTreeWidgetItem(list);
        item->setText(0, Git::displayLabel(version.checkpoint));
        item->setText(1, locale().toString(version.checkpoint.when, QLocale::ShortFormat));
        QString what;
        switch (version.change) {
        case FileChange::Kind::Added:
            what = tr("Added");
            break;
        case FileChange::Kind::Modified:
            what = tr("Changed");
            break;
        case FileChange::Kind::Deleted:
            what = tr("Deleted");
            item->setToolTip(0, tr("The file was deleted here. Select the line below it to get the last "
                                   "version before it was deleted."));
            break;
        }
        item->setText(2, what);
        item->setForeground(2, kindColor(version.change));
        item->setFont(2, bold);
        item->setData(0, Qt::UserRole, i);
    }
    if (versions.isEmpty()) {
        auto *item = new QTreeWidgetItem(list);
        item->setText(0, tr("This file is not in any checkpoint yet."));
        item->setFlags(Qt::NoItemFlags);
        item->setFirstColumnSpanned(true);
    }
    layout->addWidget(list, 1);

    auto *hint = new QLabel(tr("<small>Each line is a checkpoint in which this file was different. "
                               "Select one to open, compare or restore that version.</small>"),
                            &dialog);
    hint->setWordWrap(true);
    layout->addWidget(hint);

    auto *buttons = new QHBoxLayout;
    auto *pushOpen = new QPushButton(tr("Open this version"), &dialog);
    auto *pushSave = new QPushButton(tr("Save as…"), &dialog);
    auto *pushCompareNow = new QPushButton(tr("Compare with now…"), &dialog);
    auto *pushRestore = primaryButton(tr("Restore this version"), &dialog);
    auto *pushClose = new QPushButton(tr("Close"), &dialog);
    buttons->addWidget(pushOpen);
    buttons->addWidget(pushSave);
    buttons->addWidget(pushCompareNow);
    buttons->addStretch();
    buttons->addWidget(pushRestore);
    buttons->addWidget(pushClose);
    layout->addLayout(buttons);

    auto selected = [&]() -> std::optional<FileVersion> {
        const QTreeWidgetItem *item = list->currentItem();
        if (!item || !item->data(0, Qt::UserRole).isValid()) {
            return std::nullopt;
        }
        const FileVersion &version = versions.at(item->data(0, Qt::UserRole).toInt());
        if (version.change == FileChange::Kind::Deleted) {
            return std::nullopt; // no content at this point
        }
        return version;
    };
    auto update = [&] {
        const bool usable = selected().has_value();
        pushOpen->setEnabled(usable);
        pushSave->setEnabled(usable);
        pushCompareNow->setEnabled(usable && existsNow);
        pushRestore->setEnabled(usable && folderState == Git::Presence::Present && state != Git::Presence::Unavailable);
    };
    connect(list, &QTreeWidget::currentItemChanged, &dialog, update);
    connect(list, &QTreeWidget::itemActivated, &dialog, [&] {
        if (const auto version = selected()) {
            openVersion(version->checkpoint, file);
        }
    });
    connect(pushOpen, &QPushButton::clicked, &dialog, [&] {
        if (const auto version = selected()) {
            openVersion(version->checkpoint, file);
        }
    });
    connect(pushSave, &QPushButton::clicked, &dialog, [&] {
        if (const auto version = selected()) {
            saveVersion(version->checkpoint, file, &dialog);
        }
    });
    connect(pushCompareNow, &QPushButton::clicked, &dialog, [&] {
        if (const auto version = selected()) {
            compareVersion(version->checkpoint, file, &dialog);
        }
    });
    std::optional<FileVersion> toRestore;
    connect(pushRestore, &QPushButton::clicked, &dialog, [&] {
        const auto version = selected();
        if (version
            && confirmRestoreFiles(version->checkpoint,
                                   {{existsNow ? FileChange::Kind::Modified : FileChange::Kind::Deleted, file}},
                                   &dialog)) {
            toRestore = version;
            dialog.accept();
        }
    });
    connect(pushClose, &QPushButton::clicked, &dialog, &QDialog::reject);

    // Start on the newest version that has content
    for (int i = 0; i < list->topLevelItemCount(); ++i) {
        QTreeWidgetItem *item = list->topLevelItem(i);
        if (item->data(0, Qt::UserRole).isValid()
            && versions.at(item->data(0, Qt::UserRole).toInt()).change != FileChange::Kind::Deleted) {
            list->setCurrentItem(item);
            break;
        }
    }
    update();
    dialog.exec();
    if (toRestore) {
        runRestoreFiles(toRestore->checkpoint, {file});
    }
}

void MainWindow::findFile()
{
    if (checkpointList.isEmpty()) {
        return;
    }
    setBusy(true, false);
    const QStringList all = git.filesEverSaved();
    setBusy(false, false);

    QDialog dialog(this);
    dialog.setWindowTitle(tr("Find a file"));
    dialog.resize(700, 480);
    auto *layout = new QVBoxLayout(&dialog);
    auto *intro = new QLabel(tr("Type part of a file name. Files that were deleted are found too."), &dialog);
    intro->setWordWrap(true);
    auto *search = new QLineEdit(&dialog);
    search->setPlaceholderText(tr("File name"));
    search->setClearButtonEnabled(true);
    auto *results = new QTreeWidget(&dialog);
    results->setHeaderLabels({tr("File"), tr("Now"), tr("In folder")});
    results->setRootIsDecorated(false);
    results->setUniformRowHeights(true);
    results->setIconSize(QSize(20, 20));
    results->setColumnWidth(0, 280);
    results->setColumnWidth(1, 90);
    auto *count = new QLabel(&dialog);
    auto *buttons = new QHBoxLayout;
    auto *pushHistory = primaryButton(tr("Show versions…"), &dialog);
    auto *pushClose = new QPushButton(tr("Close"), &dialog);
    buttons->addWidget(count, 1);
    buttons->addWidget(pushHistory);
    buttons->addWidget(pushClose);
    layout->addWidget(intro);
    layout->addWidget(search);
    layout->addWidget(results, 1);
    layout->addLayout(buttons);

    constexpr int maxShown = 500;
    QFont bold = results->font();
    bold.setBold(true);
    QHash<QString, Git::Presence> states;
    auto fill = [&](const QString &text) {
        results->clear();
        int found = 0;
        QStringList shown, unchecked;
        for (const QString &path : all) {
            if (!text.isEmpty() && !path.contains(text, Qt::CaseInsensitive)) {
                continue;
            }
            if (++found > maxShown) {
                continue;
            }
            shown << path;
            if (!states.contains(path)) {
                unchecked << path;
            }
        }
        states.insert(git.fileStates(unchecked));
        for (const QString &path : std::as_const(shown)) {
            const QFileInfo info(path);
            const Git::Presence state = states.value(path);
            auto *item = new QTreeWidgetItem(results);
            item->setText(0, info.fileName());
            item->setIcon(0, iconForFile(path));
            item->setToolTip(0, path);
            item->setText(1, state == Git::Presence::Present ? tr("Exists")
                             : state == Git::Presence::Missing ? tr("Deleted") : tr("Could not check"));
            if (state == Git::Presence::Missing) {
                item->setForeground(1, kindColor(FileChange::Kind::Deleted));
                item->setFont(1, bold);
            }
            item->setText(2, info.path() == QLatin1String(".") ? QString() : info.path());
            item->setData(0, Qt::UserRole, path);
        }
        count->setText(found > maxShown ? tr("Showing %1 of %2 files; type more to narrow it down.")
                                              .arg(maxShown)
                                              .arg(found)
                                        : tr("%n file(s) found", nullptr, found));
        results->setCurrentItem(results->topLevelItem(0));
        pushHistory->setEnabled(results->topLevelItemCount() > 0);
    };
    QString chosen;
    auto choose = [&] {
        if (const QTreeWidgetItem *item = results->currentItem()) {
            chosen = item->data(0, Qt::UserRole).toString();
            dialog.accept();
        }
    };
    connect(search, &QLineEdit::textChanged, &dialog, fill);
    connect(search, &QLineEdit::returnPressed, &dialog, choose);
    connect(results, &QTreeWidget::itemActivated, &dialog, choose);
    connect(pushHistory, &QPushButton::clicked, &dialog, choose);
    connect(pushClose, &QPushButton::clicked, &dialog, &QDialog::reject);
    fill(QString());
    search->setFocus();
    if (dialog.exec() == QDialog::Accepted && !chosen.isEmpty()) {
        showFileHistory(chosen);
    }
}

void MainWindow::openCurrentFile()
{
    const auto change = currentChange();
    if (change && change->kind != FileChange::Kind::Deleted) {
        QDesktopServices::openUrl(QUrl::fromLocalFile(git.folder() + '/' + change->path));
    }
}

void MainWindow::showInFileManager()
{
    const auto change = currentChange();
    QString dir = git.folder();
    if (change) {
        const QString parent = QFileInfo(git.folder() + '/' + change->path).path();
        if (QFileInfo(parent).isDir()) {
            dir = parent;
        }
    }
    QDesktopServices::openUrl(QUrl::fromLocalFile(dir));
}

void MainWindow::changeActivated(QTreeWidgetItem *item)
{
    Q_UNUSED(item)
    const auto change = currentChange();
    if (!change) {
        return;
    }
    switch (change->kind) {
    case FileChange::Kind::Modified:
        compareSelected();
        break;
    case FileChange::Kind::Deleted:
        openCheckpointVersion();
        break;
    case FileChange::Kind::Added:
        openCurrentFile();
        break;
    }
}

void MainWindow::changesContextMenu(const QPoint &pos)
{
    QTreeWidgetItem *item = changesTree->itemAt(pos);
    if (!item || !item->data(0, IndexRole).isValid()) {
        return;
    }
    changesTree->setCurrentItem(item);
    const auto change = currentChange();
    if (!change || change->folder) {
        return; // a folder's permissions only come back with the whole folder
    }
    QMenu menu(this);
    const QString historyPath = change->path;
    menu.addAction(tr("Show all versions of this file…"), this, [this, historyPath] { showFileHistory(historyPath); });
    menu.addSeparator();
    QAction *compare = menu.addAction(tr("Compare with the current file"), this, &MainWindow::compareSelected);
    compare->setEnabled(canCompare(*change));
    QAction *openOld = menu.addAction(tr("Open checkpoint version"), this, &MainWindow::openCheckpointVersion);
    QAction *saveOld = menu.addAction(tr("Save checkpoint version as…"), this, &MainWindow::saveCheckpointVersion);
    openOld->setEnabled(change->kind != FileChange::Kind::Added);
    saveOld->setEnabled(change->kind != FileChange::Kind::Added);
    menu.addSeparator();
    QAction *openNow = menu.addAction(tr("Open current file"), this, &MainWindow::openCurrentFile);
    openNow->setEnabled(change->kind != FileChange::Kind::Deleted && folderState == Git::Presence::Present);
    menu.addAction(tr("Show in file manager"), this, &MainWindow::showInFileManager);
    menu.addSeparator();
    const QString path = change->path;
    if (nowSelected() && change->kind != FileChange::Kind::Deleted && folderState == Git::Presence::Present
        && !path.endsWith('/') && QFileInfo(path).fileName() != QLatin1String(".gitignore")) {
        menu.addAction(tr("Exclude from future checkpoints…"), this, [this, path] {
            QMessageBox box(QMessageBox::Question, tr("Exclude from future checkpoints"),
                            tr("Exclude “%1” from future checkpoints?").arg(path), QMessageBox::Cancel, this);
            box.setTextFormat(Qt::PlainText);
            QString explanation = tr("File Rewind will add a rule to .gitignore in the file’s folder, creating "
                                     "it if needed. Your file stays on disk and earlier checkpoints keep their copies.");
            if (git.storage() == Git::Storage::InFolder) {
                explanation += QStringLiteral("\n\n") + tr("If Git already tracks this file, its removal from the "
                                                        "repository will be staged for your next commit.");
            }
            box.setInformativeText(explanation);
            auto *exclude = box.addButton(tr("Exclude file"), QMessageBox::AcceptRole);
            box.setDefaultButton(QMessageBox::Cancel);
            box.exec();
            if (box.clickedButton() != exclude) {
                return;
            }
            setBusy(true);
            const bool ok = git.excludeFile(path);
            setBusy(false);
            if (!ok) {
                showFailure(tr("The file could not be excluded."));
                return;
            }
            refresh();
            showExcluded(path);
        });
        menu.addSeparator();
    }
    menu.addAction(tr("Restore this file"), this, [this, path] {
        for (int i = 0; i < changesTree->topLevelItemCount(); ++i) {
            QTreeWidgetItem *row = changesTree->topLevelItem(i);
            if (row->data(0, IndexRole).isValid()) {
                row->setCheckState(0, row->data(0, PathRole).toString() == path ? Qt::Checked : Qt::Unchecked);
            }
        }
        restoreCheckedFiles();
    });
    menu.exec(changesTree->viewport()->mapToGlobal(pos));
}

void MainWindow::scheduleChanged(int index)
{
    const auto frequency = Schedule::Frequency(comboSchedule->itemData(index).toInt());
    QString error;
    if (!Schedule::set(git.folder(), git.gitDir(), systemFolder(), frequency, &error)) {
        updateSchedule();
        QMessageBox box(QMessageBox::Warning, tr("Something went wrong"),
                        tr("Automatic checkpoints could not be changed."), QMessageBox::Ok, this);
        box.setDetailedText(error);
        box.exec();
        return;
    }
    updateSchedule(); // clear a previous read error or show a new one
    if (frequency == Schedule::Frequency::Off) {
        notification->showMessage(NotificationBar::Type::Info, tr("Automatic checkpoints are turned off."));
    } else if (frequency == Schedule::Frequency::Daily) {
        notification->showMessage(NotificationBar::Type::Success,
                                  tr("Daily checkpoints are on. A missed day is caught up when the computer is on again."));
    } else {
        notification->showMessage(
            NotificationBar::Type::Success,
            tr("<b>Automatic checkpoints: %1.</b> A checkpoint is only made when something changed. "
               "The computer must be on at that time.")
                .arg(comboSchedule->itemText(index).toLower()));
    }
}

void MainWindow::deleteAllCheckpoints()
{
    if (checkpointList.isEmpty()) {
        notification->showMessage(NotificationBar::Type::Info, tr("This folder has no checkpoints."));
        return;
    }
    QString info = tr("Your files stay as they are, but you will no longer be able to go back to earlier versions.");
    if (git.storage() == Git::Storage::InFolder) {
        info += QStringLiteral("<br><br>")
                + tr("The checkpoints of this folder are kept in its hidden “.git” folder, which will be deleted. If "
                     "this folder is a programming project that uses git, its whole history is deleted too.");
    }
    QMessageBox box(QMessageBox::Warning, tr("Delete all checkpoints"),
                    QStringLiteral("<b>%1</b>")
                        .arg(tr("Delete all %n checkpoint(s) of “%1”?", nullptr, int(checkpointList.size()))
                                 .arg(htmlEscape(folderName->text()))),
                    QMessageBox::Cancel, this);
    box.setInformativeText(info);
    QPushButton *remove = box.addButton(tr("Delete checkpoints"), QMessageBox::DestructiveRole);
    box.setDefaultButton(QMessageBox::Cancel);
    box.exec();
    if (box.clickedButton() != remove) {
        return;
    }
    setBusy(true);
    QString error;
    if (!Schedule::set(git.folder(), git.gitDir(), systemFolder(), Schedule::Frequency::Off, &error)) {
        setBusy(false);
        QMessageBox problem(QMessageBox::Warning, tr("Checkpoints kept"),
                            tr("The checkpoints were kept because File Rewind could not verify that "
                               "automatic checkpoints are off for this folder."), QMessageBox::Ok, this);
        problem.setDetailedText(error);
        problem.exec();
        return;
    }
    const bool ok = git.deleteAllCheckpoints();
    setBusy(false);
    if (!ok) {
        showFailure(tr("The checkpoints could not be deleted."));
    }
    git.setFolder(git.folder());
    refresh();
    if (ok) {
        notification->showMessage(NotificationBar::Type::Info, tr("All checkpoints of this folder were deleted."));
    }
}

void MainWindow::showHelp()
{
    QString path = QStringLiteral("/usr/share/doc/file-rewind/help.html");
    const QString local = QCoreApplication::applicationDirPath() + QStringLiteral("/../docs/help.html");
    if (!QFile::exists(path) && QFile::exists(local)) {
        path = QFileInfo(local).canonicalFilePath();
    }
    displayDoc(path, tr("%1 Help").arg(tr("File Rewind")));
}

void MainWindow::showAbout()
{
    displayAboutMsgBox(
        tr("About %1").arg(tr("File Rewind")),
        R"(<p align="center"><b><h2>File Rewind</h2></b></p><p align="center">)" + tr("Version: ")
            + QApplication::applicationVersion() + "</p><p align=\"center\"><h3>"
            + tr("Save folder checkpoints automatically and bring back earlier versions of your files.")
            + R"(</h3></p><p align="center"><a href="http://mxlinux.org">http://mxlinux.org</a><br /></p><p align="center">)"
            + tr("Copyright (c) MX Linux") + "<br /><br /></p>",
        QStringLiteral("/usr/share/doc/file-rewind/license.html"), tr("%1 License").arg(tr("File Rewind")));
}

void MainWindow::changeEvent(QEvent *event)
{
    QMainWindow::changeEvent(event);
    if (event->type() == QEvent::ApplicationPaletteChange) {
        setStyleSheet(primaryStyle()); // the theme changed between light and dark
        return;
    }
    // Coming back from editing files elsewhere: show the latest state.
    // (Not for system folders, which would ask for the password each time.)
    if (event->type() == QEvent::ActivationChange && isActiveWindow() && !busy && !git.folder().isEmpty()
        && !git.needsElevation() && pages->currentIndex() != WelcomePage && lastRefresh.isValid()
        && lastRefresh.secsTo(QDateTime::currentDateTime()) >= 2 && !QApplication::activeModalWidget()) {
        refresh();
    }
}
