#!/usr/bin/env python3
"""Compile one decomp C source to wasm32 LLVM bitcode with the PS2 EE data model.

The EE ABI the game was built for has 32-bit pointers and 32-bit int, but a 64-bit `long`
(the decomp's headers rely on it: `unsigned long low : 34`, `sizeof(long) == 8`). No clang target
has that combination, so this wrapper preprocesses the file, widens every `long` that comes from a
decomp file (not from system headers) to `long long`, except the host branches' pointer-sized
`typedef long Name;` words, and compiles the result from stdin. The
upstream sources are read in place and never copied or changed on disk.

usage: wasmcc.py <clang> <decomp-root> <source> <out.bc> [extra clang args...]
"""
import os
import re
import subprocess
import sys

TOKEN = re.compile(
    r'"(?:\\.|[^"\\\n])*"'        # string literal
    r"|'(?:\\.|[^'\\\n])*'"       # char literal
    r"|\blong(?:\s+long)?\b"      # long or long long
    r"|[A-Za-z_]\w*|.", re.S)
LINEMARK = re.compile(r'^# \d+ "([^"]*)"')
# `typedef [un]signed long Name;` is how the headers' host branches (#ifndef __MWERKS__) spell a
# pointer-sized word ("hosts use their own pointer width"). On wasm32 that is a 32-bit long, so these
# are left alone; widening them shifts struct layouts (e.g. the 12-byte gSzText_aItem entries via
# DotrTextLoadWord). The one unconditional typedef of this shape, DotrTexAnimLong, is a 64-bit
# packet word and is widened.
HOST_WORD_TYPEDEF = re.compile(r'^\s*typedef\s+(?:(?:un)?signed\s+)?long\s+(?!\w*Long\b)\w+\s*;')


def widen(text: str, decomp: str) -> str:
    out = []
    in_decomp = True
    for line in text.splitlines(keepends=True):
        m = LINEMARK.match(line)
        if m:
            path = m.group(1)
            in_decomp = path.startswith(decomp) or not path.startswith("/") and not path.startswith("<")
            out.append(line)
            continue
        if not in_decomp or "long" not in line or HOST_WORD_TYPEDEF.match(line):
            out.append(line)
            continue
        out.append(TOKEN.sub(lambda t: "long long" if t.group(0).startswith("long") else t.group(0),
                             line))
    return "".join(out)


def main():
    clang, decomp, source, output, *extra = sys.argv[1:]
    decomp = os.path.realpath(decomp)
    # Dependency-file options belong to the preprocessing step only.
    depopts, rest, i = [], [], 0
    while i < len(extra):
        if extra[i] in ("-MF", "-MT"):
            depopts += extra[i:i + 2]
            i += 2
        elif extra[i] in ("-MD", "-MMD"):
            depopts.append(extra[i])
            i += 1
        else:
            rest.append(extra[i])
            i += 1
    common = ["--target=wasm32-wasip1", "-I", os.path.join(decomp, "include"), "-I", decomp, *rest]
    pre = subprocess.run([clang, *common, *depopts, "-E", os.path.join(decomp, source)],
                         capture_output=True, text=True)
    if pre.returncode:
        sys.stderr.write(pre.stderr)
        sys.exit(pre.returncode)
    text = widen(pre.stdout, decomp)
    cc = subprocess.run([clang, *common, "-x", "cpp-output", "-c", "-emit-llvm", "-o", output, "-"],
                        input=text, capture_output=True, text=True)
    sys.stderr.write(cc.stderr)
    sys.exit(cc.returncode)


if __name__ == "__main__":
    main()
