#!/usr/bin/env bash
set -euo pipefail

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
cmake "$@" "-DCX_PACKAGE_SOURCE=$here/.." -P "$here/../../CXEmulator/packaging/package.cmake"
