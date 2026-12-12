/* GS -> GPU translation: see gs_gpu.h.
 *
 * Each primitive's GS state (TEX0/TEX1/CLAMP, ALPHA, TEST, FRAME, ZBUF, PRIM attributes) maps to
 * a gpu_state; primitives with the same state are batched into one draw. Textures are decoded
 * from GS local memory (swizzle, CLUT, TEXA) into GPU textures once and cached:
 *  - a texture's source is the GS pages it covers plus its CLUT entries;
 *  - the fast check is the pages' change counters (gs_page_gen) and the CLUT's (gs_clut_gen);
 *  - when those moved, the pages are hashed (each page once per change) and the cache is looked
 *    up by contents, so a texture streamed back into the same place is found again.
 *
 * Colour scale: the GS's 0x80 is 1.0 for vertex colours (MODULATE is Ct * Cf >> 7) and for alpha.
 * The combiner doubles RGB after the multiply; alphas are stored doubled (255 = 0x80) in
 * vertices and textures, so blending and the alpha test see 1.0 where the GS does. */
#include "gs_gpu.h"
#include "gs_hw.h"
#include "segmem.h"
#include "vu1.h"
#include "vu1_hle.h"
#define WD_RENDER
#include "watchdog.h"

#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>
#ifdef __3DS__
#include <3ds.h>
static uint64_t now_us(void) { return svcGetSystemTick() / (SYSCLOCK_ARM11 / 1000000); }
#else
#include <time.h>
static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}
#endif

struct gs_hw_stats gs_hw_stats;

static inline uint32_t bits(uint64_t v, int lo, int n) { return (uint32_t)((v >> lo) & ((1ull << n) - 1)); }
static inline uint8_t dbl(uint32_t a) { return (uint8_t)(a >= 128 ? 255 : a * 2); }

static const struct gpu_backend *be;
static struct gpu_vertex *vb;
static int vcap, vn, batch_first;
static struct gpu_state cur;
static unsigned frame_no;
/* Largest Z written this frame (GS units). A >= test against stored values that are all at most
 * this passes for any primitive at or above it; such primitives draw with the test off. The GS
 * compares integers, so equal Z (the 2D layers all use one) always passes there; interpolated
 * floating-point depth on the GPU would lose some of those ties. */
static uint32_t zmax_written;

/* ---- textures ---------------------------------------------------------------------------- */

enum { PSMCT32 = 0, PSMCT24 = 1, PSMCT16 = 2, PSMCT16S = 0x0a, PSMT8 = 0x13, PSMT4 = 0x14, PSMT8H = 0x1b,
       PSMT4HL = 0x24, PSMT4HH = 0x2c };

struct tex {
    uint64_t key, content;
    void *hw;
    unsigned last_used, bytes;
    unsigned use_no; /* sync_no when last drawn with */
    struct tex *next;
};
static unsigned frame_tex_bytes; /* textures drawn with this frame */
/* Counts frame ends and mid-frame syncs: a texture last drawn with before the current count is
 * no longer read by the GPU and may be freed. */
static unsigned sync_no = 1;

static unsigned debug_frame(void)
{
    static int dbg = -1;
    if (dbg < 0)
        dbg = getenv("GS_HW_DEBUG") ? atoi(getenv("GS_HW_DEBUG")) : 0;
    return (unsigned)dbg;
}

static void tex_touch(struct tex *t)
{
    if (t->last_used != frame_no && frame_no == debug_frame())
        printf("[gpu] uses %u KB\n", t->bytes / 1024);
    t->use_no = sync_no;
    if (t->last_used != frame_no) {
        t->last_used = frame_no;
        frame_tex_bytes += t->bytes;
    }
}

#define TEX_BUCKETS 512
static struct tex *buckets[TEX_BUCKETS];

/* Last lookup per key: skips hashing while the source pages and CLUT have not changed. */
#define RECENT 1024
static struct {
    uint64_t key;
    uint32_t gensum;
    struct tex *t;
} recent[RECENT];

static uint64_t page_hash[512];
static uint32_t page_hash_gen[512];
static uint8_t page_hashed[512];

void gs_hw_page_id(unsigned p, uint64_t id)
{
    page_hash[p] = id;
    page_hash_gen[p] = gs_page_gen[p];
    page_hashed[p] = 1;
}

static uint64_t hash_page(unsigned p)
{
    if (page_hashed[p] && page_hash_gen[p] == gs_page_gen[p])
        return page_hash[p];
    gs_page_need(p);
    const uint32_t *w = gs_vram_words + p * 2048;
    uint32_t h0 = 0x811c9dc5u, h1 = 0x1234567u;
    for (int i = 0; i < 2048; i += 2) {
        h0 = (h0 ^ w[i]) * 0x01000193u;
        h1 = (h1 ^ w[i + 1]) * 0x9e3779b1u;
    }
    page_hash[p] = (uint64_t)h0 << 32 | h1;
    page_hash_gen[p] = gs_page_gen[p];
    page_hashed[p] = 1;
    return page_hash[p];
}

/* The part of a texture a primitive samples, in texels: x, y and power-of-two w, h. Textures are
 * decoded and cached per window, not whole: the game keeps 1024 x 512 sheets and redraws small
 * parts of them (text lines uploaded and drawn one after another in a frame), which whole would
 * cost a full decode and 1-2 MB of VRAM for each change. */
struct win {
    unsigned x, y, w, h;
};

/* One axis of a window: covers [lo, hi) plus a texel for filtering; size is a power of two, the
 * start aligned to it (at most to 64 texels) so nearby primitives share windows. */
static void fit(float lo, float hi, unsigned size, int repeat, unsigned *x, unsigned *w)
{
    if (size <= 8 || (repeat && (lo < 0 || hi > (float)size))) {
        *x = 0;
        *w = size;
        return;
    }
    int a = (int)floorf(lo) - 1, b = (int)ceilf(hi) + 1; /* a texel more each side for filtering */
    if (a < 0) a = 0;
    if (b > (int)size) b = (int)size;
    if (b <= a) b = a + 1;
    uint32_t n = 8;
    while (n < (uint32_t)(b - a) && n < size)
        n <<= 1;
    for (;;) {
        uint32_t al = n < 64 ? n : 64, st = (uint32_t)a / al * al;
        if (st + n > size)
            st = size - n;
        if (st + n >= (uint32_t)b || n >= size) {
            *x = st;
            *w = n;
            return;
        }
        n <<= 1;
    }
}

/* The pages a window of a texture reads: its format's pages from TBP, TBW apart. */
static int tex_pages(uint64_t tex0, const struct win *wn, unsigned *out, int max)
{
    uint32_t tbp = bits(tex0, 0, 14), tbw = bits(tex0, 14, 6), psm = bits(tex0, 20, 6);
    uint32_t pw = 64, ph = 32, stride = tbw;
    switch (psm) {
    case PSMCT16: case PSMCT16S: case 0x32: case 0x3a: ph = 64; break;
    case PSMT8: pw = 128; ph = 64; stride = tbw / 2; break;
    case PSMT4: pw = 128; ph = 128; stride = tbw / 2; break;
    default: break;
    }
    if (stride == 0)
        stride = 1;
    uint32_t c0 = wn->x / pw, c1 = (wn->x + wn->w - 1) / pw + ((tbp & 31) ? 1 : 0);
    uint32_t r0 = wn->y / ph, r1 = (wn->y + wn->h - 1) / ph;
    int n = 0;
    for (uint32_t y = r0; y <= r1; y++)
        for (uint32_t x = c0; x <= c1 && n < max; x++)
            out[n++] = (tbp / 32 + y * stride + x) & 511;
    return n;
}

static int is_paletted(uint32_t psm)
{
    return psm == PSMT8 || psm == PSMT4 || psm == PSMT8H || psm == PSMT4HL || psm == PSMT4HH;
}

/* The decoding inputs: TEX0's address, width, format, size, CLUT format and offset; TEXA where it
 * supplies alpha (16- and 24-bit texels, 16-bit CLUTs); the window. */
static uint64_t tex_key(uint64_t tex0, const struct win *wn)
{
    uint64_t key = tex0 & (0x3ffffffffull | 0xfull << 51 | 0x1full << 56);
    uint32_t psm = bits(tex0, 20, 6), cpsm = bits(tex0, 51, 4);
    if (psm != PSMCT32 && (!is_paletted(psm) || cpsm != PSMCT32))
        key ^= (gs_reg_texa() & 0xff000080ffull) * 0x9e3779b97f4a7c15ull;
    uint64_t w = (uint64_t)wn->x | (uint64_t)wn->y << 11 | (uint64_t)wn->w << 22 | (uint64_t)wn->h << 33;
    return key ^ (w * 0xc2b2ae3d27d4eb4full);
}

static void tex_free(struct tex *t)
{
    be->tex_delete(t->hw);
    gs_hw_stats.tex_live--;
    gs_hw_stats.tex_bytes -= t->bytes;
    for (int i = 0; i < RECENT; i++)
        if (recent[i].t == t)
            recent[i].t = NULL;
    free(t);
}

/* Free a texture the GPU is done with: the least recently used, unless every candidate was drawn
 * with in the last frame or two (a frame that needs more than the budget). Then the most recently
 * used goes: under LRU, a working set past the budget evicts each texture just before it is drawn
 * again, and every texture is decoded every frame; this way only the overflow is. 0 if none. */
static int tex_evict(void)
{
    struct tex **best = NULL, **mru = NULL;
    for (int b = 0; b < TEX_BUCKETS; b++)
        for (struct tex **pp = &buckets[b]; *pp; pp = &(*pp)->next)
            if ((*pp)->use_no < sync_no) {
                if (!best || (*pp)->use_no < (*best)->use_no)
                    best = pp;
                if (!mru || (*pp)->use_no > (*mru)->use_no)
                    mru = pp;
            }
    if (!best)
        return 0;
    if ((*best)->use_no + 2 >= sync_no)
        best = mru;
    struct tex *t = *best;
    *best = t->next;
    tex_free(t);
    gs_hw_stats.tex_evict++;
    return 1;
}

/* Cached textures are kept under this many bytes (on the 3DS, in its 8 MB linear heap). */
static unsigned tex_budget = 5u << 20;
void gs_hw_set_tex_budget(unsigned bytes) { tex_budget = bytes; }

static uint32_t strip[1024 * 8];
static uint32_t strip2[1024 * 16]; /* two full-size strips, for a half-size texture */

/* rgba: 2w x 2 rows of doubled-alpha colours -> one row of w, each the mean of a 2 x 2 block */
static inline void box_row(const uint32_t *a, const uint32_t *b, uint32_t *o, int w)
{
    for (int x = 0; x < w; x++) {
        uint32_t p0 = a[2 * x], p1 = a[2 * x + 1], p2 = b[2 * x], p3 = b[2 * x + 1];
        uint32_t lo = (p0 & 0x00ff00ffu) + (p1 & 0x00ff00ffu) + (p2 & 0x00ff00ffu) + (p3 & 0x00ff00ffu);
        uint32_t hi = (p0 >> 8 & 0x00ff00ffu) + (p1 >> 8 & 0x00ff00ffu) + (p2 >> 8 & 0x00ff00ffu) +
                      (p3 >> 8 & 0x00ff00ffu);
        o[x] = (lo >> 2 & 0x00ff00ffu) | (hi >> 2 & 0x00ff00ffu) << 8;
    }
}
static void decode_into(void *hw, uint64_t tex0, const struct win *wn, int w, int h);
static void sync_gpu(void);

static void *tex_decode_fmt(uint64_t tex0, const struct win *wn, unsigned *bytes, int fmt);
static void *tex_decode(uint64_t tex0, const struct win *wn, unsigned *bytes)
{
    uint32_t psm = bits(tex0, 20, 6), cpsm = bits(tex0, 51, 4);
    /* 16-bit colour whose alphas (TEXA's TA0 / TA1) are 0 or >= 1.0 fits RGBA5551 */
    uint64_t texa = gs_reg_texa();
    int c16 = psm == PSMCT16 || psm == PSMCT16S || (is_paletted(psm) && cpsm != PSMCT32 && cpsm != PSMCT24);
    /* a 32-bit palette whose alphas are all 0 or >= 1.0 fits RGBA5551 too: half the bytes, so the
     * cache holds twice the textures (colour drops to 5 bits a channel) */
    if (is_paletted(psm) && (cpsm == PSMCT32 || cpsm == PSMCT24) && gs_clut_alpha1(tex0))
        return tex_decode_fmt(tex0, wn, bytes, GPU_FMT_RGBA5551);
    uint32_t ta0 = bits(texa, 0, 8), ta1 = bits(texa, 32, 8);
    int fmt = c16 && (ta0 == 0 || ta0 >= 0x80) && (ta1 == 0 || ta1 >= 0x80) ? GPU_FMT_RGBA5551 : GPU_FMT_RGBA8;
    return tex_decode_fmt(tex0, wn, bytes, fmt);
}

/* Large textures are kept at half size in each direction: the 3DS screen shows the PS2's 640 x 448
 * at 400 x 240 (about 0.6), so a texel row and column in two are barely visible, and a quarter of
 * the bytes lets the cache hold a full board's cards (it thrashed: texture decode reached 44% of
 * the time). GS_HW_HALF=0: full size. */
static int half_min = -1;
void gs_hw_set_half(int min_side) { half_min = min_side; }
static void *tex_decode_fmt(uint64_t tex0, const struct win *wn, unsigned *bytes, int fmt)
{
    int w = (int)(wn->w < 8 ? 8 : wn->w), h = (int)(wn->h < 8 ? 8 : wn->h);
    if (half_min < 0)
        half_min = getenv("GS_HW_HALF") ? atoi(getenv("GS_HW_HALF")) : 64;
    if (half_min > 0 && w >= half_min && h >= half_min && (int)wn->w == w && (int)wn->h == h) {
        w /= 2;
        h /= 2;
    }
    *bytes = (unsigned)(w * h * (fmt == GPU_FMT_RGBA8 ? 4 : 2));
    int synced = 0;
    for (;;) {
        while (gs_hw_stats.tex_bytes + *bytes > tex_budget && tex_evict())
            ;
        void *hw = gs_hw_stats.tex_bytes + *bytes <= tex_budget || synced ? be->tex_create(w, h, fmt) : NULL;
        if (hw) {
            decode_into(hw, tex0, wn, w, h);
            return hw;
        }
        if (tex_evict())
            continue;
        if (synced) {
            gs_hw_stats.tex_fail++;
            return NULL;
        }
        sync_gpu(); /* everything left is in use this frame: let the GPU finish it */
        synced = 1;
    }
}

static int getenv_slow(void) /* debug: GS_HW_SLOW_DECODE=1 decodes texel by texel */
{
    static int v = -1;
    if (v < 0)
        v = getenv("GS_HW_SLOW_DECODE") != NULL;
    return v;
}

static void decode_into(void *hw, uint64_t tex0, const struct win *wn, int w, int h)
{
    static int dbg = -1;
    if (dbg < 0)
        dbg = getenv("GS_HW_DEBUG") ? atoi(getenv("GS_HW_DEBUG")) : 0;
    if (dbg == 1 || (dbg > 1 && frame_no == (unsigned)dbg))
        printf("[gpu] frame %u decode tex0 %016llx window %u,%u %ux%u\n", frame_no, (unsigned long long)tex0, wn->x, wn->y,
               wn->w, wn->h);
    const char *was = wd_where;
    WD("tex decode");
    uint64_t t0 = now_us();
    int fast = (int)wn->w == w && (int)wn->h == h && !getenv_slow();
    int half = (int)wn->w == 2 * w && (int)wn->h == 2 * h && !getenv_slow();
    for (int y0 = 0; y0 < h; y0 += 8) {
        if (half && gs_texels(tex0, wn->x, wn->y + 2u * (uint32_t)y0, 2 * w, 16, strip2)) {
            for (int y = 0; y < 8; y++)
                box_row(&strip2[(2 * y) * 2 * w], &strip2[(2 * y + 1) * 2 * w], &strip[y * w], w);
            uint64_t t1 = now_us();
            be->tex_strip(hw, y0, strip);
            gs_hw_stats.tile_us += now_us() - t1;
            continue;
        }
        if (fast && gs_texels(tex0, wn->x, wn->y + (uint32_t)y0, w, 8, strip)) {
            uint64_t t1 = now_us();
            be->tex_strip(hw, y0, strip);
            gs_hw_stats.tile_us += now_us() - t1;
            continue;
        }
        for (int y = 0; y < 8; y++) {
            uint32_t gy = wn->y + (uint32_t)(y0 + y) * wn->h / (uint32_t)h;
            uint32_t *row = &strip[y * w];
            for (int x = 0; x < w; x++) {
                uint32_t gx = wn->x + (uint32_t)x * wn->w / (uint32_t)w;
                uint32_t c = gs_texel(tex0, gx & 2047, gy & 2047);
                row[x] = (c & 0xffffff) | (uint32_t)dbl(c >> 24) << 24;
            }
        }
        be->tex_strip(hw, y0, strip);
    }
    uint64_t t2 = now_us();
    be->tex_done(hw);
    gs_hw_stats.flush_us += now_us() - t2;
    gs_hw_stats.decode_us += now_us() - t0;
    gs_hw_stats.texels += (unsigned)(w * h);
    WD(was);
}

static void *tex_lookup(uint64_t tex0, const struct win *wn)
{
    unsigned pages[160];
    int np = tex_pages(tex0, wn, pages, 160);
    uint32_t psm = bits(tex0, 20, 6);
    uint64_t key = tex_key(tex0, wn);
    uint32_t gensum = 0;
    for (int i = 0; i < np; i++)
        gensum += gs_page_gen[pages[i]] * 2654435761u + pages[i];
    uint64_t clut = is_paletted(psm) ? gs_clut_hash(tex0) : 0; /* the palette by contents */
    gensum += (uint32_t)clut * 40503u + (uint32_t)(clut >> 32);
    if (frame_no == debug_frame())
        printf("[gpu] lookup tex0 %016llx window %u,%u %ux%u\n", (unsigned long long)tex0, wn->x, wn->y, wn->w,
               wn->h);
    unsigned ri = (unsigned)((key * 0x9e3779b97f4a7c15ull) >> 54) % RECENT;
    if (recent[ri].t && recent[ri].key == key && recent[ri].gensum == gensum) {
        gs_hw_stats.tex_hits++;
        tex_touch(recent[ri].t);
        return recent[ri].t->hw;
    }
    uint64_t t0 = now_us();
    uint64_t content = clut;
    for (int i = 0; i < np; i++)
        content = (content ^ hash_page(pages[i])) * 0x100000001b3ull + (uint64_t)i;
    gs_hw_stats.hash_us += now_us() - t0;
    unsigned b = (unsigned)(((key ^ content) * 0x9e3779b97f4a7c15ull) >> 40) % TEX_BUCKETS;
    struct tex *t = buckets[b];
    while (t && !(t->key == key && t->content == content))
        t = t->next;
    if (t) {
        gs_hw_stats.tex_rehash++;
    } else {
        unsigned bytes;
        void *hw = tex_decode(tex0, wn, &bytes);
        if (!hw)
            return NULL;
        t = calloc(1, sizeof *t);
        t->key = key;
        t->content = content;
        t->hw = hw;
        t->bytes = bytes;
        t->last_used = frame_no - 1;
        t->next = buckets[b];
        buckets[b] = t;
        gs_hw_stats.tex_new++;
        gs_hw_stats.tex_live++;
        gs_hw_stats.tex_bytes += bytes;
    }
    tex_touch(t);
    recent[ri].key = key;
    recent[ri].gensum = gensum;
    recent[ri].t = t;
    return t->hw;
}

/* ---- state ------------------------------------------------------------------------------- */

/* GS blend (A - B) * C >> 7 + D as source and destination factors and an equation. The weight of
 * Cs and of Cd is one + c * C; c is -1, 0 or 1. */
static void map_blend(uint64_t alpha, struct gpu_state *st)
{
    uint32_t a = bits(alpha, 0, 2), b = bits(alpha, 2, 2), c = bits(alpha, 4, 2), d = bits(alpha, 6, 2);
    int s_one = d == 0, s_c = (a == 0) - (b == 0);
    int d_one = d == 1, d_c = (a == 1) - (b == 1);
    int cf = c == 0 ? GPU_F_SRC_ALPHA : c == 1 ? GPU_F_DST_ALPHA : GPU_F_CONST_ALPHA;
    st->const_alpha = dbl(bits(alpha, 32, 8));
    /* factor for weight one + k * C with k >= 0 (one + C is past 1; taken as 1) */
#define FACTOR(one, k) ((k) == 0 ? ((one) ? GPU_F_ONE : GPU_F_ZERO) : (one) ? ((k) > 0 ? GPU_F_ONE : cf + 1) : cf)
    st->eq = GPU_EQ_ADD;
    if (!s_one && s_c < 0 && (d_one || d_c > 0)) { /* Cd * x - Cs * C */
        st->eq = GPU_EQ_RSUB;
        st->src = (uint8_t)cf;
        st->dst = (uint8_t)FACTOR(d_one, d_c);
    } else if (!d_one && d_c < 0 && (s_one || s_c > 0)) { /* Cs * x - Cd * C */
        st->eq = GPU_EQ_SUB;
        st->src = (uint8_t)FACTOR(s_one, s_c);
        st->dst = (uint8_t)cf;
    } else {
        st->src = (uint8_t)(s_c < 0 && !s_one ? GPU_F_ZERO : FACTOR(s_one, s_c));
        st->dst = (uint8_t)(d_c < 0 && !d_one ? GPU_F_ZERO : FACTOR(d_one, d_c));
    }
#undef FACTOR
}

/* Off-screen frame buffers the game draws into that are not translated (FBP + 1; 0 ends the
 * list): draws that sample them are skipped. */
#define RTT_MAX 8
static uint32_t rtt_fbp[RTT_MAX];

/* Render-to-texture: the game's off-screen buffers of the display's width (FBW 10: FBP 280, a
 * 640 x 448 buffer that the duel draws its monsters, hand cards and whole scenes into, then pastes
 * onto the screen) are GPU render targets at the screen's scale, sampled where the game reads
 * the buffer as a texture. Target 0 is the screen. */
#define RT_MAX 4
static struct {
    uint32_t fbp, fbw, psm; /* psm: the format last drawn in */
    void *hw;
} rts[RT_MAX];
static int map_rt_read; /* map_state: the target sampled (index + 1) */
static int nrt, cur_rt;
static uint32_t rt_zmax[RT_MAX + 1]; /* zmax_written per target (see there) */
static int map_rt;       /* map_state's target for the draw (0: the screen) */
static void *map_rt_tex; /* map_state: the draw samples this off-screen target */

static void flush_draws(void);

/* A buffer at FBP drawn with width FBW: the same memory at another width is another picture
 * (the duel draws each hand card into the top-left corner of FBP 280 at FBW 5, 320 wide, then
 * pastes it), so each width is its own target, at the screen's scale. */
static int rt_find(uint32_t fbp, uint32_t fbw, int create)
{
    for (int i = 0; i < nrt; i++)
        if (rts[i].fbp == fbp && rts[i].fbw == fbw)
            return rts[i].hw ? i + 1 : 0;
    if (!create || nrt == RT_MAX || !be->rt_create)
        return 0;
    rts[nrt].fbp = fbp;
    rts[nrt].fbw = fbw;
    rts[nrt].hw = be->rt_create();
    nrt++;
    return rts[nrt - 1].hw ? nrt : 0;
}

static void set_target(int rt)
{
    if (rt == cur_rt)
        return;
    flush_draws();
    rt_zmax[cur_rt] = zmax_written;
    zmax_written = rt_zmax[rt];
    cur_rt = rt;
    be->rt_bind(rt ? rts[rt - 1].hw : NULL);
    gs_hw_stats.rt_switches++;
}

static const uint8_t atst_map[8] = {GPU_T_NEVER, GPU_T_ALWAYS, GPU_T_LESS, GPU_T_LEQUAL,
                                    GPU_T_EQUAL, GPU_T_GEQUAL, GPU_T_GREATER, GPU_T_NOTEQUAL};

/* 0: not drawn (another buffer, or nothing would be written). */
static int map_state(const struct ctx *cx, uint64_t attr, struct gpu_state *st)
{
    memset(st, 0, sizeof *st);
    map_rt = map_rt_read = 0;
    map_rt_tex = NULL;
    uint32_t fbp = bits(cx->frame, 0, 9), fbw = bits(cx->frame, 16, 6);
    /* The game's two display buffers (sceGsSetDefDBuff: 640 x 448 at FBP 0 and 70) are the screen;
     * other buffers of that width or half of it are render targets; the rest are not translated. */
    int screen = fbw == 10 && (fbp == 0 || fbp == 70);
    if (!screen && (fbw == 10 || fbw == 5))
        map_rt = rt_find(fbp, fbw, 1);
    if (!screen && !map_rt) {
        gs_hw_stats.offscreen++;
        if (bits(cx->frame, 32, 32) != 0xffffffffu) { /* remember the buffer: its contents are not real */
            int k = 0;
            while (k < RTT_MAX && rtt_fbp[k] != fbp + 1 && rtt_fbp[k])
                k++;
            if (k < RTT_MAX)
                rtt_fbp[k] = fbp + 1;
        }
        return 0;
    }
    int tme = bits(attr, 4, 1);
    if (tme && bits(cx->tex0, 0, 5) == 0) { /* reads a render target (at the width it was drawn) */
        int r = rt_find(bits(cx->tex0, 0, 14) >> 5, bits(cx->tex0, 14, 6), 0);
        if (r) {
            if (r == map_rt) /* itself */
                return 0;
            map_rt_tex = rts[r - 1].hw;
            map_rt_read = r;
        }
    }
    if (tme && !map_rt_tex) { /* a texture read from such a buffer (glow and after-image passes) would show garbage */
        uint32_t tpage = bits(cx->tex0, 0, 14) >> 5;
        for (int k = 0; k < RTT_MAX && rtt_fbp[k]; k++)
            if (rtt_fbp[k] == tpage + 1) {
                gs_hw_stats.rtt_skipped++;
                return 0;
            }
    }
    if (bits(attr, 5, 1))
        gs_hw_stats.fog++; /* fog: not translated yet */
    if (tme) { /* st->tex: hw_prim, which knows the texels the primitive reads */
        uint64_t tex0 = cx->tex0;
        uint32_t tfx = bits(tex0, 35, 2), tcc = bits(tex0, 34, 1);
        if (tfx == 1)
            st->comb = (uint8_t)(tcc ? GPU_COMB_DECAL : GPU_COMB_DECAL_RGB);
        else /* MODULATE; HIGHLIGHT / HIGHLIGHT2 approximated by it */
            st->comb = (uint8_t)(tcc ? GPU_COMB_MODULATE : GPU_COMB_MODULATE_RGB);
        st->mag_linear = (uint8_t)bits(cx->tex1, 5, 1);
        st->wrap_s = bits(cx->clamp, 0, 2) == 0;
        st->wrap_t = bits(cx->clamp, 2, 2) == 0;
    } else {
        st->comb = GPU_COMB_COLOR;
    }
    if (bits(attr, 6, 1)) {
        st->blend = 1;
        map_blend(cx->alpha, st);
    }
    uint64_t test = cx->test;
    int zte = bits(test, 16, 1), ztst = bits(test, 17, 2);
    st->zwrite = (uint8_t)(zte && !bits(cx->zbuf, 32, 1));
    st->zfunc = (uint8_t)(!zte || ztst == 1 ? GPU_T_ALWAYS : ztst == 0 ? GPU_T_NEVER
                                                            : ztst == 2 ? GPU_T_GEQUAL : GPU_T_GREATER);
    /* FBMSK: a channel all of whose bits are masked is not written (the duel's red backdrop in its
     * off-screen buffer keeps the cleared alpha that way); partly masked ones are written */
    uint32_t fbmsk = bits(cx->frame, 32, 32), fpsm = bits(cx->frame, 24, 6);
    if (fpsm == PSMCT16 || fpsm == PSMCT16S) /* the bits a 16-bit pixel keeps */
        st->cwrite = (uint8_t)(((fbmsk & 0xf8u) != 0xf8u) | ((fbmsk & 0xf800u) != 0xf800u) << 1 |
                               ((fbmsk & 0xf80000u) != 0xf80000u) << 2 | ((fbmsk >> 31) == 0) << 3);
    else
        st->cwrite = (uint8_t)(((fbmsk & 0xffu) != 0xffu) | ((fbmsk & 0xff00u) != 0xff00u) << 1 |
                               ((fbmsk & 0xff0000u) != 0xff0000u) << 2 | ((fbmsk >> 24) != 0xffu) << 3);
    st->afunc = GPU_T_ALWAYS;
    if (bits(test, 0, 1)) {
        uint32_t atst = bits(test, 1, 3), afail = bits(test, 12, 2);
        if (atst == 0) { /* never passes: AFAIL says what is still written */
            if (afail == 0)
                return 0;
            if (afail == 1)
                st->zwrite = 0;
            else if (afail == 2)
                st->cwrite = 0;
            else
                st->zwrite = 0;
        } else if (afail == 0) {
            st->afunc = atst_map[atst];
            st->aref = dbl(bits(test, 4, 8));
        }
        /* other AFAIL modes write part of a failing pixel; approximated by no test */
    }
    if (!st->cwrite && !st->zwrite)
        return 0;
    /* A 16-bit target keeps one bit of alpha, which the game's paste reads as cut-out (TA0 = 0).
     * Drawn smaller than on the GS, a sprite's filtered edge texels are partly transparent: they
     * pass the game's A > 0 test and would write their low alpha over the opaque card beneath,
     * leaving holes (the hand cards' stars and ATK/DEF digits). Coverage instead: As + Ad (1 - As),
     * the same as the GS where As is 0 or 1. */
    if (map_rt && st->blend && (fpsm == PSMCT16 || fpsm == PSMCT16S))
        st->aover = 1;
    if (map_rt) {
        gs_hw_stats.rt_draws++;
        rts[map_rt - 1].psm = bits(cx->frame, 24, 6);
    }
    set_target(map_rt);
    return 1;
}

/* ---- vertices ---------------------------------------------------------------------------- */

/* GS Z (integer, larger nearer) to depth 0..1, on a log scale from the top of the format's range:
 * the GPU carries depth as a 24-bit float (16-bit mantissa), where Z values one apart near the
 * top (the 2D layers use 0xfffff8, 0xfffff9, ...) would become equal. Here they stay apart, and
 * equal Z gives exactly equal depth. */
static float zmap(const struct ctx *cx, uint32_t z)
{
    uint32_t zpsm = bits(cx->zbuf, 24, 4) | 0x30;
    float nbits = zpsm == 0x30 ? 32.0f : zpsm == 0x31 ? 24.0f : 16.0f;
    uint32_t zmax = zpsm == 0x30 ? 0xffffffffu : zpsm == 0x31 ? 0xffffffu : 0xffffu;
    if (z > zmax)
        z = zmax;
    return 1.0f - log2f(1.0f + (float)(zmax - z)) / nbits;
}

#define SX (GPU_W / 640.0f / 16.0f)
#define SY (GPU_H / 448.0f / 16.0f)

static void sync_gpu(void);
static int mcap, mvn;

/* A vertex buffer is full: submit what is recorded, wait for the GPU, and start both buffers over
 * (heavy duel frames passed the 3DS's 30000 vertices, and the hand cards, drawn last, were lost). */
static void restart_buffers(void)
{
    sync_gpu(); /* (gs_sim has no sync: it draws at once) */
    gs_hw_stats.verts += (unsigned)vn; /* gs_hw_frame counts the rest */
    vn = batch_first = 0;
    mvn = 0;
    gs_hw_stats.restarts++;
}

static struct gpu_vertex *alloc_verts(int n)
{
    if (vb && vn + n > vcap && n <= vcap)
        restart_buffers();
    if (!vb || vn + n > vcap) {
        gs_hw_stats.dropped++;
        return NULL;
    }
    struct gpu_vertex *v = &vb[vn];
    vn += n;
    return v;
}

static void put(struct gpu_vertex *o, float x, float y, float z, float w, float s, float t, const uint8_t *c)
{
    o->x = x;
    o->y = y;
    o->z = z > 1.0f ? 1.0f : z;
    o->w = w;
    o->s = s;
    o->t = t;
    o->rgba[0] = c[0];
    o->rgba[1] = c[1];
    o->rgba[2] = c[2];
    o->rgba[3] = dbl(c[3]);
}

/* Texel coordinates of v (UV, or ST / Q times the texture size) and its w (1 / Q with ST). */
static void texel_of(const struct vtx *v, int fst, float tw, float th, float *u, float *t, float *w)
{
    if (fst) {
        *u = v->u / 16.0f;
        *t = v->v / 16.0f;
        *w = 1.0f;
    } else {
        float q = v->q > 1e-6f ? v->q : 1.0f;
        *u = v->s / q * tw;
        *t = v->t / q * th;
        *w = 1.0f / q;
    }
}

static void quad(const struct gpu_vertex *c4) /* corners 0 1 / 2 3 */
{
    struct gpu_vertex *o = alloc_verts(6);
    if (!o)
        return;
    o[0] = c4[0]; o[1] = c4[1]; o[2] = c4[2];
    o[3] = c4[1]; o[4] = c4[3]; o[5] = c4[2];
}

static void mesh_flush(void);

static void hw_prim(int kind, const struct vtx *a, const struct vtx *b, const struct vtx *c,
                    const struct ctx *cx, uint64_t attr)
{
    struct gpu_state st;
    if (!map_state(cx, attr, &st))
        return;
    mesh_flush();
    const struct vtx *v[3] = {a, b, c};
    int nv = kind == 3 ? 3 : kind == 0 ? 1 : 2;

    /* texture: the window the vertices' texel coordinates span; s, t relative to it */
    float s_[3] = {0, 0, 0}, t_[3] = {0, 0, 0}, w_[3] = {1, 1, 1};
    if (st.comb != GPU_COMB_COLOR && map_rt_tex) {
        /* texels are the target's pixels (TBW = FBW): to screen pixels, then the target's s, t */
        int fst = bits(attr, 8, 1);
        for (int i = 0; i < nv; i++) {
            float u, t;
            texel_of(v[i], fst, (float)(1u << bits(cx->tex0, 26, 4)), (float)(1u << bits(cx->tex0, 30, 4)), &u, &t,
                     &w_[i]);
            be->rt_coord(map_rt_tex, u * (GPU_W / 640.0f), t * (GPU_H / 448.0f), &s_[i], &t_[i]);
        }
        st.tex = map_rt_tex;
        st.wrap_s = st.wrap_t = 0;
        gs_hw_stats.rt_reads++;
        /* A 16-bit buffer keeps one bit of alpha (A >= 0x80), read back through TEXA as TA1 or TA0.
         * The target keeps full alpha (255 = 0x80); with TA0 = 0 the pixels whose bit is clear
         * read as alpha 0, which an alpha test (the game's is A > 0) or the usual blend drops:
         * here the test passes only texels at 1.0. */
        uint32_t rpsm = rts[map_rt_read - 1].psm;
        if ((rpsm == PSMCT16 || rpsm == PSMCT16S) && st.comb == GPU_COMB_MODULATE && bits(gs_reg_texa(), 0, 8) == 0) {
            uint8_t thr = dbl(v[nv - 1]->rgba[3]); /* the result's alpha for a texel at 1.0 */
            if (thr > 1)
                thr--; /* a step of slack for the GPU's multiply */
            if (thr && (st.afunc == GPU_T_ALWAYS ||
                        ((st.afunc == GPU_T_GREATER || st.afunc == GPU_T_GEQUAL) && st.aref < thr))) {
                st.afunc = GPU_T_GEQUAL;
                st.aref = thr;
            }
        }
    } else if (st.comb != GPU_COMB_COLOR) {
        int fst = bits(attr, 8, 1);
        uint32_t tw = 1u << bits(cx->tex0, 26, 4), th = 1u << bits(cx->tex0, 30, 4);
        if (tw > 1024) tw = 1024;
        if (th > 1024) th = 1024;
        float ulo = 1e30f, uhi = -1e30f, vlo = 1e30f, vhi = -1e30f;
        for (int i = 0; i < nv; i++) {
            texel_of(v[i], fst, (float)(1u << bits(cx->tex0, 26, 4)), (float)(1u << bits(cx->tex0, 30, 4)),
                     &s_[i], &t_[i], &w_[i]);
            ulo = fminf(ulo, s_[i]); uhi = fmaxf(uhi, s_[i]);
            vlo = fminf(vlo, t_[i]); vhi = fmaxf(vhi, t_[i]);
        }
        struct win wn;
        fit(ulo, uhi, tw, st.wrap_s, &wn.x, &wn.w);
        fit(vlo, vhi, th, st.wrap_t, &wn.y, &wn.h);
        if (frame_no == debug_frame())
            printf("[gpu] prim %d fst %d u %.1f..%.1f v %.1f..%.1f -> %u,%u %ux%u\n", kind, fst, ulo, uhi, vlo, vhi,
                   wn.x, wn.y, wn.w, wn.h);
        const char *was = wd_where;
        WD("tex lookup");
        st.tex = tex_lookup(cx->tex0, &wn);
        WD(was);
        if (!st.tex)
            return;
        if (wn.w != tw)
            st.wrap_s = 0;
        if (wn.h != th)
            st.wrap_t = 0;
        for (int i = 0; i < nv; i++) {
            s_[i] = (s_[i] - (float)wn.x) / (float)wn.w;
            t_[i] = (t_[i] - (float)wn.y) / (float)wn.h;
        }
    }

    uint32_t zlo = a->z, zhi = a->z;
    for (int i = 1; i < nv; i++) {
        if (v[i]->z < zlo) zlo = v[i]->z;
        if (v[i]->z > zhi) zhi = v[i]->z;
    }
    if ((st.zfunc == GPU_T_GEQUAL && zlo >= zmax_written) || (st.zfunc == GPU_T_GREATER && zlo > zmax_written))
        st.zfunc = GPU_T_ALWAYS;
    if (st.zwrite && zhi > zmax_written)
        zmax_written = zhi;
    if (memcmp(&st, &cur, sizeof st)) {
        if (vn > batch_first) {
            be->draw(&cur, batch_first, vn - batch_first);
            gs_hw_stats.batches++;
        }
        batch_first = vn;
        cur = st;
    }
    int iip = bits(attr, 3, 1);
    switch (kind) {
    case 6: { /* sprite: flat, b's colour and Z; clipped to SCISSOR */
        float x0 = (float)a->x, y0 = (float)a->y, x1 = (float)b->x, y1 = (float)b->y;
        float s0 = s_[0], t0 = t_[0], s1 = s_[1], t1 = t_[1];
        float cx0 = bits(cx->scissor, 0, 11) * 16.0f, cx1 = (bits(cx->scissor, 16, 11) + 1) * 16.0f;
        float cy0 = bits(cx->scissor, 32, 11) * 16.0f, cy1 = (bits(cx->scissor, 48, 11) + 1) * 16.0f;
        if (x0 > x1) { float f = x0; x0 = x1; x1 = f; f = s0; s0 = s1; s1 = f; }
        if (y0 > y1) { float f = y0; y0 = y1; y1 = f; f = t0; t0 = t1; t1 = f; }
        if (x1 <= cx0 || x0 >= cx1 || y1 <= cy0 || y0 >= cy1 || x1 <= x0 || y1 <= y0)
            return;
        if (x0 < cx0) { s0 += (s1 - s0) * (cx0 - x0) / (x1 - x0); x0 = cx0; }
        if (x1 > cx1) { s1 -= (s1 - s0) * (x1 - cx1) / (x1 - x0); x1 = cx1; }
        if (y0 < cy0) { t0 += (t1 - t0) * (cy0 - y0) / (y1 - y0); y0 = cy0; }
        if (y1 > cy1) { t1 -= (t1 - t0) * (y1 - cy1) / (y1 - y0); y1 = cy1; }
        float z = zmap(cx, b->z);
        struct gpu_vertex q[4];
        put(&q[0], x0 * SX, y0 * SY, z, 1, s0, t0, b->rgba);
        put(&q[1], x1 * SX, y0 * SY, z, 1, s1, t0, b->rgba);
        put(&q[2], x0 * SX, y1 * SY, z, 1, s0, t1, b->rgba);
        put(&q[3], x1 * SX, y1 * SY, z, 1, s1, t1, b->rgba);
        quad(q);
        break;
    }
    case 3: {
        struct gpu_vertex *o = alloc_verts(3);
        if (!o)
            return;
        for (int i = 0; i < 3; i++)
            put(&o[i], v[i]->x * SX, v[i]->y * SY, zmap(cx, v[i]->z), w_[i], s_[i], t_[i], iip ? v[i]->rgba : c->rgba);
        break;
    }
    case 1: { /* line: a quad one screen pixel wide */
        float x0 = a->x * SX, y0 = a->y * SY, x1 = b->x * SX, y1 = b->y * SY;
        float dx = x1 - x0, dy = y1 - y0, len = dx * dx + dy * dy;
        if (len <= 0)
            return;
        float inv = 0.5f / sqrtf(len), nx = -dy * inv, ny = dx * inv;
        const uint8_t *ca = iip ? a->rgba : b->rgba;
        struct gpu_vertex q[4];
        put(&q[0], x0 + nx, y0 + ny, zmap(cx, a->z), 1, s_[0], t_[0], ca);
        put(&q[1], x1 + nx, y1 + ny, zmap(cx, b->z), 1, s_[1], t_[1], b->rgba);
        put(&q[2], x0 - nx, y0 - ny, zmap(cx, a->z), 1, s_[0], t_[0], ca);
        put(&q[3], x1 - nx, y1 - ny, zmap(cx, b->z), 1, s_[1], t_[1], b->rgba);
        quad(q);
        break;
    }
    default: { /* point: one screen pixel */
        float x = a->x * SX, y = a->y * SY;
        struct gpu_vertex q[4];
        put(&q[0], x, y, zmap(cx, a->z), 1, s_[0], t_[0], a->rgba);
        put(&q[1], x + 1, y, zmap(cx, a->z), 1, s_[0], t_[0], a->rgba);
        put(&q[2], x, y + 1, zmap(cx, a->z), 1, s_[0], t_[0], a->rgba);
        put(&q[3], x + 1, y + 1, zmap(cx, a->z), 1, s_[0], t_[0], a->rgba);
        quad(q);
        break;
    }
    }
}

static struct gpu_mesh_vertex *mvb;
/* The mesh draw being built: consecutive batches with the same state and constants join it
 * (strips through two repeated vertices, which make empty triangles). */
static struct {
    int on, prim, first;
    struct gpu_state st;
    struct gpu_mesh_unif u;
} pend;

static void mesh_flush(void)
{
    if (!pend.on)
        return;
    pend.on = 0;
    be->mesh_draw(&pend.st, &pend.u, pend.prim, pend.first, mvn - pend.first);
    gs_hw_stats.meshes++;
}
unsigned gs_hw_mesh_clipped; /* triangles cut at the near plane (Z = the buffer's maximum) */

/* The model cache: a rigid batch's vertices, converted, with their bounding box, kept while the
 * main RAM they were unpacked from stays unwritten (99% of batches repeat between drawn frames).
 * A batch is known by where its three quadwords a vertex came from: one UNPACK each, normally
 * the same one (ST, normal, position interleaved). */
#define MC_SLOTS 8192 /* four ways a set */
#define MC_WAYS 4
#define MC_VERTS (36 * 1024)
struct mc_key {
    const uint8_t *src; /* lane 0 (ST) */
    uint32_t bytes, fmt;
    int32_t d1, d2; /* lanes 1 (normal) and 2 (position) relative to it */
    int32_t n;
};
static struct mc_ent {
    struct mc_key k;
    uint32_t epoch, off, used;
    float lo[3], hi[3];
} *mc;
static struct gpu_mesh_vertex *mc_v;
static uint32_t mc_used;
static int mc_on = -1;
unsigned long long gs_hw_mc_hit, gs_hw_mc_miss, gs_hw_mc_unknown, gs_hw_mc_dirty, gs_hw_mc_resets;

/* The batch's key and the main RAM span its lanes came from; 0 if not from plain UNPACKs. */
static int mc_key_of(const struct vu1_mesh *m, struct mc_key *k, const uint8_t **lo, uint32_t *bytes)
{
    struct gs_vu_src l[3];
    for (int i = 0; i < 3; i++)
        if (!gs_vu_lane(m->vaddr + (uint32_t)i, m->n, &l[i]))
            return 0;
    if (l[1].bytes != l[0].bytes || l[2].bytes != l[0].bytes || l[1].fmt != l[0].fmt || l[2].fmt != l[0].fmt)
        return 0;
    memset(k, 0, sizeof *k);
    k->src = l[0].src;
    k->bytes = l[0].bytes;
    k->fmt = l[0].fmt;
    k->d1 = (int32_t)(l[1].src - l[0].src);
    k->d2 = (int32_t)(l[2].src - l[0].src);
    k->n = m->n;
    const uint8_t *a = l[0].src, *b = l[0].src + l[0].bytes;
    for (int i = 1; i < 3; i++) {
        if (l[i].src < a)
            a = l[i].src;
        if (l[i].src + l[i].bytes > b)
            b = l[i].src + l[i].bytes;
    }
    *lo = a;
    *bytes = (uint32_t)(b - a);
    return 1;
}

static struct mc_ent *mc_find(const struct vu1_mesh *m, struct mc_key *k, const uint8_t **src, uint32_t *bytes,
                              int *hit)
{
    *hit = 0;
    if (mc_on < 0) {
        mc_on = !getenv("DOTR_MESH_CACHE") || atoi(getenv("DOTR_MESH_CACHE"));
        if (mc_on) {
            mc = calloc(MC_SLOTS, sizeof *mc);
            mc_v = malloc(MC_VERTS * sizeof *mc_v);
            if (!mc || !mc_v) {
                printf("[gpu] model cache: not enough memory, off\n");
                mc_on = 0;
            } else {
                printf("[gpu] model cache: %u KB\n",
                       (unsigned)((MC_SLOTS * sizeof *mc + MC_VERTS * sizeof *mc_v) / 1024));
            }
        }
    }
    if (!mc_on)
        return NULL;
    if (!mc_key_of(m, k, src, bytes)) {
        gs_hw_mc_unknown++;
        return NULL;
    }
    uint64_t h = ((uint64_t)(uintptr_t)k->src ^ (uint64_t)k->n << 40) * 0x9e3779b97f4a7c15ull;
    struct mc_ent *set = &mc[(h >> 40) & (MC_SLOTS - MC_WAYS)], *old = set;
    for (int w = 0; w < MC_WAYS; w++) {
        struct mc_ent *e = &set[w];
        if (!memcmp(&e->k, k, sizeof *k) && e->off + (uint32_t)k->n <= mc_used) {
            int ok = gs_src_unwritten(*src, *bytes, e->epoch);
            gs_hw_mc_miss += !ok;
            gs_hw_mc_dirty += !ok;
            gs_hw_mc_hit += ok;
            *hit = ok;
            e->used = frame_no;
            return e; /* rebuilt in place if its source was written */
        }
        if (e->used < old->used)
            old = e;
    }
    gs_hw_mc_miss++;
    return old; /* the way used longest ago */
}

static void mc_store(struct mc_ent *e, const struct mc_key *k, const struct gpu_mesh_vertex *o, const float lo[3],
                     const float hi[3], uint32_t epoch)
{
    int n = k->n;
    if (memcmp(&e->k, k, sizeof *k) || e->off + (uint32_t)n > mc_used) { /* new: room at the end */
        if (mc_used + (uint32_t)n > MC_VERTS) { /* full: start over */
            gs_hw_mc_resets++;
            mc_used = 0;
            memset(mc, 0, MC_SLOTS * sizeof *mc);
        }
        e->k = *k;
        e->off = mc_used;
        mc_used += (uint32_t)n;
    } /* else the same batch, its source written since: rebuilt where it was */
    e->epoch = epoch;
    e->used = frame_no;
    memcpy(e->lo, lo, sizeof e->lo);
    memcpy(e->hi, hi, sizeof e->hi);
    memcpy(&mc_v[e->off], o, (size_t)n * sizeof *o);
}

static float dot4(const float *a, const float *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3]; }

/* All four coordinates finite (NaN and infinity fail x - x == 0). */
static int finite4(const float *p) { return p[0] - p[0] == 0 && p[1] - p[1] == 0 && p[2] - p[2] == 0 && p[3] - p[3] == 0; }

static void mesh_lerp(const struct gpu_mesh_vertex *a, const struct gpu_mesh_vertex *b, float f,
                      struct gpu_mesh_vertex *o)
{
    for (int k = 0; k < 4; k++)
        o->p[k] = a->p[k] + (b->p[k] - a->p[k]) * f;
    for (int k = 0; k < 3; k++)
        o->n[k] = a->n[k] + (b->n[k] - a->n[k]) * f;
    for (int k = 0; k < 2; k++)
        o->st[k] = a->st[k] + (b->st[k] - a->st[k]) * f;
}

/* Clipping planes of a mesh, as rows dotted with an object-space position (inside: >= 0): w > 0
 * (the log depth in mesh.v.pica is undefined at w = 0), a guard band GUARD times the screen in x
 * and y (a vertex just in front of the camera lands millions of pixels away, and the PICA's
 * rasterizer can grind on such a triangle for seconds), and the game's near plane (program
 * 0x1a4's clipper) when given. */
#define GUARD 2.0f
#define MESH_PLANES 6
static int mesh_planes(const struct gpu_mesh_unif *u, const float *near, float pl[MESH_PLANES][4])
{
    int n = 0;
    for (int c = 0; c < 4; c++) {
        pl[0][c] = u->pos[3][c];
        pl[1][c] = GUARD * u->pos[3][c] - u->pos[0][c];
        pl[2][c] = GUARD * u->pos[3][c] + u->pos[0][c];
        pl[3][c] = GUARD * u->pos[3][c] - u->pos[1][c];
        pl[4][c] = GUARD * u->pos[3][c] + u->pos[1][c];
    }
    n = 5; /* plane 0 (w) is tested against 1e-6, not 0 (mesh_clip) */
    if (near) {
        memcpy(pl[5], near, sizeof pl[5]);
        n = 6;
    }
    return n;
}

/* Clip each triangle, in object space (the planes are linear in it), against the planes, into a
 * triangle list at o. (Z beyond the buffer's maximum is not cut: the GS clamps it, and so does
 * the shader.) Returns the vertices written. */
static int mesh_clip(const struct gpu_mesh_vertex *v, int n, int kind, float pl[][4], int npl,
                     struct gpu_mesh_vertex *o, int room)
{
    /* per vertex: bit p set when outside plane p, bit 7 when not finite. A triangle inside every
     * plane is copied as it is, one outside a common plane dropped (what the cut below gives
     * them); only those crossing a plane are cut. */
    uint8_t oc[1024];
    if (n > 1024)
        n = 1024;
    for (int i = 0; i < n; i++) {
        unsigned c = finite4(v[i].p) ? 0 : 0x80;
        for (int plane = 0; plane < npl; plane++)
            if (!(dot4(pl[plane], v[i].p) - (plane == 0 ? 1e-6f : 0.0f) >= 0))
                c |= 1u << plane;
        oc[i] = (uint8_t)c;
    }
    int out = 0;
    for (int i = 0; i + 2 < n; i += kind == 3 ? 3 : 1) {
        int i0 = kind == 5 ? 0 : i;
        const struct gpu_mesh_vertex *t[3] = {&v[i0], &v[i + 1], &v[i + 2]};
        unsigned c0 = oc[i0], c1 = oc[i + 1], c2 = oc[i + 2];
        if ((c0 | c1 | c2) & 0x80) {
            gs_hw_stats.mesh_bad++;
            continue;
        }
        if (c0 & c1 & c2)
            continue;
        if (!(c0 | c1 | c2)) {
            if (out + 3 <= room) {
                o[out++] = *t[0];
                o[out++] = *t[1];
                o[out++] = *t[2];
            } else
                gs_hw_mesh_clipped++;
            continue;
        }
        struct gpu_mesh_vertex pa[12], pb[12], *src = pa, *dst = pb;
        int np = 3;
        for (int k = 0; k < 3; k++)
            pa[k] = *t[k];
        for (int plane = 0; plane < npl && np; plane++) {
            if (!((c0 | c1 | c2) >> plane & 1)) /* no corner outside it: no cut */
                continue;
            const float *row = pl[plane];
            int nd = 0;
            for (int k = 0; k < np; k++) {
                const struct gpu_mesh_vertex *p = &src[k], *q = &src[(k + 1) % np];
                const float bias = plane == 0 ? 1e-6f : 0.0f;
                float dp = dot4(row, p->p) - bias, dq = dot4(row, q->p) - bias;
                if (dp >= 0)
                    dst[nd++] = *p;
                if ((dp >= 0) != (dq >= 0) && dp - dq != 0)
                    mesh_lerp(p, q, dp / (dp - dq), &dst[nd++]);
            }
            np = nd;
            struct gpu_mesh_vertex *sw = src;
            src = dst;
            dst = sw;
        }
        for (int k = 1; k + 1 < np && out + 3 <= room; k++) {
            o[out++] = src[0];
            o[out++] = src[k];
            o[out++] = src[k + 1];
        }
        if (np != 3 || out + 3 > room)
            gs_hw_mesh_clipped++;
    }
    return out;
}

/* A VU1 batch (vu1_hle.c): the GS state its GIF tag draws with, the texture window its
 * coordinates span, and the shader constants that take its vertices to the top screen. */
static void hw_mesh(const struct vu1_mesh *m, const struct ctx *cx, uint64_t attr)
{
    int kind = bits(attr, 0, 3);
    if (kind < 3 || kind > 5 || bits(attr, 8, 1) || !be->mesh_draw) { /* not a triangle kind, or UV */
        gs_hw_stats.mesh_other++;
        return;
    }
    if (m->n < 3)
        return;
    struct gpu_state st;
    static int mlog = -1;
    if (mlog < 0)
        mlog = getenv("GS_HW_MESHLOG") != NULL; /* debug: one line per mesh */
    static int mskip = -1;
    if (mskip < 0)
        mskip = getenv("GS_HW_MESHSKIP") ? atoi(getenv("GS_HW_MESHSKIP")) : 0; /* debug: 1 drop 0x30, 2 drop 0x1a4 */
    if (mskip && (mskip == 2) == m->has_near)
        return;
    if (mlog) {
        vu1_hle_fill(m);
        struct vu1_hle_out v0;
        vu1_hle_vertex(m, 0, &v0);
        printf("[mesh] f%u kind %d n %d attr %03x frame %llx zbuf %llx test %llx v0 %d,%d z %u w %g near %d\n", frame_no,
               kind, m->n, (unsigned)attr, (unsigned long long)cx->frame, (unsigned long long)cx->zbuf,
               (unsigned long long)cx->test, (int)(v0.x - (int)bits(cx->xyoffset, 0, 16)) / 16,
               (int)(v0.y - (int)bits(cx->xyoffset, 32, 16)) / 16, (unsigned)v0.z, 1.0 / v0.q, m->has_near);
    }
    if (!map_state(cx, attr, &st))
        return;
    if (map_rt_tex) { /* a mesh sampling a render target: not translated */
        gs_hw_stats.rtt_skipped++;
        return;
    }
    struct gpu_mesh_unif u;
    memset(&u, 0, sizeof u);
    if (st.comb != GPU_COMB_COLOR) {
        uint32_t tw = 1u << bits(cx->tex0, 26, 4), th = 1u << bits(cx->tex0, 30, 4);
        float ulo = 1e30f, uhi = -1e30f, vlo = 1e30f, vhi = -1e30f;
        if (tw * th > 512u * 512u) /* the window comes from the coordinates */
            vu1_hle_fill(m);
        for (int i = 0; i < m->n && tw * th > 512u * 512u; i++) {
            float su = m->st[i][0] * (float)tw, tv = m->st[i][1] * (float)th;
            ulo = fminf(ulo, su); uhi = fmaxf(uhi, su);
            vlo = fminf(vlo, tv); vhi = fmaxf(vhi, tv);
        }
        if (tw > 1024) tw = 1024;
        if (th > 1024) th = 1024;
        struct win wn;
        if (tw * th <= 512u * 512u) { /* the whole texture: a model's batches then share it (one draw) */
            wn.x = wn.y = 0;
            wn.w = tw;
            wn.h = th;
        } else {
            fit(ulo, uhi, tw, st.wrap_s, &wn.x, &wn.w);
            fit(vlo, vhi, th, st.wrap_t, &wn.y, &wn.h);
        }
        WD("tex lookup");
        st.tex = tex_lookup(cx->tex0, &wn);
        WD("mesh build");
        if (!st.tex)
            return;
        if (wn.w != tw)
            st.wrap_s = 0;
        if (wn.h != th)
            st.wrap_t = 0;
        float ftw = (float)(1u << bits(cx->tex0, 26, 4)), fth = (float)(1u << bits(cx->tex0, 30, 4));
        u.tex[0] = ftw / (float)wn.w;
        u.tex[1] = -(float)wn.x / (float)wn.w;
        u.tex[2] = -fth / (float)wn.h; /* flipped, as gs.v.pica flips t */
        u.tex[3] = 1.0f + (float)wn.y / (float)wn.h;
    }
    if (st.zwrite) /* its Z is not known here */
        zmax_written = 0xffffffffu;
    WD("mesh setup");

    /* rows of the batch's matrix: GS window x, y (pixels, offset included), Z, and w */
    float row[4][4];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++)
            row[r][c] = m->m[c][r];
    float ox = (float)bits(cx->xyoffset, 0, 16) / 16.0f, oy = (float)bits(cx->xyoffset, 32, 16) / 16.0f;
    const float cx_ = GPU_W / 640.0f / 200.0f, cy_ = GPU_H / 448.0f / 120.0f; /* as gs.v.pica */
    uint32_t zpsm = bits(cx->zbuf, 24, 4) | 0x30;
    float zmax = zpsm == 0x30 ? 4294967295.0f : zpsm == 0x31 ? 16777215.0f : 65535.0f;
    for (int c = 0; c < 4; c++) {
        u.pos[0][c] = row[3][c] * (1.0f + oy * cy_) - row[1][c] * cy_; /* clip x = w (1 - py / 120) */
        u.pos[1][c] = row[3][c] * (1.0f + ox * cx_) - row[0][c] * cx_; /* clip y = w (1 - px / 200) */
        u.pos[2][c] = row[3][c] * zmax - row[2][c];
        u.pos[3][c] = row[3][c];
    }
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++)
            u.light[r][c] = m->lc[c][r];
    for (int c = 0; c < 3; c++) {
        u.ka[c] = m->a[c];
        u.kb[c] = m->b[c];
        u.amb[c] = m->amb[c];
        u.cmax[c] = m->cmax[c];
    }
    u.misc[0] = 1.0f / (zpsm == 0x30 ? 32.0f : zpsm == 0x31 ? 24.0f : 16.0f);
    u.misc[1] = (float)dbl(m->alpha) / 255.0f;
    u.misc[2] = 1.0f / 255.0f;

    if (mvb && mvn + m->n + 2 > mcap)
        restart_buffers();
    if (!mvb || mvn + m->n + 2 > mcap) {
        gs_hw_stats.dropped++;
        return;
    }
    WD("mesh verts");
    struct gpu_mesh_vertex *o = &mvb[mvn + 2]; /* room for the joining vertices */
    int inside = 1, count = m->n, prim = kind == 3 ? GPU_PRIM_TRIANGLES : kind == 4 ? GPU_PRIM_STRIP : GPU_PRIM_FAN;
    float pl[MESH_PLANES][4];
    int npl = mesh_planes(&u, m->has_near ? m->near : NULL, pl);
    if (m->lazy) {
        /* rigid batch: integers straight from VU memory (ST ITOF12, normal, position ITOF0), and
         * the planes tested at the corners of its bounding box (w = 1): inside them all, every
         * vertex is */
        float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
        struct mc_key key;
        const uint8_t *src = NULL;
        uint32_t src_bytes = 0;
        int hit;
        uint32_t epoch = gs_dirty_epoch_now(); /* before the reads: a write after them is newer */
        WD("mesh cache");
        struct mc_ent *e = mc_find(m, &key, &src, &src_bytes, &hit);
        if (!hit)
            WD("mesh verts");
        if (hit) {
            memcpy(o, &mc_v[e->off], (size_t)m->n * sizeof *o);
            memcpy(lo, e->lo, sizeof lo);
            memcpy(hi, e->hi, sizeof hi);
        }
        for (int i = 0; i < m->n && !hit; i++) {
            uint32_t a = m->vaddr + 3u * (uint32_t)i;
            const int32_t *q0 = (const int32_t *)(vu1_mem + ((a & 0x3ffu) << 4));
            const int32_t *q1 = (const int32_t *)(vu1_mem + (((a + 1) & 0x3ffu) << 4));
            const int32_t *q2 = (const int32_t *)(vu1_mem + (((a + 2) & 0x3ffu) << 4));
            struct gpu_mesh_vertex *v = &o[i];
            v->st[0] = (float)q0[0] * (1.0f / 4096.0f);
            v->st[1] = (float)q0[1] * (1.0f / 4096.0f);
            v->n[0] = (float)q1[0];
            v->n[1] = (float)q1[1];
            v->n[2] = (float)q1[2];
            for (int c = 0; c < 3; c++) {
                float f = (float)q2[c];
                v->p[c] = f;
                if (f < lo[c])
                    lo[c] = f;
                if (f > hi[c])
                    hi[c] = f;
            }
            v->p[3] = 1.0f;
        }
        /* kept only if its source is not written frame after frame (per-frame buffers are new
         * every time, and would push out the models) */
        if (e && !hit && m->n <= MC_VERTS && epoch > 2 && gs_src_unwritten(src, src_bytes, epoch - 2))
            mc_store(e, &key, o, lo, hi, epoch);
        for (int k = 0; k < 8 && inside; k++) {
            float c4[4] = {k & 1 ? hi[0] : lo[0], k & 2 ? hi[1] : lo[1], k & 4 ? hi[2] : lo[2], 1.0f};
            float cx = dot4(u.pos[0], c4), cy = dot4(u.pos[1], c4), cw = dot4(u.pos[3], c4);
            float g = GUARD * cw;
            if (!(cw > 1e-6f && cx <= g && -cx <= g && cy <= g && -cy <= g) ||
                (m->has_near && !(dot4(m->near, c4) >= 0)))
                inside = 0;
        }
        for (int i = 0; i < m->n && !inside; i++) { /* the box crosses a plane: per vertex */
            float cx = dot4(u.pos[0], o[i].p), cy = dot4(u.pos[1], o[i].p), cw = dot4(u.pos[3], o[i].p);
            float g = GUARD * cw;
            if (!(cw > 1e-6f && cx <= g && -cx <= g && cy <= g && -cy <= g) ||
                (m->has_near && !(dot4(m->near, o[i].p) >= 0)))
                break;
            if (i == m->n - 1)
                inside = 1;
        }
    }
    for (int i = 0; i < m->n && !m->lazy; i++) {
        memcpy(o[i].p, m->p[i], sizeof o[i].p);
        memcpy(o[i].n, m->nrm[i], sizeof o[i].n);
        o[i].st[0] = m->st[i][0];
        o[i].st[1] = m->st[i][1];
        /* the planes of mesh_planes, from clip x, y and w; written so that NaN fails (a
         * non-finite vertex takes the clipping path, which drops it) */
        if (inside) {
            float cx = dot4(u.pos[0], o[i].p), cy = dot4(u.pos[1], o[i].p), cw = dot4(u.pos[3], o[i].p);
            float g = GUARD * cw;
            if (!(cw > 1e-6f && cx <= g && -cx <= g && cy <= g && -cy <= g) ||
                (m->has_near && !(dot4(m->near, o[i].p) >= 0)))
                inside = 0;
        }
    }
    WD("mesh clip");
    if (!inside) { /* cut at the planes, behind the batch's own vertices */
        int room = mcap - mvn - 2 - m->n;
        count = mesh_clip(o, m->n, kind, pl, npl, o + m->n, room);
        memmove(o, o + m->n, (size_t)count * sizeof *o);
        prim = GPU_PRIM_TRIANGLES;
        if (!count)
            return;
    }
    WD("mesh copy");
    if (vn > batch_first) { /* what is batched draws first */
        be->draw(&cur, batch_first, vn - batch_first);
        gs_hw_stats.batches++;
    }
    batch_first = vn;
    memset(&cur, 0xff, sizeof cur);
    if (pend.on && pend.prim == prim && prim != GPU_PRIM_FAN && !memcmp(&pend.st, &st, sizeof st) &&
        !memcmp(&pend.u, &u, sizeof u)) {
        if (prim == GPU_PRIM_STRIP) {
            mvb[mvn] = mvb[mvn - 1];
            mvb[mvn + 1] = o[0];
            mvn += 2;
        }
    } else {
        mesh_flush();
        pend.on = 1;
        pend.prim = prim;
        pend.first = mvn;
        pend.st = st;
        pend.u = u;
    }
    memmove(&mvb[mvn], o, (size_t)count * sizeof *o);
    mvn += count;
    gs_hw_stats.mesh_verts += (unsigned)count;
    if (prim == GPU_PRIM_FAN)
        mesh_flush();
}

/* Draw what is batched (before the target or the GPU's state changes under it). */
static void flush_draws(void)
{
    mesh_flush();
    if (vn > batch_first) {
        be->draw(&cur, batch_first, vn - batch_first);
        gs_hw_stats.batches++;
    }
    batch_first = vn;
    memset(&cur, 0xff, sizeof cur);
}

static void sync_gpu(void)
{
    mesh_flush();
    if (vn > batch_first) {
        be->draw(&cur, batch_first, vn - batch_first);
        gs_hw_stats.batches++;
        batch_first = vn;
    }
    if (be->sync)
        be->sync();
    sync_no++;
    gs_hw_stats.syncs++;
}

void gs_hw_frame(void)
{
    mesh_flush();
    if (vn > batch_first) {
        be->draw(&cur, batch_first, vn - batch_first);
        gs_hw_stats.batches++;
    }
    gs_hw_stats.verts += (unsigned)vn;
    be->frame_end();
    if (getenv("GS_HW_FRAMES") && frame_no % 50 == 0)
        printf("[gpu] frame %u: %u KB textures, %u texels decoded so far\n", frame_no, frame_tex_bytes / 1024,
               gs_hw_stats.texels);
    if (frame_tex_bytes > gs_hw_stats.frame_tex_max) {
        gs_hw_stats.frame_tex_max = frame_tex_bytes;
        if (getenv("GS_HW_DEBUG"))
            printf("[gpu] frame %u: %u KB of textures\n", frame_no, frame_tex_bytes / 1024);
    }
    frame_tex_bytes = 0;
    frame_no++;
    sync_no++;
    be->frame_begin(); /* binds the screen */
    cur_rt = 0;
    for (int i = 1; i <= RT_MAX; i++) /* off-screen depth carries over from earlier frames: unknown */
        rt_zmax[i] = 0xffffffffu;
    vb = be->vbo(&vcap);
    vn = batch_first = 0;
    mvb = be->mesh_vbo ? be->mesh_vbo(&mcap) : NULL;
    mvn = 0;
    memset(&cur, 0xff, sizeof cur);
    zmax_written = 0;
}

void gs_hw_init(const struct gpu_backend *backend)
{
    const char *bud = getenv("GS_HW_BUDGET_KB");
    if (bud)
        tex_budget = (unsigned)atoi(bud) * 1024u;
    be = backend;
    be->frame_begin(); /* binds the screen */
    cur_rt = 0;
    for (int i = 1; i <= RT_MAX; i++) /* off-screen depth carries over from earlier frames: unknown */
        rt_zmax[i] = 0xffffffffu;
    vb = be->vbo(&vcap);
    vn = batch_first = 0;
    mvb = be->mesh_vbo ? be->mesh_vbo(&mcap) : NULL;
    mvn = 0;
    memset(&cur, 0xff, sizeof cur);
    gs_hw_prim = hw_prim;
    gs_hw_mesh = hw_mesh;
}
