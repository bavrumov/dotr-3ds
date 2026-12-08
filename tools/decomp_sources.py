#!/usr/bin/env python3
"""List the decomp's C translation units for a whole-program build.

Reads config/ntsc-u/function-builds.json of the upstream decomp (never modified). A function whose
source is a comparison unit (it has `unit_sources`) is built from those unit sources instead, because
the unit only #includes them. Assembly functions (match_kind "asm") are skipped: the port provides C
for them. Prints one repo-relative path per line, or with --symbols, `name address` for every function
and every external symbol the functions reference.

An optional overrides file (platform/overrides.txt: one function name per line, # comments) names
decomp functions the platform layer implements instead; their sources are left out. Each must be
the only function in its source, so nothing else is lost with it.
"""
import json
import sys
from pathlib import Path


def load(decomp: Path):
    return json.loads((decomp / "config/ntsc-u/function-builds.json").read_text())


def read_overrides(path):
    if not path:
        return set()
    names = set()
    for line in Path(path).read_text().splitlines():
        line = line.split("#", 1)[0].strip()
        if line:
            names.add(line)
    return names


def sources(decomp: Path, overrides=frozenset()):
    out = []
    seen = set()
    funcs = load(decomp)["functions"]
    skip = set()
    for name in overrides:
        f = next((f for f in funcs if f["name"] == name), None)
        if f is None:
            sys.exit(f"overrides: no decomp function named {name}")
        srcs = f.get("unit_sources") or [f["source"]]
        for src in srcs:
            others = [g["name"] for g in funcs if g["name"] != name
                      and src in (g.get("unit_sources") or [g["source"]])]
            if others:
                sys.exit(f"overrides: {name}'s source {src} also holds {', '.join(others[:5])}")
            skip.add(src)
    for f in funcs:
        if f.get("match_kind") == "asm":
            continue
        for s in f.get("unit_sources") or [f["source"]]:
            if s in skip:
                continue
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
        print("\n".join(sources(decomp, read_overrides(sys.argv[2] if len(sys.argv) > 2 else None))))
