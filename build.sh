#!/bin/bash

# **********************************************************************
# * Copyright (C) 2017-2025 MX Authors
# *
# * Authors: Adrian
# *          MX Linux <http://mxlinux.org>
# *
# * This file is part of file-rewind.
# *
# * file-rewind is free software: you can redistribute it and/or modify
# * it under the terms of the GNU General Public License as published by
# * the Free Software Foundation, either version 3 of the License, or
# * (at your option) any later version.
# *
# * file-rewind is distributed in the hope that it will be useful,
# * but WITHOUT ANY WARRANTY; without even the implied warranty of
# * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# * GNU General Public License for more details.
# *
# * You should have received a copy of the GNU General Public License
# * along with file-rewind.  If not, see <http://www.gnu.org/licenses/>.
# **********************************************************************/

set -e

# Default values
BUILD_DIR="build"
BUILD_TYPE="Release"
USE_CLANG=false
CLEAN=false
DEBIAN_BUILD=false

# Parse command line arguments
while [[ $# -gt 0 ]]; do
    case $1 in
        -d|--debug)
            BUILD_TYPE="Debug"
            shift
            ;;
        -c|--clang)
            USE_CLANG=true
            shift
            ;;
        --clean)
            CLEAN=true
            shift
            ;;
        --debian)
            DEBIAN_BUILD=true
            shift
            ;;
        -h|--help)
            echo "Usage: $0 [OPTIONS]"
            echo "Options:"
            echo "  -d, --debug     Build in Debug mode (default: Release)"
            echo "  -c, --clang     Use clang compiler"
            echo "  --clean         Clean build directory before building"
            echo "  --debian        Build Debian package"
            echo "  -h, --help      Show this help message"
            exit 0
            ;;
        *)
            echo "Unknown option: $1"
            exit 1
            ;;
    esac
done

# This package's own build outputs in the parent folder, which other projects share. Their names are
# exactly "<source>_<version>_<kind>.<ext>" for the version being built (epoch left out), where kind
# is a Debian architecture, "all" or "source": the .build logs, .buildinfo files and .changes
# manifests, and the files each manifest lists.
package_names() {
    local source version kind file
    source=$(dpkg-parsechangelog -S Source)
    version=$(dpkg-parsechangelog -S Version)
    version=${version#*:}
    PREFIX="../${source}_${version}_"
    local -A kinds=([all]=1 [source]=1)
    while read -r kind; do
        kinds[$kind]=1
    done < <(dpkg-architecture -L)
    LOGS=()
    MANIFESTS=()
    for file in "$PREFIX"*; do
        kind=${file#"$PREFIX"}
        case $kind in
        *.build | *.buildinfo | *.changes) ;;
        *) continue ;;
        esac
        # a regular file (not a link to someone else's), with a real kind before the extension
        if [[ -f $file && ! -L $file && -n ${kinds[${kind%.*}]:-} ]]; then
            if [[ $kind == *.changes ]]; then
                MANIFESTS+=("$file")
            else
                LOGS+=("$file")
            fi
        fi
    done
}

# Everything to move into debs/, each path once; fails (moving nothing) unless there is at least
# one manifest, every manifest can be read and lists files, and every listed file is there
package_artifacts() {
    package_names
    ARTIFACTS=()
    local -A seen=()
    local file listed files
    if ((${#MANIFESTS[@]} == 0)); then
        echo "No .changes file for this version was found next to the source folder" >&2
        return 1
    fi
    for file in "${LOGS[@]}" "${MANIFESTS[@]}"; do
        seen[$file]=1
        ARTIFACTS+=("$file")
    done
    for file in "${MANIFESTS[@]}"; do
        # The "Files" field, read as dpkg reads it (Deb822): one "md5sum size section priority name"
        # entry per line
        if ! files=$(perl -MDpkg::Control -e '
                my $changes = Dpkg::Control->new(type => CTRL_FILE_CHANGES);
                $changes->load($ARGV[0]);
                my $list = $changes->{Files} // exit 2;
                for (split /\n/, $list) {
                    my @entry = split " ";
                    next unless @entry;
                    exit 2 unless @entry == 5;
                    print "$entry[4]\n";
                }' "$file") || [[ -z $files ]]; then
            echo "Cannot read the list of files in $file" >&2
            return 1
        fi
        while read -r listed; do
            if [[ $listed == */* || ! -f ../$listed || -L ../$listed ]]; then
                echo "$file lists $listed, which is not next to the source folder" >&2
                return 1
            fi
            if [[ -z ${seen[../$listed]:-} ]]; then
                seen[../$listed]=1
                ARTIFACTS+=("../$listed")
            fi
        done <<<"$files"
    done
}

# Build Debian package
if [ "$DEBIAN_BUILD" = true ]; then
    echo "Building Debian package..."
    debuild -us -uc

    echo "Creating debs directory and moving debian artifacts..."
    mkdir -p debs
    package_artifacts || exit 1
    mv -- "${ARTIFACTS[@]}" debs/

    echo "Cleaning build directory and debian artifacts..."
    rm -rf "$BUILD_DIR"
    rm -f debian/*.debhelper.log debian/*.substvars debian/files
    rm -rf debian/.debhelper/ debian/file-rewind/ obj-*/
    rm -f translations/*.qm src/version.h

    echo "Debian package build completed!"
    echo "Debian artifacts moved to debs/ directory"
    exit 0
fi

# Clean build directory if requested
if [ "$CLEAN" = true ]; then
    echo "Cleaning build directory and debian artifacts..."
    rm -rf "$BUILD_DIR"
    rm -f debian/*.debhelper.log debian/*.substvars debian/files
    rm -rf debian/.debhelper/ debian/file-rewind/ obj-*/
    rm -f translations/*.qm src/version.h
    # This version's own debuild logs in the parent folder, by exact name (its packages stay)
    package_names
    if ((${#LOGS[@]})); then
        rm -f -- "${LOGS[@]}"
    fi
fi

# Create build directory
mkdir -p "$BUILD_DIR"

# Configure CMake with Ninja
echo "Configuring CMake with Ninja generator..."
CMAKE_ARGS=(
    -G Ninja
    -B "$BUILD_DIR"
    -DCMAKE_BUILD_TYPE="$BUILD_TYPE"
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
)

if [ "$USE_CLANG" = true ]; then
    CMAKE_ARGS+=(-DUSE_CLANG=ON)
    echo "Using clang compiler"
fi

cmake "${CMAKE_ARGS[@]}"

# Build the project
echo "Building project with Ninja..."
cmake --build "$BUILD_DIR" --parallel

echo "Build completed successfully!"
echo "Executable: $BUILD_DIR/file-rewind"
