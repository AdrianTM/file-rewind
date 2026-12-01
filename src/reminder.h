/**********************************************************************
 *  reminder.h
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
#ifndef REMINDER_H
#define REMINDER_H

#include <QObject>
#include <QStringList>

// Started at login (restore-gui --remind, from /etc/xdg/autostart). If a
// protected folder has changes that have not been saved in a checkpoint for
// a while, shows a desktop notification offering to save a checkpoint now
// or to open the program. Shows at most one reminder a day.
class Reminder : public QObject
{
    Q_OBJECT
public:
    static constexpr int staleDays = 7;

    explicit Reminder(QObject *parent = nullptr);
    int run(int delaySeconds);

    [[nodiscard]] static bool enabled();
    static void setEnabled(bool on);

private slots:
    void actionInvoked(uint id, const QString &action);
    void notificationClosed(uint id, uint reason);

private:
    struct StaleFolder {
        QString path;
        int changes {0};
        qint64 days {0};
    };
    QList<StaleFolder> stale;
    uint notificationId {0};
    bool working {false}; // saving checkpoints: quitting now would also stop the wait for git

    void quitWhenIdle();

    void check();
    [[nodiscard]] static QList<StaleFolder> findStaleFolders();
    uint notify(const QString &summary, const QString &body, const QStringList &actions);
    void saveCheckpoints();
};

#endif // REMINDER_H
