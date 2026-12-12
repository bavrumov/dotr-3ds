#!/usr/bin/env python3
"""Decode a raw GIF stream (quadwords: GIF tags and their data) into the vertices it draws.

usage: gifprims.py STREAM [--gsdump] [--list N]

STREAM is either raw GIF data (the port's DOTR_GIF_LOG files, *.p1 = VU1 XGKICK output) or,
with --gsdump, a decompressed PCSX2 GS dump (first frame's transfers). Prints a summary: GIF tags,
primitives by type, drawing kicks (vertices with the drawing kick, ADC clear), and --list N
prints the first N kicked vertices as "prim x y z rgba st/uv". The port and the reference can be
compared with `diff` on the sorted vertex lists (--list 0 prints all).
"""
import struct
import sys
from collections import Counter

PRIMS = ["point", "line", "linestrip", "tri", "tristrip", "trifan", "sprite", "?"]


def decode(buf):
    prim = 0
    rgba, st, uv = 0, 0, 0
    out = []
    tags = 0
    pos = 0

    def write(reg, v):
        nonlocal prim, rgba, st, uv
        if reg == 0x00:
            prim = v & 0x7ff
        elif reg == 0x01:
            rgba = v & 0xffffffff
        elif reg == 0x02:
            st = v
        elif reg == 0x03:
            uv = v & 0x3fff3fff
        elif reg in (0x04, 0x05, 0x0c, 0x0d):
            x, y = v & 0xffff, (v >> 16) & 0xffff
            z = (v >> 32) & (0xffffff if reg in (0x04, 0x0c) else 0xffffffff)
            if reg in (0x04, 0x05):
                out.append((PRIMS[prim & 7], x, y, z, rgba, uv if prim >> 8 & 1 else st))

    while pos + 16 <= len(buf):
        lo, hi = struct.unpack_from("<QQ", buf, pos)
        pos += 16
        tags += 1
        nloop, pre, flg = lo & 0x7fff, lo >> 46 & 1, lo >> 58 & 3
        nreg = lo >> 60 or 16
        if pre and flg != 2:
            prim = lo >> 47 & 0x7ff
        if flg == 0:
            for _ in range(nloop):
                for r in range(nreg):
                    if pos + 16 > len(buf):
                        return tags, out
                    a, b, c, d = struct.unpack_from("<IIII", buf, pos)
                    pos += 16
                    desc = hi >> (4 * r) & 15
                    if desc == 0x0:
                        write(0, a)
                    elif desc == 0x1:
                        write(1, (a & 255) | (b & 255) << 8 | (c & 255) << 16 | (d & 255) << 24)
                    elif desc == 0x2:
                        write(2, a | b << 32)
                    elif desc == 0x3:
                        write(3, (a & 0x3fff) | (b & 0x3fff) << 16)
                    elif desc in (0x4, 0x5):
                        adc = d >> 15 & 1
                        if desc == 0x4:
                            v = (a & 0xffff) | (b & 0xffff) << 16 | ((c >> 4) & 0xffffff) << 32
                        else:
                            v = (a & 0xffff) | (b & 0xffff) << 16 | c << 32
                        write((0x0c if adc else 0x04) + (desc - 4), v)
                    elif desc == 0xe:
                        write(c & 0xff, a | b << 32)
        elif flg == 1:
            n = nloop * nreg
            words = struct.unpack_from("<%dQ" % n, buf, pos) if pos + 8 * n <= len(buf) else ()
            for k, v in enumerate(words):
                desc = hi >> (4 * (k % nreg)) & 15
                if desc not in (0xe, 0xf):
                    write(desc, v)
            pos += (n + 1) // 2 * 16
        else:
            pos += nloop * 16
    return tags, out


def gsdump_stream(path):
    sys.path.insert(0, __import__("os").path.dirname(__file__))
    import gsdump
    _, pk = gsdump.packets(open(path, "rb").read())
    buf = bytearray()
    for kind, x, payload in pk:
        if kind == "vsync":
            if buf:
                break
            continue
        if kind == "transfer":
            buf += payload
    return bytes(buf)


def main():
    a = sys.argv[1:]
    buf = gsdump_stream(a[0]) if "--gsdump" in a else open(a[0], "rb").read()
    tags, verts = decode(buf)
    print("%d GIF tags, %d kicked vertices" % (tags, len(verts)))
    for k, v in sorted(Counter(v[0] for v in verts).items()):
        print("  %-10s %d" % (k, v))
    if "--list" in a:
        n = int(a[a.index("--list") + 1]) or len(verts)
        for v in verts[:n]:
            print("%s %d %d %d %08x %x" % v)


if __name__ == "__main__":
    main()
