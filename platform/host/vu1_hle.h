/* VU1 fast path: what the game's VU1 programs compute, without running their microcode.
 *
 * The game's microcode (one 16 KB image, entry 0 dispatching on VU memory word 0) has two
 * vertex programs that do nearly all the work:
 *   0x030  lit transform: per batch a GIF tag (NLOOP | EOP, PRIM, and in its unused REGS words
 *          a skinning flag and the matrix block address), then per vertex ST, normal, position
 *          (3 quadwords). A skinned batch instead has per vertex ST and a bone count, then per
 *          bone (matrix block, weight), normal, position.
 *   0x1a4  the same with a separate projection matrix (VU memory 68..71), fog from view z, and
 *          a software clipper (0x35c) for triangles that cross the guard band.
 * A matrix block (VU address A) is A+0..3, the columns of the position matrix, and A+4..6, the
 * normal's; the light (VU 63..65) is folded into the latter as the program does.
 *
 * vu1_hle_run decodes the batches of one MSCAL into vu1_mesh records: object-space vertices and
 * the per-batch constants. The GPU's vertex shader (3ds/shaders/mesh.v.pica, gs_sim.c on the Mac)
 * does the per-vertex work and the GPU's clipper replaces the program's. */
#ifndef DOTR_VU1_HLE_H
#define DOTR_VU1_HLE_H

#include <stdint.h>

struct vu1_mesh {
    uint64_t tag_lo, tag_hi; /* the batch's GIF tag as the program kicks it */
    int n;                   /* vertices */
    const float (*p)[4];     /* position (x, y, z, 1), or for skinned vertices already m-transformed */
    const float (*nrm)[4];   /* normal (xyz), or for skinned vertices already lit (lc applied) */
    const float (*st)[2];    /* texture coordinates (ITOF12), Q comes from the projection */
    /* h = m[0] p.x + m[1] p.y + m[2] p.z + m[3] p.w: GS window coordinates (offset included)
     * times w; Z in GS units. Identity for skinned batches. */
    float m[4][4];
    /* n' = lc[0] n.x + lc[1] n.y + lc[2] n.z; identity for skinned batches */
    float lc[3][4];
    /* colour = min(max(n' * a, 0) * b + amb, cmax), truncated; alpha constant */
    float a[3], b[3], amb[3], cmax[3];
    uint8_t alpha;
    /* fog = fog0 - fog1 * (frow . p), clamped to 0..fogmax (vf6.w, set by program 0x008) */
    float fog0, fog1, frow[4];
    /* the program's own clipper (0x1a4): it draws only where near . p >= 0 (view z >= VU 82.z) */
    int has_near;
    float near[4];
    /* Lazy rigid batch (vu1_hle_lazy): p, nrm and st are not filled; the vertices are still in VU
     * memory, 3 quadwords each from vaddr (ST ITOF12, normal, position as integers). A consumer
     * that converts them itself reads them there; any other calls vu1_hle_fill first. */
    int lazy;
    uint32_t vaddr;
};

/* 1: rigid batches are handed over lazy (see vu1_mesh.lazy). gs.c sets it for gs_hw. */
extern int vu1_hle_lazy;
/* Fill p, nrm and st of a lazy batch (no-op otherwise). */
void vu1_hle_fill(const struct vu1_mesh *m);

/* Decode one MSCAL at pc (0: the dispatcher) and hand each batch to draw, in kick order.
 * Returns 0 when the program is not one the fast path knows (nothing drawn). */
extern volatile int vu1_hle_models; /* test switch: 0 all, 1 none from program 0x030, 2 none */
int vu1_hle_run(int pc, void (*draw)(const struct vu1_mesh *m));

/* What the program kicks for vertex i: S, T, Q; R, G, B, A; X, Y (12.4, offset included), Z. */
struct vu1_hle_out {
    float s, t, q;
    int rgba[4];
    int32_t x, y;
    uint32_t z;
};
void vu1_hle_vertex(const struct vu1_mesh *m, int i, struct vu1_hle_out *o);

/* Check mode (Mac, DOTR_VU1_CHECK): decode before the interpreter runs, then compare what it
 * kicks with the decoded batches. */
void vu1_hle_check_begin(int pc);
void vu1_hle_check_kick(uint32_t qaddr);
void vu1_hle_check_report(void);

/* Counters: batches and vertices decoded, batches the fast path does not handle. */
extern unsigned vu1_hle_batches, vu1_hle_verts, vu1_hle_unknown;

#endif
