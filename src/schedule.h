/**********************************************************************
 *  schedule.h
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
#ifndef SCHEDULE_H
#define SCHEDULE_H

#include <QString>

// Automatic checkpoints through cron. Folders the user owns go in the user's
// crontab; system folders go in /etc/cron.d/restore-gui (run as root).
// Each entry runs: restore-gui --auto-checkpoint '<folder>'
namespace Schedule
{
enum class Frequency { Off, Hourly, Daily, Weekly, AtStartup };

[[nodiscard]] Frequency current(const QString &folder, bool system);
void setSystemCronFileForTesting(const QString &path); // empty: the real one
void setUserCrontabForTesting(const QString &program); // absolute test executable; empty: crontab
// store: the folder's checkpoint store (system jobs are only created for a store root owns)
bool set(const QString &folder, const QString &store, bool system, Frequency frequency, QString *error = nullptr);
} // namespace Schedule

#endif // SCHEDULE_H
