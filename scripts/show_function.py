#!/usr/bin/env python3
"""Show one function of the game, with recompose's disassembler (maintainers).

    py -3 scripts/show_function.py 0x00032520          one function
    py -3 scripts/show_function.py 0x00032520 --refs   what refers to an address

For porting Ultramix 1's gameplay features (CLAUDE.md, rule 3). It takes one
address, prints to the terminal and writes nothing: do not save its output in
the repository. Needs the pipeline's output in build/_pipeline (build.py).
"""

import argparse
import bisect
import json
import re
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.dont_write_bytecode = True
sys.path.insert(0, str(ROOT / "recompose"))
from tools.disasm.loader import load_image  # noqa: E402
from tools.recomp.disasm import Disassembler  # noqa: E402


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("address", type=lambda s: int(s, 16))
    ap.add_argument("--refs", action="store_true", help="list references to the address instead")
    args = ap.parse_args()
    out = ROOT / "build" / "_pipeline" / "disasm"
    funcs = sorted((int(f["start"], 16), int(f["end"], 16))
                   for f in json.loads((out / "functions.json").read_text()))
    starts = [f[0] for f in funcs]

    def owner(va):
        i = bisect.bisect_right(starts, va) - 1
        return funcs[i] if i >= 0 and va < funcs[i][1] else None

    if args.refs:
        for x in json.loads((out / "xrefs.json").read_text()):
            if int(x["to"], 16) == args.address:
                at = int(x["from"], 16)
                f = owner(at)
                print(f"{at:08X} in {f[0]:08X}  {x['type']}" if f else f"{at:08X}  {x['type']}")
        return
    f = owner(args.address)
    if not f:
        sys.exit(f"no function holds {args.address:08X}")
    image = load_image(str(ROOT / "game" / "default.xbe"))
    code = image.read_bytes_at_va(f[0], f[1] - f[0])
    print(f"sub_{f[0]:08X} .. {f[1]:08X}")
    for i in Disassembler().disassemble_function(code, f[0], f[1]):
        line = f"{i.address:X} {i.mnemonic} {i.op_str.replace('dword ptr ', '').replace('0x', '')}"
        m = re.search(r"\[0x([0-9a-f]+)\]", i.op_str)      # a constant: its value
        sec = image.get_section_at_va(int(m[1], 16)) if m else None
        if sec and sec.name == ".rdata":
            raw = image.read_bytes_at_va(int(m[1], 16), 4)
            line += f"   ; {struct.unpack('<f', raw)[0]:g}"
        print(line)


if __name__ == "__main__":
    main()
