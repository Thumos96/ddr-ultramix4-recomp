#!/usr/bin/env python3
"""Put Microsoft's DXC, the shader compiler the Vulkan renderer needs, into
recompose/third_party/dxc, where the build looks for it.

    py -3 scripts/get_dxc.py                  (Windows)
    python3 scripts/get_dxc.py                (Linux)

    --zip PATH        a dxc_2026_11_26.zip you downloaded yourself (Windows)
    --recompose PATH  another recompose checkout (default: recompose/, which scripts/build.py fetches)

DXC is not in this repository: it is Microsoft's (MIT and LLVM licences,
copies land beside it) and 74 MB unpacked. scripts/build.py offers to run
this when it is missing; without it the game builds with Direct3D 11 only.

Windows: downloads the official release from GitHub (32.5 MB), refuses it
unless its SHA-256 matches the one below, and unpacks it. Linux: runs
recompose's tools/linux/fetch_dxc.sh for the same release. Nothing else is
touched. Rebuild afterwards (scripts/build.py) to switch the Vulkan
renderer on.
"""

import argparse
import hashlib
import os
import shutil
import subprocess
import sys
import tempfile
import urllib.request
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

TAG = "v1.10.2611"
ZIP_NAME = "dxc_2026_11_26.zip"
ZIP_URL = f"https://github.com/microsoft/DirectXShaderCompiler/releases/download/{TAG}/{ZIP_NAME}"
ZIP_SIZE = 32_522_444
ZIP_SHA256 = "c3a3a2ae487b80907671eb2b141749a875fe316f50de228d1bf20eb96374f113"


def dxc_dir(recompose):
    return Path(recompose) / "third_party" / "dxc"


def present(recompose):
    """True when the build will find DXC's headers (and so build Vulkan)."""
    d = dxc_dir(recompose)
    if os.name == "nt":
        return (d / "inc" / "dxcapi.h").is_file() and (d / "bin" / "x64" / "dxcompiler.dll").is_file()
    return (d / "include" / "dxc" / "dxcapi.h").is_file() or (d / "inc" / "dxcapi.h").is_file()


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def download(url, dest):
    print(f"  downloading {url}", flush=True)
    req = urllib.request.Request(url, headers={"User-Agent": "dxc-fetch"})
    with urllib.request.urlopen(req, timeout=60) as r, open(dest, "wb") as f:
        done, last = 0, -1
        while True:
            block = r.read(1 << 16)
            if not block:
                break
            f.write(block)
            done += len(block)
            pct = done * 100 // ZIP_SIZE
            if pct // 10 != last:
                last = pct // 10
                print(f"  {done / 1e6:5.1f} of {ZIP_SIZE / 1e6:.1f} MB", flush=True)


def unpack(zip_path, dest):
    """Unpack into dest, replacing what an earlier DXC left there."""
    with zipfile.ZipFile(zip_path) as z:
        names = z.namelist()
        if "inc/dxcapi.h" not in names or "bin/x64/dxcompiler.dll" not in names:
            raise RuntimeError(f"{zip_path} is not laid out as DXC's Windows release (inc/, bin/x64/)")
        for n in names:                      # no entry may land outside dest
            p = Path(n)
            if p.is_absolute() or ".." in p.parts:
                raise RuntimeError(f"{zip_path} holds an unsafe path: {n}")
        for sub in ("bin", "inc", "lib"):
            shutil.rmtree(dest / sub, ignore_errors=True)
        dest.mkdir(parents=True, exist_ok=True)
        z.extractall(dest)


def install_windows(recompose, zip_path=None):
    dest = dxc_dir(recompose)
    with tempfile.TemporaryDirectory() as tmp:
        if zip_path is None:
            zip_path = Path(tmp) / ZIP_NAME
            download(ZIP_URL, zip_path)
        zip_path = Path(zip_path)
        size, digest = zip_path.stat().st_size, sha256(zip_path)
        if size != ZIP_SIZE or digest != ZIP_SHA256:
            raise RuntimeError(f"{zip_path.name} is not the expected DXC {TAG} release "
                               f"({size} bytes, SHA-256 {digest}; expected {ZIP_SIZE} bytes, "
                               f"{ZIP_SHA256}). Nothing was unpacked.")
        print(f"  SHA-256 matches DXC {TAG}", flush=True)
        unpack(zip_path, dest)
    print(f"  DXC {TAG} is in {dest}", flush=True)


def install_linux(recompose):
    script = Path(recompose) / "tools" / "linux" / "fetch_dxc.sh"
    if not script.is_file():
        raise RuntimeError(f"{script} is missing")
    r = subprocess.run(["bash", str(script), TAG])
    if r.returncode != 0:
        raise RuntimeError(f"fetch_dxc.sh exited with {r.returncode}")


def install(recompose, zip_path=None):
    """Fetch and unpack DXC; raises RuntimeError with a readable reason."""
    if os.name == "nt":
        install_windows(recompose, zip_path)
    elif sys.platform.startswith("linux"):
        install_linux(recompose)
    else:
        raise RuntimeError("on macOS DXC comes with the LunarG Vulkan SDK; see "
                           "recompose/docs/GETTING_STARTED.md")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--zip", help=f"a {ZIP_NAME} you downloaded yourself (Windows)")
    ap.add_argument("--recompose", help="another recompose checkout (default: recompose/, which scripts/build.py fetches)")
    ap.add_argument("--force", action="store_true", help="fetch again even if DXC is there")
    args = ap.parse_args()
    recompose = Path(args.recompose or os.environ.get("RECOMPOSE_DIR") or ROOT / "recompose").resolve()
    if not (recompose / "CMakeLists.txt").is_file():
        sys.exit(f"error: recompose was not found at {recompose}: build the game first "
                 "(scripts/build.py fetches it), or run scripts/get_recompose.py")
    if present(recompose) and not args.force and not args.zip:
        print(f"DXC is already in {dxc_dir(recompose)} (--force to fetch it again).")
        return
    try:
        install(recompose, args.zip)
    except (OSError, RuntimeError) as e:
        sys.exit(f"error: {e}")
    print("Now rebuild (scripts/build.py, or build-desktop.cmd) to build the Vulkan renderer.")


if __name__ == "__main__":
    main()
