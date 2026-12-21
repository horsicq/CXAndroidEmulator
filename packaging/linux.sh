#!/usr/bin/env bash
set -euo pipefail

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
packager="$here/../dep/CXEmulator/packaging/package.cmake"
if [ ! -f "$packager" ]; then
    packager="$here/../../CXEmulator/packaging/package.cmake"
fi
cmake "$@" "-DCX_PACKAGE_SOURCE=$here/.." -P "$packager"
