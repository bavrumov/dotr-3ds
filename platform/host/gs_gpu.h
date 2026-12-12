/* GS -> GPU translation (gs_hw.c) and the backends it draws with: citro3D on the 3DS (gs_c3d.c),
 * and on macOS a small software model of the same pipeline (gs_sim.c) to check the translation
 * against the reference GS before it goes to the console.
 *
 * Output is the 3DS top screen, 400 x 240; the PS2's 640 x 448 frame is scaled to it. */
#ifndef DOTR_GS_GPU_H
#define DOTR_GS_GPU_H

#include <stdint.h>

#define GPU_W 400
#define GPU_H 240

/* x, y: screen pixels; z: depth 0..1 (larger is nearer, as GS Z); w: 1/Q (1 without perspective).
 * s, t: texture coordinates 0..1 over the texture, already divided by Q. rgba: colour, alpha
 * scaled so 255 = the GS's 0x80 (1.0). */
struct gpu_vertex {
    float x, y, z, w;
    float s, t;
    uint8_t rgba[4];
};

enum { GPU_COMB_COLOR, GPU_COMB_MODULATE, GPU_COMB_MODULATE_RGB, GPU_COMB_DECAL, GPU_COMB_DECAL_RGB };
enum { GPU_F_ZERO, GPU_F_ONE, GPU_F_SRC_ALPHA, GPU_F_ONE_MINUS_SRC_ALPHA, GPU_F_DST_ALPHA,
       GPU_F_ONE_MINUS_DST_ALPHA, GPU_F_CONST_ALPHA, GPU_F_ONE_MINUS_CONST_ALPHA };
enum { GPU_EQ_ADD, GPU_EQ_SUB /* src - dst */, GPU_EQ_RSUB /* dst - src */ };
enum { GPU_T_NEVER, GPU_T_ALWAYS, GPU_T_EQUAL, GPU_T_NOTEQUAL, GPU_T_LESS, GPU_T_LEQUAL, GPU_T_GREATER,
       GPU_T_GEQUAL };
enum { GPU_FMT_RGBA8, GPU_FMT_RGBA5551 };

/* Everything a batch of triangles is drawn with; compared with memcmp, so no padding. */
struct gpu_state {
    void *tex;
    uint8_t comb, mag_linear, wrap_s, wrap_t; /* wrap: 0 clamp, 1 repeat */
    uint8_t blend, eq, src, dst;
    uint8_t const_alpha, afunc, aref, zfunc; /* afunc GPU_T_ALWAYS: no alpha test */
    uint8_t zwrite, cwrite; /* cwrite: colour channels written, 1 R 2 G 4 B 8 A (the PICA's mask) */
    uint8_t aover; /* blending writes alpha As + Ad (1 - As) rather than As (see gs_hw.c's map_state) */
    uint8_t pad;
};

/* 3D meshes (VU1 batches decoded by vu1_hle.c): object-space vertices that the GPU's vertex
 * shader transforms, lights and clips (3ds/shaders/mesh.v.pica; gs_sim.c's mesh_shade is the
 * same arithmetic). */
struct gpu_mesh_vertex {
    float p[4];  /* position (w = 1, or a skinned vertex's already projected position) */
    float n[3];  /* normal */
    float st[2]; /* texture coordinates (S/Q, T/Q of the GS) */
};

/* Per-draw constants (shader uniforms). Output position: x = pos[0] . p, y = pos[1] . p,
 * w = pos[3] . p (the top screen's rotated clip space), z = -depth * w with
 * depth = 1 - log2(1 + max(pos[2] . p / w, 0)) * misc[0], as gs_hw.c's zmap gives 2D vertices
 * (pos[2] . p / w is the GS Z's distance below the buffer's maximum).
 * Colour: n' = light . n; rgb = floor(min(max(n' * ka, 0) * kb + amb, cmax)) * misc[2]; a = misc[1].
 * Texture: s' = s * tex[0] + tex[1], t' = t * tex[2] + tex[3]. */
struct gpu_mesh_unif {
    float pos[4][4];
    float light[3][4];
    float ka[4], kb[4], amb[4], cmax[4];
    float tex[4];
    float misc[4];
};

enum { GPU_PRIM_TRIANGLES, GPU_PRIM_STRIP, GPU_PRIM_FAN };

struct gpu_backend {
    /* A w x h texture (powers of two, 8..1024); NULL when out of memory. */
    void *(*tex_create)(int w, int h, int fmt);
    /* Rows y0 .. y0+7 (an 8-row strip) as 0xAABBGGRR, w per row; then tex_done once. */
    void (*tex_strip)(void *tex, int y0, const uint32_t *rgba);
    void (*tex_done)(void *tex);
    void (*tex_delete)(void *tex);
    struct gpu_vertex *(*vbo)(int *cap);
    void (*draw)(const struct gpu_state *st, int first, int count);
    void (*frame_begin)(void);
    void (*frame_end)(void);
    /* Run every draw issued so far and wait for it, so the textures they used can be freed. */
    void (*sync)(void);
    /* 3D meshes: their own vertex buffer (per frame, like vbo) and draw */
    struct gpu_mesh_vertex *(*mesh_vbo)(int *cap);
    void (*mesh_draw)(const struct gpu_state *st, const struct gpu_mesh_unif *u, int prim, int first, int count);
    /* Render-to-texture: an off-screen GPU_W x GPU_H target (NULL if there is none), drawn on like
     * the screen once bound, and sampled as gpu_state.tex. Bound NULL is the screen; frame_begin
     * binds the screen. rt_coord gives the s, t (as 2D vertices carry them) of the texel under
     * screen pixel x, y. */
    void *(*rt_create)(void);
    void (*rt_bind)(void *rt);
    void (*rt_coord)(const void *rt, float x, float y, float *s, float *t);
};

/* Route the GS's primitives to be (gs_hw_prim). */
void gs_hw_init(const struct gpu_backend *be);
/* End of a game frame: draw what is batched, show it, start the next. */
void gs_hw_frame(void);

struct gs_hw_stats {
    unsigned batches, verts, dropped, offscreen, fog, rtt_skipped;
    unsigned restarts; /* vertex buffers full mid-frame: GPU synced and the buffers started over */
    unsigned rt_draws, rt_reads, rt_switches; /* draws into off-screen targets, draws sampling them, target changes */
    unsigned meshes, mesh_verts, mesh_other; /* 3D mesh draws, their vertices, meshes not drawn (kind) */
    unsigned mesh_state_reused; /* VU1 batches that reused the previous batch's state (hw_mesh) */
    unsigned mesh_bad; /* mesh triangles dropped for a non-finite position (they can wedge the PICA) */
    unsigned tex_hits, tex_rehash, tex_new, tex_evict, tex_fail, texels;
    unsigned tex_live, tex_bytes, frame_tex_max; /* bytes; most drawn with in one frame */
    unsigned syncs;
    uint64_t decode_us, hash_us, tile_us, flush_us; /* decode_us includes tiling and the cache flush */
};
extern unsigned gs_hw_mesh_clipped; /* mesh triangles cut at the near plane or w = 0 */
extern struct gs_hw_stats gs_hw_stats;
void gs_hw_set_tex_budget(unsigned bytes); /* texture cache size (default 5 MB) */
void gs_hw_set_half(int min_side); /* textures this size or larger kept at half size (0: never) */

#ifdef __3DS__
const struct gpu_backend *gs_c3d_backend(void);
#else
const struct gpu_backend *gs_sim_backend(void);
/* The simulated top screen as 0xAABBGGRR, GPU_W x GPU_H. */
const uint32_t *gs_sim_pixels(void);
#endif

#endif
