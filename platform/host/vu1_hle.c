/* VU1 fast path: decode the game's VU1 batches (see vu1_hle.h). Each function names the
 * microcode it stands for; tools/vu_disasm.py on the micro memory shows the originals. */
#include "vu1_hle.h"
#include "vu1.h"
#define WD_RENDER
#include "watchdog.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

unsigned vu1_hle_batches, vu1_hle_verts, vu1_hle_unknown;
unsigned long long vu1_hle_skin_verts, vu1_hle_skin_bones, vu1_hle_skin_batches;
unsigned long long vu1_hle_skin_ticks, vu1_hle_skin_loads; /* CPU ticks in skinned(), matrix block loads there */
#ifdef __3DS__
#include <3ds.h>
__attribute__((unused)) static inline unsigned long long ticks(void) { return svcGetSystemTick(); }
#else
#include <time.h>
__attribute__((unused)) static inline unsigned long long ticks(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec;
}
#endif

#define MAXV 1024
static float vp[MAXV][4], vn[MAXV][4], vst[MAXV][2];

/* The VU registers that outlive a batch: a header whose matrix address is 0x7fff keeps them. */
static struct {
    float cols[4][4]; /* vf24..vf27: position matrix columns */
    float lc[3][4];   /* vf28..vf30: light times normal matrix */
    float m2[4][4];   /* vf16..vf19: projection (program 0x1a4) */
} R;

static inline const int32_t *qi(uint32_t a) { return (const int32_t *)(vu1_mem + ((a & 0x3ffu) << 4)); }
static inline const float *qf(uint32_t a) { return (const float *)(vu1_mem + ((a & 0x3ffu) << 4)); }

static int ftoi(float f) /* FTOI0: truncate, saturating */
{
    if (!(f > -2147483648.0f))
        return f != f ? 0 : INT32_MIN;
    if (f >= 2147483648.0f)
        return INT32_MAX;
    return (int)f;
}

/* LQ vf24..vf30 from a matrix block, the normal columns multiplied by the light (VU 63..65):
 * MULAx ACC, vf2, vf28; MADDAy ACC, vf3, vf28; MADDz vf28, vf4, vf28. */
static void load_block(uint32_t a, int with_m2)
{
    const float *l0 = qf(63), *l1 = qf(64), *l2 = qf(65);
    for (int i = 0; i < 4; i++)
        memcpy(R.cols[i], qf(a + i), 16);
    for (int i = 0; i < 3; i++) {
        const float *n = qf(a + 4 + i);
        for (int c = 0; c < 3; c++)
            R.lc[i][c] = (l0[c] * n[0] + l1[c] * n[1]) + l2[c] * n[2];
        R.lc[i][3] = n[3];
    }
    if (with_m2) /* LQ vf16..vf19, 68..71(vi0) */
        for (int i = 0; i < 4; i++)
            memcpy(R.m2[i], qf(68 + i), 16);
}

static void constants(struct vu1_mesh *m)
{
    const float *k21 = qf(60), *k22 = qf(61), *k23 = qf(62), *k83 = qf(83);
    for (int c = 0; c < 3; c++) {
        m->amb[c] = k21[c];  /* vf21.xyz */
        m->cmax[c] = k23[c]; /* vf23.xyz */
    }
    m->alpha = (uint8_t)ftoi(k22[3]); /* FTOI0.w vf10, vf22 */
    m->fog0 = k83[3];                 /* vf23.w */
    m->fog1 = k83[2];                 /* vf21.w */
}

static void identity(float (*a)[4], int n)
{
    for (int i = 0; i < n; i++)
        for (int c = 0; c < 4; c++)
            a[i][c] = i == c ? 1.0f : 0.0f;
}

/* ITOF12 texture coordinates, ITOF0 normal and position, from the 3-quadword vertex at a. */
static void rigid_vertex(uint32_t a, int i)
{
    const int32_t *q0 = qi(a), *q1 = qi(a + 1), *q2 = qi(a + 2);
    vst[i][0] = (float)q0[0] * (1.0f / 4096.0f);
    vst[i][1] = (float)q0[1] * (1.0f / 4096.0f);
    for (int c = 0; c < 3; c++) {
        vn[i][c] = (float)q1[c];
        vp[i][c] = (float)q2[c];
    }
    vn[i][3] = 0.0f;
    vp[i][3] = 1.0f;
}

int vu1_hle_lazy = 1;
volatile int vu1_hle_models = 0; /* test switch: 0 all models, 1 none from program 0x030 (board, monsters), 2 none */ /* gs_hw.c converts rigid batches itself */

void vu1_hle_fill(const struct vu1_mesh *m)
{
    if (!m->lazy)
        return;
    for (int i = 0; i < m->n; i++)
        rigid_vertex(m->vaddr + 3u * (uint32_t)i, i);
    ((struct vu1_mesh *)m)->lazy = 0;
}

static void header(struct vu1_mesh *m, uint32_t a)
{
    m->has_near = 0;
    m->lazy = 0;
    m->vaddr = 0;
    const uint32_t *h = (const uint32_t *)qi(a);
    m->tag_lo = (uint64_t)h[0] | (uint64_t)h[1] << 32;
    m->tag_hi = (uint64_t)h[2] | (uint64_t)h[3] << 32;
    m->n = (int)(h[0] & 0x7fff);
    if (m->n > MAXV)
        m->n = MAXV;
    m->p = (const float (*)[4])vp;
    m->nrm = (const float (*)[4])vn;
    m->st = (const float (*)[2])vst;
    constants(m);
}

/* Program 0x030, skinned batch (0x09d): per vertex (s, t, bones), then per bone (matrix block,
 * weight), normal, position. Sums w * (M p) and w * (L N n) over the bones; the colour is then
 * min(max(n, 0) * vf22 + vf21, vf23) and Q = 1 / sum.w. */
static uint32_t skinned(struct vu1_mesh *m, uint32_t a)
{
#ifdef DOTR_TIME
    unsigned long long t0 = ticks();
#endif
    const float *k22 = qf(61);
    uint32_t cached = 0x7fff; /* vi9 */
    struct { uint32_t blk; float cols[4][4], lc[3][4]; } bc[8];
    int nbc = 0;
    const float (*cols)[4] = R.cols, (*lc)[4] = R.lc; /* the current block's (vf24..vf30) */
    unsigned long long nb = 0;
    for (int i = 0; i < m->n; i++) {
        const int32_t *q0 = qi(a);
        vst[i][0] = (float)q0[0] * (1.0f / 4096.0f);
        vst[i][1] = (float)q0[1] * (1.0f / 4096.0f);
        int bones = (int16_t)(q0[2] & 0xffff);
        a++;
        float ps[4] = {0, 0, 0, 0}, ns[4] = {0, 0, 0, 0};
        do {
            const int32_t *qb = qi(a), *qn = qi(a + 1), *qp = qi(a + 2);
            uint32_t blk = (uint32_t)qb[0] & 0xffff;
            if (blk != cached) {
                /* bones alternate between a few matrix blocks: keep each one's lit matrices
                 * (VU memory does not change during the batch) */
                int e = 0;
                while (e < nbc && bc[e].blk != blk)
                    e++;
                if (e == nbc) {
                    load_block(blk, 0);
                    vu1_hle_skin_loads++;
                    if (nbc == 8) /* full: reuse the last entry */
                        e = nbc = 7;
                    bc[e].blk = blk;
                    memcpy(bc[e].cols, R.cols, sizeof R.cols);
                    memcpy(bc[e].lc, R.lc, sizeof R.lc);
                    nbc++;
                }
                cols = bc[e].cols;
                lc = bc[e].lc;
                cached = blk;
            }
            float w = (float)qb[1] * (1.0f / 4096.0f);
            float n[3] = {(float)qn[0], (float)qn[1], (float)qn[2]};
            float p[3] = {(float)qp[0], (float)qp[1], (float)qp[2]};
            for (int c = 0; c < 4; c++) {
                float hp = ((cols[0][c] * p[0] + cols[1][c] * p[1]) + cols[2][c] * p[2]) + cols[3][c];
                ps[c] = hp * w + ps[c];
                if (c < 3) {
                    float hn = (lc[0][c] * n[0] + lc[1][c] * n[1]) + lc[2][c] * n[2];
                    ns[c] = hn * w + ns[c];
                }
            }
            a += 3;
            nb++;
        } while (--bones > 0);
        memcpy(vp[i], ps, sizeof ps);
        memcpy(vn[i], ns, sizeof ns);
    }
    if (cols != R.cols) { /* the registers keep the last block, as the program leaves them */
        memcpy(R.cols, cols, sizeof R.cols);
        memcpy(R.lc, lc, sizeof R.lc);
    }
    vu1_hle_skin_bones += nb;
    vu1_hle_skin_batches++;
    vu1_hle_skin_verts += (unsigned)m->n;
    identity(m->m, 4);
    identity(m->lc, 3);
    for (int c = 0; c < 3; c++) {
        m->a[c] = 1.0f;
        m->b[c] = k22[c];
    }
    m->frow[0] = m->frow[1] = m->frow[2] = 0.0f;
    m->frow[3] = 1.0f; /* fog from sum.w */
#ifdef DOTR_TIME
    vu1_hle_skin_ticks += ticks() - t0;
#endif
    return a;
}

/* Program 0x030 (and its skinned batches). Rigid: h = M p, colour = min(max(n' * vf22, 0) +
 * vf21, vf23), fog from h.w. */
static void run_030(uint32_t a, void (*draw)(const struct vu1_mesh *))
{
    for (int guard = 0; guard < 256; guard++) {
        struct vu1_mesh m;
        header(&m, a);
        const uint32_t *h = (const uint32_t *)qi(a);
        int last = (h[0] >> 15) & 1, skin = (int16_t)(h[2] & 0xffff) < 0;
        uint32_t blk = h[3] & 0xffff;
        a++;
        if (skin) {
            WD("vu1 skin");
            a = skinned(&m, a);
            WD("vu1 decode");
        } else {
            if (blk != 0x7fff)
                load_block(blk, 1);
            m.lazy = 1;
            m.vaddr = a;
            if (!vu1_hle_lazy)
                vu1_hle_fill(&m);
            a += 3u * (uint32_t)m.n;
            const float *k22 = qf(61);
            memcpy(m.m, R.cols, sizeof m.m);
            memcpy(m.lc, R.lc, sizeof m.lc);
            for (int c = 0; c < 3; c++) {
                m.a[c] = k22[c];
                m.b[c] = 1.0f;
            }
            for (int i = 0; i < 4; i++)
                m.frow[i] = R.cols[i][3];
        }
        vu1_hle_batches++;
        vu1_hle_verts += (unsigned)m.n;
        draw(&m);
        if (last)
            break;
    }
}

/* Program 0x1a4: v = M p (view space), h = P v (P: VU 68..71), colour = min(max(n', 0) * vf22 +
 * vf21, vf23), fog from v.z. Its clipper (0x35c) is the GPU's job here. */
static int run_1a4(uint32_t a, void (*draw)(const struct vu1_mesh *))
{
    for (int guard = 0; guard < 256; guard++) {
        struct vu1_mesh m;
        header(&m, a);
        const uint32_t *h = (const uint32_t *)qi(a);
        int last = (h[0] >> 15) & 1;
        if ((int16_t)(h[2] & 0xffff) < 0) { /* 0x211: not seen in play yet */
            vu1_hle_unknown++;
            return 0;
        }
        uint32_t blk = h[3] & 0xffff;
        a++;
        if (blk != 0x7fff)
            load_block(blk, 1);
        m.lazy = 1;
        m.vaddr = a;
        if (!vu1_hle_lazy)
            vu1_hle_fill(&m);
        a += 3u * (uint32_t)m.n;
        const float *k22 = qf(61);
        for (int i = 0; i < 4; i++) /* compose: column i of P M */
            for (int c = 0; c < 4; c++)
                m.m[i][c] = ((R.m2[0][c] * R.cols[i][0] + R.m2[1][c] * R.cols[i][1]) + R.m2[2][c] * R.cols[i][2]) +
                            R.m2[3][c] * R.cols[i][3];
        memcpy(m.lc, R.lc, sizeof m.lc);
        for (int c = 0; c < 3; c++) {
            m.a[c] = 1.0f;
            m.b[c] = k22[c];
        }
        for (int i = 0; i < 4; i++) {
            m.frow[i] = R.cols[i][2];
            m.near[i] = R.cols[i][2];
        }
        /* the near plane: view z >= VU 82.z (SUB.z vf31, vf2, vf1; FSAND vi2, 0x20002 flags a vertex
         * in front of it); the program's other tests are guard bands, which the GPU clips itself */
        m.near[3] -= qf(82)[2];
        m.has_near = 1;
        vu1_hle_batches++;
        vu1_hle_verts += (unsigned)m.n;
        draw(&m);
        if (last)
            break;
    }
    return 1;
}

int vu1_hle_run(int pc, void (*draw)(const struct vu1_mesh *m))
{
    if (pc < 0) {
        vu1_hle_unknown++;
        return 0;
    }
    if (pc == 0) /* the dispatcher: ILW.x vi1, 0(vi0); JR vi1; XTOP vi15 */
        pc = qi(0)[0] & 0xffff;
    switch (pc) {
    case 0x008: /* one-off setup at boot (fog limit, clip constants) */
        return 1;
    case 0x030:
        if (vu1_hle_models == 1)
            return 1;
        run_030(vu1_top, draw);
        return 1;
    case 0x1a4:
        return run_1a4(vu1_top, draw);
    default:
        vu1_hle_unknown++;
        return 0;
    }
}

void vu1_hle_vertex(const struct vu1_mesh *m, int i, struct vu1_hle_out *o)
{
    const float *p = m->p[i], *n = m->nrm[i];
    float h[4], c[3];
    for (int k = 0; k < 4; k++)
        h[k] = ((m->m[0][k] * p[0] + m->m[1][k] * p[1]) + m->m[2][k] * p[2]) + m->m[3][k] * p[3];
    for (int k = 0; k < 3; k++) {
        float l = (m->lc[0][k] * n[0] + m->lc[1][k] * n[1]) + m->lc[2][k] * n[2];
        l *= m->a[k];
        if (l < 0.0f)
            l = 0.0f;
        l = l * m->b[k] + m->amb[k];
        c[k] = l < m->cmax[k] ? l : m->cmax[k];
        o->rgba[k] = ftoi(c[k]);
    }
    o->rgba[3] = m->alpha;
    float q = 1.0f / h[3];
    o->s = m->st[i][0] * q;
    o->t = m->st[i][1] * q;
    o->q = q;
    o->x = ftoi(h[0] * q * 16.0f);
    o->y = ftoi(h[1] * q * 16.0f);
    o->z = (uint32_t)ftoi(h[2] * q * 16.0f) >> 4;
}

/* ---- check mode ---- */

#define CHK_MAXB 512
#define CHK_MAXV 16384
static struct { uint64_t lo, hi; int n, first; } chk_b[CHK_MAXB];
static struct vu1_hle_out chk_v[CHK_MAXV];
static int chk_nb, chk_nv, chk_next, chk_pc;
static unsigned long long chk_qbad_by_pc[2], chk_qbad_by_idx[4];
static unsigned long long chk_verts, chk_adc, chk_tags, chk_badtag, chk_bad[5];
static int chk_printed;

static void chk_collect(const struct vu1_mesh *m)
{
    if (chk_nb >= CHK_MAXB || chk_nv + m->n > CHK_MAXV)
        return;
    chk_b[chk_nb].lo = m->tag_lo;
    chk_b[chk_nb].hi = m->tag_hi;
    chk_b[chk_nb].n = m->n;
    chk_b[chk_nb].first = chk_nv;
    chk_nb++;
    for (int i = 0; i < m->n; i++)
        vu1_hle_vertex(m, i, &chk_v[chk_nv++]);
}

void vu1_hle_check_begin(int pc)
{
    chk_nb = chk_nv = chk_next = 0;
    chk_pc = pc == 0 ? (qi(0)[0] & 0xffff) : pc;
    int lazy = vu1_hle_lazy;
    vu1_hle_lazy = 0;
    vu1_hle_run(pc, chk_collect);
    vu1_hle_lazy = lazy;
}

static int fclose_(float a, float b)
{
    float d = fabsf(a - b), s = fmaxf(fabsf(a), fabsf(b));
    return d <= s * 2e-5f + 1e-6f;
}

void vu1_hle_check_kick(uint32_t a)
{
    while (chk_next < chk_nb) {
        const uint32_t *t = (const uint32_t *)qi(a);
        uint64_t lo = (uint64_t)t[0] | (uint64_t)t[1] << 32, hi = (uint64_t)t[2] | (uint64_t)t[3] << 32;
        int bi = chk_next++;
        chk_tags++;
        if (lo != chk_b[bi].lo || hi != chk_b[bi].hi) {
            chk_badtag++;
            if (chk_printed++ < 10)
                printf("[vu1 check] batch %d: tag %016llx %016llx, decoded %016llx %016llx\n", bi,
                       (unsigned long long)hi, (unsigned long long)lo, (unsigned long long)chk_b[bi].hi,
                       (unsigned long long)chk_b[bi].lo);
            chk_next = chk_nb;
            return;
        }
        for (int i = 0; i < chk_b[bi].n; i++) {
            const uint32_t *stq = (const uint32_t *)qi(a + 1 + 3u * (uint32_t)i);
            const uint32_t *col = (const uint32_t *)qi(a + 2 + 3u * (uint32_t)i);
            const uint32_t *xyz = (const uint32_t *)qi(a + 3 + 3u * (uint32_t)i);
            const struct vu1_hle_out *e = &chk_v[chk_b[bi].first + i];
            chk_verts++;
            if ((xyz[3] >> 15) & 1) { /* ADC: the program's clipper redraws it */
                chk_adc++;
                continue;
            }
            float s, tt, q;
            memcpy(&s, &stq[0], 4);
            memcpy(&tt, &stq[1], 4);
            memcpy(&q, &stq[2], 4);
            int bad = 0;
            int dx = (int16_t)((xyz[0] & 0xffff) - ((uint32_t)e->x & 0xffff));
            int dy = (int16_t)((xyz[1] & 0xffff) - ((uint32_t)e->y & 0xffff));
            uint32_t z = (xyz[2] >> 4) & 0xffffff, ez = e->z & 0xffffff;
            double dz = fabs((double)z - (double)ez);
            if (dx < -1 || dx > 1 || dy < -1 || dy > 1)
                bad |= 1, chk_bad[0]++;
            if (dz > 2.0 + (double)ez * 2e-6)
                bad |= 2, chk_bad[1]++;
            if (!fclose_(s, e->s) || !fclose_(tt, e->t) || !fclose_(q, e->q))
                bad |= 4, chk_bad[2]++, chk_qbad_by_pc[chk_pc == 0x1a4]++, chk_qbad_by_idx[i < 3 ? i : 3]++;
            for (int k = 0; k < 4; k++)
                if (abs((int)(col[k] & 0xff) - (e->rgba[k] & 0xff)) > 1) {
                    bad |= 8, chk_bad[3]++;
                    break;
                }
            if (bad && chk_printed++ < 20)
                printf("[vu1 check] run %u batch %d vertex %d (bad %x): xy %d,%d z %u stq %g %g %g rgba %u %u %u %u | "
                       "decoded xy %d,%d z %u stq %g %g %g rgba %d %d %d %d\n",
                       vu1_programs, bi, i, bad, (int)(xyz[0] & 0xffff), (int)(xyz[1] & 0xffff), (unsigned)z, s, tt,
                       q, (unsigned)(col[0] & 0xff), (unsigned)(col[1] & 0xff), (unsigned)(col[2] & 0xff),
                       (unsigned)(col[3] & 0xff), (int)(e->x & 0xffff), (int)(e->y & 0xffff), (unsigned)ez, e->s,
                       e->t, e->q, e->rgba[0], e->rgba[1], e->rgba[2], e->rgba[3]);
        }
        a += 1 + 3u * (uint32_t)chk_b[bi].n;
        if ((t[0] >> 15) & 1)
            break;
    }
}

void vu1_hle_check_report(void)
{
    printf("[vu1 check] stq differs: program 0x30 %llu, 0x1a4 %llu; at vertex 0 %llu, 1 %llu, 2 %llu, later %llu\n",
           chk_qbad_by_pc[0], chk_qbad_by_pc[1], chk_qbad_by_idx[0], chk_qbad_by_idx[1], chk_qbad_by_idx[2],
           chk_qbad_by_idx[3]);
    printf("[vu1 check] %llu batches (%llu tags differ), %llu vertices (%llu ADC, not compared); "
           "differ: xy %llu, z %llu, stq %llu, rgba %llu; %u not decoded\n",
           chk_tags, chk_badtag, chk_verts, chk_adc, chk_bad[0], chk_bad[1], chk_bad[2], chk_bad[3],
           vu1_hle_unknown);
}
