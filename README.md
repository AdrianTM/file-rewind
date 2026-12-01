# Restore GUI

A Qt6-based application for managing Git-based checkpoints and restoring functionality. Provides a user-friendly graphical interface to create snapshots and restore files using Git's underlying functionality without requiring Git knowledge.

[![latest packaged version(s)](https://repology.org/badge/latest-versions/restore-gui.svg)](https://repology.org/project/restore-gui/versions)
[![build result](https://build.opensuse.org/projects/home:mx-packaging/packages/restore-gui/badge.svg?type=default)](https://software.opensuse.org//download.html?project=home%3Amx-packaging&package=restore-gui)

## Features

- **Checkpoints of any folder**: save the state of all files in a folder, by hand or automatically (hourly, daily, weekly or at startup)
- **Timeline of changes**: see what changed since any checkpoint, in plain words ("Changed", "New since then", "Deleted since then")
- **Compare and peek**: view the changed lines of a text file, or open the old version of any file without restoring it
- **Find a file**: search everything ever saved, including deleted files, and see every version of one file
- **Reminders**: at login, a notification offers to save a protected folder if it has unsaved changes
  and its last checkpoint is at least a week old (`restore-gui --remind`, started from `/etc/xdg/autostart`;
  can be turned off in the ⋮ menu)
- **File manager integration**: "Earlier versions (Restore GUI)" in Thunar's Send To menu and Dolphin's context menu;
  `restore-gui <file>` opens the versions of that file
- **Restore that can always be undone**: restore single files or the whole folder; the current state is saved first and an Undo button is offered
- **Deleted folders can come back**: checkpoints are stored outside the folder
- **No Git knowledge or setup**: no name/e-mail prompts, no Git terms in the interface
- **System folders**: folders that need administrator rights are handled through polkit
- **Internationalization**: multi-language support with 10+ translations

## Installation

### Prerequisites

- Qt6 (Core, DBus, Gui, Widgets, LinguistTools)
- C++20 compatible compiler (GCC 12+ or Clang)
- CMake 3.16+
- Ninja build system (recommended)
- Git (for underlying functionality)

### Building from Source

#### Quick Build
```bash
./build.sh           # Release build
./build.sh --debug   # Debug build
./build.sh --clean   # Clean rebuild
./build.sh --debian  # Build Debian package
```

#### Manual CMake Build
```bash
cmake -G Ninja -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr
cmake --build build --parallel
sudo cmake --install build
```

The helper, its Polkit action and system schedules use fixed paths under `/usr`.
To stage the complete installation in an empty directory, run
`DESTDIR=/path/to/staging cmake --install build` as an ordinary user.

#### Debian Package Build
```bash
./build.sh --debian
# Or manually:
debuild -us -uc
```

### Package Installation

On MX Linux and compatible Debian-based systems:
```bash
sudo apt update
sudo apt install restore-gui
```

## Usage

1. Launch the application from the application menu, or run `restore-gui [folder or file]` in a terminal
2. Choose a folder and create the first checkpoint
3. Create more checkpoints whenever you like (Ctrl+S), or turn on automatic checkpoints
4. Select a checkpoint in the history to see what changed, compare files, open old versions, or restore

See `docs/help.html` (installed to `/usr/share/doc/restore-gui/help.html`) for the user guide.

### Where checkpoints are stored

- Folders you can write to: `~/.local/share/restore-gui/<name>-<hash>.git`
- System folders: `/var/lib/restore-gui/<name>-<hash>.git` (mode 0700, managed through pkexec)
- Folders that already contain a `.git` directory (for example created by older versions) keep using it

Each store is an ordinary Git repository whose work tree is the folder, so it can be inspected with
`git --git-dir=<store> --work-tree=<folder> log`. Restores never rewrite history; they add commits.

### Automatic checkpoints

Scheduled checkpoints are cron entries (user crontab, or `/etc/cron.d/restore-gui` for system folders) that run
`restore-gui --auto-checkpoint <folder>`, which saves a checkpoint only when something changed.

**Note**: If you need more advanced Git options, use Git directly or other Git GUI programs.

## Technical Details

- **Language**: C++20
- **Framework**: Qt6
- **Build System**: CMake with Ninja generator
- **License**: GPL v3
- **Dependencies**: Git, Qt6, polkit (for privilege escalation)

## Development

### Code Style
- Modern C++20 with Qt6 framework
- Traditional `#ifndef` header guards (`cmd.h` uses `#pragma once`)
- Member variables use camelCase

### Contributing

1. Fork the repository
2. Create a feature branch
3. Follow the existing code style
4. Test your changes thoroughly
5. Submit a pull request

### Translation Contributions

- Please join Translation Forum: https://forum.mxlinux.org/viewforum.php?f=96
- Please register on Transifex: https://forum.mxlinux.org/viewtopic.php?t=38671
- Choose your language and start translating: https://app.transifex.com/anticapitalista/antix-development

## License

This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, either version 3 of the License, or (at your option) any later version.

See [LICENSE](LICENSE) for the full license text.

## Authors

- **Adrian** <adrian@mxlinux.org>
- **MX Linux Team** <http://mxlinux.org>

## Links

- [MX Linux](http://mxlinux.org)
- [Source Repository](https://github.com/AdrianTM/restore-gui)
- [Issue Tracker](https://github.com/AdrianTM/restore-gui/issues)
