#!/usr/bin/env python3
"""Read a PCSX2 GS dump (.gs, after `zstd -d`), the reference for the port's VU1 output.

usage: gsdump.py DUMP.gs [--extract-path1 OUT.bin] [--giftags N]

Prints the header and a summary of the packets: GIF transfers per path (PATH1 = VU1 XGKICK,
PATH2 = VIF1 DIRECT, PATH3 = GIF DMA), vsyncs, register snapshots. --extract-path1 writes the
concatenated PATH1 data of the first frame (up to the first vsync) to OUT.bin. --giftags N
lists the first N GIF tags of PATH1.

Format (PCSX2 GSDumpFile, new style): u32 0xffffffff, u32 header_size, header {u32
state_version, state_size, serial_offset, serial_size, crc, screenshot_width/height,
screenshot_offset, screenshot_size}, serial and screenshot inside the header area, then the GS
state blob (state_size), 8192 bytes of privileged registers, then packets: u8 id;
0 = transfer (u8 path, u32 size, data), 1 = vsync (u8 field), 2 = read FIFO2 (u32 size),
3 = registers (8192 bytes).
"""
import struct
import sys

PATHS = {0: "PATH1(old)", 1: "PATH2", 2: "PATH3", 3: "PATH1", 4: "dummy"}


def packets(data):
    magic, hsize = struct.unpack_from("<II", data, 0)
    assert magic == 0xFFFFFFFF, "old-style dump not supported"
    hdr = struct.unpack_from("<9I", data, 8)
    pos = 8 + hsize
    state_size = hdr[1]
    pos += state_size + 8192
    out = []
    while pos < len(data):
        pid = data[pos]
        pos += 1
        if pid == 0:
            path, size = struct.unpack_from("<BI", data, pos)
            pos += 5
            out.append(("transfer", path, data[pos:pos + size]))
            pos += size
        elif pid == 1:
            out.append(("vsync", data[pos], None))
            pos += 1
        elif pid == 2:
            out.append(("fifo2", struct.unpack_from("<I", data, pos)[0], None))
            pos += 4
        elif pid == 3:
            out.append(("regs", 0, data[pos:pos + 8192]))
            pos += 8192
        else:
            raise SystemExit("unknown packet id %d at %d" % (pid, pos - 1))
    return hdr, out


def giftags(buf, limit):
    pos, n = 0, 0
    while pos + 16 <= len(buf) and n < limit:
        lo, hi = struct.unpack_from("<QQ", buf, pos)
        nloop, eop, pre, prim = lo & 0x7fff, lo >> 15 & 1, lo >> 46 & 1, lo >> 47 & 0x7ff
        flg, nreg = lo >> 58 & 3, lo >> 60 or 16
        regs = " ".join("%x" % (hi >> (4 * i) & 15) for i in range(nreg))
        print("  +%06x giftag nloop %d eop %d flg %d pre %d prim %03x regs [%s]"
              % (pos, nloop, eop, flg, pre, prim, regs))
        pos += 16
        if flg == 0:
            pos += nloop * nreg * 16
        elif flg == 1:
            pos += (nloop * nreg + 1) // 2 * 16
        else:
            pos += nloop * 16
        n += 1


def main():
    a = sys.argv[1:]
    data = open(a[0], "rb").read()
    hdr, pk = packets(data)
    print("state v%d, %d bytes; crc %08x; screenshot %dx%d" % (hdr[0], hdr[1], hdr[4], hdr[5], hdr[6]))
    frame, counts, path1 = 0, {}, bytearray()
    for kind, x, payload in pk:
        if kind == "vsync":
            frame += 1
            continue
        if kind == "transfer":
            key = (frame, PATHS.get(x, x))
            c = counts.setdefault(key, [0, 0])
            c[0] += 1
            c[1] += len(payload)
            if frame == 0 and x in (0, 3):
                path1 += payload
    for (f, p), (n, b) in sorted(counts.items()):
        print("frame %d %-10s %5d transfers %9d bytes" % (f, p, n, b))
    if "--extract-path1" in a:
        open(a[a.index("--extract-path1") + 1], "wb").write(path1)
    if "--giftags" in a:
        giftags(path1, int(a[a.index("--giftags") + 1]))


if __name__ == "__main__":
    main()
