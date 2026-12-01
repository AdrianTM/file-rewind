/**********************************************************************
 *  cmd.h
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
#pragma once

#include <QByteArray>
#include <QString>
#include <QStringList>

class QProcessEnvironment;

// Result of running an external program
struct CmdResult {
    int exitCode {-1};
    QByteArray out;
    QByteArray err;
    bool authCancelled {false}; // pkexec was dismissed or not authorized
    bool failedToStart {false};

    [[nodiscard]] bool ok() const { return exitCode == 0; }
    [[nodiscard]] QString outText() const { return QString::fromUtf8(out).trimmed(); }
    [[nodiscard]] QString errText() const { return QString::fromUtf8(err).trimmed(); }
};

// Runs programs with an argument list (never through a shell, so file names
// with spaces or quotes are safe). The call blocks but keeps the event loop
// running so the GUI repaints while git works.
namespace Cmd
{
CmdResult run(const QString &program, const QStringList &args, const QByteArray &input = {},
              const QString &workDir = {}, const QProcessEnvironment *environment = nullptr);
// One operation of the privileged helper (scripts/helper), through pkexec unless already root.
// The helper only performs a fixed set of checkpoint operations; see the script.
CmdResult runHelper(const QStringList &args, const QByteArray &input = {});
// Tests: run this helper script directly, without pkexec
void setHelperForTesting(const QString &path);
[[nodiscard]] bool isRoot();
} // namespace Cmd
