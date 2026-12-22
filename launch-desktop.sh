#!/bin/sh
# The DDR Ultramix 4 launcher on Linux (scripts/launcher.py): play the game,
# install its downloadable songs, or see how to build it. launch-desktop.cmd
# is the Windows one. Needs Python 3 with Tk (python3-tk on Debian and
# Ubuntu). Untested on Linux so far.
set -e
cd "$(dirname "$0")"

if ! command -v python3 >/dev/null 2>&1; then
    echo "python3 was not found." >&2
    exit 1
fi
exec python3 scripts/launcher.py "$@"
