/**********************************************************************
 *  reminder.cpp
 **********************************************************************
 * Copyright (C) 2026 MX Authors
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
#include "reminder.h"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusReply>
#include <QDate>
#include <QFileInfo>
#include <QProcess>
#include <QSettings>
#include <QTimer>

#include "git.h"

namespace
{
const QString service = QStringLiteral("org.freedesktop.Notifications");
const QString path = QStringLiteral("/org/freedesktop/Notifications");
const QString interface = QStringLiteral("org.freedesktop.Notifications");
const QString keyEnabled = QStringLiteral("reminders");
const QString keyLastShown = QStringLiteral("lastReminder");

constexpr int maxWaitMs = 30 * 60 * 1000; // give up waiting for a click after half an hour

QString folderName(const QString &folder)
{
    const QString name = QFileInfo(folder).fileName();
    return name.isEmpty() ? folder : name;
}
} // namespace

Reminder::Reminder(QObject *parent)
    : QObject(parent)
{
}

bool Reminder::enabled()
{
    return QSettings().value(keyEnabled, true).toBool();
}

void Reminder::setEnabled(bool on)
{
    QSettings().setValue(keyEnabled, on);
}

int Reminder::run(int delaySeconds)
{
    if (Cmd::isRoot() || !enabled()) {
        return EXIT_SUCCESS;
    }
    if (QSettings().value(keyLastShown).toDate() == QDate::currentDate()) {
        return EXIT_SUCCESS; // once a day is enough
    }
    if (!QDBusConnection::sessionBus().isConnected()) {
        return EXIT_SUCCESS;
    }
    // Most people never protect a folder: don't keep a process waiting at every login for them
    if (Git::protectedFolders().isEmpty() && QSettings().value(QStringLiteral("recentFolders")).toStringList().isEmpty()) {
        return EXIT_SUCCESS;
    }
    // Let the desktop finish starting before running git
    QTimer::singleShot(delaySeconds * 1000, this, &Reminder::check);
    QTimer::singleShot(delaySeconds * 1000 + maxWaitMs, this, &Reminder::quitWhenIdle);
    return QCoreApplication::exec();
}

QList<Reminder::StaleFolder> Reminder::findStaleFolders(const QDateTime &now)
{
    QStringList candidates = Git::protectedFolders();
    for (const QString &folder : QSettings().value(QStringLiteral("recentFolders")).toStringList()) {
        if (!candidates.contains(folder)) {
            candidates << folder;
        }
    }

    QList<StaleFolder> result;
    for (const QString &folder : std::as_const(candidates)) {
        if (!Git::folderEligibilityError(folder).isEmpty()) {
            continue;
        }
        Git git(folder);
        if (git.needsElevation() || git.folderState() != Git::Presence::Present || !git.isProtected()) {
            continue;
        }
        const QList<Checkpoint> checkpoints = git.checkpoints();
        if (checkpoints.isEmpty()) {
            continue;
        }
        constexpr int secondsPerDay = 24 * 60 * 60;
        const qint64 days = checkpoints.first().when.secsTo(now) / secondsPerDay;
        if (days < staleDays) {
            continue;
        }
        const ChangeScan scan = git.changesSince(checkpoints.first().id, true);
        if (!scan.ok()) {
            qWarning().noquote() << folder << scan.error;
            continue;
        }
        if (!scan.incompleteNote.isEmpty()) {
            qWarning().noquote() << folder << scan.incompleteNote;
        }
        const int changes = int(scan.changeCount());
        if (changes > 0) {
            result.append({git.folder(), changes, days});
        }
    }
    return result;
}

void Reminder::check()
{
    stale = findStaleFolders(QDateTime::currentDateTime());
    if (stale.isEmpty()) {
        QCoreApplication::quit();
        return;
    }

    QString summary;
    QString body;
    if (stale.size() == 1) {
        const StaleFolder &folder = stale.first();
        summary = tr("Unsaved changes in “%1”").arg(folderName(folder.path));
        body = tr("%n file(s) changed since the last checkpoint", nullptr, folder.changes) + ' '
               + tr("(%n day(s) ago).", nullptr, int(folder.days));
    } else {
        QStringList names;
        for (const StaleFolder &folder : std::as_const(stale)) {
            names << folderName(folder.path);
        }
        summary = tr("%n folder(s) have unsaved changes", nullptr, int(stale.size()));
        body = names.join(QStringLiteral(", ")) + '\n'
               + tr("Each folder’s last checkpoint is at least %n day(s) old.", nullptr, staleDays);
    }
    notificationId = notify(summary, body,
                            {QStringLiteral("save"), tr("Save checkpoint now"), QStringLiteral("default"),
                             tr("Open File Rewind")});
    if (notificationId == 0) {
        QCoreApplication::quit();
        return;
    }
    QSettings().setValue(keyLastShown, QDate::currentDate());

    QDBusConnection bus = QDBusConnection::sessionBus();
    bus.connect(service, path, interface, QStringLiteral("ActionInvoked"), this,
                SLOT(actionInvoked(uint, QString)));
    bus.connect(service, path, interface, QStringLiteral("NotificationClosed"), this,
                SLOT(notificationClosed(uint, uint)));
}

uint Reminder::notify(const QString &summary, const QString &body, const QStringList &actions)
{
    QDBusInterface notifications(service, path, interface, QDBusConnection::sessionBus());
    if (!notifications.isValid()) {
        return 0;
    }
    const QVariantMap hints {{QStringLiteral("desktop-entry"), QStringLiteral("file-rewind")}};
    const QDBusReply<uint> reply
        = notifications.call(QStringLiteral("Notify"), tr("File Rewind"), uint(0), QStringLiteral("file-rewind"),
                             summary, body, actions, hints, int(-1));
    return reply.isValid() ? reply.value() : 0;
}

void Reminder::actionInvoked(uint id, const QString &action)
{
    if (id != notificationId) {
        return;
    }
    if (action == QLatin1String("save")) {
        working = true;
        saveCheckpoints();
        working = false;
    } else {
        QProcess::startDetached(QCoreApplication::applicationFilePath(), {stale.first().path});
    }
    QCoreApplication::quit();
}

void Reminder::notificationClosed(uint id, uint reason)
{
    Q_UNUSED(reason)
    // Some notification servers send "closed" just before the action; give it a moment
    if (id == notificationId) {
        QTimer::singleShot(2000, this, &Reminder::quitWhenIdle);
    }
}

void Reminder::quitWhenIdle()
{
    if (!working) {
        QCoreApplication::quit();
    }
}

void Reminder::saveCheckpoints()
{
    QStringList saved;
    QStringList incomplete; // left something out (with or without a new checkpoint)
    QStringList unchanged;
    QStringList failed;
    for (const StaleFolder &folder : std::as_const(stale)) {
        Git git(folder.path);
        const auto result = git.createCheckpoint(tr("Checkpoint from reminder"));
        if (result == Git::Result::Failed) {
            failed << folderName(folder.path);
        } else if (git.incomplete()) {
            incomplete << folderName(folder.path);
        } else if (result == Git::Result::NothingToSave) {
            unchanged << folderName(folder.path);
        } else {
            saved << folderName(folder.path);
        }
    }
    const QString separator = QStringLiteral(", ");
    QStringList lines;
    if (!failed.isEmpty()) {
        lines << tr("Not saved: %1").arg(failed.join(separator));
    }
    if (!incomplete.isEmpty()) {
        lines << tr("Not completely saved: %1").arg(incomplete.join(separator));
    }
    if (!saved.isEmpty()) {
        lines << tr("Saved: %1").arg(saved.join(separator));
    }
    if (!unchanged.isEmpty()) {
        lines << tr("Nothing had changed: %1").arg(unchanged.join(separator));
    }
    const QString title = !failed.isEmpty()       ? tr("Some checkpoints could not be saved")
                          : !incomplete.isEmpty() ? tr("Some checkpoints are not complete")
                          : !saved.isEmpty()      ? tr("Checkpoint saved")
                                                  : tr("No checkpoint was needed");
    if (!failed.isEmpty() || !incomplete.isEmpty()) {
        lines << tr("Open File Rewind and create a checkpoint there to see the details.");
    }
    notify(title, lines.join('\n'), {});
}
