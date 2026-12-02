/**********************************************************************
 *  cmd.cpp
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
#include "cmd.h"

#include <QCoreApplication>
#include <QDebug>
#include <QEventLoop>
#include <QProcess>

#include <unistd.h>

namespace
{
const QString pkexec = QStringLiteral("/usr/bin/pkexec");

QString testHelper;

QString helperPath()
{
    return QStringLiteral("/usr/lib/file-rewind/helper");
}
} // namespace

bool Cmd::isRoot()
{
    return getuid() == 0;
}

void Cmd::setHelperForTesting(const QString &path)
{
    testHelper = path;
}

CmdResult Cmd::runHelper(const QStringList &args, const QByteArray &input)
{
    CmdResult result;
    if (!testHelper.isEmpty()) {
        result = run(QStringLiteral("/bin/bash"), QStringList {testHelper} + args, input);
    } else if (isRoot()) {
        return run(helperPath(), args, input);
    } else {
        result = run(pkexec, QStringList {helperPath()} + args, input);
    }
    // pkexec: 126 = dialog dismissed, 127 = not authorized
    result.authCancelled = result.exitCode == 126 || result.exitCode == 127;
    return result;
}

CmdResult Cmd::run(const QString &program, const QStringList &args, const QByteArray &input, const QString &workDir,
                   const QProcessEnvironment *environment)
{
    CmdResult result;
    QProcess proc;
    if (!workDir.isEmpty()) {
        proc.setWorkingDirectory(workDir);
    }
    if (environment) {
        proc.setProcessEnvironment(*environment);
    }

    proc.setProgram(program);
    proc.setArguments(args);
    qDebug().noquote() << program << args.join(' ');

    QEventLoop loop;
    QObject::connect(&proc, &QProcess::finished, &loop, &QEventLoop::quit);
    QObject::connect(&proc, &QProcess::errorOccurred, &loop, [&loop](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) {
            loop.quit();
        }
    });
    proc.start();
    if (!proc.waitForStarted()) {
        result.failedToStart = proc.error() == QProcess::FailedToStart;
        result.err = QStringLiteral("Could not start %1").arg(proc.program()).toUtf8();
        return result;
    }
    if (!input.isEmpty()) {
        proc.write(input);
    }
    proc.closeWriteChannel();
    if (proc.state() != QProcess::NotRunning) {
        loop.exec(QEventLoop::ExcludeUserInputEvents);
    }

    result.out = proc.readAllStandardOutput();
    result.err = proc.readAllStandardError();
    result.exitCode = (proc.exitStatus() == QProcess::NormalExit) ? proc.exitCode() : -1;
    if (!result.ok()) {
        qDebug().noquote() << "  exit" << result.exitCode << result.errText();
    }
    return result;
}
