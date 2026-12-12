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
#include <QFileInfo>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QDebug>
#include <QLockFile>
#include <QProcessEnvironment>
#include <QStandardPaths>
#include <QStringList>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <optional>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cmd.h"
#include "git.h"

namespace
{
QString systemCronFile = QStringLiteral("/etc/cron.d/file-rewind");
QString userCrontab = QStringLiteral("crontab");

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
    // Jobs name the folder and its store: "--auto-checkpoint 'folder' --store 'store'"
    const QString job = ' ' + jobCommand(folder);
    return trimmed.endsWith(job) || trimmed.contains(job + QStringLiteral(" --store "))
           || trimmed.contains(legacyCommand(folder));
}

QString pattern(Schedule::Frequency frequency)
{
    switch (frequency) {
    case Schedule::Frequency::Hourly:
        return QStringLiteral("0 * * * *");
    case Schedule::Frequency::Daily:
        return QStringLiteral("*/15 * * * *");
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
    if (line.trimmed().startsWith(pattern(Schedule::Frequency::Daily) + ' ')) {
        return Schedule::Frequency::Daily;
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

bool readLines(bool system, QStringList *lines, QString *error = nullptr, bool needCrontab = false)
{
    lines->clear();
    if (error) {
        error->clear();
    }
    QString cause;
    if (system) {
        struct stat st {};
        QFile file(systemCronFile);
        if (::lstat(QFile::encodeName(systemCronFile).constData(), &st) < 0) {
            if (errno == ENOENT) {
                return true;
            }
            cause = QString::fromLocal8Bit(std::strerror(errno));
        } else if (S_ISREG(st.st_mode) && file.open(QIODevice::ReadOnly)) {
            const QByteArray content = file.readAll();
            if (file.error() == QFile::NoError) {
                *lines = QString::fromUtf8(content).split('\n');
                return true;
            }
        }
        if (file.error() != QFile::NoError) {
            cause = file.errorString();
        }
        cause = cause.isEmpty() ? systemCronFile : systemCronFile + QStringLiteral(": ") + cause;
    } else {
        auto environment = QProcessEnvironment::systemEnvironment();
        environment.insert(QStringLiteral("LC_ALL"), QStringLiteral("C"));
        environment.insert(QStringLiteral("LANGUAGE"), QString());
        const CmdResult result = Cmd::run(userCrontab, {QStringLiteral("-l")}, {}, {}, &environment);
        if (result.ok()) {
            *lines = QString::fromUtf8(result.out).split('\n');
            return true;
        }
        // crontab also exits with 1 on access errors. Only its no-table diagnostic means empty.
        if (result.exitCode == 1 && result.out.isEmpty() && result.err.startsWith("no crontab for ")
            && !result.err.trimmed().contains('\n')) {
            return true;
        }
        if (result.failedToStart && !needCrontab) {
            return true; // No personal schedule can run without crontab.
        }
        cause = result.failedToStart ? QCoreApplication::translate("Schedule", "Is the “cron” package installed?")
                                     : result.errText();
    }
    if (error) {
        *error = QCoreApplication::translate("Schedule", "Could not read the list of scheduled tasks.");
        if (!cause.isEmpty()) {
            *error += '\n' + cause;
        }
    }
    return false;
}
} // namespace

void Schedule::setSystemCronFileForTesting(const QString &path)
{
    systemCronFile = path.isEmpty() ? QStringLiteral("/etc/cron.d/file-rewind") : path;
}

void Schedule::setUserCrontabForTesting(const QString &program)
{
    userCrontab = program.isEmpty() ? QStringLiteral("crontab") : program;
}

std::optional<Schedule::Frequency> Schedule::current(const QString &folder, bool system, QString *error)
{
    QStringList lines;
    if (!readLines(system, &lines, error)) {
        return std::nullopt;
    }
    const QString job = ' ' + jobCommand(folder);
    for (const QString &line : lines) {
        if (!belongsTo(line, folder)) {
            continue;
        }
        // A system job that names the folder but not its store (right after it) is refused when it
        // runs, so it shows as off until turned on again, which replaces it. The oldest jobs run
        // git directly and do run, so they show as on and can be turned off.
        const bool bound = line.contains(job + QStringLiteral(" --store '"));
        const bool direct = line.contains(legacyCommand(folder));
        if (!system || bound || direct) {
            return frequencyOf(line);
        }
    }
    return Frequency::Off;
}

bool Schedule::set(const QString &folder, const QString &store, bool system, Frequency frequency, QString *error)
{
    // A line break in the name would start a new line in the cron table
    if (frequency != Frequency::Off && (folder.contains('\n') || folder.contains('\r'))) {
        if (error) {
            *error = QCoreApplication::translate("Schedule", "Folder names containing line breaks are not supported.");
        }
        return false;
    }
    QStringList lines;
    // Every personal job shares one table. Keep the lock through installation and readback.
    std::optional<QLockFile> lock;
    if (!system) {
        const QString runtime = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
        if (!runtime.isEmpty()) {
            lock.emplace(runtime + QStringLiteral("/file-rewind-crontab.lock"));
            lock->setStaleLockTime(0);
        }
        if (!lock || !lock->tryLock(5000)) {
            if (error) {
                *error = QCoreApplication::translate("Schedule", "Could not lock the list of scheduled tasks.");
            }
            return false;
        }
    }
    const auto mine = [&folder](const QString &line) { return belongsTo(line, folder); };
    if (!system || frequency == Frequency::Off) {
        if (readLines(system, &lines, error, frequency != Frequency::Off)) {
            if (lines.removeIf(mine) == 0 && frequency == Frequency::Off) {
                return true; // verified off; leave unrelated jobs alone
            }
        } else if (!system) {
            return false;
        }
        // If a system table couldn't be read here, the privileged helper can still remove the job.
    }
    CmdResult result;
    if (system) {
        // Root's jobs are written by the privileged helper, which builds the line itself and only
        // ever runs the installed program (never one a user could replace)
        static const char *const words[] = {"off", "hourly", "daily", "weekly", "startup"};
        result = Cmd::runHelper(
            {QStringLiteral("schedule"), store, folder, QString::fromLatin1(words[static_cast<int>(frequency)])});
    } else {
        while (!lines.isEmpty() && lines.last().trimmed().isEmpty()) {
            lines.removeLast();
        }
        if (frequency != Frequency::Off) {
            const QString program = cronQuote(QCoreApplication::applicationFilePath());
            lines << pattern(frequency) + QStringLiteral(" test ! -x ") + program + QStringLiteral(" || ") + program
                         + (frequency == Frequency::Daily ? QStringLiteral(" --daily ") : QStringLiteral(" "))
                         + jobCommand(folder) + QStringLiteral(" --store ") + cronQuote(store);
        }
        const QByteArray content = lines.isEmpty() ? QByteArray() : (lines.join('\n') + '\n').toUtf8();
        result = Cmd::run(userCrontab, {QStringLiteral("-")}, content);
    }
    // If crontab disappeared between reading and writing, recheck before declaring the schedule off.
    const bool lostCrontab = !system && result.failedToStart && frequency == Frequency::Off;
    if (!result.ok() && !lostCrontab) {
        if (error) {
            *error = result.authCancelled ? QCoreApplication::translate("Schedule", "Administrator permission was not given.")
                                          : result.errText();
        }
        return false;
    }
    if (frequency == Frequency::Off) {
        if (!readLines(system, &lines, error)) {
            return false;
        }
        if (std::any_of(lines.cbegin(), lines.cend(), mine)) {
            if (error) {
                *error = QCoreApplication::translate("Schedule", "An automatic checkpoint is still scheduled for this folder.");
            }
            return false;
        }
    }
    return true;
}

namespace
{
int openPrivateDirectory(int parent, const QByteArray &name)
{
    if (::mkdirat(parent, name.constData(), 0700) < 0 && errno != EEXIST) {
        return -1;
    }
    const int fd = ::openat(parent, name.constData(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    struct stat st {};
    if (::fstat(fd, &st) == 0 && st.st_uid == ::getuid() && (st.st_mode & 07777) == 0700) {
        return fd;
    }
    ::close(fd);
    return -1;
}

bool openDailyStamp(QFile &stamp, const QString &folder, const QString &store)
{
    const QFileInfo root(Cmd::isRoot() ? Git::systemStoreRoot() : Git::userStoreRoot());
    const QString parent = root.absolutePath();
    if (Cmd::isRoot() ? !Git::isTrustedPath(parent, 0) : !QDir().mkpath(parent)) {
        return false;
    }
    const int parentFd = ::open(QFile::encodeName(parent).constData(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (parentFd < 0) {
        return false;
    }
    const int rootFd = openPrivateDirectory(parentFd, QFile::encodeName(root.fileName()));
    ::close(parentFd);
    if (rootFd < 0) {
        return false;
    }
    const int dailyFd = openPrivateDirectory(rootFd, "daily");
    ::close(rootFd);
    if (dailyFd < 0) {
        return false;
    }
    const QByteArray id = QCryptographicHash::hash(folder.toUtf8() + '\0' + store.toUtf8(),
                                                   QCryptographicHash::Sha256).toHex();
    const int fd = ::openat(dailyFd, id.constData(), O_RDWR | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600);
    ::close(dailyFd);
    if (fd < 0) {
        return false;
    }
    struct stat st {};
    if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == ::getuid() && st.st_nlink == 1
        && (st.st_mode & 07777) == 0600 && stamp.open(fd, QIODevice::ReadWrite, QFileDevice::AutoCloseHandle)) {
        return true;
    }
    ::close(fd);
    return false;
}
} // namespace

int Schedule::runCheckpoint(const QString &folder, const QString &store, bool daily)
{
    QFile stamp;
    QByteArray lastSuccess;
    QDateTime lastFailure;
    if (daily) {
        if (!QDir::isAbsolutePath(folder) || !QDir::isAbsolutePath(store)) {
            qWarning("--daily requires an absolute --auto-checkpoint folder and --store.");
            return 1;
        }
        if (!openDailyStamp(stamp, folder, store)) {
            qWarning().noquote() << "Could not open the private daily checkpoint record for" << folder;
            return 1;
        }
        if (::flock(stamp.handle(), LOCK_EX | LOCK_NB) < 0) {
            if (errno == EWOULDBLOCK) {
                return 0; // A check of this same folder and store is already in progress.
            }
            qWarning("Could not lock the daily checkpoint record: %s", std::strerror(errno));
            return 1;
        }
        // First line: date last completed. Second line, when present: last failed attempt with UTC offset.
        const auto lines = stamp.read(128).split('\n');
        if (stamp.error() != QFileDevice::NoError) {
            qWarning().noquote() << "Could not read the daily checkpoint record:" << stamp.errorString();
            return 1;
        }
        lastSuccess = lines.value(0);
        lastFailure = QDateTime::fromString(QString::fromLatin1(lines.value(1)), Qt::ISODate);
        const QDateTime now = QDateTime::currentDateTime();
        const qint64 elapsed = lastFailure.secsTo(now);
        if (lastSuccess == now.date().toString(QStringLiteral("yyyyMMdd")).toLatin1()
            || (lastFailure.date() == now.date() && elapsed >= 0 && elapsed < 3600)) {
            return 0;
        }
    }

    QString message;
    bool incomplete = false;
    const auto result = Git::autoCheckpoint(folder, store, &message, &incomplete);
    const QDateTime finished = QDateTime::currentDateTime();
    const bool failed = result == Git::Result::Failed;
    if (!message.isEmpty() && (!daily || !failed || lastFailure.date() != finished.date())) {
        qWarning().noquote() << message; // cron mails the first failure of the day
    }
    if (daily) {
        const QByteArray record = failed
            ? lastSuccess + '\n' + finished.toOffsetFromUtc(finished.offsetFromUtc()).toString(Qt::ISODate).toLatin1() + '\n'
            : finished.date().toString(QStringLiteral("yyyyMMdd")).toLatin1() + '\n';
        if (!stamp.seek(0) || stamp.write(record) != record.size() || !stamp.flush() || !stamp.resize(record.size())) {
            qWarning().noquote() << "Could not update the daily checkpoint record:" << stamp.errorString();
            return 1;
        }
    }
    switch (result) {
    case Git::Result::Failed:
        return 1;
    case Git::Result::Partial:
        return 2;
    case Git::Result::NothingToSave:
        return incomplete ? 3 : 0;
    case Git::Result::Created:
        return 0;
    }
    Q_UNREACHABLE();
}
