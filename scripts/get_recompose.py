#!/usr/bin/env python3
"""Put recompose, the recompiler this game builds with, into recompose/:
the public repository at the commit DDR Ultramix 4's changes were made on,
the third-party libraries the build uses, and those changes.

    py -3 scripts/get_recompose.py          (Windows; scripts/build.py runs it)
    python3 scripts/get_recompose.py        (Linux)

    --update    the patch changed (after pulling this repository): put
                recompose back to BASE and apply it again. Edits of your own
                inside recompose/ are lost; git-ignored files (DXC) are kept.

recompose is not in this repository (it is about 130 MB with its
libraries). Instead this needs Git, and:

  1. fetches recompose at BASE from REPO_URL (that one commit, not its history)
  2. fetches the libraries the build uses (SUBMODULES), at the versions
     recompose pins, one commit each
  3. applies patches/recompose-ddr.patch: this game's changes to recompose
     (rendering, sound, input, frame pacing, the in-game menu...), which the
     public repository does not have

and writes recompose/.ddr-patch (the patch's SHA-256), so a later run knows
it is done, or that the patch has changed since.

Maintainers: after changing files inside recompose/, run
scripts/make_recompose_patch.py to write the patch again.
"""

import argparse
import hashlib
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
REPO_URL = "https://github.com/Joshspeakman/recompose"
# "Launcher: PLAY is always a game alone; Play Together's Start Game starts
# the one played together", 2026-12-10, on main.
BASE = "bbe8d8ed7829038dd57a31843720d0476d606ad4"
PATCH = ROOT / "patches" / "recompose-ddr.patch"
MARKER = ".ddr-patch"
# The libraries the build uses; recompose's other submodules (Cxbx-Reloaded,
# xemu, nxdk) are references it does not build with, and large.
SUBMODULES = ["third_party/SDL", "third_party/Vulkan-Headers", "third_party/volk",
              "third_party/VulkanMemoryAllocator", "third_party/XbSymbolDatabase",
              "third_party/libsamplerate", "third_party/miniupnp"]


class FetchError(Exception):
    pass


def patch_hash():
    return hashlib.sha256(PATCH.read_bytes()).hexdigest()


def git(dest, *argv, quiet=False):
    """git in dest, with the repository's own line endings (the patch is
    made against them)."""
    cmd = ["git", "-c", "core.autocrlf=false", "-c", "advice.detachedHead=false"]
    cmd += (["-C", str(dest)] if dest else []) + list(argv)
    if not quiet:
        print("  $ git " + " ".join(argv), flush=True)
    r = subprocess.run(cmd, capture_output=quiet, text=True)
    if r.returncode != 0:
        detail = (r.stderr or "").strip() if quiet else "see the output above"
        raise FetchError(f"git {argv[0]} failed ({detail})")
    return r.stdout if quiet else ""


def state(dest):
    """'missing', 'ready', 'stale' (an older patch), 'unpatched' (fetched,
    patch not applied), or 'other' (a folder this did not make)."""
    if not (dest / "scripts" / "recompile.py").is_file():
        return "missing"
    if not (dest / ".git").exists():
        return "other"
    marker = dest / MARKER
    if marker.is_file():
        return "ready" if marker.read_text().strip() == patch_hash() else "stale"
    return "unpatched"


def apply_patch(dest):
    git(dest, "apply", "--whitespace=nowarn", str(PATCH))
    (dest / MARKER).write_text(patch_hash() + "\n")


def fetch(dest):
    if not shutil.which("git"):
        raise FetchError("Git is needed to fetch recompose. Install it from https://git-scm.com/ "
                         "(Windows: Git for Windows), then run this again.")
    if not PATCH.is_file():
        raise FetchError(f"{PATCH} is missing")
    if dest.exists() and any(dest.iterdir()):
        raise FetchError(f"{dest} exists but has no recompose in it; move it away and run this again")
    print(f"  fetching recompose {BASE[:7]} from {REPO_URL}", flush=True)
    dest.mkdir(parents=True, exist_ok=True)
    try:
        git(dest, "init", "-q")
        git(dest, "config", "core.autocrlf", "false")
        git(dest, "remote", "add", "origin", REPO_URL)
        git(dest, "fetch", "--depth", "1", "origin", BASE)
        git(dest, "checkout", "-q", "--detach", "FETCH_HEAD")
        print("  fetching the libraries it builds with (SDL, Vulkan headers, ...)", flush=True)
        git(dest, "submodule", "update", "--init", "--depth", "1", "--", *SUBMODULES)
        print("  applying this game's changes (patches/recompose-ddr.patch)", flush=True)
        apply_patch(dest)
    except FetchError as e:
        raise FetchError(f"{e}\n  Check the internet connection, delete {dest} and run this again.")


def update(dest):
    """The patch changed: back to BASE (ignored files such as DXC stay), then apply it."""
    print("  recompose: this game's patch has changed; applying the new one", flush=True)
    git(dest, "checkout", "-q", "-f", "--detach", BASE)
    git(dest, "clean", "-q", "-f", "-d")
    (dest / MARKER).unlink(missing_ok=True)
    apply_patch(dest)


def ensure(dest, allow_update=True):
    """recompose ready at dest, fetching or re-patching as needed. Returns
    what was found: 'ready' or 'other' (used as it is)."""
    s = state(dest)
    if s == "missing":
        fetch(dest)
        return "ready"
    if s == "unpatched":
        apply_patch(dest)
        return "ready"
    if s == "stale":
        if not allow_update:
            print("  warning: recompose/ was patched with an older patches/recompose-ddr.patch. "
                  "Run scripts/get_recompose.py --update to apply the new one (edits of your "
                  "own in recompose/ are lost).", flush=True)
            return "ready"
        update(dest)
    return s if s == "other" else "ready"


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--update", action="store_true",
                    help="re-apply a changed patch (your own edits in recompose/ are lost)")
    args = ap.parse_args()
    dest = ROOT / "recompose"
    try:
        found = ensure(dest, allow_update=args.update)
    except FetchError as e:
        sys.exit(f"error: {e}")
    if found == "other":
        print(f"{dest} is not a git checkout made by this script; it is used as it is.")
    else:
        print(f"recompose is ready in {dest}")


if __name__ == "__main__":
    main()
