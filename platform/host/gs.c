/* Software GS: see gs.h. Register and field layouts are the GS's (GS User's Manual); memory
 * layouts are the GS local-memory swizzles (page / block / column tables below). */
#define WD_RENDER
#include "watchdog.h"
#include "gs.h"
#include "gs_hw.h"
#include "segmem.h"
#include "vu1.h"
#include "vu1_hle.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct gs_stats gs_stats;
int gs_trace;
int gs_draw = 1;
int gs_fast_uploads = 1;
#ifdef __3DS__
int gs_vu1 = 0; /* the interpreter is far too slow for the ARM11 */
int gs_vu1_hle = 1;
#else
int gs_vu1 = 1;
int gs_vu1_hle = 0;
#endif
int gs_dbg_notex1; /* debug: VU1 triangles untextured (DOTR_NOTEX1) */
int gs_dbg_noz1;   /* debug: VU1 triangles without the depth test (DOTR_NOZ1) */
void (*gs_poll_hook)(void);
void gs_stats_reset(void) { memset(&gs_stats, 0, sizeof gs_stats); }

/* ---------------------------------------------------------------------------------------------
 * Local memory (4 MB) and its layouts
 * ------------------------------------------------------------------------------------------- */
static uint32_t vram[1 << 20];
const uint32_t *gs_vram_words = vram;
uint32_t gs_page_gen[512];
uint32_t gs_clut_gen;
/* Bumped whenever something a drawn batch's state may depend on changes: a GS register other
 * than the vertex ones takes a new value, GS memory or the CLUT changes, or a primitive is drawn
 * (gs_hw.c reuses a VU1 batch's state while it stays the same). */
uint32_t gs_state_gen;
void (*gs_hw_mesh)(const struct vu1_mesh *m, const struct ctx *cx, uint64_t attr);
void (*gs_hw_prim)(int kind, const struct vtx *a, const struct vtx *b, const struct vtx *c,
                   const struct ctx *cx, uint64_t attr);
#define VRAM16 ((uint16_t *)vram)
#define VRAM8 ((uint8_t *)vram)

static const uint8_t block32[4][8] = {
    {0, 1, 4, 5, 16, 17, 20, 21}, {2, 3, 6, 7, 18, 19, 22, 23},
    {8, 9, 12, 13, 24, 25, 28, 29}, {10, 11, 14, 15, 26, 27, 30, 31}};
static const uint8_t block16[8][4] = {
    {0, 2, 8, 10}, {1, 3, 9, 11}, {4, 6, 12, 14}, {5, 7, 13, 15},
    {16, 18, 24, 26}, {17, 19, 25, 27}, {20, 22, 28, 30}, {21, 23, 29, 31}};
static const uint8_t block16s[8][4] = {
    {0, 2, 16, 18}, {1, 3, 17, 19}, {8, 10, 24, 26}, {9, 11, 25, 27},
    {4, 6, 20, 22}, {5, 7, 21, 23}, {12, 14, 28, 30}, {13, 15, 29, 31}};
static const uint8_t column32[8][8] = {
    {0, 1, 4, 5, 8, 9, 12, 13}, {2, 3, 6, 7, 10, 11, 14, 15},
    {16, 17, 20, 21, 24, 25, 28, 29}, {18, 19, 22, 23, 26, 27, 30, 31},
    {32, 33, 36, 37, 40, 41, 44, 45}, {34, 35, 38, 39, 42, 43, 46, 47},
    {48, 49, 52, 53, 56, 57, 60, 61}, {50, 51, 54, 55, 58, 59, 62, 63}};
static const uint8_t column16[8][16] = {
    {0, 2, 8, 10, 16, 18, 24, 26, 1, 3, 9, 11, 17, 19, 25, 27},
    {4, 6, 12, 14, 20, 22, 28, 30, 5, 7, 13, 15, 21, 23, 29, 31},
    {32, 34, 40, 42, 48, 50, 56, 58, 33, 35, 41, 43, 49, 51, 57, 59},
    {36, 38, 44, 46, 52, 54, 60, 62, 37, 39, 45, 47, 53, 55, 61, 63},
    {64, 66, 72, 74, 80, 82, 88, 90, 65, 67, 73, 75, 81, 83, 89, 91},
    {68, 70, 76, 78, 84, 86, 92, 94, 69, 71, 77, 79, 85, 87, 93, 95},
    {96, 98, 104, 106, 112, 114, 120, 122, 97, 99, 105, 107, 113, 115, 121, 123},
    {100, 102, 108, 110, 116, 118, 124, 126, 101, 103, 109, 111, 117, 119, 125, 127}};
static const uint8_t column8[16][16] = {
    {0, 4, 16, 20, 32, 36, 48, 52, 2, 6, 18, 22, 34, 38, 50, 54},
    {8, 12, 24, 28, 40, 44, 56, 60, 10, 14, 26, 30, 42, 46, 58, 62},
    {33, 37, 49, 53, 1, 5, 17, 21, 35, 39, 51, 55, 3, 7, 19, 23},
    {41, 45, 57, 61, 9, 13, 25, 29, 43, 47, 59, 63, 11, 15, 27, 31},
    {96, 100, 112, 116, 64, 68, 80, 84, 98, 102, 114, 118, 66, 70, 82, 86},
    {104, 108, 120, 124, 72, 76, 88, 92, 106, 110, 122, 126, 74, 78, 90, 94},
    {65, 69, 81, 85, 97, 101, 113, 117, 67, 71, 83, 87, 99, 103, 115, 119},
    {73, 77, 89, 93, 105, 109, 121, 125, 75, 79, 91, 95, 107, 111, 123, 127},
    {128, 132, 144, 148, 160, 164, 176, 180, 130, 134, 146, 150, 162, 166, 178, 182},
    {136, 140, 152, 156, 168, 172, 184, 188, 138, 142, 154, 158, 170, 174, 186, 190},
    {161, 165, 177, 181, 129, 133, 145, 149, 163, 167, 179, 183, 131, 135, 147, 151},
    {169, 173, 185, 189, 137, 141, 153, 157, 171, 175, 187, 191, 139, 143, 155, 159},
    {224, 228, 240, 244, 192, 196, 208, 212, 226, 230, 242, 246, 194, 198, 210, 214},
    {232, 236, 248, 252, 200, 204, 216, 220, 234, 238, 250, 254, 202, 206, 218, 222},
    {193, 197, 209, 213, 225, 229, 241, 245, 195, 199, 211, 215, 227, 231, 243, 247},
    {201, 205, 217, 221, 233, 237, 249, 253, 203, 207, 219, 223, 235, 239, 251, 255}};
static const uint16_t column4_half[8][32] = {
    {0, 8, 32, 40, 64, 72, 96, 104, 2, 10, 34, 42, 66, 74, 98, 106,
     4, 12, 36, 44, 68, 76, 100, 108, 6, 14, 38, 46, 70, 78, 102, 110},
    {16, 24, 48, 56, 80, 88, 112, 120, 18, 26, 50, 58, 82, 90, 114, 122,
     20, 28, 52, 60, 84, 92, 116, 124, 22, 30, 54, 62, 86, 94, 118, 126},
    {65, 73, 97, 105, 1, 9, 33, 41, 67, 75, 99, 107, 3, 11, 35, 43,
     69, 77, 101, 109, 5, 13, 37, 45, 71, 79, 103, 111, 7, 15, 39, 47},
    {81, 89, 113, 121, 17, 25, 49, 57, 83, 91, 115, 123, 19, 27, 51, 59,
     85, 93, 117, 125, 21, 29, 53, 61, 87, 95, 119, 127, 23, 31, 55, 63},
    {192, 200, 224, 232, 128, 136, 160, 168, 194, 202, 226, 234, 130, 138, 162, 170,
     196, 204, 228, 236, 132, 140, 164, 172, 198, 206, 230, 238, 134, 142, 166, 174},
    {208, 216, 240, 248, 144, 152, 176, 184, 210, 218, 242, 250, 146, 154, 178, 186,
     212, 220, 244, 252, 148, 156, 180, 188, 214, 222, 246, 254, 150, 158, 182, 190},
    {129, 137, 161, 169, 193, 201, 225, 233, 131, 139, 163, 171, 195, 203, 227, 235,
     133, 141, 165, 173, 197, 205, 229, 237, 135, 143, 167, 175, 199, 207, 231, 239},
    {145, 153, 177, 185, 209, 217, 241, 249, 147, 155, 179, 187, 211, 219, 243, 251,
     149, 157, 181, 189, 213, 221, 245, 253, 151, 159, 183, 191, 215, 223, 247, 255}};

enum {
    PSMCT32 = 0x00, PSMCT24 = 0x01, PSMCT16 = 0x02, PSMCT16S = 0x0a, PSMT8 = 0x13, PSMT4 = 0x14,
    PSMT8H = 0x1b, PSMT4HL = 0x24, PSMT4HH = 0x2c, PSMZ32 = 0x30, PSMZ24 = 0x31, PSMZ16 = 0x32,
    PSMZ16S = 0x3a
};

/* Word / halfword / byte / nibble index of pixel (x, y) in a buffer at block bp, width bw * 64.
 * Depth formats use the same tables with the block number's top bits flipped (xor 24). */
static inline uint32_t addr32(uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t zx)
{
    uint32_t page = (y >> 5) * bw + (x >> 6);
    uint32_t block = bp + page * 32 + (block32[(y >> 3) & 3][(x >> 3) & 7] ^ zx);
    return (block * 64 + column32[y & 7][x & 7]) & 0xfffff;
}
static inline uint32_t addr16(uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, int s, uint32_t zx)
{
    uint32_t page = (y >> 6) * bw + (x >> 6);
    uint32_t b = s ? block16s[(y >> 3) & 7][(x >> 4) & 3] : block16[(y >> 3) & 7][(x >> 4) & 3];
    uint32_t block = bp + page * 32 + (b ^ zx);
    return (block * 128 + column16[y & 7][x & 15]) & 0x1fffff;
}
static inline uint32_t addr8(uint32_t bp, uint32_t bw, uint32_t x, uint32_t y)
{
    uint32_t page = (y >> 6) * (bw >> 1) + (x >> 7);
    uint32_t block = bp + page * 32 + block32[(y >> 4) & 3][(x >> 4) & 7];
    return (block * 256 + column8[y & 15][x & 15]) & 0x3fffff;
}
static inline uint32_t addr4(uint32_t bp, uint32_t bw, uint32_t x, uint32_t y)
{
    uint32_t page = (y >> 7) * (bw >> 1) + (x >> 7);
    uint32_t block = bp + page * 32 + block16[(y >> 4) & 7][(x >> 5) & 3];
    uint32_t col = column4_half[y & 7][x & 31] + ((y & 8) ? 256 : 0);
    return (block * 512 + col) & 0x7fffff;
}

/* Deferred uploads (trx_defer): VRAM whose upload has not been written yet, two levels. A page
 * pending whole from one record has pwhole[] = record index + 1 (one entry, as cheap as before);
 * a page holding blocks of several records, or only some pending, has per 256-byte block pendb[] =
 * record + 1 and pendk[] = the block's place in the record ((row << 8) | column). A small upload
 * that lands on a whole page splits it, then replaces only the blocks it covers: nothing is
 * written until something reads or partly overwrites a block. Reads call BLOCK_NEED or PX_NEED
 * (PAGE_NEED for a whole page), writes WBLOCK_NEED, which also ends the page's identity (a page
 * a page-aligned record covers whole is known to gs_hw.c by that record's checksum, unwritten).
 * npend counts pending blocks, so the check costs one load while nothing is pending. */
unsigned long long gs_wr_stat[2][4][2]; /* upload words written: [drawn][direct partial, direct, deferred written out] */
static uint16_t pendb[16384], pendk[16384], pwhole[512], pcnt[512], owner_r[512], owner_k[512];
static uint8_t pkx[512], pky[512]; /* a whole page's column and row in its record, in pages */
static unsigned npend;
static void pend_need_block(unsigned b, int known_ok);
static void page_need_all(unsigned pg);
static void page_split(unsigned pg);
static inline uint32_t px_word(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y)
{
    switch (psm) {
    case PSMZ32: case PSMZ24: return addr32(bp, bw, x, y, 24);
    case PSMCT16: return addr16(bp, bw, x, y, 0, 0) >> 1;
    case PSMCT16S: return addr16(bp, bw, x, y, 1, 0) >> 1;
    case PSMZ16: return addr16(bp, bw, x, y, 0, 24) >> 1;
    case PSMZ16S: return addr16(bp, bw, x, y, 1, 24) >> 1;
    case PSMT8: return addr8(bp, bw, x, y) >> 2;
    case PSMT4: return addr4(bp, bw, x, y) >> 3;
    default: return addr32(bp, bw, x, y, 0);
    }
}
/* A read of block b: a whole pending page is written out whole, a split one block by block. */
#define BLOCK_NEED(b)                                                                              \
    do {                                                                                           \
        if (npend) {                                                                               \
            unsigned b_ = (b) & 16383;                                                             \
            if (pwhole[b_ >> 5])                                                                   \
                page_need_all(b_ >> 5);                                                            \
            else if (pendb[b_])                                                                    \
                pend_need_block(b_, -1);                                                           \
        }                                                                                          \
    } while (0)
/* A write into block b: only that block is written out first; the page loses its identity. */
#define WBLOCK_NEED(b)                                                                             \
    do {                                                                                           \
        if (npend) {                                                                               \
            unsigned b_ = (b) & 16383;                                                             \
            owner_r[b_ >> 5] = 0;                                                                  \
            if (pwhole[b_ >> 5])                                                                   \
                page_split(b_ >> 5);                                                               \
            if (pendb[b_])                                                                         \
                pend_need_block(b_, -1);                                                           \
        }                                                                                          \
    } while (0)
#define PX_NEED(bp, bw, psm, x, y)                                                                 \
    do {                                                                                           \
        if (npend)                                                                                 \
            BLOCK_NEED(px_word(bp, bw, psm, x, y) >> 6);                                           \
    } while (0)
#define PAGE_NEED(pg)                                                                              \
    do {                                                                                           \
        if (npend && pcnt[(pg) & 511])                                                             \
            page_need_all((pg) & 511);                                                             \
    } while (0)

/* Raw pixel value of (x, y) in format psm (indices for T8/T4, 0x00ffffff for 24-bit). */
static uint32_t read_px(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y)
{
    PX_NEED(bp, bw, psm, x, y);
    switch (psm) {
    case PSMCT32: return vram[addr32(bp, bw, x, y, 0)];
    case PSMZ32: return vram[addr32(bp, bw, x, y, 24)];
    case PSMCT24: return vram[addr32(bp, bw, x, y, 0)] & 0xffffff;
    case PSMZ24: return vram[addr32(bp, bw, x, y, 24)] & 0xffffff;
    case PSMCT16: return VRAM16[addr16(bp, bw, x, y, 0, 0)];
    case PSMCT16S: return VRAM16[addr16(bp, bw, x, y, 1, 0)];
    case PSMZ16: return VRAM16[addr16(bp, bw, x, y, 0, 24)];
    case PSMZ16S: return VRAM16[addr16(bp, bw, x, y, 1, 24)];
    case PSMT8: return VRAM8[addr8(bp, bw, x, y)];
    case PSMT4: {
        uint32_t n = addr4(bp, bw, x, y);
        return (VRAM8[n >> 1] >> ((n & 1) * 4)) & 15;
    }
    case PSMT8H: return vram[addr32(bp, bw, x, y, 0)] >> 24;
    case PSMT4HL: return (vram[addr32(bp, bw, x, y, 0)] >> 24) & 15;
    case PSMT4HH: return vram[addr32(bp, bw, x, y, 0)] >> 28;
    default: return vram[addr32(bp, bw, x, y, 0)];
    }
}

static void write_px(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y, uint32_t v)
{
    if (npend)
        WBLOCK_NEED(px_word(bp, bw, psm, x, y) >> 6);
    uint32_t *w, i, old;
    switch (psm) {
    case PSMCT32: w = &vram[i = addr32(bp, bw, x, y, 0)]; old = *w; *w = v; break;
    case PSMZ32: w = &vram[i = addr32(bp, bw, x, y, 24)]; old = *w; *w = v; break;
    case PSMCT24: w = &vram[i = addr32(bp, bw, x, y, 0)]; old = *w; *w = (*w & 0xff000000) | (v & 0xffffff); break;
    case PSMZ24: w = &vram[i = addr32(bp, bw, x, y, 24)]; old = *w; *w = (*w & 0xff000000) | (v & 0xffffff); break;
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: {
        uint32_t n = addr16(bp, bw, x, y, psm == PSMCT16S || psm == PSMZ16S, psm >= PSMZ32 ? 24 : 0);
        old = VRAM16[n];
        VRAM16[n] = (uint16_t)v;
        if (old != (uint16_t)v)
            (gs_page_gen[n >> 12]++, gs_state_gen++);
        return;
    }
    case PSMT8: {
        uint32_t n = addr8(bp, bw, x, y);
        old = VRAM8[n];
        VRAM8[n] = (uint8_t)v;
        if (old != (uint8_t)v)
            (gs_page_gen[n >> 13]++, gs_state_gen++);
        return;
    }
    case PSMT4: {
        uint32_t n = addr4(bp, bw, x, y);
        uint8_t *b = &VRAM8[n >> 1];
        old = *b;
        *b = (n & 1) ? (uint8_t)((*b & 0x0f) | (v << 4)) : (uint8_t)((*b & 0xf0) | (v & 15));
        if (old != *b)
            (gs_page_gen[n >> 14]++, gs_state_gen++);
        return;
    }
    case PSMT8H: w = &vram[i = addr32(bp, bw, x, y, 0)]; old = *w; *w = (*w & 0x00ffffff) | (v << 24); break;
    case PSMT4HL: w = &vram[i = addr32(bp, bw, x, y, 0)]; old = *w; *w = (*w & 0xf0ffffff) | ((v & 15) << 24); break;
    case PSMT4HH: w = &vram[i = addr32(bp, bw, x, y, 0)]; old = *w; *w = (*w & 0x0fffffff) | (v << 28); break;
    default: w = &vram[i = addr32(bp, bw, x, y, 0)]; old = *w; *w = v; break;
    }
    if (old != *w)
        (gs_page_gen[i >> 11]++, gs_state_gen++);
}

static int psm_bits(uint32_t psm)
{
    switch (psm) {
    case PSMCT32: case PSMZ32: return 32;
    case PSMCT24: case PSMZ24: return 24;
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: return 16;
    case PSMT8: case PSMT8H: return 8;
    default: return 4;
    }
}

/* ---------------------------------------------------------------------------------------------
 * GS registers
 * ------------------------------------------------------------------------------------------- */
static struct {
    uint64_t prim, prmode, rgbaq, st, uv, fog, texa, fogcol, colclamp, dthe, pabe, prmodecont;
    uint64_t bitbltbuf, trxpos, trxreg, texclut;
    struct ctx c[2];
    float q; /* Q of the last ST (PACKED RGBAQ takes it) */
} r;

static inline uint32_t bits(uint64_t v, int lo, int n) { return (uint32_t)((v >> lo) & ((1ull << n) - 1)); }

/* CLUT buffer: 256 32-bit entries (16-bit CLUTs stored expanded at lookup time from clut16). */
static uint32_t clut32[256];
static uint16_t clut16[512];
static uint32_t cbp0, cbp1;

/* On a skipped frame (nothing drawn) a CLUT load only matters for what the buffer holds when drawing
 * resumes: the loads are noted (the latest of each kind, in order) and replayed when a drawn frame
 * begins (gs_frame_draw). Reading them on every skipped frame cost a few % and forced deferred
 * uploads out to VRAM. */
int gs_skip_work = 1; /* DOTR_SKIP_WORK=0: do skipped frames' vertex and CLUT work anyway */
#define CLUT_PEND 16
static struct { uint64_t tex0, texclut; } clut_pend[CLUT_PEND];
static int clut_npend;
static void load_clut_now(uint64_t tex0);
static int skipping(void) { return gs_skip_work && !gs_draw && gs_hw_prim && !gs_vu1_check; }
static void load_clut(uint64_t tex0)
{
    if (!bits(tex0, 61, 3))
        return;
    if (skipping()) {
        uint64_t key_mask = 0x3fffull << 37 | 0xfull << 51 | 1ull << 55 | 0x1full << 56 | 0x3full << 20 | 7ull << 61;
        int k = 0;
        while (k < clut_npend && (clut_pend[k].tex0 & key_mask) != (tex0 & key_mask))
            k++;
        if (k == clut_npend && clut_npend == CLUT_PEND)
            k = 0; /* full: the oldest goes */
        if (k < clut_npend) {
            memmove(&clut_pend[k], &clut_pend[k + 1], (size_t)(clut_npend - k - 1) * sizeof clut_pend[0]);
            clut_npend--;
        }
        clut_pend[clut_npend].tex0 = tex0;
        clut_pend[clut_npend].texclut = r.texclut;
        clut_npend++;
        return;
    }
    load_clut_now(tex0);
}
void gs_frame_draw(void)
{
    uint64_t texclut = r.texclut;
    for (int k = 0; k < clut_npend; k++) {
        r.texclut = clut_pend[k].texclut;
        load_clut_now(clut_pend[k].tex0);
    }
    r.texclut = texclut;
    clut_npend = 0;
}
static void load_clut_now(uint64_t tex0)
{
    uint32_t cld = bits(tex0, 61, 3), cbp = bits(tex0, 37, 14);
    switch (cld) {
    case 0: return;
    case 2: cbp0 = cbp; break;
    case 3: cbp1 = cbp; break;
    case 4: if (cbp == cbp0) return; cbp0 = cbp; break;
    case 5: if (cbp == cbp1) return; cbp1 = cbp; break;
    default: break;
    }
    uint32_t psm = bits(tex0, 20, 6), cpsm = bits(tex0, 51, 4), csm = bits(tex0, 55, 1);
    uint32_t csa = bits(tex0, 56, 5);
    int n = (psm == PSMT8 || psm == PSMT8H) ? 256 : 16;
    gs_stats.clut_loads++;
    /* The same load as last time from memory that has not changed since (the page generations of
     * the CLUT's blocks) leaves the CLUT buffer as it is. Games reload the CLUT with every TEX0. */
    static uint64_t last_key = ~0ull, last_texclut;
    static uint32_t last_gen0, last_gen1;
    uint64_t key = (uint64_t)cbp | (uint64_t)cpsm << 14 | (uint64_t)csm << 18 | (uint64_t)csa << 19 |
                   (uint64_t)n << 24;
    uint32_t pg0 = (cbp >> 5) & 511, pg1 = ((cbp + 31) >> 5) & 511; /* a CSM2 line can span 2 pages */
    if (key == last_key && (!csm || r.texclut == last_texclut) && gs_page_gen[pg0] == last_gen0 &&
        gs_page_gen[pg1] == last_gen1)
        return;
    last_key = key;
    last_texclut = r.texclut;
    last_gen0 = gs_page_gen[pg0];
    last_gen1 = gs_page_gen[pg1];
    const char *was = wd_where;
    WD("clut load");
    int changed = 0;
    for (int i = 0; i < n; i++) {
        uint32_t x, y;
        if (csm) { /* CSM2: a line at TEXCLUT */
            x = bits(r.texclut, 6, 6) * 16 + (uint32_t)i;
            y = bits(r.texclut, 12, 10);
        } else if (n == 256) {
            uint32_t j = (uint32_t)((i & 0xe7) | ((i & 8) << 1) | ((i & 0x10) >> 1));
            x = j & 15;
            y = j >> 4;
        } else {
            x = (uint32_t)i & 7;
            y = (uint32_t)i >> 3;
        }
        uint32_t bw = csm ? bits(r.texclut, 0, 6) : 1;
        PX_NEED(cbp, bw, cpsm == PSMCT32 || cpsm == PSMCT24 ? PSMCT32 : cpsm, x, y);
        if (cpsm == PSMCT32 || cpsm == PSMCT24) {
            uint32_t idx = n == 256 ? (uint32_t)i : ((csa & 15) * 16 + (uint32_t)i) & 255;
            uint32_t c = vram[addr32(cbp, bw, x, y, 0)];
            changed |= clut32[idx] != c;
            clut32[idx] = c;
        } else {
            uint32_t idx = n == 256 ? (uint32_t)i : (csa * 16 + (uint32_t)i) & 511;
            uint16_t c = VRAM16[addr16(cbp, bw, x, y, cpsm == PSMCT16S, 0)];
            changed |= clut16[idx] != c;
            clut16[idx] = c;
        }
    }
    if (changed) {
        gs_clut_gen++;
        gs_state_gen++;
    }
    WD(was);
}

/* ---------------------------------------------------------------------------------------------
 * Transfers (BITBLTBUF / TRXPOS / TRXREG / TRXDIR and IMAGE data)
 * ------------------------------------------------------------------------------------------- */
static struct {
    int active;
    uint32_t bp, bw, psm, x0, y0, w, h, x, y;
    uint64_t acc;
    int acc_bits;
} trx;

static void trx_pixel(uint32_t v)
{
    if (trx.y >= trx.h)
        return;
    write_px(trx.bp, trx.bw, trx.psm, (trx.x0 + trx.x) & 2047, (trx.y0 + trx.y) & 2047, v);
    if (++trx.x >= trx.w) {
        trx.x = 0;
        trx.y++;
    }
}

/* CT32 uploads (most of the game's: textures go up as 32-bit pages): one word per pixel, the
 * page/block part of the address computed once per 8-pixel run of a block row. */
static void trx_ct32(const uint32_t *q, int words)
{
    while (words > 0 && trx.y < trx.h) {
        /* whole 8-pixel runs of one row: a block row is words {0,1,4,5,8,9,12,13} from its start.
         * Unchanged data (most re-sent textures) is only compared, not stored. */
        if (((trx.x0 + trx.x) & 7) == 0 && words >= 8 && trx.w - trx.x >= 8) {
            uint32_t y = (trx.y0 + trx.y) & 2047;
            uint32_t rowpage = trx.bp + (y >> 5) * trx.bw * 32;
            const uint8_t *brow = block32[(y >> 3) & 3];
            uint32_t coff = column32[y & 7][0];
            do {
                uint32_t x = (trx.x0 + trx.x) & 2047;
                uint32_t base = (rowpage + (x >> 6) * 32 + brow[(x >> 3) & 7]) * 64;
                WBLOCK_NEED(base >> 6);
                uint32_t *w = &vram[(base + coff) & 0xfffff];
                uint32_t diff = (w[0] ^ q[0]) | (w[1] ^ q[1]) | (w[4] ^ q[2]) | (w[5] ^ q[3]) |
                                (w[8] ^ q[4]) | (w[9] ^ q[5]) | (w[12] ^ q[6]) | (w[13] ^ q[7]);
                if (diff) {
                    w[0] = q[0], w[1] = q[1], w[4] = q[2], w[5] = q[3];
                    w[8] = q[4], w[9] = q[5], w[12] = q[6], w[13] = q[7];
                    (gs_page_gen[(base >> 11) & 511]++, gs_state_gen++);
                }
                q += 8;
                words -= 8;
                trx.x += 8;
            } while (words >= 8 && trx.w - trx.x >= 8);
            if (trx.x >= trx.w) {
                trx.x = 0;
                trx.y++;
            }
            continue;
        }
        uint32_t x = trx.x0 + trx.x, y = (trx.y0 + trx.y) & 2047;
        int run = 8 - (int)(x & 7);
        if (run > (int)(trx.w - trx.x))
            run = (int)(trx.w - trx.x);
        if (run > words)
            run = words;
        uint32_t page = (y >> 5) * trx.bw + ((x & 2047) >> 6);
        uint32_t block = trx.bp + page * 32 + block32[(y >> 3) & 3][((x & 2047) >> 3) & 7];
        const uint8_t *col = column32[y & 7];
        uint32_t base = block * 64;
        WBLOCK_NEED(base >> 6);
        uint32_t diff = 0;
        for (int i = 0; i < run; i++) {
            uint32_t *w = &vram[(base + col[(x + (uint32_t)i) & 7]) & 0xfffff];
            diff |= *w ^ q[i];
            *w = q[i];
        }
        if (diff)
            (gs_page_gen[(base >> 11) & 511]++, gs_state_gen++);
        q += run;
        words -= run;
        trx.x += (uint32_t)run;
        if (trx.x >= trx.w) {
            trx.x = 0;
            trx.y++;
        }
    }
    if (trx.y >= trx.h)
        trx.active = 0;
}

/* CT16, T8 and T4 uploads, one block-row run at a time: the pixels of a run (up to 16 or 32 of
 * one row) share a base address and a column table row; the page generation is bumped once per
 * changed run. Pixel pi of the call's data is bits pi*bpp.. of the word stream. */
#define TRX_RUNS(SPAN, PPW, SETUP, STORE)                                                          \
    uint32_t total = (uint32_t)words * PPW, pi = 0;                                                \
    while (pi < total && trx.y < trx.h) {                                                          \
        uint32_t x = (trx.x0 + trx.x) & 2047, y = (trx.y0 + trx.y) & 2047;                         \
        uint32_t len = SPAN - (x & (SPAN - 1));                                                    \
        if (len > trx.w - trx.x)                                                                   \
            len = trx.w - trx.x;                                                                   \
        if (len > total - pi)                                                                      \
            len = total - pi;                                                                      \
        SETUP                                                                                      \
        WBLOCK_NEED(blk);                                                                          \
        uint32_t dirty = 0;                                                                        \
        for (uint32_t j = 0; j < len; j++, pi++) {                                                 \
            uint32_t xx = (x + j) & (SPAN - 1);                                                    \
            uint32_t p = (q[pi / PPW] >> ((pi % PPW) * (32 / PPW))) & ((1u << (32 / PPW)) - 1);   \
            STORE                                                                                  \
        }                                                                                          \
        if (dirty)                                                                                 \
            (gs_page_gen[page]++, gs_state_gen++);                                                                   \
        trx.x += len;                                                                              \
        if (trx.x >= trx.w) {                                                                      \
            trx.x = 0;                                                                             \
            trx.y++;                                                                               \
        }                                                                                          \
    }                                                                                              \
    if (trx.y >= trx.h)                                                                            \
        trx.active = 0;

static void trx_ct16(const uint32_t *q, int words)
{
    TRX_RUNS(16, 2,
             uint32_t base = (trx.bp + ((y >> 6) * trx.bw + (x >> 6)) * 32 + block16[(y >> 3) & 7][(x >> 4) & 3]) * 128;
             const uint8_t *col = column16[y & 7]; uint32_t page = (base & 0x1fffff) >> 12; uint32_t blk = (base & 0x1fffff) >> 7;,
             uint16_t *d = &VRAM16[(base + col[xx]) & 0x1fffff];
             dirty |= *d ^ p; *d = (uint16_t)p;)
}

static void trx_t8(const uint32_t *q, int words)
{
    TRX_RUNS(16, 4,
             uint32_t base = (trx.bp + ((y >> 6) * (trx.bw >> 1) + (x >> 7)) * 32 + block32[(y >> 4) & 3][(x >> 4) & 7]) * 256;
             const uint8_t *col = column8[y & 15]; uint32_t page = (base & 0x3fffff) >> 13; uint32_t blk = (base & 0x3fffff) >> 8;,
             uint8_t *d = &VRAM8[(base + col[xx]) & 0x3fffff];
             dirty |= *d ^ p; *d = (uint8_t)p;)
}

static void trx_t4(const uint32_t *q, int words)
{
    TRX_RUNS(32, 8,
             uint32_t base = (trx.bp + ((y >> 7) * (trx.bw >> 1) + (x >> 7)) * 32 + block16[(y >> 4) & 7][(x >> 5) & 3]) * 512 + ((y & 8) ? 256 : 0);
             const uint16_t *col = column4_half[y & 7]; uint32_t page = (base & 0x7fffff) >> 14; uint32_t blk = (base & 0x7fffff) >> 9;,
             uint32_t n = (base + col[xx]) & 0x7fffff; uint8_t *d = &VRAM8[n >> 1];
             uint32_t sh = (n & 1) * 4; uint8_t nv = (uint8_t)((*d & ~(15u << sh)) | (p << sh));
             dirty |= *d ^ nv; *d = nv;)
}

static void trx_write_(const uint32_t *q, int words);
static void trx_write(const uint32_t *q, int words)
{
    const char *was = wd_where;
    WD("upload write");
    trx_write_(q, words);
    WD(was);
}
static void trx_write_(const uint32_t *q, int words)
{
    if (!trx.active)
        return;
    if (gs_fast_uploads && trx.psm == PSMCT32 && !trx.acc_bits) {
        trx_ct32(q, words);
        return;
    }
    if (gs_fast_uploads && (trx.psm == PSMCT16 || trx.psm == PSMT8 || trx.psm == PSMT4) && !trx.acc_bits) {
        (trx.psm == PSMT4 ? trx_t4 : trx.psm == PSMT8 ? trx_t8 : trx_ct16)(q, words);
        return;
    }
    int bpp = psm_bits(trx.psm);
    for (int i = 0; i < words; i++) {
        trx.acc |= (uint64_t)q[i] << trx.acc_bits;
        trx.acc_bits += 32;
        while (trx.acc_bits >= bpp) {
            trx_pixel((uint32_t)(trx.acc & ((1ull << bpp) - 1)));
            trx.acc >>= bpp;
            trx.acc_bits -= bpp;
        }
    }
    if (trx.y >= trx.h)
        trx.active = 0;
}

/* Identical uploads: the game sends many textures again every frame. A host -> local transfer
 * whose data comes in one piece (all of them, in play) is hashed first; when the same transfer
 * (destination, position, size) brings the same data and no page it covers has changed since it
 * was written, VRAM already holds it and the write is skipped. Page generations move with every
 * content change (uploads and local copies), so a skip never leaves stale texels. */
int gs_upload_skip = 1;
int gs_upload_unread_ok = 1; /* reuse checksums of unchanged sources (DOTR_NO_UNREAD=1: off) */
struct gs_upload_stats gs_upload_stats;
static uint64_t trx_key[3]; /* BITBLTBUF (destination), TRXPOS, TRXREG of the current transfer */
static uint32_t trx_need;   /* its size in words */
#define UPC 1024
static struct {
    uint64_t key[3];
    uint32_t h1, h2, gens;
} upc[UPC];
#define SRCM 4096
static struct {
    const uint32_t *src; /* a source the checksum was taken of, and the epoch it was taken in */
    uint32_t words, epoch, h1, h2;
} srcm[SRCM];

/* Source pages unchanged since a checksum (segmem.h dotr_dirty): each frame end moves the pages
 * written that frame into page_written (the epoch they were last written in). A source whose pages
 * are all clean now and were last written before the checksum's epoch still holds those bytes,
 * so the checksum stands without reading 1+ MB a frame again. */
static uint32_t dirty_epoch = 1, page_written[8192];
unsigned long long gs_upload_unread; /* transfers whose checksum was reused (pages clean) */
void gs_dirty_frame_end(void)
{
    /* (the game may be storing flags on another thread meanwhile: take each word atomically, so a
     * flag set while folding is either folded now or left for the next frame) */
    uint32_t *w = (uint32_t *)dotr_dirty;
    for (unsigned i = 0; i < 8192 / 4; i++)
        if (__atomic_load_n(&w[i], __ATOMIC_RELAXED)) {
            uint32_t v = __atomic_exchange_n(&w[i], 0, __ATOMIC_ACQ_REL);
            for (unsigned k = 0; k < 4; k++)
                if ((v >> (k * 8)) & 0xff)
                    page_written[i * 4 + k] = dirty_epoch;
        }
    dirty_epoch++;
}

static int src_clean(const uint32_t *q, uint32_t words, uint32_t since)
{
    const uint8_t *ram = dotr_ptr(0, 1), *b = (const uint8_t *)q;
    if (b < ram || b + (size_t)words * 4 > ram + (32u << 20) || dotr_ptr(0x01000000u, 1) != ram + 0x01000000u)
        return 0;
    uint32_t a = (uint32_t)(b - ram);
    for (uint32_t p = a >> 12, e = (a + words * 4 - 1) >> 12; p <= e; p++)
        if (dotr_dirty[p] || page_written[p] >= since)
            return 0;
    return 1;
}

/* A checksum of the generations of the pages the current transfer covers. */
static uint32_t trx_gens(void)
{
    uint32_t pw = 64, ph = 32;
    switch (trx.psm) {
    case 0x02: case 0x0a: case 0x32: case 0x3a: ph = 64; break; /* 16-bit */
    case 0x13: pw = 128; ph = 64; break;                      /* T8 */
    case 0x14: pw = 128; ph = 128; break;                     /* T4 */
    default: break;
    }
    uint32_t ppr = trx.bw * 64 / pw;
    if (!ppr)
        ppr = 1;
    uint32_t sum = 0x811c9dc5u;
    for (uint32_t py = trx.y0 / ph; py <= (trx.y0 + trx.h - 1) / ph; py++)
        for (uint32_t px = trx.x0 / pw; px <= (trx.x0 + trx.w - 1) / pw; px++)
            sum = (sum ^ gs_page_gen[(trx.bp / 32 + py * ppr + px) & 511]) * 0x01000193u;
    return sum;
}

/* Two running sums (Fletcher style: the second weighs each word by its position): adds only,
 * so the loop runs at memory speed on the ARM11, where multiply chains cost more than the writes
 * they saved. Four lanes, folded at the end. */
static void upload_hash(const uint32_t *q, uint32_t n, uint32_t *h1, uint32_t *h2)
{
    uint32_t a0 = 0, a1 = 0, a2 = 0, a3 = 0, b0 = 0, b1 = 0, b2 = 0, b3 = 0, i = 0;
    for (; i + 4 <= n; i += 4) {
        __builtin_prefetch(q + i + 32);
        a0 += q[i];
        a1 += q[i + 1];
        a2 += q[i + 2];
        a3 += q[i + 3];
        b0 += a0;
        b1 += a1;
        b2 += a2;
        b3 += a3;
    }
    for (; i < n; i++) {
        a0 += q[i];
        b0 += a0;
    }
    *h1 = a0 ^ (a1 * 3u) ^ (a2 * 5u) ^ (a3 * 7u) ^ n;
    *h2 = b0 + (b1 << 7 | b1 >> 25) + (b2 << 14 | b2 >> 18) + (b3 << 21 | b3 >> 11);
}

/* ---- deferred uploads ----
 * The game streams most of its textures through the same VRAM pages every frame (about 1 MB a
 * frame in 3D scenes): A, draw, B, draw, A, ... Writing them is the largest CPU cost on the 3DS,
 * yet the GPU texture cache already holds what they decode to. So an upload that covers whole
 * pages, from main RAM, is not written: its pages are marked pending, with an id for each that
 * stands for its contents in the texture cache (gs_hw_page_id), and their generations move as a
 * write would move them. The data is written when something needs the raw VRAM (a texture decode,
 * a CLUT load, a transfer or draw touching the page), from the game's buffer, after checking that
 * the buffer still holds the same data (upload_hash); if it does not, the page keeps what it had
 * and the loss is counted. */
int gs_upload_defer = 1;
#define PREC 1024
static struct prec {
    uint32_t bp, bw, psm, x0, y0, w, h, pw, ph, words, h1, h2, refs;
    uint32_t bwb, bhb, nbx; /* block size in pixels, blocks a row */
    uint32_t checked; /* dirty_epoch of the last check that found the source unchanged */
    const uint32_t *src;
    uint32_t epoch; /* dirty_epoch when deferred: source pages unwritten since mean it is unchanged */
} prec[PREC];

static int psm_page(uint32_t psm, uint32_t *pw, uint32_t *ph)
{
    switch (psm) {
    case PSMCT32: *pw = 64; *ph = 32; return 1;
    case PSMCT16: *pw = 64; *ph = 64; return 1;
    case PSMT8: *pw = 128; *ph = 64; return 1;
    case PSMT4: *pw = 128; *ph = 128; return 1;
    default: return 0;
    }
}

static int psm_block(uint32_t psm, uint32_t *bw, uint32_t *bh)
{
    switch (psm) {
    case PSMCT32: *bw = 8; *bh = 8; return 1;
    case PSMCT16: *bw = 16; *bh = 8; return 1;
    case PSMT8: *bw = 16; *bh = 16; return 1;
    case PSMT4: *bw = 32; *bh = 16; return 1;
    default: return 0;
    }
}

static unsigned prec_page(const struct prec *r, uint32_t px, uint32_t py)
{
    return (r->bp / 32 + py * (r->bw * 64 / r->pw) + px) & 511;
}

static uint64_t prec_id(const struct prec *r, uint32_t k)
{
    uint64_t z = ((uint64_t)r->h1 << 32 | r->h2) ^ ((uint64_t)r->w << 48 | (uint64_t)r->h << 32 | r->psm << 24 | k);
    z += 0x9e3779b97f4a7c15ull;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

/* Which block of a page sits where, by format kind (CT32, CT16, T8, T4): slot_of[k][row * cols +
 * col] is the block's number in the page; slot_x/slot_y the inverse. */
static uint8_t slot_of[4][32], slot_x[4][32], slot_y[4][32];
static int psm_kind(uint32_t psm) { return psm == PSMCT32 ? 0 : psm == PSMCT16 ? 1 : psm == PSMT8 ? 2 : 3; }
static void slots_init(void)
{
    static int done;
    if (done)
        return;
    static const uint32_t ps[4] = {PSMCT32, PSMCT16, PSMT8, PSMT4};
    for (int t = 0; t < 4; t++) {
        uint32_t bw = 8, bh = 8, pw = 64, ph = 32;
        psm_page(ps[t], &pw, &ph);
        psm_block(ps[t], &bw, &bh);
        uint32_t cols = pw / bw;
        for (uint32_t j = 0; j < 32; j++) {
            unsigned sl = (px_word(0, pw / 64, ps[t], (j % cols) * bw, (j / cols) * bh) >> 6) & 31;
            slot_of[t][j] = (uint8_t)sl;
            slot_x[t][sl] = (uint8_t)(j % cols);
            slot_y[t][sl] = (uint8_t)(j / cols);
        }
    }
    done = 1;
}

static void pend_drop(unsigned b)
{
    struct prec *r = &prec[pendb[b] - 1];
    pendb[b] = 0;
    pcnt[b >> 5]--;
    npend--;
    r->refs--;
}

static void page_drop_whole(unsigned pg)
{
    prec[pwhole[pg] - 1].refs -= 32;
    pwhole[pg] = 0;
    pcnt[pg] = 0;
    npend -= 32;
}

/* A whole pending page becomes 32 pending blocks (still all deferred). */
static void page_split(unsigned pg)
{
    unsigned ri1 = pwhole[pg];
    const struct prec *r = &prec[ri1 - 1];
    int t = psm_kind(r->psm);
    uint32_t bx0 = pkx[pg] * (r->pw / r->bwb), by0 = pky[pg] * (r->ph / r->bhb);
    for (unsigned sl = 0; sl < 32; sl++) {
        pendb[pg * 32 + sl] = (uint16_t)ri1;
        pendk[pg * 32 + sl] = (uint16_t)((by0 + slot_y[t][sl]) << 8 | (bx0 + slot_x[t][sl]));
    }
    pwhole[pg] = 0;
}

void gs_page_need(unsigned p)
{
    PAGE_NEED(p);
}

/* Is the record's source still what was deferred? Checked once a frame. */
static int prec_ok(struct prec *r)
{
    if (r->checked == dirty_epoch)
        return 1;
    if (gs_upload_unread_ok && src_clean(r->src, r->words, r->epoch)) {
        gs_upload_unread++; /* unwritten since it was deferred: no need to read it to know */
        r->checked = dirty_epoch;
        return 1;
    }
    uint32_t h1, h2;
    upload_hash(r->src, r->words, &h1, &h2);
    if (h1 != r->h1 || h2 != r->h2)
        return 0;
    r->checked = dirty_epoch;
    return 1;
}

/* The source changed: every block still pending on record ri keeps what VRAM had. */
static void prec_lost(unsigned ri)
{
    for (unsigned pg = 0; pg < 512; pg++) {
        if (pwhole[pg] == ri + 1) {
            page_drop_whole(pg);
            gs_upload_stats.lost += 32;
        } else if (pcnt[pg]) {
            for (unsigned b = pg * 32; b < pg * 32 + 32; b++)
                if (pendb[b] == ri + 1) {
                    pend_drop(b);
                    gs_upload_stats.lost++;
                }
        }
    }
}

/* Block b of record r, at (x, y), straight from the source: within a block, a pixel's place is the
 * column table's. Returns nonzero if VRAM changed. */
static uint32_t block_write(const struct prec *r, unsigned b, uint32_t x, uint32_t y)
{
    uint32_t dirty = 0, sx = x - r->x0, sy = y - r->y0;
    gs_upload_stats.written_out++;
    switch (r->psm) {
    case PSMCT32: {
        uint32_t *d = &vram[b * 64];
        for (uint32_t row = 0; row < 8; row++) {
            const uint32_t *sr = r->src + (sy + row) * r->w + sx;
            const uint8_t *col = column32[row];
            for (uint32_t c = 0; c < 8; c++) {
                uint32_t *w = &d[col[c]];
                dirty |= *w ^ sr[c];
                *w = sr[c];
            }
        }
        break;
    }
    case PSMCT16: {
        uint16_t *d = &VRAM16[b * 128];
        for (uint32_t row = 0; row < 8; row++) {
            const uint16_t *sr = (const uint16_t *)r->src + (sy + row) * r->w + sx;
            const uint8_t *col = column16[row];
            for (uint32_t c = 0; c < 16; c++) {
                uint16_t *w = &d[col[c]];
                dirty |= (uint32_t)(*w ^ sr[c]);
                *w = sr[c];
            }
        }
        break;
    }
    case PSMT8: {
        uint8_t *d = &VRAM8[b * 256];
        for (uint32_t row = 0; row < 16; row++) {
            const uint8_t *sr = (const uint8_t *)r->src + (sy + row) * r->w + sx;
            const uint8_t *col = column8[row];
            for (uint32_t c = 0; c < 16; c++) {
                uint8_t *w = &d[col[c]];
                dirty |= (uint32_t)(*w ^ sr[c]);
                *w = sr[c];
            }
        }
        break;
    }
    default: { /* PSMT4: nibbles, the first pixel in the low one */
        for (uint32_t row = 0; row < 16; row++) {
            const uint8_t *sr = (const uint8_t *)r->src + ((sy + row) * r->w + sx) / 2;
            const uint16_t *col = column4_half[row & 7];
            uint32_t base = b * 512 + ((row & 8) ? 256 : 0);
            for (uint32_t c = 0; c < 32; c++) {
                uint32_t p = (sr[c >> 1] >> ((c & 1) * 4)) & 15, n = base + col[c];
                uint8_t *w = &VRAM8[(n >> 1) & 0x3fffff];
                uint32_t sh = (n & 1) * 4;
                uint8_t nv = (uint8_t)((*w & ~(15u << sh)) | (p << sh));
                dirty |= (uint32_t)(*w ^ nv);
                *w = nv;
            }
        }
        break;
    }
    }
    gs_wr_stat[!!gs_draw][2][0]++; gs_wr_stat[!!gs_draw][2][1] += 64;
    return dirty;
}

/* After writing out part of a page that a record identifies: VRAM moved, the identity did not. */
static void owner_keep(unsigned pg, unsigned own, unsigned ownk)
{
    if (own && owner_r[pg] == own) {
        const struct prec *r = &prec[own - 1];
        gs_hw_page_id(pg, prec_id(r, ownk));
    }
}

/* Write out block b's deferred upload (only that block). known_ok: prec_ok for its record, or -1. */
static void pend_need_block(unsigned b, int known_ok)
{
    unsigned ri = pendb[b] - 1u, pg = b >> 5;
    struct prec *r = &prec[ri];
    if (!(known_ok >= 0 ? known_ok : prec_ok(r))) {
        prec_lost(ri);
        return;
    }
    unsigned k = pendk[b], own = owner_r[pg], ownk = owner_k[pg];
    pend_drop(b);
    if (block_write(r, b, r->x0 + (k & 255) * r->bwb, r->y0 + (k >> 8) * r->bhb))
        (gs_page_gen[pg]++, gs_state_gen++);
    owner_keep(pg, own, ownk);
}

/* Write out everything pending in page pg. */
static void page_need_all(unsigned pg)
{
    unsigned own = owner_r[pg], ownk = owner_k[pg];
    if (pwhole[pg]) {
        unsigned ri = pwhole[pg] - 1u;
        struct prec *r = &prec[ri];
        if (!prec_ok(r)) {
            prec_lost(ri);
            return;
        }
        int t = psm_kind(r->psm);
        uint32_t x0 = r->x0 + pkx[pg] * r->pw, y0 = r->y0 + pky[pg] * r->ph, dirty = 0;
        page_drop_whole(pg);
        for (unsigned sl = 0; sl < 32; sl++)
            dirty |= block_write(r, pg * 32 + sl, x0 + slot_x[t][sl] * r->bwb, y0 + slot_y[t][sl] * r->bhb);
        if (dirty)
            (gs_page_gen[pg]++, gs_state_gen++);
        owner_keep(pg, own, ownk);
        return;
    }
    unsigned last = 0;
    int ok = -1;
    for (unsigned b = pg * 32; b < pg * 32 + 32; b++)
        if (pendb[b]) {
            if (pendb[b] != last) {
                last = pendb[b];
                ok = prec_ok(&prec[last - 1]);
            }
            pend_need_block(b, ok);
        }
}

/* Deferred uploads from the render queue (gs_thread.c) keep pointing into it: gs_thread releases
 * queue space only after gs_flush_pending_range has written out what it still holds. */
int (*gs_defer_src_ok)(const void *p, size_t bytes);

void gs_flush_pending_range(const void *lo, const void *hi)
{
    if (!npend)
        return;
    for (unsigned pg = 0; pg < 512; pg++) {
        if (pwhole[pg]) {
            const struct prec *r = &prec[pwhole[pg] - 1];
            if ((const void *)r->src >= lo && (const void *)r->src < hi)
                page_need_all(pg);
            continue;
        }
        if (pcnt[pg])
            for (unsigned b = pg * 32; b < pg * 32 + 32; b++)
                if (pendb[b]) {
                    const struct prec *r = &prec[pendb[b] - 1];
                    if ((const void *)r->src >= lo && (const void *)r->src < hi)
                        pend_need_block(b, -1);
                }
    }
}

static int in_ram(const uint32_t *q, uint32_t words)
{
    if (gs_defer_src_ok && gs_defer_src_ok(q, (size_t)words * 4))
        return 1;
    const uint8_t *ram = dotr_ptr(0, 1), *b = (const uint8_t *)q;
    static int ok = -1;
    if (ok < 0) /* RAM must be one block for the check below */
        ok = dotr_ptr(0x01000000u, 1) == ram + 0x01000000u;
    return ok && b >= ram && b + (size_t)words * 4 <= ram + (32u << 20);
}

/* Defer the current transfer if it covers whole blocks from main RAM. Returns 1 if deferred. */
static int trx_defer(const uint32_t *q, uint32_t h1, uint32_t h2)
{
    uint32_t pw, ph, bwb, bhb;
    if (!gs_upload_defer || trx.acc_bits || !psm_page(trx.psm, &pw, &ph) || !psm_block(trx.psm, &bwb, &bhb))
        return 0;
    if (trx.x0 % bwb || trx.y0 % bhb || !trx.w || !trx.h || trx.w % bwb || trx.h % bhb || !trx.bw ||
        trx.x0 + trx.w > trx.bw * 64 || trx.y0 + trx.h > 2048 || !in_ram(q, trx_need))
        return 0;
    uint32_t nbx = trx.w / bwb, nb = nbx * (trx.h / bhb);
    int whole_pages = trx.bp % 32 == 0 && trx.x0 % pw == 0 && trx.y0 % ph == 0 && trx.w % pw == 0 &&
                      trx.h % ph == 0 && trx.bw * 64 / pw;
    if (nb > 8192)
        return 0;
    /* Smaller than pages (the game's per-frame text and palettes among them): only from memory the
     * game has not written for two frames, or the source may change before it is written out. */
    if (!whole_pages && !(gs_upload_unread_ok && dirty_epoch > 2 && src_clean(q, trx_need, dirty_epoch - 2)))
        return 0;
    static unsigned hint;
    int ri = -1;
    for (unsigned i = 0; i < PREC; i++) {
        unsigned j = (hint + i) % PREC;
        if (!prec[j].refs) {
            ri = (int)j;
            hint = j + 1;
            break;
        }
    }
    if (ri < 0)
        return 0;
    struct prec *r = &prec[ri];
    r->bp = trx.bp, r->bw = trx.bw, r->psm = trx.psm, r->x0 = trx.x0, r->y0 = trx.y0, r->w = trx.w, r->h = trx.h;
    r->pw = pw, r->ph = ph, r->words = trx_need, r->h1 = h1, r->h2 = h2, r->src = q, r->refs = 0;
    r->bwb = bwb, r->bhb = bhb, r->nbx = nbx, r->checked = 0;
    r->epoch = dirty_epoch;
    slots_init();
    if (whole_pages) { /* one entry a page, as before blocks */
        uint32_t pk = 0;
        for (uint32_t py = r->y0 / ph; py < (r->y0 + r->h) / ph; py++)
            for (uint32_t px = r->x0 / pw; px < (r->x0 + r->w) / pw; px++, pk++) {
                unsigned pg = prec_page(r, px, py);
                if (pwhole[pg]) {
                    page_drop_whole(pg); /* covered whole: the older upload no longer matters */
                } else if (pcnt[pg]) {
                    for (unsigned b = pg * 32; b < pg * 32 + 32; b++)
                        if (pendb[b])
                            pend_drop(b);
                }
                pwhole[pg] = (uint16_t)(ri + 1);
                pkx[pg] = (uint8_t)(px - r->x0 / pw);
                pky[pg] = (uint8_t)(py - r->y0 / ph);
                pcnt[pg] = 32;
                npend += 32;
                r->refs += 32;
                (gs_page_gen[pg]++, gs_state_gen++);
                owner_r[pg] = (uint16_t)(ri + 1);
                owner_k[pg] = (uint16_t)pk;
                gs_hw_page_id(pg, prec_id(r, pk));
            }
        return 1;
    }
    for (uint32_t by = 0, y = r->y0; by < r->h / bhb; by++, y += bhb)
        for (uint32_t bx = 0, x = r->x0; bx < nbx; bx++, x += bwb) {
            unsigned b = (px_word(r->bp, r->bw, r->psm, x, y) >> 6) & 16383, pg = b >> 5;
            if (pwhole[pg])
                page_split(pg);
            if (pendb[b])
                pend_drop(b); /* covered whole: the older upload no longer matters */
            pendb[b] = (uint16_t)(ri + 1);
            pendk[b] = (uint16_t)(by << 8 | bx);
            pcnt[pg]++;
            npend++;
            r->refs++;
            owner_r[pg] = 0;
            (gs_page_gen[pg]++, gs_state_gen++);
        }
    return 1;
}

/* A transfer written straight away (not deferred): what was pending in blocks it covers whole is
 * overwritten whole, so it is dropped rather than written out first (blocks it covers in part
 * are still written out by the write itself). */
static void drop_covered(void)
{
    uint32_t bwb, bhb;
    if (!npend || trx.acc_bits || !psm_block(trx.psm, &bwb, &bhb) || !trx.bw || !trx.w || !trx.h ||
        trx.x0 + trx.w > trx.bw * 64 || trx.y0 + trx.h > 2048)
        return;
    uint32_t xa = (trx.x0 + bwb - 1) & ~(bwb - 1), xb = (trx.x0 + trx.w) & ~(bwb - 1);
    uint32_t ya = (trx.y0 + bhb - 1) & ~(bhb - 1), yb = (trx.y0 + trx.h) & ~(bhb - 1);
    for (uint32_t y = ya; y < yb; y += bhb)
        for (uint32_t x = xa; x < xb; x += bwb) {
            unsigned b = (px_word(trx.bp, trx.bw, trx.psm, x, y) >> 6) & 16383, pg = b >> 5;
            if (pwhole[pg])
                page_split(pg);
            if (pendb[b])
                pend_drop(b);
        }
}

static void trx_data(const uint32_t *q, int words)
{
    if (!gs_upload_skip || !trx.active || trx.x || trx.y || !trx_need || (uint32_t)words < trx_need) {
        gs_wr_stat[!!gs_draw][0][0]++; gs_wr_stat[!!gs_draw][0][1] += (uint32_t)words;
        trx_write(q, words);
        return;
    }
    const char *was = wd_where;
    WD("upload hash");
    uint32_t h1, h2;
    uint32_t slot = (uint32_t)(((trx_key[0] ^ trx_key[1] * 31u ^ trx_key[2] * 131u) * 0x9e3779b97f4a7c15ull) >> 54) &
                    (UPC - 1);
    /* the source's checksum, remembered by source address: reused while its pages stay unwritten */
    uint32_t ss = (uint32_t)(((uintptr_t)q ^ trx_need * 0x9e3779b9u) * 0x9e3779b97f4a7c15ull >> 52) & (SRCM - 1);
    if (gs_upload_unread_ok && srcm[ss].src == q && srcm[ss].words == trx_need &&
        src_clean(q, trx_need, srcm[ss].epoch)) {
        h1 = srcm[ss].h1; /* the same bytes as last time: no need to read them */
        h2 = srcm[ss].h2;
        gs_upload_unread++;
    } else {
        upload_hash(q, trx_need, &h1, &h2);
        srcm[ss].src = q;
        srcm[ss].words = trx_need;
        srcm[ss].epoch = dirty_epoch;
        srcm[ss].h1 = h1;
        srcm[ss].h2 = h2;
    }
    gs_upload_stats.transfers++;
    gs_upload_stats.words += trx_need;
    if (!memcmp(upc[slot].key, trx_key, sizeof trx_key) && upc[slot].h1 == h1 && upc[slot].h2 == h2 &&
        upc[slot].gens == trx_gens()) {
        trx.active = 0; /* VRAM already holds it */
        gs_upload_stats.skipped++;
        gs_upload_stats.skipped_words += trx_need;
        WD(was);
        return;
    }
    WD("upload defer");
    if (trx_defer(q, h1, h2)) {
        trx.active = 0;
        gs_upload_stats.deferred++;
        gs_upload_stats.deferred_words += trx_need;
    } else {
        gs_wr_stat[!!gs_draw][1][0]++; gs_wr_stat[!!gs_draw][1][1] += (uint32_t)words;
        drop_covered();
        trx_write(q, words);
    }
    WD(was);
    memcpy(upc[slot].key, trx_key, sizeof trx_key);
    upc[slot].h1 = h1;
    upc[slot].h2 = h2;
    upc[slot].gens = trx_gens();
}

static void trx_start(uint32_t dir)
{
    uint32_t w = bits(r.trxreg, 0, 12), h = bits(r.trxreg, 32, 12);
    if (gs_trace)
        printf("[gst] trx dir %u bitblt %016llx pos %016llx reg %016llx\n", (unsigned)dir,
               (unsigned long long)r.bitbltbuf, (unsigned long long)r.trxpos, (unsigned long long)r.trxreg);
    if (dir == 0) { /* host -> local */
        trx.active = 1;
        trx.bp = bits(r.bitbltbuf, 32, 14);
        trx.bw = bits(r.bitbltbuf, 48, 6);
        trx.psm = bits(r.bitbltbuf, 56, 6);
        trx.x0 = bits(r.trxpos, 32, 11);
        trx.y0 = bits(r.trxpos, 48, 11);
        trx.w = w;
        trx.h = h;
        trx.x = trx.y = 0;
        trx.acc = 0;
        trx.acc_bits = 0;
        trx_need = (uint32_t)(((uint64_t)w * h * (uint64_t)psm_bits(trx.psm) + 31) / 32);
        trx_key[0] = r.bitbltbuf >> 32;
        trx_key[1] = r.trxpos;
        trx_key[2] = r.trxreg;
    } else if (dir == 2) { /* local -> local */
        uint32_t sbp = bits(r.bitbltbuf, 0, 14), sbw = bits(r.bitbltbuf, 16, 6), spsm = bits(r.bitbltbuf, 24, 6);
        uint32_t dbp = bits(r.bitbltbuf, 32, 14), dbw = bits(r.bitbltbuf, 48, 6), dpsm = bits(r.bitbltbuf, 56, 6);
        uint32_t sx = bits(r.trxpos, 0, 11), sy = bits(r.trxpos, 16, 11);
        uint32_t dx = bits(r.trxpos, 32, 11), dy = bits(r.trxpos, 48, 11);
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++)
                write_px(dbp, dbw, dpsm, (dx + x) & 2047, (dy + y) & 2047,
                         read_px(sbp, sbw, spsm, (sx + x) & 2047, (sy + y) & 2047));
    }
    /* dir 1 (local -> host) is never waited on by the host; ignored */
}

/* ---------------------------------------------------------------------------------------------
 * Drawing
 * ------------------------------------------------------------------------------------------- */
static struct vtx vq[3];
static int vcount;
static uint64_t gs_xyz; /* the XYZ register being written, and whether it has F */
static int gs_xyz_f;

static inline uint32_t clamp255(int v) { return v < 0 ? 0 : v > 255 ? 255 : (uint32_t)v; }

static uint32_t expand16(uint32_t c, uint64_t texa)
{
    uint32_t rr = (c & 0x1f) << 3, gg = ((c >> 5) & 0x1f) << 3, bb = ((c >> 10) & 0x1f) << 3;
    uint32_t a;
    if (c & 0x8000)
        a = bits(texa, 32, 8);
    else
        a = (bits(texa, 15, 1) && !(c & 0x7fff)) ? 0 : bits(texa, 0, 8);
    return rr | gg << 8 | bb << 16 | a << 24;
}

/* Texel (integer coordinates, already wrapped) as 0xAABBGGRR. */
static uint32_t texel(uint64_t tex0, uint32_t x, uint32_t y)
{
    uint32_t tbp = bits(tex0, 0, 14), tbw = bits(tex0, 14, 6), psm = bits(tex0, 20, 6);
    uint32_t v = read_px(tbp, tbw, psm, x, y);
    switch (psm) {
    case PSMCT32: case PSMZ32: return v;
    case PSMCT24: case PSMZ24: {
        uint32_t a = (bits(r.texa, 15, 1) && !(v & 0xffffff)) ? 0 : bits(r.texa, 0, 8);
        return (v & 0xffffff) | a << 24;
    }
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: return expand16(v, r.texa);
    default: {
        uint32_t cpsm = bits(tex0, 51, 4), csa = bits(tex0, 56, 5);
        int four = !(psm == PSMT8 || psm == PSMT8H);
        if (cpsm == PSMCT32 || cpsm == PSMCT24)
            return clut32[four ? (((csa & 15) * 16 + v) & 255) : v];
        return expand16(clut16[four ? ((csa * 16 + v) & 511) : v], r.texa);
    }
    }
}

uint32_t gs_texel(uint64_t tex0, uint32_t x, uint32_t y) { return texel(tex0, x, y); }

static inline uint32_t dbl_alpha(uint32_t c) /* alpha doubled (0x80 -> 255), as gs_hw stores it */
{
    uint32_t a = c >> 24;
    return (c & 0xffffff) | (a >= 128 ? 255u : a * 2) << 24;
}

/* Texels (x0..x0+w-1, y0..y0+h-1) of a texture as gs_texel gives them, alpha doubled, row by row
 * into out (w per row): the paletted and 32-bit formats with the address arithmetic hoisted out
 * of the loop and the palette expanded once. 0 for the formats it does not do (the caller then
 * goes texel by texel). */
int gs_texels(uint64_t tex0, uint32_t x0, uint32_t y0, int w, int h, uint32_t *out)
{
    uint32_t tbp = bits(tex0, 0, 14), tbw = bits(tex0, 14, 6), psm = bits(tex0, 20, 6);
    if (x0 + (uint32_t)w > 2048 || y0 + (uint32_t)h > 2048 || !tbw)
        return 0;
    if (psm != PSMT8 && psm != PSMT4 && psm != PSMCT32)
        return 0;
    uint32_t sbw = 8, sbh = 8;
    psm_block(psm, &sbw, &sbh);
    if (npend) /* deferred uploads under the rectangle: written out first, a block at a time */
        for (uint32_t y = y0;; y += sbh) {
            uint32_t yy = y < y0 + (uint32_t)h ? y : y0 + (uint32_t)h - 1;
            for (uint32_t x = x0;; x += sbw) {
                uint32_t xx = x < x0 + (uint32_t)w ? x : x0 + (uint32_t)w - 1;
                PX_NEED(tbp, tbw, psm, xx, yy);
                if (xx == x0 + (uint32_t)w - 1)
                    break;
            }
            if (yy == y0 + (uint32_t)h - 1)
                break;
        }
    if (psm == PSMCT32) {
        for (int j = 0; j < h; j++) {
            uint32_t y = y0 + (uint32_t)j, *o = out + j * w;
            for (int i = 0; i < w; i++)
                o[i] = dbl_alpha(vram[addr32(tbp, tbw, x0 + (uint32_t)i, y, 0)]);
        }
        return 1;
    }
    uint32_t cpsm = bits(tex0, 51, 4), csa = bits(tex0, 56, 5);
    int n = psm == PSMT8 ? 256 : 16;
    uint32_t pal[256];
    for (int i = 0; i < n; i++) {
        uint32_t c;
        if (cpsm == PSMCT32 || cpsm == PSMCT24)
            c = clut32[n == 256 ? (uint32_t)i : (((csa & 15) * 16 + (uint32_t)i) & 255)];
        else
            c = expand16(clut16[n == 256 ? (uint32_t)i : ((csa * 16 + (uint32_t)i) & 511)], r.texa);
        pal[i] = dbl_alpha(c);
    }
    if (psm == PSMT8) {
        uint32_t hb = tbw >> 1;
        for (int j = 0; j < h; j++) {
            uint32_t y = y0 + (uint32_t)j, *o = out + j * w;
            uint32_t prow = (y >> 6) * hb, br = (y >> 4) & 3;
            const uint8_t *col = column8[y & 15];
            for (int i = 0; i < w; i++) {
                uint32_t x = x0 + (uint32_t)i;
                uint32_t block = tbp + (prow + (x >> 7)) * 32 + block32[br][(x >> 4) & 7];
                o[i] = pal[VRAM8[(block * 256 + col[x & 15]) & 0x3fffff]];
            }
        }
    } else {
        uint32_t hb = tbw >> 1;
        for (int j = 0; j < h; j++) {
            uint32_t y = y0 + (uint32_t)j, *o = out + j * w;
            uint32_t prow = (y >> 7) * hb, br = (y >> 4) & 7, hi = (y & 8) ? 256 : 0;
            const uint16_t *col = column4_half[y & 7];
            for (int i = 0; i < w; i++) {
                uint32_t x = x0 + (uint32_t)i;
                uint32_t block = tbp + (prow + (x >> 7)) * 32 + block16[br][(x >> 5) & 3];
                uint32_t nib = (block * 512 + col[x & 31] + hi) & 0x7fffff;
                o[i] = pal[(VRAM8[nib >> 1] >> ((nib & 1) * 4)) & 15];
            }
        }
    }
    return 1;
}
uint64_t gs_reg_texa(void) { return r.texa; }

/* Every palette entry a T8 / T4 texture can use (32-bit CLUT) has alpha 0 or >= 0x80. */
int gs_clut_alpha1(uint64_t tex0)
{
    uint32_t psm = bits(tex0, 20, 6), csa = bits(tex0, 56, 5);
    int n = psm == PSMT8 || psm == PSMT8H ? 256 : 16;
    static uint32_t m_gen = 0xffffffffu, m_sel;
    static int m_v;
    uint32_t sel = (uint32_t)n | (csa & 15) << 9 | bits(tex0, 51, 4) << 13;
    if (m_gen == gs_clut_gen && m_sel == sel)
        return m_v;
    int v = bits(tex0, 51, 4) == PSMCT32; /* (a 24-bit CLUT: not decided here) */
    for (int i = 0; i < n && v; i++) {
        uint32_t a = clut32[n == 256 ? (uint32_t)i : (((csa & 15) * 16 + (uint32_t)i) & 255)] >> 24;
        if (a != 0 && a < 0x80)
            v = 0;
    }
    m_gen = gs_clut_gen;
    m_sel = sel;
    m_v = v;
    return v;
}

uint64_t gs_clut_hash(uint64_t tex0)
{
    uint32_t psm = bits(tex0, 20, 6), cpsm = bits(tex0, 51, 4), csa = bits(tex0, 56, 5);
    int n;
    if (psm == PSMT8 || psm == PSMT8H)
        n = 256;
    else if (psm == PSMT4 || psm == PSMT4HL || psm == PSMT4HH)
        n = 16;
    else
        return 0;
    /* memo: the CLUT buffer changes only in load_clut (gs_clut_gen), so a hash holds until then */
    static struct { uint32_t gen, sel; uint64_t h; } memo[8];
    uint32_t sel = 1u | cpsm << 1 | csa << 5 | (uint32_t)(n == 256) << 10;
    unsigned mi = (sel * 2654435761u) >> 29;
    if (memo[mi].sel == sel && memo[mi].gen == gs_clut_gen)
        return memo[mi].h;
    uint64_t h = 0x9e3779b97f4a7c15ull ^ cpsm;
    for (int i = 0; i < n; i++) {
        uint32_t v;
        if (cpsm == PSMCT32 || cpsm == PSMCT24)
            v = clut32[n == 256 ? (uint32_t)i : (((csa & 15) * 16 + (uint32_t)i) & 255)];
        else
            v = clut16[n == 256 ? (uint32_t)i : ((csa * 16 + (uint32_t)i) & 511)];
        h = (h ^ v) * 0x100000001b3ull;
    }
    memo[mi].sel = sel;
    memo[mi].gen = gs_clut_gen;
    memo[mi].h = h;
    return h;
}

static int wrap(int c, int size, uint32_t mode, int minv, int maxv)
{
    switch (mode) {
    case 0: return c & (size - 1);
    case 1: return c < 0 ? 0 : c >= size ? size - 1 : c;
    case 2: return c < minv ? minv : c > maxv ? maxv : c;
    default: return (c & minv) | maxv;
    }
}

static uint32_t sample(const struct ctx *cx, float u, float v)
{
    uint32_t tw = 1u << bits(cx->tex0, 26, 4), th = 1u << bits(cx->tex0, 30, 4);
    int x = (int)floorf(u), y = (int)floorf(v);
    x = wrap(x, (int)tw, bits(cx->clamp, 0, 2), (int)bits(cx->clamp, 4, 10), (int)bits(cx->clamp, 14, 10));
    y = wrap(y, (int)th, bits(cx->clamp, 2, 2), (int)bits(cx->clamp, 24, 10), (int)bits(cx->clamp, 34, 10));
    return texel(cx->tex0, (uint32_t)x & 2047, (uint32_t)y & 2047);
}

/* Attributes of the current primitive (PRIM, or PRMODE when PRMODECONT says so). */
static uint64_t prim_attr(void) { return bits(r.prmodecont, 0, 1) ? r.prim : r.prmode; }

/* One fragment at window pixel (x, y). c = source colour (0xAABBGGRR, alpha 0x80 = 1.0). */
static void fragment(const struct ctx *cx, uint64_t attr, int x, int y, uint32_t z, uint32_t c, uint8_t fog)
{
    uint64_t test = cx->test, frame = cx->frame, zbuf = cx->zbuf;
    if (x < (int)bits(cx->scissor, 0, 11) || x > (int)bits(cx->scissor, 16, 11) ||
        y < (int)bits(cx->scissor, 32, 11) || y > (int)bits(cx->scissor, 48, 11))
        return;
    uint32_t fbp = bits(frame, 0, 9) * 32, fbw = bits(frame, 16, 6), fpsm = bits(frame, 24, 6);
    uint32_t fbmsk = bits(frame, 32, 32);
    int write_fb = 1, write_z = !bits(zbuf, 32, 1), write_a = 1;
    uint32_t as = c >> 24;

    if (bits(attr, 5, 1)) { /* fog */
        uint32_t fc = (uint32_t)r.fogcol;
        uint32_t out = 0;
        for (int i = 0; i < 3; i++) {
            uint32_t cs = (c >> (i * 8)) & 255, fcol = (fc >> (i * 8)) & 255;
            out |= ((cs * fog + fcol * (255u - fog)) >> 8) << (i * 8);
        }
        c = (c & 0xff000000) | out;
    }
    if (bits(test, 0, 1)) { /* alpha test */
        uint32_t aref = bits(test, 4, 8);
        int pass;
        switch (bits(test, 1, 3)) {
        case 0: pass = 0; break;
        case 1: pass = 1; break;
        case 2: pass = as < aref; break;
        case 3: pass = as <= aref; break;
        case 4: pass = as == aref; break;
        case 5: pass = as >= aref; break;
        case 6: pass = as > aref; break;
        default: pass = as != aref; break;
        }
        if (!pass) {
            gs_stats.afail++;
            switch (bits(test, 12, 2)) {
            case 0: return;
            case 1: write_z = 0; break;
            case 2: write_fb = 0; break;
            default: write_z = 0; write_a = 0; break;
            }
        }
    }
    uint32_t d = read_px(fbp, fbw, fpsm, (uint32_t)x, (uint32_t)y);
    int d16 = fpsm == PSMCT16 || fpsm == PSMCT16S;
    if (bits(test, 14, 1)) { /* destination alpha test */
        uint32_t da = d16 ? (d >> 15) & 1 : (d >> 31) & 1;
        if (da != bits(test, 15, 1)) {
            gs_stats.datefail++;
            return;
        }
    }
    if (bits(test, 16, 1) && !gs_dbg_noz1) { /* depth test */
        uint32_t zbp = bits(zbuf, 0, 9) * 32, zpsm = bits(zbuf, 24, 4) | 0x30;
        uint32_t zmax = zpsm == PSMZ32 ? 0xffffffffu : zpsm == PSMZ24 ? 0xffffff : 0xffff;
        if (z > zmax)
            z = zmax;
        uint32_t zd = read_px(zbp, fbw, zpsm, (uint32_t)x, (uint32_t)y);
        int pass;
        switch (bits(test, 17, 2)) {
        case 0: pass = 0; break;
        case 1: pass = 1; break;
        case 2: pass = z >= zd; break;
        default: pass = z > zd; break;
        }
        if (!pass) {
            gs_stats.zfail++;
            return;
        }
        if (write_z)
            write_px(zbp, fbw, zpsm, (uint32_t)x, (uint32_t)y, z);
    }
    if (!write_fb)
        return;
    uint32_t dc = d16 ? expand16(d, 0x80ull << 32 | 0) : d; /* 16-bit dest: alpha bit -> 0x80 */
    if (fpsm == PSMCT24)
        dc |= 0x80000000;
    if (bits(attr, 6, 1) && (!bits(r.pabe, 0, 1) || (as & 0x80))) { /* alpha blend */
        uint64_t al = cx->alpha;
        uint32_t ad = dc >> 24, fix = bits(al, 32, 8);
        uint32_t cc = bits(al, 4, 2) == 0 ? as : bits(al, 4, 2) == 1 ? ad : fix;
        uint32_t out = 0;
        for (int i = 0; i < 3; i++) {
            int cs = (int)((c >> (i * 8)) & 255), cd = (int)((dc >> (i * 8)) & 255);
            int sel[3] = {cs, cd, 0};
            int a = sel[bits(al, 0, 2) < 3 ? bits(al, 0, 2) : 2];
            int b = sel[bits(al, 2, 2) < 3 ? bits(al, 2, 2) : 2];
            int dd = sel[bits(al, 6, 2) < 3 ? bits(al, 6, 2) : 2];
            int v = (((a - b) * (int)cc) >> 7) + dd;
            out |= (bits(r.colclamp, 0, 1) ? clamp255(v) : (uint32_t)v & 255) << (i * 8);
        }
        c = (c & 0xff000000) | out;
    }
    if (bits(cx->fba, 0, 1))
        c |= 0x80000000;
    if (!write_a)
        c = (c & 0x00ffffff) | (dc & 0xff000000);
    uint32_t outv;
    if (d16) {
        outv = ((c >> 3) & 0x1f) | ((c >> 11) & 0x1f) << 5 | ((c >> 19) & 0x1f) << 10 | ((c >> 31) & 1) << 15;
        /* FBMSK is in the 32-bit layout: each 5551 field is masked by its colour's top bits */
        uint32_t m16 = ((fbmsk >> 3) & 0x1f) | ((fbmsk >> 11) & 0x1f) << 5 | ((fbmsk >> 19) & 0x1f) << 10 |
                       ((fbmsk >> 31) & 1) << 15;
        outv = (outv & ~m16) | (d & m16);
    } else {
        outv = (c & ~fbmsk) | (d & fbmsk);
    }
    write_px(fbp, fbw, fpsm, (uint32_t)x, (uint32_t)y, outv);
    gs_stats.pixels++;
}

/* Texture function: combine texel t with vertex colour f (both 0xAABBGGRR). */
static uint32_t tex_func(const struct ctx *cx, uint32_t t, uint32_t f)
{
    uint32_t tfx = bits(cx->tex0, 35, 2), tcc = bits(cx->tex0, 34, 1);
    uint32_t out = 0;
    uint32_t af = f >> 24, at = t >> 24;
    for (int i = 0; i < 3; i++) {
        uint32_t ct = (t >> (i * 8)) & 255, cf = (f >> (i * 8)) & 255, v;
        switch (tfx) {
        case 0: v = clamp255((int)((ct * cf) >> 7)); break;
        case 1: v = ct; break;
        default: v = clamp255((int)((ct * cf) >> 7) + (int)af); break;
        }
        out |= v << (i * 8);
    }
    uint32_t a;
    switch (tfx) {
    case 0: a = tcc ? clamp255((int)((at * af) >> 7)) : af; break;
    case 1: a = tcc ? at : af; break;
    case 2: a = tcc ? clamp255((int)(at + af)) : af; break;
    default: a = tcc ? at : af; break;
    }
    return out | a << 24;
}

static inline uint32_t pack(const uint8_t c[4]) { return c[0] | c[1] << 8 | c[2] << 16 | (uint32_t)c[3] << 24; }

static void draw_sprite(const struct vtx *a, const struct vtx *b)
{
    uint64_t attr = prim_attr();
    const struct ctx *cx = &r.c[bits(attr, 9, 1)];
    int tme = bits(attr, 4, 1), fst = bits(attr, 8, 1);
    int32_t x0 = a->x, x1 = b->x, y0 = a->y, y1 = b->y;
    float u0, v0, u1, v1;
    if (fst) {
        u0 = a->u / 16.0f; v0 = a->v / 16.0f; u1 = b->u / 16.0f; v1 = b->v / 16.0f;
    } else {
        float tw = (float)(1u << bits(cx->tex0, 26, 4)), th = (float)(1u << bits(cx->tex0, 30, 4));
        u0 = a->s / a->q * tw; v0 = a->t / a->q * th; u1 = b->s / b->q * tw; v1 = b->t / b->q * th;
    }
    if (x0 > x1) { int32_t t = x0; x0 = x1; x1 = t; float f = u0; u0 = u1; u1 = f; }
    if (y0 > y1) { int32_t t = y0; y0 = y1; y1 = t; float f = v0; v0 = v1; v1 = f; }
    int px0 = (x0 + 15) >> 4, px1 = (x1 + 15) >> 4, py0 = (y0 + 15) >> 4, py1 = (y1 + 15) >> 4;
    float du = x1 > x0 ? (u1 - u0) / (float)(x1 - x0) * 16.0f : 0;
    float dv = y1 > y0 ? (v1 - v0) / (float)(y1 - y0) * 16.0f : 0;
    uint32_t col = pack(b->rgba);
    for (int y = py0; y < py1; y++) {
        float v = v0 + ((float)(y * 16 - y0) / 16.0f) * dv;
        for (int x = px0; x < px1; x++) {
            uint32_t c = col;
            if (tme) {
                float u = u0 + ((float)(x * 16 - x0) / 16.0f) * du;
                c = tex_func(cx, sample(cx, u, v), col);
            }
            fragment(cx, attr, x, y, b->z, c, b->fog);
        }
    }
}

static void draw_triangle(const struct vtx *v0, const struct vtx *v1, const struct vtx *v2)
{
    uint64_t attr = prim_attr();
    const struct ctx *cx = &r.c[bits(attr, 9, 1)];
    int tme = bits(attr, 4, 1) && !gs_dbg_notex1, fst = bits(attr, 8, 1), iip = bits(attr, 3, 1);
    float x[3] = {v0->x / 16.0f, v1->x / 16.0f, v2->x / 16.0f};
    float y[3] = {v0->y / 16.0f, v1->y / 16.0f, v2->y / 16.0f};
    float area = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
    if (area == 0)
        return;
    const struct vtx *vv[3] = {v0, v1, v2};
    int minx = (int)floorf(fminf(x[0], fminf(x[1], x[2])));
    int maxx = (int)ceilf(fmaxf(x[0], fmaxf(x[1], x[2])));
    int miny = (int)floorf(fminf(y[0], fminf(y[1], y[2])));
    int maxy = (int)ceilf(fmaxf(y[0], fmaxf(y[1], y[2])));
    if (minx < 0) minx = 0;
    if (miny < 0) miny = 0;
    if (maxx > 2047) maxx = 2047;
    if (maxy > 2047) maxy = 2047;
    float tw = (float)(1u << bits(cx->tex0, 26, 4)), th = (float)(1u << bits(cx->tex0, 30, 4));
    uint32_t flat = pack(v2->rgba);
    for (int py = miny; py <= maxy; py++) {
        for (int px = minx; px <= maxx; px++) {
            float fx = (float)px, fy = (float)py;
            float w0 = ((x[1] - fx) * (y[2] - fy) - (x[2] - fx) * (y[1] - fy)) / area;
            float w1 = ((x[2] - fx) * (y[0] - fy) - (x[0] - fx) * (y[2] - fy)) / area;
            float w2 = 1.0f - w0 - w1;
            if (w0 < 0 || w1 < 0 || w2 < 0)
                continue;
            /* top-left rule, roughly: exclude pixels exactly on a right/bottom edge */
            if ((w0 == 0 && px == maxx) || (w1 == 0 && py == maxy))
                continue;
            float w[3] = {w0, w1, w2};
            uint32_t c = flat;
            if (iip) {
                c = 0;
                for (int i = 0; i < 4; i++) {
                    float s = w[0] * vv[0]->rgba[i] + w[1] * vv[1]->rgba[i] + w[2] * vv[2]->rgba[i];
                    c |= clamp255((int)(s + 0.5f)) << (i * 8);
                }
            }
            if (tme) {
                float u, v;
                if (fst) {
                    u = (w[0] * vv[0]->u + w[1] * vv[1]->u + w[2] * vv[2]->u) / 16.0f;
                    v = (w[0] * vv[0]->v + w[1] * vv[1]->v + w[2] * vv[2]->v) / 16.0f;
                } else {
                    float s = w[0] * vv[0]->s + w[1] * vv[1]->s + w[2] * vv[2]->s;
                    float t = w[0] * vv[0]->t + w[1] * vv[1]->t + w[2] * vv[2]->t;
                    float q = w[0] * vv[0]->q + w[1] * vv[1]->q + w[2] * vv[2]->q;
                    if (q == 0) q = 1;
                    u = s / q * tw;
                    v = t / q * th;
                }
                c = tex_func(cx, sample(cx, u, v), c);
            }
            /* relative to vertex 0, so equal Z stays exactly equal (2D layers rely on >= ties) */
            double z = (double)vv[0]->z + (double)w[1] * ((double)vv[1]->z - vv[0]->z) +
                       (double)w[2] * ((double)vv[2]->z - vv[0]->z);
            uint8_t fog = (uint8_t)(w[0] * vv[0]->fog + w[1] * vv[1]->fog + w[2] * vv[2]->fog);
            fragment(cx, attr, px, py, (uint32_t)(z + 0.5), c, fog); /* rounded: equal Z must stay equal */
        }
    }
}

static void draw_line(const struct vtx *a, const struct vtx *b)
{
    uint64_t attr = prim_attr();
    const struct ctx *cx = &r.c[bits(attr, 9, 1)];
    int x0 = a->x >> 4, y0 = a->y >> 4, x1 = b->x >> 4, y1 = b->y >> 4;
    int dx = x1 > x0 ? x1 - x0 : x0 - x1, dy = y1 > y0 ? y1 - y0 : y0 - y1;
    int n = dx > dy ? dx : dy;
    for (int i = 0; i < n; i++) {
        int x = x0 + (x1 - x0) * i / (n ? n : 1), y = y0 + (y1 - y0) * i / (n ? n : 1);
        fragment(cx, attr, x, y, b->z, pack(b->rgba), b->fog);
    }
}

static void vertex_kick(int draw)
{
    if (skipping()) { /* nothing is drawn: no vertex to build */
        vcount = 0;
        return;
    }
    uint64_t attr = prim_attr();
    const struct ctx *cx = &r.c[bits(attr, 9, 1)];
    struct vtx v;
    v.rgba[0] = (uint8_t)r.rgbaq;
    v.rgba[1] = (uint8_t)(r.rgbaq >> 8);
    v.rgba[2] = (uint8_t)(r.rgbaq >> 16);
    v.rgba[3] = (uint8_t)(r.rgbaq >> 24);
    uint32_t qbits = (uint32_t)(r.rgbaq >> 32);
    memcpy(&v.q, &qbits, 4);
    uint32_t sb = (uint32_t)r.st, tb = (uint32_t)(r.st >> 32);
    memcpy(&v.s, &sb, 4);
    memcpy(&v.t, &tb, 4);
    v.u = (int32_t)bits(r.uv, 0, 14);
    v.v = (int32_t)bits(r.uv, 16, 14);
    v.fog = (uint8_t)bits(r.fog, 56, 8);
    v.x = (int32_t)bits(gs_xyz, 0, 16) - (int32_t)bits(cx->xyoffset, 0, 16);
    v.y = (int32_t)bits(gs_xyz, 16, 16) - (int32_t)bits(cx->xyoffset, 32, 16);
    if (gs_xyz_f) {
        v.z = bits(gs_xyz, 32, 24);
        v.fog = (uint8_t)bits(gs_xyz, 56, 8);
    } else {
        v.z = (uint32_t)(gs_xyz >> 32);
    }
    uint32_t prim = bits(r.prim, 0, 3);
    static const int need[8] = {1, 2, 2, 3, 3, 3, 2, 1};
    if (vcount >= 3)
        vcount = 2;
    vq[vcount++] = v;
    if (vcount < need[prim])
        return;
    draw = draw && gs_draw;
    if (draw)
        gs_stats.prims[prim]++;
    if (draw && gs_poll_hook && (gs_stats.prims[prim] & 15) == 0)
        gs_poll_hook();
    if (draw && gs_trace)
        printf("[gst] prim %u attr %03llx rgba %08x xy (%d,%d)-(%d,%d) uv (%d,%d)-(%d,%d) tex0 %016llx "
               "frame %llx alpha %llx test %llx zbuf %llx z %x/%x\n",
               (unsigned)prim, (unsigned long long)(attr & 0x7f8), (unsigned)pack(v.rgba), (int)(vq[0].x >> 4),
               (int)(vq[0].y >> 4), (int)(v.x >> 4), (int)(v.y >> 4), (int)(vq[0].u >> 4), (int)(vq[0].v >> 4),
               (int)(v.u >> 4), (int)(v.v >> 4), (unsigned long long)cx->tex0,
               (unsigned long long)cx->frame, (unsigned long long)cx->alpha, (unsigned long long)cx->test,
               (unsigned long long)cx->zbuf, (unsigned)vq[0].z, (unsigned)v.z);
    if (draw && gs_trace && prim == 6 && bits(attr, 4, 1) && bits(cx->tex0, 0, 14) == 8960 && getenv("DOTR_RT_DUMP")) {
        /* debug: the off-screen buffer FBP 280 (CT16: RGB | alpha bit) and Z (ZBP 0x15e, Z24 high
         * bits) as the game samples them */
        static int n;
        char path[512];
        snprintf(path, sizeof path, "%s/rt_%d.ppm", getenv("DOTR_RT_DUMP"), n++);
        FILE *f = fopen(path, "wb");
        if (f) {
            fprintf(f, "P6\n%d %d\n255\n", 640 * 3, 448);
            for (uint32_t y = 0; y < 448; y++)
                for (uint32_t x = 0; x < 640 * 3; x++) {
                    uint8_t o[3];
                    uint32_t px = read_px(8960, 10, PSMCT16, x % 640, y);
                    if (x < 640) {
                        o[0] = (uint8_t)((px & 31) << 3); o[1] = (uint8_t)(((px >> 5) & 31) << 3); o[2] = (uint8_t)(((px >> 10) & 31) << 3);
                    } else if (x < 1280) {
                        o[0] = o[1] = o[2] = px & 0x8000 ? 255 : 0;
                    } else {
                        uint32_t z = read_px(0x15e * 32, 10, PSMZ24, x % 640, y);
                        o[0] = (uint8_t)(z >> 16); o[1] = (uint8_t)(z >> 8); o[2] = 0;
                    }
                    fwrite(o, 1, 3, f);
                }
            fclose(f);
            printf("[rtdump] %s before sprite z %x rgba %08x\n", path, (unsigned)v.z, (unsigned)pack(v.rgba));
        }
    }
    const char *was = wd_where;
    if (draw)
        WD("gs prim");
    switch (prim) {
    case 0:
        if (draw) { if (gs_hw_prim) gs_hw_prim(0, &v, NULL, NULL, cx, attr); else fragment(cx, attr, v.x >> 4, v.y >> 4, v.z, pack(v.rgba), v.fog); }
        vcount = 0;
        break;
    case 1:
        if (draw) { if (gs_hw_prim) gs_hw_prim(1, &vq[0], &vq[1], NULL, cx, attr); else draw_line(&vq[0], &vq[1]); }
        vcount = 0;
        break;
    case 2:
        if (draw) { if (gs_hw_prim) gs_hw_prim(1, &vq[0], &vq[1], NULL, cx, attr); else draw_line(&vq[0], &vq[1]); }
        vq[0] = vq[1];
        vcount = 1;
        break;
    case 3:
        if (draw) { if (gs_hw_prim) gs_hw_prim(3, &vq[0], &vq[1], &vq[2], cx, attr); else draw_triangle(&vq[0], &vq[1], &vq[2]); }
        vcount = 0;
        break;
    case 4:
        if (draw) { if (gs_hw_prim) gs_hw_prim(3, &vq[0], &vq[1], &vq[2], cx, attr); else draw_triangle(&vq[0], &vq[1], &vq[2]); }
        vq[0] = vq[1];
        vq[1] = vq[2];
        vcount = 2;
        break;
    case 5:
        if (draw) { if (gs_hw_prim) gs_hw_prim(3, &vq[0], &vq[1], &vq[2], cx, attr); else draw_triangle(&vq[0], &vq[1], &vq[2]); }
        vq[1] = vq[2];
        vcount = 2;
        break;
    case 6:
        if (draw) { if (gs_hw_prim) gs_hw_prim(6, &vq[0], &vq[1], NULL, cx, attr); else draw_sprite(&vq[0], &vq[1]); }
        vcount = 0;
        break;
    default:
        vcount = 0;
        break;
    }
    WD(was);
}

static void gs_write(uint32_t reg, uint64_t v)
{
    static uint64_t last[0x60];
    if (reg >= 0x06 && reg < 0x60 && reg != 0x0c && reg != 0x0d && last[reg] != v) {
        last[reg] = v;
        gs_state_gen++;
    }
    switch (reg) {
    case 0x00: r.prim = v; vcount = 0; break;
    case 0x01: r.rgbaq = v; break;
    case 0x02: r.st = v; break;
    case 0x03: r.uv = v; break;
    case 0x04: gs_xyz = v; gs_xyz_f = 1; vertex_kick(1); break;
    case 0x05: gs_xyz = v; gs_xyz_f = 0; vertex_kick(1); break;
    case 0x0c: gs_xyz = v; gs_xyz_f = 1; vertex_kick(0); break;
    case 0x0d: gs_xyz = v; gs_xyz_f = 0; vertex_kick(0); break;
    case 0x06: case 0x07: r.c[reg - 0x06].tex0 = v; load_clut(v); break;
    case 0x08: case 0x09: r.c[reg - 0x08].clamp = v; break;
    case 0x0a: r.fog = v; break;
    case 0x14: case 0x15: r.c[reg - 0x14].tex1 = v; break;
    case 0x16: case 0x17: { /* TEX2: the CLUT fields of TEX0 */
        uint64_t mask = 0x3full << 20 | 0xffffffffffe0ull << 32;
        struct ctx *cx = &r.c[reg - 0x16];
        cx->tex0 = (cx->tex0 & ~mask) | (v & mask);
        load_clut(cx->tex0);
        break;
    }
    case 0x18: case 0x19: r.c[reg - 0x18].xyoffset = v; break;
    case 0x1a: r.prmodecont = v; break;
    case 0x1b: r.prmode = v; break;
    case 0x1c: r.texclut = v; break;
    case 0x3b: r.texa = v; break;
    case 0x3d: r.fogcol = v; break;
    case 0x40: case 0x41: r.c[reg - 0x40].scissor = v; break;
    case 0x42: case 0x43: r.c[reg - 0x42].alpha = v; break;
    case 0x44: break; /* DIMX */
    case 0x45: r.dthe = v; break;
    case 0x46: r.colclamp = v; break;
    case 0x47: case 0x48: r.c[reg - 0x47].test = v; break;
    case 0x49: r.pabe = v; break;
    case 0x4a: case 0x4b: r.c[reg - 0x4a].fba = v; break;
    case 0x4c: case 0x4d: r.c[reg - 0x4c].frame = v; break;
    case 0x4e: case 0x4f: r.c[reg - 0x4e].zbuf = v; break;
    case 0x50: r.bitbltbuf = v; break;
    case 0x51: r.trxpos = v; break;
    case 0x52: r.trxreg = v; break;
    case 0x53: trx_start(bits(v, 0, 2)); break;
    case 0x54: { uint32_t w[2] = {(uint32_t)v, (uint32_t)(v >> 32)}; trx_data(w, 2); break; }
    default: break;
    }
}

/* ---------------------------------------------------------------------------------------------
 * GIF: tags and PACKED / REGLIST / IMAGE data. One decoder state per path.
 * ------------------------------------------------------------------------------------------- */
struct gif {
    uint32_t nloop, nreg, flg, reg, loops;
    uint64_t regs;
    int open; /* inside a tag's data */
};
static struct gif path1, path2, path3;

static void gif_packed(const uint32_t *q, uint32_t desc)
{
    uint64_t lo = (uint64_t)q[0] | (uint64_t)q[1] << 32, hi = (uint64_t)q[2] | (uint64_t)q[3] << 32;
    switch (desc) {
    case 0x0: gs_write(0x00, lo & 0x7ff); break;
    case 0x1: {
        uint32_t qb;
        memcpy(&qb, &r.q, 4);
        gs_write(0x01, (q[0] & 255) | (q[1] & 255) << 8 | (q[2] & 255) << 16 | (uint64_t)(q[3] & 255) << 24 |
                       (uint64_t)qb << 32);
        break;
    }
    case 0x2:
        memcpy(&r.q, &q[2], 4);
        gs_write(0x02, lo);
        break;
    case 0x3: gs_write(0x03, (q[0] & 0x3fff) | (uint64_t)(q[1] & 0x3fff) << 16); break;
    case 0x4: {
        uint64_t v = (q[0] & 0xffff) | (uint64_t)(q[1] & 0xffff) << 16 | (uint64_t)((q[2] >> 4) & 0xffffff) << 32 |
                     (uint64_t)((q[3] >> 4) & 0xff) << 56;
        gs_write((q[3] >> 15) & 1 ? 0x0c : 0x04, v);
        break;
    }
    case 0x5: {
        uint64_t v = (q[0] & 0xffff) | (uint64_t)(q[1] & 0xffff) << 16 | (uint64_t)q[2] << 32;
        gs_write((q[3] >> 15) & 1 ? 0x0d : 0x05, v);
        break;
    }
    case 0xa: gs_write(0x0a, (uint64_t)((q[3] >> 4) & 0xff) << 56); break;
    case 0xc: case 0xd: {
        uint64_t v = (q[0] & 0xffff) | (uint64_t)(q[1] & 0xffff) << 16;
        v |= desc == 0xc ? ((uint64_t)((q[2] >> 4) & 0xffffff) << 32 | (uint64_t)((q[3] >> 4) & 0xff) << 56)
                         : (uint64_t)q[2] << 32;
        gs_write(desc == 0xc ? 0x0c : 0x0d, v);
        break;
    }
    case 0xe:
        gs_write((uint32_t)(hi & 0xff), lo);
        break;
    case 0xf: break;
    default: gs_write(desc, lo); break; /* TEX0/CLAMP 1/2: 6-9 */
    }
}

FILE *gs_giflog[3], *gs_giflog_all; /* debug: raw GIF data per path (1, 2, 3) of a chosen frame */

/* Feed n quadwords to a path. */
static void gif_feed(struct gif *g, const uint32_t *q, uint32_t n)
{
    if (gs_giflog[0]) {
        FILE *f = gs_giflog[g == &path1 ? 0 : g == &path2 ? 1 : 2];
        fwrite(q, 16, n, f);
        if (gs_giflog_all) { /* all paths in order: u32 path, u32 qwords, data */
            uint32_t h[2] = {g == &path1 ? 1u : g == &path2 ? 2u : 3u, n};
            fwrite(h, 4, 2, gs_giflog_all);
            fwrite(q, 16, n, gs_giflog_all);
        }
    }
    const char *was = wd_where;
    WD("gs gif packets");
    while (n) {
        if (!g->open) {
            uint64_t lo = (uint64_t)q[0] | (uint64_t)q[1] << 32;
            g->regs = (uint64_t)q[2] | (uint64_t)q[3] << 32;
            g->nloop = (uint32_t)(lo & 0x7fff);
            g->flg = (uint32_t)(lo >> 58) & 3;
            g->nreg = (uint32_t)(lo >> 60);
            if (!g->nreg)
                g->nreg = 16;
            g->reg = 0;
            g->loops = 0;
            gs_stats.giftags++;
            if (gs_trace)
                printf("[gst] giftag %s nloop %u flg %u nreg %u regs %016llx pre %d prim %03llx\n",
                       g == &path2 ? "p2" : "p3", (unsigned)g->nloop, (unsigned)g->flg, (unsigned)g->nreg,
                       (unsigned long long)g->regs, (int)((lo >> 46) & 1), (unsigned long long)((lo >> 47) & 0x7ff));
            if (((lo >> 46) & 1) && g->flg != 2)
                gs_write(0x00, (lo >> 47) & 0x7ff);
            g->open = g->nloop > 0;
            q += 4;
            n--;
            continue;
        }
        if (g->flg == 0 && g->reg == 0 && g->nloop - g->loops > 1 && skipping()) {
            /* a skipped frame: loops of vertex data (no TEX0, A+D) draw nothing; keep the last loop,
             * which leaves the registers as they would be */
            int plain = 1;
            for (uint32_t k = 0; k < g->nreg; k++) {
                uint32_t d = (uint32_t)(g->regs >> (k * 4)) & 15;
                if (d == 6 || d == 7 || d == 0xe)
                    plain = 0;
            }
            uint32_t loops = n / g->nreg, left = g->nloop - g->loops - 1;
            if (plain && loops) {
                if (loops > left)
                    loops = left;
                q += loops * g->nreg * 4;
                n -= loops * g->nreg;
                g->loops += loops;
                if (!n)
                    break;
            }
        }
        if (g->flg == 0) { /* PACKED: one quadword per register */
            gif_packed(q, (uint32_t)(g->regs >> (g->reg * 4)) & 15);
            q += 4;
            n--;
            if (++g->reg >= g->nreg) {
                g->reg = 0;
                if (++g->loops >= g->nloop)
                    g->open = 0;
            }
        } else if (g->flg == 1) { /* REGLIST: two 64-bit registers per quadword */
            for (int half = 0; half < 2 && g->open; half++) {
                uint64_t v = (uint64_t)q[half * 2] | (uint64_t)q[half * 2 + 1] << 32;
                uint32_t desc = (uint32_t)(g->regs >> (g->reg * 4)) & 15;
                if (desc != 0xe && desc != 0xf)
                    gs_write(desc == 0xa ? 0x0a : desc, v);
                if (++g->reg >= g->nreg) {
                    g->reg = 0;
                    if (++g->loops >= g->nloop)
                        g->open = 0;
                }
            }
            q += 4;
            n--;
        } else { /* IMAGE */
            uint32_t take = g->nloop - g->loops;
            if (take > n)
                take = n;
            trx_data(q, (int)take * 4);
            gs_stats.image_qw += take;
            g->loops += take;
            q += take * 4;
            n -= take;
            if (g->loops >= g->nloop)
                g->open = 0;
        }
    }
    WD(was);
}

/* ---------------------------------------------------------------------------------------------
 * VIF1: a word stream. DIRECT/DIRECTHL go to path 2. MPG loads VU1 micro memory, UNPACK fills
 * VU1 data memory (formats, CL/WL cycles, masks, ROW/COL and the offset/difference modes as in
 * the VIF chapter of the EE User's Manual), MSCAL/MSCNT run the VU1 interpreter, whose XGKICKs
 * come back here as path 1.
 * ------------------------------------------------------------------------------------------- */
static struct {
    uint32_t direct;   /* words of DIRECT data still to come */
    uint32_t qbuf[4];
    int qn;
    uint32_t cl, wl, mask, mode, row[4], col[4];
    uint32_t base, ofst, tops, itops, dbf;
    uint32_t cmd;      /* command whose data is being collected */
    uint32_t need, got;
    uint32_t buf[1024 + 8];
} vif;

int gs_vu1_check;

static void xgkick(uint32_t a)
{
    if (gs_vu1_check)
        vu1_hle_check_kick(a);
    path1.open = 0;
    static int env = -1, envz = -1;
    if (env < 0) {
        env = getenv("DOTR_NOTEX1") != NULL;
        envz = getenv("DOTR_NOZ1") != NULL;
    }
    gs_dbg_notex1 = env;
    gs_dbg_noz1 = envz;
    for (int guard = 0; guard < 1024; guard++) {
        const uint32_t *t = (const uint32_t *)(vu1_mem + ((a & 0x3ffu) << 4));
        uint64_t lo = (uint64_t)t[0] | (uint64_t)t[1] << 32;
        uint32_t nloop = (uint32_t)(lo & 0x7fff), eop = (uint32_t)(lo >> 15) & 1;
        uint32_t flg = (uint32_t)(lo >> 58) & 3, nreg = (uint32_t)(lo >> 60);
        if (!nreg)
            nreg = 16;
        uint32_t size = 1 + (flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop);
        while (size) { /* the packet may wrap around the end of VU1 memory */
            uint32_t q = a & 0x3ffu, take = 1024 - q < size ? 1024 - q : size;
            gif_feed(&path1, (const uint32_t *)(vu1_mem + (q << 4)), take);
            a += take;
            size -= take;
        }
        if (eop)
            break;
    }
    gs_dbg_notex1 = 0;
    gs_dbg_noz1 = 0;
}

/* A batch from the VU1 fast path: its GIF tag sets PRIM as the kicked tag would (PRE). */
static void gs_mesh(const struct vu1_mesh *m)
{
    if (bits(m->tag_lo, 46, 1)) {
        r.prim = bits(m->tag_lo, 47, 11);
        vcount = 0;
    }
    WD("vu1 attr");
    uint64_t attr = prim_attr();
    WD("vu1 decode");
    if (gs_draw && gs_hw_mesh) {
        WD("mesh build");
        gs_hw_mesh(m, &r.c[bits(attr, 9, 1)], attr);
        WD("vu1 decode");
    }
}

static void vif_mscal(int pc)
{
    vu1_top = vif.tops;
    vu1_itop = vif.itops;
    vif.dbf ^= 1;
    vif.tops = vif.base + (vif.dbf ? vif.ofst : 0);
    gs_stats.mscal++;
    if (gs_vu1_check)
        vu1_hle_check_begin(pc);
    const char *was = wd_where;
    WD("vu1 decode");
    if (gs_vu1)
        vu1_run(pc, xgkick);
    else if (gs_vu1_hle && (gs_draw || gs_vu1_check) && (vu1_hle_models < 2 || gs_vu1_check)) /* a skipped frame draws nothing: no need to decode */
        vu1_hle_run(pc, gs_mesh);
    WD(was);
}

/* One element of an UNPACK input stream: element k of size bits (32, 16, 8). */
static inline uint32_t unpack_elem(const uint8_t *d, uint32_t k, uint32_t vl, int usn)
{
    switch (vl) {
    case 0: { uint32_t v; memcpy(&v, d + k * 4, 4); return v; }
    case 1: { uint16_t v; memcpy(&v, d + k * 2, 2); return usn ? v : (uint32_t)(int32_t)(int16_t)v; }
    default: return usn ? d[k] : (uint32_t)(int32_t)(int8_t)d[k];
    }
}

unsigned long long gs_up_stat[2][2][2];
unsigned gs_unpack_kinds[64][4]; /* debug: UNPACK counts by format, [fmt][masked|usn<<1] */
unsigned long long gs_unpack_skipped; /* UNPACKs of batch data left out on undrawn frames */
static void vif_unpack(const uint32_t *data, uint32_t got)
{
    uint32_t cmd = vif.cmd >> 24 & 0x7f, imm = vif.cmd & 0xffff, num = (vif.cmd >> 16) & 0xff;
    /* A frame that is not drawn decodes no VU1 batches (vif_mscal), so their data (sent relative
     * to TOPS, the double buffer) is not needed; constants and matrices at fixed addresses still
     * go in. */
    if ((imm & 0x8000) && !gs_draw && gs_vu1_hle && !gs_vu1 && !gs_vu1_check) {
        gs_unpack_skipped++;
        return;
    }
    gs_unpack_kinds[cmd & 0xf][((cmd >> 4) & 1) | ((imm >> 13) & 2)]++;
    { extern unsigned long long gs_up_stat[2][2][2]; gs_up_stat[!!gs_draw][!!(imm & 0x8000)][0]++; gs_up_stat[!!gs_draw][!!(imm & 0x8000)][1] += got; }
    uint32_t vn = (cmd >> 2) & 3, vl = cmd & 3, n = num ? num : 256, masked = cmd & 0x10;
    uint32_t addr = imm & 0x3ff, usn = (imm >> 14) & 1;
    if (imm & 0x8000)
        addr += vif.tops;
    uint32_t cl = vif.cl, wl = vif.wl ? vif.wl : 1;
    const uint8_t *d = (const uint8_t *)data;
    uint32_t elems = vn + 1, k = 0; /* element index into the stream */
    /* Fast path for what the game sends (V4-32, V3-32, V3-16; no mask, no row addition, no
     * filling): straight copies. cyc and blk count i % wl and i / wl (the ARM11 has no divide). */
    if (!masked && vif.mode == 0 && cl >= wl && vl <= 1 && (vn == 2 || vn == 3)) {
        uint32_t avail = got * 32 / (32u >> vl); /* elements in the stream */
        uint32_t cyc = 0, row = addr;
        if (vl == 0 && vn == 3 && cl == wl) { /* V4-32, contiguous (most of the game's): a copy */
            uint32_t a = addr & 0x3ffu, left = n;
            while (left) { /* it may wrap around the end of VU1 memory */
                uint32_t take = 1024 - a < left ? 1024 - a : left;
                memcpy(vu1_mem + (a << 4), d, (size_t)take * 16);
                d += take * 16;
                left -= take;
                a = 0;
            }
            return;
        }
        if (vl == 1 && vn == 2 && !usn && n && 3 * n <= avail) { /* V3-16 signed, w from the next element */
            const int16_t *h = (const int16_t *)d;
            for (uint32_t i = 0; i < n; i++, h += 3) {
                uint32_t *m = (uint32_t *)(vu1_mem + (((row + cyc) & 0x3ffu) << 4));
                m[0] = (uint32_t)(int32_t)h[0];
                m[1] = (uint32_t)(int32_t)h[1];
                m[2] = (uint32_t)(int32_t)h[2];
                m[3] = i + 1 < n || 3 * n < avail ? (uint32_t)(int32_t)h[3] : 0;
                if (++cyc == wl) {
                    cyc = 0;
                    row += cl;
                }
            }
            return;
        }
        for (uint32_t i = 0; i < n; i++) {
            uint32_t *m = (uint32_t *)(vu1_mem + (((row + cyc) & 0x3ffu) << 4));
            if (vl == 0) {
                const uint32_t *w = (const uint32_t *)d + k;
                m[0] = w[0];
                m[1] = w[1];
                m[2] = w[2];
                m[3] = vn == 3 || k + 3 < avail ? w[3] : 0; /* V3: w is whatever follows */
            } else {
                const uint16_t *h = (const uint16_t *)d + k;
                if (usn) {
                    m[0] = h[0];
                    m[1] = h[1];
                    m[2] = h[2];
                    m[3] = vn == 3 || k + 3 < avail ? h[3] : 0;
                } else {
                    m[0] = (uint32_t)(int32_t)(int16_t)h[0];
                    m[1] = (uint32_t)(int32_t)(int16_t)h[1];
                    m[2] = (uint32_t)(int32_t)(int16_t)h[2];
                    m[3] = vn == 3 || k + 3 < avail ? (uint32_t)(int32_t)(int16_t)h[3] : 0;
                }
            }
            k += elems;
            if (++cyc == wl) {
                cyc = 0;
                row += cl;
            }
        }
        return;
    }
    uint32_t cyc = 0, blk = 0; /* i % wl, i / wl */
    for (uint32_t i = 0; i < n; i++, cyc = cyc + 1 == wl ? (blk++, 0) : cyc + 1) {
        uint32_t q;
        int fill;
        if (cl >= wl) {
            q = addr + blk * cl + cyc;
            fill = 0;
        } else {
            q = addr + i;
            fill = cyc >= cl;
        }
        uint32_t v[4] = {0, 0, 0, 0};
        if (!fill) {
            if (vn == 3 && vl == 3) { /* V4-5: RGBA 5551 */
                uint16_t c;
                memcpy(&c, d + k * 2, 2);
                v[0] = (c & 0x1fu) << 3;
                v[1] = ((c >> 5) & 0x1fu) << 3;
                v[2] = ((c >> 10) & 0x1fu) << 3;
                v[3] = ((c >> 15) & 1u) << 7;
                k++;
            } else if (vn == 0) {
                v[0] = v[1] = v[2] = v[3] = unpack_elem(d, k, vl, (int)usn);
                k++;
            } else {
                for (uint32_t e = 0; e < elems; e++)
                    v[e] = unpack_elem(d, k + e, vl, (int)usn);
                if (vn == 1) { /* V2: z, w repeat x, y */
                    v[2] = v[0];
                    v[3] = v[1];
                } else if (vn == 2) { /* V3: w is whatever follows in the stream */
                    uint32_t avail = got * 32 / (32u >> vl);
                    v[3] = k + 3 < avail ? unpack_elem(d, k + 3, vl, (int)usn) : 0;
                }
                k += elems;
            }
        }
        uint32_t *m = (uint32_t *)(vu1_mem + ((q & 0x3ffu) << 4));
        uint32_t mrow = cyc < 3 ? cyc : 3;
        for (int c = 0; c < 4; c++) {
            uint32_t sel = masked ? (vif.mask >> (mrow * 8 + (uint32_t)c * 2)) & 3 : 0;
            if (fill && sel == 0)
                sel = 1; /* no data for a filling write: the manual leaves it to the mask */
            switch (sel) {
            case 0:
                if (vif.mode == 1)
                    m[c] = v[c] + vif.row[c];
                else if (vif.mode == 2)
                    m[c] = vif.row[c] = v[c] + vif.row[c];
                else
                    m[c] = v[c];
                break;
            case 1: m[c] = vif.row[c]; break;
            case 2: m[c] = vif.col[mrow]; break;
            default: break; /* write-protected */
            }
        }
    }
}

/* All data words of the current command are in vif.buf. */
static void vif_finish(void)
{
    uint32_t cmd = (vif.cmd >> 24) & 0x7f, imm = vif.cmd & 0xffff;
    if ((cmd & 0x60) == 0x60) {
        const char *was = wd_where;
        WD("vif unpack");
        vif_unpack(vif.buf, vif.got);
        WD(was);
    } else if (cmd == 0x4a) { /* MPG */
        uint32_t pairs = vif.got / 2;
        for (uint32_t p = 0; p < pairs; p++)
            memcpy(vu1_micro + (((imm + p) & 0x7ffu) << 3), &vif.buf[p * 2], 8);
    } else if (cmd == 0x20) {
        vif.mask = vif.buf[0];
    } else if (cmd == 0x30) {
        memcpy(vif.row, vif.buf, 16);
    } else if (cmd == 0x31) {
        memcpy(vif.col, vif.buf, 16);
    }
    vif.need = 0;
}

static void vif_word(uint32_t w)
{
    if (vif.direct) {
        vif.qbuf[vif.qn++] = w;
        if (vif.qn == 4) {
            gif_feed(&path2, vif.qbuf, 1);
            vif.qn = 0;
        }
        vif.direct--;
        return;
    }
    if (vif.need) {
        vif.buf[vif.got++] = w;
        if (vif.got == vif.need)
            vif_finish();
        return;
    }
    uint32_t cmd = (w >> 24) & 0x7f, imm = w & 0xffff, num = (w >> 16) & 0xff;
    if (gs_trace && cmd)
        printf("[gst] vif %08x\n", (unsigned)w);
    vif.cmd = w;
    vif.got = 0;
    if ((cmd & 0x60) == 0x60) { /* UNPACK */
        uint32_t vn = (cmd >> 2) & 3, vl = cmd & 3, n = num ? num : 256;
        uint32_t bits_per = (32u >> vl) * (vn + 1);
        if (vn == 3 && vl == 3)
            bits_per = 16;
        uint32_t vectors = n;
        if (vif.wl > vif.cl && vif.wl)
            vectors = vif.cl * (n / vif.wl) + ((n % vif.wl) < vif.cl ? n % vif.wl : vif.cl);
        vif.need = (vectors * bits_per + 31) / 32;
        gs_stats.unpacks++;
        if (!vif.need)
            vif_finish();
        return;
    }
    switch (cmd) {
    case 0x01: vif.cl = imm & 0xff; vif.wl = (imm >> 8) & 0xff; break; /* STCYCL */
    case 0x02: vif.ofst = imm & 0x3ff; vif.dbf = 0; vif.tops = vif.base; break; /* OFFSET */
    case 0x03: vif.base = imm & 0x3ff; break;                          /* BASE */
    case 0x04: vif.itops = imm & 0x3ff; break;                         /* ITOP */
    case 0x05: vif.mode = imm & 3; break;                              /* STMOD */
    case 0x14: case 0x15: vif_mscal((int)imm); break;                  /* MSCAL/MSCALF */
    case 0x17: vif_mscal(-1); break;                                   /* MSCNT */
    case 0x20: vif.need = 1; break;                                    /* STMASK */
    case 0x30: case 0x31: vif.need = 4; break;                         /* STROW/STCOL */
    case 0x4a: vif.need = (num ? num : 256) * 2; gs_stats.mpg++; break; /* MPG */
    case 0x50: case 0x51:                                               /* DIRECT/DIRECTHL */
        vif.direct = (imm ? imm : 65536) * 4;
        vif.qn = 0;
        gs_stats.direct_qw += imm ? imm : 65536;
        break;
    default: break; /* NOP, MSKPATH3, MARK, FLUSH* */
    }
}

/* ---------------------------------------------------------------------------------------------
 * DMA
 * ------------------------------------------------------------------------------------------- */
static const uint32_t *qptr(uint32_t addr, uint32_t qwc)
{
    if (addr & 0x80000000u) /* scratchpad */
        addr = 0x70000000u | (addr & 0x3ff0);
    else
        addr &= 0x01fffff0u;
    return (const uint32_t *)dotr_ptr(addr, qwc * 16);
}

static void send(int vif1, const uint32_t *q, uint32_t qwc)
{
    const char *was = wd_where;
    WD(vif1 ? "gs vif stream" : "gs gif stream");
    if (!vif1) {
        gif_feed(&path3, q, qwc);
        return;
    }
    uint32_t n = qwc * 4, i = 0;
    while (i < n) {
        if (vif.direct >= 4 && vif.qn == 0 && n - i >= 4) { /* DIRECT data: whole quadwords at once */
            uint32_t qw = (vif.direct < n - i ? vif.direct : n - i) / 4;
            gif_feed(&path2, q + i, qw);
            i += qw * 4;
            vif.direct -= qw * 4;
        } else if (vif.need && !vif.direct && !vif.got && n - i >= vif.need && ((vif.cmd >> 24) & 0x60) == 0x60) {
            /* a whole UNPACK in this packet: straight from it, without the copy into vif.buf */
            const char *was = wd_where;
            WD("vif unpack");
            vif.got = vif.need;
            vif_unpack(q + i, vif.need);
            WD(was);
            i += vif.need;
            vif.need = vif.got = 0;
        } else if (vif.need && !vif.direct) { /* command data (UNPACK, MPG, ...): bulk copy */
            uint32_t k = vif.need - vif.got < n - i ? vif.need - vif.got : n - i;
            memcpy(&vif.buf[vif.got], q + i, k * 4);
            vif.got += k;
            i += k;
            if (vif.got == vif.need)
                vif_finish();
        } else {
            vif_word(q[i++]);
        }
    }
    WD(was);
}

void gs_send(int vif1, const uint32_t *q, uint32_t qwc) { send(vif1, q, qwc); }
void gs_vif_word(uint32_t w) { vif_word(w); }

void gs_dma(uint32_t chan, uint32_t addr, uint32_t qwc)
{
    int vif1 = chan == 0x10009000u;
    gs_stats.kicks++;
    if (gs_trace)
        printf("[gst] dma chan %08x addr %08x qwc %u\n", (unsigned)chan, (unsigned)addr, (unsigned)qwc);
    if (qwc) {
        send(vif1, qptr(addr, qwc), qwc);
        return;
    }
    uint32_t tadr = addr, stack[2];
    int sp = 0;
    const char *was = wd_where;
    for (int guard = 0; guard < 1 << 20; guard++) {
        WD("gs dma chain");
        const uint32_t *tag = qptr(tadr, 1);
        uint32_t t0 = tag[0], taddr = tag[1];
        uint32_t n = t0 & 0xffff, id = (t0 >> 28) & 7;
        gs_stats.tags++;
        if (gs_trace)
            printf("[gst] dmatag %08x %08x id %u qwc %u at %08x\n", (unsigned)t0, (unsigned)taddr, (unsigned)id,
                   (unsigned)n, (unsigned)tadr);
        if (vif1) { /* TTE: the tag's upper half goes to the VIF */
            vif_word(tag[2]);
            vif_word(tag[3]);
        }
        uint32_t next = tadr + 16;
        int end = 0;
        switch (id) {
        case 0: send(vif1, qptr(taddr, n), n); end = 1; break;                 /* refe */
        case 1: send(vif1, qptr(tadr + 16, n), n); next = tadr + 16 + n * 16; break; /* cnt */
        case 2: send(vif1, qptr(tadr + 16, n), n); next = taddr; break;        /* next */
        case 3: case 4: send(vif1, qptr(taddr, n), n); break;                   /* ref/refs */
        case 5:                                                                 /* call */
            send(vif1, qptr(tadr + 16, n), n);
            if (sp < 2)
                stack[sp++] = tadr + 16 + n * 16;
            next = taddr;
            break;
        case 6:                                                                 /* ret */
            send(vif1, qptr(tadr + 16, n), n);
            if (sp)
                next = stack[--sp];
            else
                end = 1;
            break;
        default: send(vif1, qptr(tadr + 16, n), n); end = 1; break;            /* end */
        }
        if (end || ((t0 >> 31) & 1)) /* IRQ with TIE would stop too; the game sets neither mid-chain */
            break;
        tadr = next;
    }
    WD(was);
}

/* ---------------------------------------------------------------------------------------------
 * Display
 * ------------------------------------------------------------------------------------------- */
int gs_display(uint32_t *rgba, int *w, int *h)
{
    uint64_t dispfb = *(uint64_t *)dotr_ptr(0x12000090u, 8);
    if (!dispfb)
        dispfb = *(uint64_t *)dotr_ptr(0x12000070u, 8);
    uint32_t fbp = bits(dispfb, 0, 9) * 32, fbw = bits(dispfb, 9, 6), psm = bits(dispfb, 15, 5);
    if (!fbw)
        return 0;
    int width = (int)fbw * 64, height = 448;
    if (width > 640)
        width = 640;
    for (int y = 0; y < height; y++)
        for (int x = 0; x < width; x++) {
            uint32_t v = read_px(fbp, fbw, psm, (uint32_t)x, (uint32_t)y);
            if (psm == PSMCT16 || psm == PSMCT16S)
                v = expand16(v, 0x80ull << 32 | 0x80);
            rgba[y * width + x] = v | 0xff000000u;
        }
    *w = width;
    *h = height;
    return 1;
}

/* The frame buffer drawn this frame (FRAME_1, as the draw environment set it), sampled nearest
 * to dw x dh, as 0xAABBGGRR. Unlike gs_display this does not wait a frame for the swap. */
int gs_display_drawn(uint32_t *rgba, int dw, int dh)
{
    uint64_t frame = r.c[0].frame;
    uint32_t fbp = bits(frame, 0, 9) * 32, fbw = bits(frame, 16, 6), psm = bits(frame, 24, 6);
    if (!fbw)
        return 0;
    int sw = (int)fbw * 64 > 640 ? 640 : (int)fbw * 64, sh = 448;
    for (int y = 0; y < dh; y++) {
        uint32_t sy = (uint32_t)((y * sh + sh / 2) / dh);
        for (int x = 0; x < dw; x++) {
            uint32_t sx = (uint32_t)((x * sw + sw / 2) / dw);
            uint32_t v = read_px(fbp, fbw, psm, sx, sy);
            if (psm == PSMCT16 || psm == PSMCT16S)
                v = expand16(v, 0x80ull << 32 | 0x80);
            rgba[y * dw + x] = v;
        }
    }
    return 1;
}

void gs_debug(void)
{
    printf("[gs]   DISPFB1 %016llx DISPFB2 %016llx FRAME_1 %016llx XYOFF %016llx SCISSOR %016llx\n",
           (unsigned long long)*(uint64_t *)dotr_ptr(0x12000070u, 8),
           (unsigned long long)*(uint64_t *)dotr_ptr(0x12000090u, 8), (unsigned long long)r.c[0].frame,
           (unsigned long long)r.c[0].xyoffset, (unsigned long long)r.c[0].scissor);
}

void gs_init(void)
{
    memset(vram, 0, sizeof vram);
    memset(&r, 0, sizeof r);
    r.prmodecont = 1;
}
