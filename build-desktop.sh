#!/bin/sh
# Build the DDR Ultramix 4 executable from your own disc image in rom/ on Linux;
# build-desktop.cmd is the Windows one, and scripts/build.py says what each step
# does. Needs Python 3.10+ with capstone, CMake 3.20+, a C/C++ compiler (Clang
# preferred) and what recompose's runtime needs (recompose's
# tools/linux/install_deps.sh). Untested on Linux so far: no title has been run
# there yet (recompose's README).
set -e
cd "$(dirname "$0")"

if ! command -v python3 >/dev/null 2>&1; then
    echo "python3 was not found." >&2
    exit 1
fi
# Clang where installed: the generated C is large, and Clang builds it about
# three times faster than GCC. CC/CXX set by the caller win.
if [ -z "$CC" ] && command -v clang >/dev/null 2>&1 && command -v clang++ >/dev/null 2>&1; then
    export CC=clang CXX=clang++
fi
exec python3 scripts/build.py "$@"
