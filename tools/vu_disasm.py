#!/usr/bin/env python3
"""Disassemble PS2 VU microcode (64-bit instruction pairs: lower word first, upper word second).

usage: vu_disasm.py MICROMEM.bin [--from ADDR] [--count N] [--hist]

ADDR and N count instruction pairs (MSCAL uses the same unit). --hist prints how often each
mnemonic occurs in the non-zero part of the image instead of the listing. Reads a raw micro
memory dump (e.g. vu1MicroMem.bin from a PCSX2 savestate); prints nothing from the game itself
beyond the listing you ask for.
"""
import struct
import sys
from collections import Counter

BC = "xyzw"
UPPER = {}
for i, n in enumerate(["ADD", "SUB", "MADD", "MSUB", "MAX", "MINI", "MUL"]):
    for b in range(4):
        UPPER[i * 4 + b] = n + BC[b]
UPPER.update({0x1c: "MULq", 0x1d: "MAXi", 0x1e: "MULi", 0x1f: "MINIi", 0x20: "ADDq", 0x21: "MADDq",
              0x22: "ADDi", 0x23: "MADDi", 0x24: "SUBq", 0x25: "MSUBq", 0x26: "SUBi", 0x27: "MSUBi",
              0x28: "ADD", 0x29: "MADD", 0x2a: "MUL", 0x2b: "MAX", 0x2c: "SUB", 0x2d: "MSUB",
              0x2e: "OPMSUB", 0x2f: "MINI"})
UPPER_S = {}
for i, n in enumerate(["ADDA", "SUBA", "MADDA", "MSUBA"]):
    for b in range(4):
        UPPER_S[i * 4 + b] = n + BC[b]
for b in range(4):
    UPPER_S[0x18 + b] = "MULA" + BC[b]
UPPER_S.update({0x10: "ITOF0", 0x11: "ITOF4", 0x12: "ITOF12", 0x13: "ITOF15", 0x14: "FTOI0",
                0x15: "FTOI4", 0x16: "FTOI12", 0x17: "FTOI15", 0x1c: "MULAq", 0x1d: "ABS",
                0x1e: "MULAi", 0x1f: "CLIP", 0x20: "ADDAq", 0x21: "MADDAq", 0x22: "ADDAi",
                0x23: "MADDAi", 0x24: "SUBAq", 0x25: "MSUBAq", 0x26: "SUBAi", 0x27: "MSUBAi",
                0x28: "ADDA", 0x29: "MADDA", 0x2a: "MULA", 0x2c: "SUBA", 0x2d: "MSUBA",
                0x2e: "OPMULA", 0x2f: "NOP"})
LOWER = {0x00: "LQ", 0x01: "SQ", 0x04: "ILW", 0x05: "ISW", 0x08: "IADDIU", 0x09: "ISUBIU",
         0x10: "FCEQ", 0x11: "FCSET", 0x12: "FCAND", 0x13: "FCOR", 0x14: "FSEQ", 0x15: "FSSET",
         0x16: "FSAND", 0x17: "FSOR", 0x18: "FMEQ", 0x1a: "FMAND", 0x1b: "FMOR", 0x1c: "FCGET",
         0x20: "B", 0x21: "BAL", 0x24: "JR", 0x25: "JALR", 0x28: "IBEQ", 0x29: "IBNE",
         0x2c: "IBLTZ", 0x2d: "IBGTZ", 0x2e: "IBLEZ", 0x2f: "IBGEZ"}
LOWER1 = {0x30: "IADD", 0x31: "ISUB", 0x32: "IADDI", 0x34: "IAND", 0x35: "IOR"}
LOWER2 = {0x30: "MOVE", 0x31: "MR32", 0x34: "LQI", 0x35: "SQI", 0x36: "LQD", 0x37: "SQD",
          0x38: "DIV", 0x39: "SQRT", 0x3a: "RSQRT", 0x3b: "WAITQ", 0x3c: "MTIR", 0x3d: "MFIR",
          0x3e: "ILWR", 0x3f: "ISWR", 0x40: "RNEXT", 0x41: "RGET", 0x42: "RINIT", 0x43: "RXOR",
          0x64: "MFP", 0x68: "XTOP", 0x69: "XITOP", 0x6c: "XGKICK", 0x70: "ESADD", 0x71: "ERSADD",
          0x72: "ELENG", 0x73: "ERLENG", 0x74: "EATANxy", 0x75: "EATANxz", 0x76: "ESUM",
          0x78: "ESQRT", 0x79: "ERSQRT", 0x7a: "ERCPR", 0x7b: "WAITP", 0x7c: "ESIN", 0x7d: "EATAN",
          0x7e: "EEXP"}


def dest(w):
    return "".join(c for c, b in zip("xyzw", (24, 23, 22, 21)) if w >> b & 1)


def upper(u):
    f = u & 0x3f
    if f >= 0x3c:
        name = UPPER_S.get(((u >> 6) & 0x1f) << 2 | (u & 3), "?u%08x" % u)
    else:
        name = UPPER.get(f, "?u%08x" % u)
    if name == "NOP":
        return name
    fd, fs, ft = (u >> 6) & 31, (u >> 11) & 31, (u >> 16) & 31
    d = dest(u)
    if f >= 0x3c:
        if name.startswith(("ITOF", "FTOI", "ABS")):
            return "%s.%s vf%d, vf%d" % (name, d, ft, fs)
        if name == "CLIP":
            return "CLIPw.xyz vf%d, vf%d" % (fs, ft)
        if name[-1] in "qi" and name[-2] in "AaUu" or name.endswith(("Aq", "Ai")):
            return "%s.%s ACC, vf%d" % (name, d, fs)
        return "%s.%s ACC, vf%d, vf%d" % (name, d, fs, ft)
    if name[-1] in "qi" and name not in ("MINI",):
        return "%s.%s vf%d, vf%d" % (name, d, fd, fs)
    return "%s.%s vf%d, vf%d, vf%d" % (name, d, fd, fs, ft)


def lower_name(l):
    op = l >> 25
    if op == 0x40:
        f = l & 0x3f
        if f >= 0x3c:
            return LOWER2.get(((l >> 6) & 0x1f) << 2 | (l & 3), "?l%08x" % l)
        return LOWER1.get(f, "?l%08x" % l)
    return LOWER.get(op, "?l%08x" % l)


def sext(v, bits):
    return v - (1 << bits) if v >> (bits - 1) & 1 else v


def lower(l, pc):
    name = lower_name(l)
    it, is_, id_ = (l >> 16) & 31, (l >> 11) & 31, (l >> 6) & 31
    d = dest(l)
    imm11 = sext(l & 0x7ff, 11)
    if name in ("B", "BAL"):
        return "%s vi%d, 0x%x" % (name, it, pc + 1 + imm11) if name == "BAL" else "B 0x%x" % (pc + 1 + imm11)
    if name.startswith("IB"):
        if name in ("IBEQ", "IBNE"):
            return "%s vi%d, vi%d, 0x%x" % (name, it, is_, pc + 1 + imm11)
        return "%s vi%d, 0x%x" % (name, is_, pc + 1 + imm11)
    if name in ("LQ", "SQ"):
        return "%s.%s vf%d, %d(vi%d)" % (name, d, it, imm11, is_) if name == "LQ" else \
            "SQ.%s vf%d, %d(vi%d)" % (d, is_, imm11, it)
    if name in ("ILW", "ISW"):
        return "%s.%s vi%d, %d(vi%d)" % (name, d, it, imm11, is_)
    if name in ("IADDIU", "ISUBIU"):
        return "%s vi%d, vi%d, 0x%x" % (name, it, is_, ((l >> 10) & 0x7800) | (l & 0x7ff))
    if name in ("IADD", "ISUB", "IAND", "IOR"):
        return "%s vi%d, vi%d, vi%d" % (name, id_, is_, it)
    if name == "IADDI":
        return "IADDI vi%d, vi%d, %d" % (it, is_, sext(id_, 5))
    if name in ("MOVE", "MR32"):
        return "%s.%s vf%d, vf%d" % (name, d, it, is_)
    if name == "LQI":
        return "LQI.%s vf%d, (vi%d++)" % (d, it, is_)
    if name == "LQD":
        return "LQD.%s vf%d, (--vi%d)" % (d, it, is_)
    if name == "SQI":
        return "SQI.%s vf%d, (vi%d++)" % (d, is_, it)
    if name == "SQD":
        return "SQD.%s vf%d, (--vi%d)" % (d, is_, it)
    if name == "MFIR":
        return "MFIR.%s vf%d, vi%d" % (d, it, is_)
    if name == "MTIR":
        return "MTIR vi%d, vf%d.%s" % (it, is_, "xyzw"[(l >> 21) & 3])
    if name in ("ILWR", "ISWR"):
        return "%s.%s vi%d, (vi%d)" % (name, d, it, is_)
    if name in ("DIV", "RSQRT"):
        return "%s Q, vf%d.%s, vf%d.%s" % (name, is_, "xyzw"[(l >> 21) & 3], it, "xyzw"[(l >> 23) & 3])
    if name == "SQRT":
        return "SQRT Q, vf%d.%s" % (it, "xyzw"[(l >> 23) & 3])
    if name in ("XGKICK", "XTOP", "XITOP", "JR", "JALR"):
        return "%s vi%d vi%d" % (name, is_, it)
    if name.startswith("F"):
        return "%s vi%d, vi%d, 0x%x" % (name, it, is_, l & 0xffffff)
    return name


def main():
    args = sys.argv[1:]
    data = open(args[0], "rb").read()
    start = int(args[args.index("--from") + 1], 0) if "--from" in args else 0
    count = int(args[args.index("--count") + 1], 0) if "--count" in args else len(data) // 8
    pairs = [struct.unpack_from("<II", data, i * 8) for i in range(len(data) // 8)]
    if "--hist" in args:
        h = Counter()
        for l, u in pairs:
            if l == 0 and u == 0:
                continue
            h[upper(u).split(" ")[0].split(".")[0]] += 1
            if not u >> 31 & 1:
                h[lower_name(l)] += 1
            for bit, flag in ((30, "E-bit"), (29, "M-bit"), (28, "D-bit"), (27, "T-bit"), (31, "I-bit")):
                if u >> bit & 1:
                    h[flag] += 1
        for k, v in sorted(h.items(), key=lambda kv: -kv[1]):
            print("%6d %s" % (v, k))
        return
    for pc in range(start, min(start + count, len(pairs))):
        l, u = pairs[pc]
        flags = "".join(f for bit, f in ((30, "E"), (29, "M"), (28, "D"), (27, "T")) if u >> bit & 1)
        lo = "LOI 0x%08x (%g)" % (l, struct.unpack("<f", struct.pack("<I", l))[0]) if u >> 31 & 1 \
            else lower(l, pc)
        print("%04x: %-34s %-34s %s" % (pc, upper(u), lo, flags))


if __name__ == "__main__":
    main()
