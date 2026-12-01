/**********************************************************************
 *  schedule.cpp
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
#include "schedule.h"

#include <QCoreApplication>
#include <QFile>
#include <QStringList>

#include "cmd.h"

namespace
{
const QString systemCronFile = QStringLiteral("/etc/cron.d/restore-gui");

// Single-quote for the shell that cron uses; '%' is special to cron
QString cronQuote(const QString &text)
{
    QString quoted = text;
    quoted.replace('\'', QStringLiteral("'\\''"));
    quoted.replace('%', QStringLiteral("\\%"));
    return '\'' + quoted + '\'';
}

QString jobCommand(const QString &folder)
{
    return QStringLiteral("--auto-checkpoint ") + cronQuote(folder);
}

// Entries written by older versions of the program
QString legacyCommand(const QString &folder)
{
    return QStringLiteral("cd %1 && git add . && git commit -m \"Scheduled checkpoint\"").arg(folder);
}

bool belongsTo(const QString &line, const QString &folder)
{
    const QString trimmed = line.trimmed();
    if (trimmed.startsWith('#')) {
        return false;
    }
    return trimmed.endsWith(jobCommand(folder)) || trimmed.contains(legacyCommand(folder));
}

QString pattern(Schedule::Frequency frequency)
{
    switch (frequency) {
    case Schedule::Frequency::Hourly:
        return QStringLiteral("0 * * * *");
    case Schedule::Frequency::Daily:
        return QStringLiteral("30 12 * * *");
    case Schedule::Frequency::Weekly:
        return QStringLiteral("30 12 * * 1");
    case Schedule::Frequency::AtStartup:
        return QStringLiteral("@reboot");
    case Schedule::Frequency::Off:
        break;
    }
    return {};
}

Schedule::Frequency frequencyOf(const QString &line)
{
    const QStringList fields = line.simplified().split(' ');
    if (fields.isEmpty()) {
        return Schedule::Frequency::Off;
    }
    if (fields.first() == QLatin1String("@reboot")) {
        return Schedule::Frequency::AtStartup;
    }
    if (fields.first() == QLatin1String("@hourly")) {
        return Schedule::Frequency::Hourly;
    }
    if (fields.first() == QLatin1String("@weekly")) {
        return Schedule::Frequency::Weekly;
    }
    if (fields.first().startsWith('@') || fields.size() < 5) {
        return Schedule::Frequency::Daily;
    }
    if (fields.at(1) == QLatin1String("*")) {
        return Schedule::Frequency::Hourly;
    }
    if (fields.at(4) != QLatin1String("*")) {
        return Schedule::Frequency::Weekly;
    }
    return Schedule::Frequency::Daily;
}

QStringList readLines(bool system, bool *ok)
{
    *ok = true;
    if (system) {
        QFile file(systemCronFile);
        if (!file.exists()) {
            return {};
        }
        if (!file.open(QIODevice::ReadOnly)) {
            *ok = false;
            return {};
        }
        return QString::fromUtf8(file.readAll()).split('\n');
    }
    const CmdResult result = Cmd::run(QStringLiteral("crontab"), {QStringLiteral("-l")});
    if (!result.ok()) {
        // "no crontab for user" is fine; a missing crontab program is not
        *ok = result.exitCode == 1;
        return {};
    }
    return QString::fromUtf8(result.out).split('\n');
}
} // namespace

Schedule::Frequency Schedule::current(const QString &folder, bool system)
{
    bool ok = false;
    const QStringList lines = readLines(system, &ok);
    for (const QString &line : lines) {
        if (belongsTo(line, folder)) {
            return frequencyOf(line);
        }
    }
    return Frequency::Off;
}

bool Schedule::set(const QString &folder, bool system, Frequency frequency, QString *error)
{
    // A line break in the name would start a new line in the cron table
    if (folder.contains('\n') || folder.contains('\r')) {
        if (error) {
            *error = QCoreApplication::translate("Schedule", "Folder names containing line breaks are not supported.");
        }
        return false;
    }
    bool ok = false;
    QStringList lines = readLines(system, &ok);
    if (!ok) {
        if (error) {
            *error = QCoreApplication::translate("Schedule", "Could not read the list of scheduled tasks. "
                                                             "Is the “cron” package installed?");
        }
        return false;
    }
    lines.removeIf([&folder](const QString &line) { return belongsTo(line, folder); });
    while (!lines.isEmpty() && lines.last().trimmed().isEmpty()) {
        lines.removeLast();
    }
    if (frequency != Frequency::Off) {
        const QString program = QCoreApplication::applicationFilePath();
        lines << pattern(frequency) + (system ? QStringLiteral(" root ") : QStringLiteral(" ")) + cronQuote(program)
                     + ' ' + jobCommand(folder);
    }
    const QByteArray content = lines.isEmpty() ? QByteArray() : (lines.join('\n') + '\n').toUtf8();

    CmdResult result;
    if (system) {
        if (content.isEmpty()) {
            result = Cmd::run(QStringLiteral("/bin/rm"), {QStringLiteral("-f"), systemCronFile}, true);
        } else {
            result = Cmd::run(QStringLiteral("/bin/sh"),
                              {QStringLiteral("-c"), QStringLiteral("umask 022 && cat > \"$1\""), QStringLiteral("sh"),
                               systemCronFile},
                              true, content);
        }
    } else {
        result = Cmd::run(QStringLiteral("crontab"), {QStringLiteral("-")}, false, content);
    }
    if (!result.ok() && error) {
        *error = result.authCancelled
                     ? QCoreApplication::translate("Schedule", "Administrator permission was not given.")
                     : result.errText();
    }
    return result.ok();
}
