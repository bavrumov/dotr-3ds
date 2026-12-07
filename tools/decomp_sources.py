#!/usr/bin/env python3
"""List the decomp's C translation units for a whole-program build.

Reads config/ntsc-u/function-builds.json of the upstream decomp (never modified). A function whose
source is a comparison unit (it has `unit_sources`) is built from those unit sources instead, because
the unit only #includes them. Assembly functions (match_kind "asm") are skipped: the port provides C
for them. Prints one repo-relative path per line, or with --symbols, `name address` for every function
and every external symbol the functions reference.
"""
import json
import sys
from pathlib import Path


def load(decomp: Path):
    return json.loads((decomp / "config/ntsc-u/function-builds.json").read_text())


def sources(decomp: Path):
    out = []
    seen = set()
    for f in load(decomp)["functions"]:
        if f.get("match_kind") == "asm":
            continue
        for s in f.get("unit_sources") or [f["source"]]:
            if s not in seen:
                seen.add(s)
                out.append(s)
    return out


def symbols(decomp: Path):
    """name -> (address, kind) where kind is 'func' for decomp functions, else 'ext'."""
    d = load(decomp)
    syms = {}
    for f in d["functions"]:
        syms[f["name"]] = (int(f["address"], 16), "func")
    for f in d["functions"]:
        for name, addr in f.get("globals", {}).items():
            syms.setdefault(name, (int(addr, 16), "ext"))
    return syms


if __name__ == "__main__":
    decomp = Path(sys.argv[1])
    if len(sys.argv) > 2 and sys.argv[2] == "--symbols":
        for name, (addr, kind) in sorted(symbols(decomp).items(), key=lambda x: (x[1][0], x[0])):
            print(f"{name} 0x{addr:08x} {kind}")
    else:
        print("\n".join(sources(decomp)))
