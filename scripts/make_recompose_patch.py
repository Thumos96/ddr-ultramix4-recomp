#!/usr/bin/env python3
"""Write patches/recompose-ddr.patch again from recompose/ (for maintainers).

    py -3 scripts/make_recompose_patch.py

After changing files inside recompose/ (the checkout scripts/get_recompose.py
made), this records every difference from the public commit it is based on
(get_recompose.BASE), new files included, as the patch the build applies
for everybody else. It uses a temporary index, so recompose/'s own git state
is not touched, and leaves out the library submodules, git-ignored files
(DXC, __pycache__) and recompose/.ddr-patch, which it then updates so the
build does not take the checkout for an old one.

Commit the patch with the change that needed it.
"""

import os
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import get_recompose as gr  # noqa: E402


def main():
    dest = gr.ROOT / "recompose"
    if not (dest / ".git").exists():
        sys.exit(f"error: {dest} is not a git checkout; run scripts/get_recompose.py first")
    excludes = [":(exclude)" + gr.MARKER] + [":(exclude)" + s for s in gr.SUBMODULES]
    with tempfile.TemporaryDirectory() as tmp:
        env = dict(os.environ, GIT_INDEX_FILE=str(Path(tmp) / "index"))
        base = ["git", "-c", "core.autocrlf=false", "-C", str(dest)]

        def run(*argv, **kw):
            r = subprocess.run(base + list(argv), env=env, capture_output=True, **kw)
            if r.returncode != 0:
                sys.exit(f"error: git {argv[0]}: {r.stderr.decode(errors='replace').strip()}")
            return r.stdout

        run("read-tree", gr.BASE)
        run("add", "-A", "--", ".", *excludes)
        stat = run("diff", "--cached", "--shortstat", gr.BASE).decode().strip()
        patch = run("diff", "--cached", "--binary", gr.BASE)
    gr.PATCH.parent.mkdir(parents=True, exist_ok=True)
    gr.PATCH.write_bytes(patch)
    (dest / gr.MARKER).write_text(gr.patch_hash() + "\n")
    print(f"{gr.PATCH}: {len(patch):,} bytes ({stat or 'no changes'})")


if __name__ == "__main__":
    main()
