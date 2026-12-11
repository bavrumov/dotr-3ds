/* Graphics side of the library block: the VIF1/GIF packet builders (libvifpk/libgifpk), DMA kicks
 * and the GS sync calls.
 *
 * The packet builders follow the library code at their addresses instruction for instruction (the
 * game relies on the exact layout: tag counts patched in at close, zero padding to quadwords).
 * Packet objects are { current, base, dma tag, VIF code (VIF1 only), -, GIF tag } words.
 *
 * DMA kicks go to the host (host_dma), which walks the chain and feeds the GS renderer. A kick
 * written straight to the channel registers (RhBase_FlipBuffer sets D1_CHCR) is picked up by
 * dotr_gfx_poll, which runs at the next GS sync and once a frame. */
#include "platform.h"

typedef unsigned __int128 u128;

struct vif_pk { uint32_t cur, base, dmatag, vifcode, unused, giftag; };
struct gif_pk { uint32_t cur, base, dmatag, giftag; };

#define W(a) (*(volatile uint32_t *)(uintptr_t)(a))
#define D(a) (*(volatile uint64_t *)(uintptr_t)(a))

/* Zero-fill to the next quadword, close the open DMA tag (its QWC counts the quadwords after it)
 * and return the cursor. sceVif1PkTerminate / sceGifPkTerminate. */
static uint32_t terminate(uint32_t *cur, uint32_t *dmatag)
{
    uint32_t c = *cur;
    while (c & 0xc) {
        W(c) = 0;
        c += 4;
    }
    if (*dmatag)
        W(*dmatag) += ((int32_t)(c - *dmatag) >> 4) - 1;
    *dmatag = 0;
    *cur = c;
    return c;
}

/* Set NLOOP of the open GIF tag from the data written after it (sce*PkCloseGifTag). */
static void close_giftag(uint32_t *cur, uint32_t *giftag)
{
    uint32_t t = *giftag, c = *cur;
    uint64_t tag = D(t);
    uint32_t n = (uint32_t)((int32_t)(c - t) >> 3) - 2; /* 64-bit words after the tag */
    uint32_t flg = (uint32_t)(tag >> 58) & 3;
    if (flg != 1)
        n >>= 1; /* PACKED and IMAGE count quadwords */
    if (flg != 2) {
        uint32_t nreg = (uint32_t)(tag >> 60);
        if (!nreg)
            nreg = 16;
        n = (n + nreg - 1) / nreg;
    }
    *giftag = 0;
    D(t) = tag + n;
    while (c & 0xc) {
        W(c) = 0;
        c += 4;
    }
    *cur = c;
}

/* ---- libvifpk ---- */
void func_001875f8(struct vif_pk *p, uint32_t base) { p->cur = p->base = base; p->dmatag = 0; } /* Init */
uint32_t func_00187608(struct vif_pk *p) { return terminate(&p->cur, &p->dmatag); }        /* Terminate */
void func_00187660(struct vif_pk *p, uint32_t flag)                                        /* Cnt */
{
    uint32_t t = terminate(&p->cur, &p->dmatag);
    p->dmatag = t;
    W(t) = flag | 0x10000000;
    W(t + 4) = 0;
    p->vifcode = 0;
    p->cur = t + 8;
}
void func_001876b8(struct vif_pk *p, u128 tag)                                             /* OpenGifTag */
{
    *(volatile u128 *)(uintptr_t)p->cur = tag;
    p->giftag = p->cur;
    p->cur += 16;
}
void func_001876d0(struct vif_pk *p) { close_giftag(&p->cur, &p->giftag); }                 /* CloseGifTag */
void func_00187778(struct vif_pk *p, int bit, int pos)                                     /* Align */
{
    uint32_t mask = 0xffffffffu >> (32 - ((bit + 2) & 31));
    uint32_t c = p->cur, end = (c & ~mask) + (uint32_t)pos * 4;
    if (end < c)
        end += mask + 1;
    while (c < end) {
        W(c) = 0;
        c += 4;
        p->cur = c;
    }
}
void func_001877f8(struct vif_pk *p, uint32_t code) { W(p->cur) = code; p->cur += 4; }     /* AddCode */
void func_00187810(struct vif_pk *p, uint32_t data) { W(p->cur) = data; p->cur += 4; }     /* AddData */
void func_00187828(struct vif_pk *p, uint32_t reg, uint64_t value)                         /* AddGsAD */
{
    uint32_t c = p->cur;
    W(c) = (uint32_t)value;
    W(c + 4) = (uint32_t)(value >> 32);
    W(c + 8) = reg;
    W(c + 12) = 0;
    p->cur = c + 16;
}
void func_00187858(struct vif_pk *p, int irq)                                              /* OpenDirect */
{
    func_00187778(p, 2, 3);
    p->vifcode = p->cur;
    W(p->cur) = irq ? 0xd1000000u : 0x51000000u;
    p->cur += 4;
}
void func_001878b0(struct vif_pk *p)                                                       /* CloseDirect */
{
    uint32_t v = p->vifcode;
    p->vifcode = 0;
    W(v) += (uint32_t)((int32_t)(p->cur - 4 - v) >> 2) >> 2;
}

/* ---- libgifpk ---- */
void func_001872f8(struct gif_pk *p, uint32_t base) { p->cur = p->base = base; p->dmatag = 0; } /* Init */
void func_00187308(struct gif_pk *p) { p->cur = p->base; p->dmatag = 0; }                  /* Reset */
uint32_t func_00187318(struct gif_pk *p) { return terminate(&p->cur, &p->dmatag); }        /* Terminate */
static void gif_tag(struct gif_pk *p, uint32_t id, uint32_t a, uint32_t b, uint32_t flag)
{
    uint32_t t = terminate(&p->cur, &p->dmatag);
    p->dmatag = t;
    W(t) = flag | id;
    W(t + 4) = 0;
    W(t + 8) = a;
    W(t + 12) = b;
    p->cur = t + 16;
}
void func_00187370(struct gif_pk *p, uint32_t a, uint32_t b, uint32_t flag) { gif_tag(p, 0x10000000, a, b, flag); } /* Cnt */
void func_00187480(struct gif_pk *p, uint32_t a, uint32_t b, uint32_t flag) { gif_tag(p, 0x70000000, a, b, flag); } /* End */
void func_001873e8(struct gif_pk *p, uint32_t addr, uint32_t size, uint32_t a, uint32_t b, uint32_t flag) /* Ref */
{
    uint32_t t = terminate(&p->cur, &p->dmatag);
    W(t) = flag | size | 0x30000000;
    W(t + 4) = addr & 0x9fffffffu;
    W(t + 8) = a;
    W(t + 12) = b;
    p->cur = t + 16;
}
uint32_t func_001874f8(struct gif_pk *p, int words) { uint32_t c = p->cur; p->cur += (uint32_t)words * 4; return c; } /* Reserve */
void func_00187510(struct gif_pk *p, u128 tag)                                             /* OpenGifTag */
{
    *(volatile u128 *)(uintptr_t)p->cur = tag;
    p->giftag = p->cur;
    p->cur += 16;
}
void func_00187528(struct gif_pk *p) { close_giftag(&p->cur, &p->giftag); }                 /* CloseGifTag */
void func_001875d0(struct gif_pk *p, uint32_t reg, uint64_t value)                         /* AddGsAD */
{
    D(p->cur) = value;
    D(p->cur + 8) = reg;
    p->cur += 16;
}

/* ---- DMA ---- */
#define D1_CHCR 0x10009000u
#define D1_TADR 0x10009030u

/* sceDmaSend(channel registers, tag): a source-chain transfer starting at tag. */
void func_00186470(uint32_t chan, uint32_t tag)
{
    host_dma(chan, tag & 0x8fffffffu, 0);
}

/* A chain RhBase_FlipBuffer started by writing D1_CHCR (STR set): hand it to the host, then show
 * the channel idle again. */
void dotr_gfx_poll(void)
{
    if (W(D1_CHCR) & 0x100) {
        host_dma(D1_CHCR, W(D1_TADR), 0);
        W(D1_CHCR) &= ~0x100u;
    }
}

int func_00185578(int mode, int timeout) /* sceGsSyncPath: finish the pending transfer; idle */
{
    (void)mode;
    (void)timeout;
    dotr_gfx_poll();
    host_gs_sync();
    return 0;
}

/* ---- libgraph: display and draw environments ----
 * Layouts as the library writes them: a draw environment is 8 A+D quadwords (value, register),
 * a clear packet 6, and the double buffer sceGsDBuff is disp[2] (0x28 bytes each) at 0, then
 * GIF tag + draw env + clear for buffer 0 at 0x50/0x60/0xe0 and buffer 1 at 0x140/0x150/0x1d0. */
#define GPARAM 0x0029d8f0u /* sceGsGParam: short interlace, omode, ffmode, version */
#define GP_INTERLACE (*(volatile int16_t *)(uintptr_t)(GPARAM + 0))
#define GP_OMODE (*(volatile int16_t *)(uintptr_t)(GPARAM + 2))
#define GP_FFMODE (*(volatile int16_t *)(uintptr_t)(GPARAM + 4))
#define GP_VERSION (*(volatile int16_t *)(uintptr_t)(GPARAM + 6))

uint32_t func_001849a0(void) { return GPARAM; } /* sceGsGetGParam */

/* sceGsResetGraph(mode, interlace, omode, ffmode): record the video mode. */
int func_00184810(int mode, int16_t interlace, int16_t omode, int16_t ffmode)
{
    (void)mode;
    GP_INTERLACE = interlace;
    GP_OMODE = omode;
    GP_FFMODE = ffmode;
    GP_VERSION = 0;
    dotr_log("[gs] ResetGraph: interlace %d, omode %d, ffmode %d\n", interlace, omode, ffmode);
    return 0;
}

/* Pages (2048 words) one frame buffer of psm w x h takes, doubled unless interlaced field mode. */
static int fb_pages(int psm, int16_t w, int16_t h)
{
    int wp = (w + 63) >> 6;
    int hp = (psm & 2) ? (h + 63) >> 6 : (h + 31) >> 5;
    int r = wp * hp;
    uint64_t gp = D(GPARAM) & 0x0000ffff0000ffffull;
    return gp == 1 ? (int16_t)r : (int16_t)(r << 1);
}
int func_00184d48(int16_t psm, int16_t w, int16_t h) { return fb_pages(psm, w, h); }

/* sceGsSetDefDispEnv(env, psm, w, h, dx, dy): PMODE, SMODE2, DISPFB (FBP 0), DISPLAY, BGCOLOR.
 * DISPLAY is left 0: the host shows the frame buffer itself, not the CRT timing. */
void func_00184a18(uint64_t *env, int16_t psm, int16_t w, int16_t h, int16_t dx, int16_t dy)
{
    (void)h;
    (void)dx;
    (void)dy;
    env[0] = 0x66;
    env[1] = GP_INTERLACE ? (GP_FFMODE ? 3 : 1) : 2;
    env[2] = (uint64_t)(((w + 63) >> 6) & 0x3f) << 9 | (uint64_t)(psm & 0xf) << 15;
    env[3] = 0;
    env[4] = 0;
}

/* sceGsPutDispEnv: write the privileged display registers. */
void func_00184c88(uint64_t *env)
{
    D(0x12000000u) = env[0];
    if (GP_VERSION == 1) {
        D(0x12000070u) = env[2];
        D(0x12000080u) = env[3];
        D(0x120000c0u) = env[4];
    } else {
        D(0x12000020u) = env[1];
        D(0x12000090u) = env[2];
        D(0x120000a0u) = env[3];
        D(0x120000e0u) = env[4];
    }
}

/* sceGsSetDefDrawEnv(env, psm, w, h, ztest, zpsm): FRAME_1 (FBP 0), ZBUF_1, XYOFFSET_1 centred on
 * (2048, 2048), SCISSOR_1, PRMODECONT, COLCLAMP, DTHE (16-bit formats), TEST_1. Returns 8. */
int func_00184e10(uint64_t *env, int16_t psm, int16_t w, int16_t h, int16_t ztest, int16_t zpsm)
{
    env[0] = (uint64_t)(((w + 63) >> 6) & 0x3f) << 16 | (uint64_t)(psm & 0xf) << 24;
    env[1] = 0x4c;
    env[2] = (uint64_t)(int64_t)(int16_t)fb_pages(psm, w, h) | (uint64_t)(zpsm & 0xf) << 24 |
             (ztest ? 0 : 1ull << 32);
    env[3] = 0x4e;
    env[4] = (uint64_t)(uint32_t)((0x800 - (w >> 1)) << 4) | (uint64_t)(uint32_t)((0x800 - (h >> 1)) << 4) << 32;
    env[5] = 0x18;
    env[6] = (uint64_t)(uint16_t)(w - 1) << 16 | (uint64_t)(uint16_t)(h - 1) << 48;
    env[7] = 0x40;
    env[8] |= 1;
    env[9] = 0x1a;
    env[10] |= 1;
    env[11] = 0x46;
    env[12] = (psm & 2) ? (env[12] | 1) : (env[12] & ~1ull);
    env[13] = 0x45;
    env[14] = ztest ? ((uint64_t)(ztest & 3) << 17 | 0x10000) : 0x30000;
    env[15] = 0x47;
    return 8;
}

/* sceGsSetDefClear(packet, ztest, x, y, w, h, r, g, b, a, z): TEST (always pass), PRIM sprite,
 * RGBAQ, two XYZ2 corners, then TEST for ztest. Returns 6. */
int func_00184ff8(uint64_t *p, int ztest, int16_t x, int16_t y, int16_t w, int16_t h, int r, int g, int b,
                  int a, uint32_t z)
{
    p[0] = 0x30000;
    p[1] = 0x47;
    p[2] = 6;
    p[3] = 0;
    p[4] = (uint64_t)(r & 0xff) | (uint64_t)(g & 0xff) << 8 | (uint64_t)(b & 0xff) << 16 |
           (uint64_t)(a & 0xff) << 24 | 0x3f80000000000000ull;
    p[5] = 1;
    p[6] = (uint64_t)(uint32_t)((x << 4) | ((y << 4) << 16)) | (uint64_t)z << 32;
    p[7] = 5;
    p[8] = (uint64_t)(uint32_t)(((x + w) << 4) | (((y + h) << 4) << 16)) | (uint64_t)z << 32;
    p[9] = 5;
    p[10] = ztest ? ((uint64_t)(ztest & 3) << 17 | 0x10000) : 0x30000;
    p[11] = 0x47;
    return 6;
}

/* sceGsPutDrawEnv(giftag): send the GIF tag and the NLOOP quadwords after it over path 3. */
int func_00185100(uint64_t *giftag)
{
    host_dma(0x1000a000u, (uint32_t)(uintptr_t)giftag, (uint32_t)(giftag[0] & 0x7fff) + 1);
    return 0;
}

/* sceGsSetDefDBuff(db, psm, w, h, ztest, zpsm, clear) */
void func_001851e8(uint64_t *db, int16_t psm, int16_t w, int16_t h, int16_t ztest, int16_t zpsm, int16_t clear)
{
    func_00184a18(db, psm, w, h, 0, 0);
    func_00184a18(db + 5, psm, w, h, 0, 0);
    func_00184e10(db + 12, psm, w, h, ztest, zpsm);
    func_00184e10(db + 42, psm, w, h, ztest, zpsm);
    if (clear) {
        func_00184ff8(db + 28, ztest, 0x800 - (w >> 1), 0x800 - (h >> 1), w, h, 0, 0, 0, 0, 0);
        func_00184ff8(db + 58, ztest, 0x800 - (w >> 1), 0x800 - (h >> 1), w, h, 0, 0, 0, 0, 0);
    }
    uint64_t lo = (clear ? 14 : 8) | 0x8000 | 1ull << 60; /* NLOOP, EOP, NREG 1 */
    db[10] = lo;                                          /* buffer 0 GIF tag */
    db[11] = 0xe;                                         /* REGS: A+D */
    db[40] = lo;                                          /* buffer 1 GIF tag */
    db[41] = 0xe;
    int16_t gp_ok = (D(GPARAM) & 0x0000ffff0000ffffull) == 0x0000000100000001ull || GP_INTERLACE == 0;
    if (gp_ok) {
        int fbp = (fb_pages(psm, w, h) >> 1) & 0x1ff;
        db[7] = (db[7] & ~0x1ffull) | (uint64_t)fbp;   /* disp[1] DISPFB */
        db[12] = (db[12] & ~0x1ffull) | (uint64_t)fbp; /* draw env 0 FRAME_1 */
    }
}

/* sceGsSwapDBuff(db, id): show buffer id, draw into the other one. */
int func_00185480(uint64_t *db, int id)
{
    func_00184c88(db + (id & 1) * 5);
    return func_00185100((id & 1) ? db + 40 : db + 10);
}
