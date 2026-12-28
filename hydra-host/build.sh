#!/bin/sh
# Builds the Hydra host on Linux or macOS into build/.
# Required environment: CMAKE_PREFIX_PATH, where the libraries are installed (see README.md).
# Optional: Python3_ROOT_DIR, the Python that OpenUSD was built with, when CMake cannot find it.
set -e
[ -n "${CMAKE_PREFIX_PATH:-}" ] || { echo "CMAKE_PREFIX_PATH is not set: it names the installs of the libraries, see hydra-host/README.md" >&2; exit 1; }
here=$(cd "$(dirname "$0")" && pwd)
cmake -S "$here" -B "$here/build" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build "$here/build"
