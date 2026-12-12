/* Internal: what the GS core (gs.c) shares with the hardware translation (gs_hw.c). */
#ifndef DOTR_GS_HW_H
#define DOTR_GS_HW_H

#include <stdint.h>

/* One drawing context's registers (GS contexts 1 and 2). */
struct ctx {
    uint64_t tex0, tex1, clamp, xyoffset, scissor, alpha, test, fba, frame, zbuf;
};

/* A kicked vertex. */
struct vtx {
    int32_t x, y;  /* 12.4 window coordinates (offset applied) */
    uint32_t z;
    uint8_t rgba[4];
    float s, t, q; /* ST and Q */
    int32_t u, v;  /* 10.4 texel coordinates */
    uint8_t fog;
};

/* Change counters for the 512 pages (8 KB) of GS local memory and for the CLUT buffer. A counter
 * moves only when a write changes the contents, so re-sending the same data keeps it. */
extern uint32_t gs_page_gen[512];
extern uint32_t gs_clut_gen;
extern const uint32_t *gs_vram_words; /* 1 M words */

/* Texel (x, y) of the texture tex0 with the current CLUT and TEXA, as 0xAABBGGRR. */
uint32_t gs_texel(uint64_t tex0, uint32_t x, uint32_t y);
int gs_clut_alpha1(uint64_t tex0);
int gs_texels(uint64_t tex0, uint32_t x0, uint32_t y0, int w, int h, uint32_t *out);
/* Hash of the CLUT entries tex0 uses (0 for a non-paletted format). */
uint64_t gs_clut_hash(uint64_t tex0);
uint64_t gs_reg_texa(void);

/* When set, primitives go here instead of the software rasterizer. kind: 0 point, 1 line,
 * 3 triangle, 6 sprite (a, b). attr: PRIM or PRMODE, as the GS uses them. */
extern void (*gs_hw_prim)(int kind, const struct vtx *a, const struct vtx *b, const struct vtx *c,
                          const struct ctx *cx, uint64_t attr);

/* VU1 batches (vu1_hle.c) for the GPU's vertex shader; set by gs_hw_init. */
struct vu1_mesh;
/* Deferred uploads: gs.c names a page's contents with an id (its texture-cache identity) without
 * writing it, and gs_hw.c asks for the real contents before hashing a page. */
void gs_hw_page_id(unsigned page, uint64_t id);
void gs_page_need(unsigned page);
/* The model cache: where the quadwords a, a+3, ... a+3(n-1) of VU1 memory came from (one plain
 * UNPACK from main RAM), and whether that memory is unwritten since a dirty epoch. */
struct gs_vu_src { const uint8_t *src; uint32_t bytes, fmt; };
int gs_vu_lane(uint32_t a, int n, struct gs_vu_src *o);
uint32_t gs_dirty_epoch_now(void);
int gs_src_unwritten(const void *src, uint32_t bytes, uint32_t since);
extern void (*gs_hw_mesh)(const struct vu1_mesh *m, const struct ctx *cx, uint64_t attr);

#endif
