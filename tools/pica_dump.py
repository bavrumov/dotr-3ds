#!/usr/bin/env python3
"""Decode a PICA200 command list saved by the 3DS watchdog (gs_c3d_hang_dump) and check its draws.

    tools/pica_dump.py DIR [-v]

DIR holds hang_hdr.bin (magic, cmd VA, cmd PA, size, vbo VA, vbo PA, mvbo VA, mvbo PA),
hang_cmd.bin, hang_vbo.bin and hang_mvbo.bin. For every draw it prints the primitive mode, the
vertex range, which buffer it reads and whether that range lies inside the data written this
frame, the texture, and for mesh draws (mesh.v.pica, 36-byte vertices) the clip-space extent of
its vertices computed from the uploaded uniforms: anything non-finite, past the guard band or with
w <= 0 is flagged. -v prints every register write.
"""
import math
import struct
import sys

REG = {
    0x0040: "CULL", 0x0041: "VIEWPORT_W", 0x0043: "VIEWPORT_H", 0x004D: "DEPTHMAP_SCALE",
    0x004E: "DEPTHMAP_OFFSET", 0x0068: "SCISSOR", 0x0080: "TEXUNIT_CONFIG", 0x0082: "TEX0_DIM",
    0x0083: "TEX0_PARAM", 0x0085: "TEX0_ADDR", 0x008E: "TEX0_TYPE", 0x0100: "COLOR_OP",
    0x0101: "BLEND_FUNC", 0x0104: "FRAGOP_ALPHA_TEST", 0x0107: "DEPTH_COLOR_MASK",
    0x0110: "FRAMEBUFFER_INVALIDATE", 0x0111: "FRAMEBUFFER_FLUSH", 0x0200: "ATTRIBBUFFERS_LOC",
    0x0201: "ATTRIBBUFFERS_FORMAT_LOW", 0x0202: "ATTRIBBUFFERS_FORMAT_HIGH", 0x0227: "INDEXBUFFER_CONFIG",
    0x0228: "NUMVERTICES", 0x0229: "GEOSTAGE_CONFIG", 0x022A: "VERTEX_OFFSET", 0x022E: "DRAWARRAYS",
    0x022F: "DRAWELEMENTS", 0x0231: "VTX_FUNC", 0x0242: "VSH_NUM_ATTR", 0x024A: "VSH_COM_MODE",
    0x025E: "PRIMITIVE_CONFIG", 0x025F: "RESTART_PRIMITIVE", 0x02B0: "VSH_BOOLUNIFORM",
    0x02BA: "VSH_ENTRYPOINT", 0x02BB: "VSH_ATTRIBUTES_PERMUTATION_LOW", 0x02C0: "VSH_FLOATUNIFORM_CONFIG",
    0x02CB: "VSH_CODETRANSFER_CONFIG", 0x02D5: "VSH_OPDESCS_CONFIG",
}
for i in range(12):
    REG[0x203 + 3 * i] = "ATTRIBBUFFER%d_OFFSET" % i
    REG[0x204 + 3 * i] = "ATTRIBBUFFER%d_CONFIG1" % i
    REG[0x205 + 3 * i] = "ATTRIBBUFFER%d_CONFIG2" % i
for i in range(8):
    REG[0x2C1 + i] = "VSH_FLOATUNIFORM_DATA"
    REG[0x2CC + i] = "VSH_CODETRANSFER_DATA"
    REG[0x2D6 + i] = "VSH_OPDESCS_DATA"
PRIM = {0: "triangles", 1: "strip", 2: "fan", 3: "geometry"}
GUARD = 2.0


def f32(w):
    return struct.unpack("<f", struct.pack("<I", w & 0xffffffff))[0]


def main():
    d = sys.argv[1]
    verbose = "-v" in sys.argv
    hdr = struct.unpack("<8I", open(d + "/hang_hdr.bin", "rb").read()[:32])
    magic, cmd_va, cmd_pa, size, vbo_va, vbo_pa, mvbo_va, mvbo_pa = hdr
    cmd = open(d + "/hang_cmd.bin", "rb").read()
    vbo = open(d + "/hang_vbo.bin", "rb").read()
    mvbo = open(d + "/hang_mvbo.bin", "rb").read()
    print("cmd %d bytes at PA %08x; vbo PA %08x (%d bytes written), mvbo PA %08x (%d bytes written)"
          % (size, cmd_pa, vbo_pa, len(vbo), mvbo_pa, len(mvbo)))
    words = struct.unpack("<%dI" % (len(cmd) // 4), cmd)

    regs = {}
    funif = [[0.0] * 4 for _ in range(96)]  # x, y, z, w
    fu_idx = 0
    fu_buf = []
    draws = 0
    problems = 0
    i = 0
    while i + 1 < len(words):
        param, header = words[i], words[i + 1]
        rid = header & 0xffff
        mask = (header >> 16) & 0xf
        extra = (header >> 20) & 0xff
        consec = header >> 31
        vals = [param] + list(words[i + 2:i + 2 + extra])
        n = 2 + extra
        i += n + (n & 1)  # 8-byte aligned
        for k, v in enumerate(vals):
            r = rid + k if consec else rid
            if verbose:
                print("  %04x %-32s %08x mask %x" % (r, REG.get(r, "?"), v, mask))
            if r == 0x2C0:
                fu_idx = v & 0x7f
                fu_buf = []
                regs[r] = v
                continue
            if 0x2C1 <= r <= 0x2C8:  # f32 mode: w, z, y, x per vector
                fu_buf.append(v)
                if len(fu_buf) == 4:
                    w_, z_, y_, x_ = (f32(t) for t in fu_buf)
                    if fu_idx < 96:
                        funif[fu_idx] = [x_, y_, z_, w_]
                    fu_idx += 1
                    fu_buf = []
                continue
            if mask == 0xf:
                regs[r] = v
            else:
                old = regs.get(r, 0)
                bm = sum(0xff << (8 * b) for b in range(4) if mask >> b & 1)
                regs[r] = (old & ~bm) | (v & bm)
            if r in (0x22E, 0x22F) and v & 1:
                draws += 1
                problems += check_draw(draws, regs, funif, vbo, vbo_pa, mvbo, mvbo_pa, r == 0x22F)
    print("%d draws, %d with problems" % (draws, problems))


def check_draw(no, regs, funif, vbo, vbo_pa, mvbo, mvbo_pa, elements):
    count = regs.get(0x228, 0)
    first = regs.get(0x22A, 0)
    mode = PRIM.get((regs.get(0x25E, 0) >> 8) & 3, "?")
    base = (regs.get(0x200, 0) & 0x0fffffff) << 3
    off = regs.get(0x203, 0) & 0x0fffffff
    cfg2 = regs.get(0x205, 0)
    stride = (cfg2 >> 16) & 0xff
    nattr = cfg2 >> 28
    addr = base + off
    tex_addr = (regs.get(0x85, 0) & 0x0fffffff) << 3
    dim = regs.get(0x82, 0)
    issues = []
    if elements:
        issues.append("DrawElements (never used by gs_c3d)")
    if count == 0:
        issues.append("zero vertices")
    if mode == "triangles" and count % 3:
        issues.append("triangle list of %d vertices" % count)
    if stride == 36:
        buf, pa, name = mvbo, mvbo_pa, "mvbo"
    elif stride == 28:
        buf, pa, name = vbo, vbo_pa, "vbo"
    else:
        buf, pa, name = None, 0, "stride %d?" % stride
    lo = addr + first * stride
    hi = lo + count * stride
    if buf is not None:
        if lo < pa or hi > pa + len(buf):
            issues.append("reads %08x-%08x outside the %s data (%08x-%08x)" % (lo, hi, name, pa, pa + len(buf)))
    ext = ""
    if name == "mvbo" and buf is not None and pa <= lo and hi <= pa + len(buf):
        pos = funif[0:4]
        mx = 0.0
        bad = 0
        minw = 1e30
        for v in range(count):
            o = lo - pa + v * stride
            p = struct.unpack_from("<4f", buf, o)
            c = [sum(pos[r][k] * p[k] for k in range(4)) for r in range(4)]
            if not all(math.isfinite(t) for t in c + list(p)):
                bad += 1
                continue
            w = c[3]
            minw = min(minw, w)
            if w <= 0:
                bad += 1
                continue
            mx = max(mx, abs(c[0]) / w, abs(c[1]) / w)
        if bad:
            issues.append("%d vertices non-finite or w <= 0" % bad)
        if mx > GUARD * 1.01:
            issues.append("vertices reach %.1fx the screen" % mx)
        ext = " max|xy/w| %.2f min w %.3g" % (mx, minw)
        if not all(math.isfinite(t) for r in funif[0:13] for t in r):
            issues.append("non-finite uniforms")
    print("draw %3d %-9s first %5d count %5d %s +%d stride %d attrs %d tex %08x %dx%d%s%s"
          % (no, mode, first, count, name, lo - pa if buf is not None else 0, stride, nattr, tex_addr,
             (dim >> 16) & 0x7ff, dim & 0x7ff, ext, ("  <-- " + "; ".join(issues)) if issues else ""))
    return 1 if issues else 0


if __name__ == "__main__":
    main()
