/* VU1 interpreter: see vu1.h. Encodings and semantics follow the VU User's Manual (instruction
 * pairs: lower word at +0, upper word at +4; upper bits 31-27 are the I, E, M, D, T flags).
 *
 * Pipeline model, as far as microcode can observe it:
 *  - VF results are applied at once; a reader of a register still in the FMAC pipeline (4 cycles)
 *    stalls on real hardware, so it sees the new value either way. The stalls are counted, since
 *    they move the cycle at which Q, P and the flags become visible.
 *  - Q (DIV 7, SQRT 7, RSQRT 13 cycles) and P (EFU): a reader waits for a result in flight
 *    (checked against PCSX2 output); WAITQ / WAITP wait explicitly.
 *  - MAC, status and clip flags become visible 4 cycles after the instruction that sets them.
 *  - Within a pair both halves read their sources first; if both write the same VF register the
 *    upper result wins.
 *  - Branches and the E-bit have one delay slot. */
#include "vu1.h"

#include <fenv.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __clang__
#pragma STDC FP_CONTRACT OFF /* MADD rounds the product, then the sum, like the VU */
#endif

uint8_t vu1_mem[VU1_MEM_SIZE] __attribute__((aligned(16)));
uint8_t vu1_micro[VU1_MICRO_SIZE] __attribute__((aligned(16)));
uint32_t vu1_top, vu1_itop;
unsigned vu1_programs, vu1_pairs;
int vu1_trace;

#define MEMQ(a) ((uint32_t *)(vu1_mem + (((a) & 0x3ffu) << 4)))

static struct {
    uint32_t vf[32][4];
    uint32_t acc[4];
    uint16_t vi[16];
    uint32_t i;
    uint32_t q, q_next;
    uint64_t q_ready;
    int q_div_in_pair; /* the lower half of this pair started a DIV: its upper reads the older Q */
    uint32_t p, p_next;
    uint64_t p_ready;
    uint32_t mac, status, clip; /* visible values */
    uint64_t cycle;
    uint64_t ready[32][4]; /* cycle from which each component of a VF register can be read */
    int pc;
} vu = {.vf = {{0, 0, 0, 0x3f800000u}}};

/* Flag writes in flight (visible from .at on). */
#define FLAGQ 16
static struct fw {
    uint64_t at;
    uint8_t kind; /* 0: MAC + status (from an FMAC op), 1: clip */
    uint32_t mac, stat, clip;
} flagq[FLAGQ];
static int flag_head, flag_n;

static void flags_commit(void)
{
    while (flag_n && flagq[flag_head].at <= vu.cycle) {
        const struct fw *f = &flagq[flag_head];
        if (f->kind == 0) {
            vu.mac = f->mac;
            vu.status = (vu.status & ~0x0fu) | f->stat | (f->stat << 6);
        } else {
            vu.clip = f->clip;
        }
        flag_head = (flag_head + 1) % FLAGQ;
        flag_n--;
    }
}

static void flags_push(int kind, uint32_t mac, uint32_t stat, uint32_t clip)
{
    flags_commit();
    if (flag_n == FLAGQ) { /* deeper than the pipeline can be: retire the oldest now */
        if (flagq[flag_head].at > vu.cycle) /* never backwards: Q and P timing read the cycle */
            vu.cycle = flagq[flag_head].at;
        flags_commit();
    }
    struct fw *f = &flagq[(flag_head + flag_n) % FLAGQ];
    f->at = vu.cycle + 4;
    f->kind = (uint8_t)kind;
    f->mac = mac;
    f->stat = stat;
    f->clip = clip;
    flag_n++;
}

/* The clip flag as the next CLIP sees it: the newest value, in flight or not. */
static uint32_t clip_latest(void)
{
    for (int k = flag_n - 1; k >= 0; k--) {
        const struct fw *f = &flagq[(flag_head + k) % FLAGQ];
        if (f->kind == 1)
            return f->clip;
    }
    return vu.clip;
}

/* Q is interlocked for its readers: an upper instruction that reads Q while a DIV / SQRT / RSQRT
 * is in flight waits for it (checked against PCSX2: without the wait, the first vertex of many
 * triangle strips takes the previous vertex's 1/w). A newer DIV only replaces Q when it finishes. */
static void q_wait(void)
{
    if (vu.q_div_in_pair)
        return;
    if (vu.q_ready > vu.cycle)
        vu.cycle = vu.q_ready;
}

static void q_commit(void)
{
    if (vu.q_ready && vu.cycle >= vu.q_ready) {
        vu.q = vu.q_next;
        vu.q_ready = 0;
    }
}

static void p_commit(void)
{
    if (vu.p_ready && vu.cycle >= vu.p_ready) {
        vu.p = vu.p_next;
        vu.p_ready = 0;
    }
}

static void stall_on(int r)
{
    (void)r; /* stalls are applied per pair, before either half runs: see pair_stall */
}

/* VF register r was written in fields dest (bit 3 = x) this cycle: readable 4 cycles later. */
static void wrote(int r, uint32_t dest)
{
    if (r > 0)
        for (int c = 0; c < 4; c++)
            if ((dest >> (3 - c)) & 1)
                vu.ready[r][c] = vu.cycle + 4;
}

/* Wait until fields mask (bit 3 = x) of VF register r can be read. */
static void need(uint32_t r, uint32_t mask)
{
    if (!r)
        return;
    for (int c = 0; c < 4; c++)
        if ((mask >> (3 - c)) & 1 && vu.ready[r][c] > vu.cycle)
            vu.cycle = vu.ready[r][c];
}

#define FX(c) (8u >> (c)) /* field mask of component c */

/* The FMAC interlock: the whole pair waits for the VF fields either half reads. */
static void pair_stall(uint32_t l, uint32_t u, int ibit)
{
    uint32_t dest = (u >> 21) & 15, ft = (u >> 16) & 31, fs = (u >> 11) & 31, f = u & 0x3f;
    if (f < 0x3c) {
        if (f < 0x1c) {
            need(fs, dest);
            need(ft, FX(f & 3));
        } else if (f < 0x28) {
            need(fs, dest);
        } else if (f == 0x2e) {
            need(fs, 0xe);
            need(ft, 0xe);
        } else {
            need(fs, dest);
            need(ft, dest);
        }
    } else {
        uint32_t idx = ((u >> 6) & 0x1f) << 2 | (u & 3);
        if (idx < 0x10 || (idx >= 0x18 && idx < 0x1c)) {
            need(fs, dest);
            need(ft, FX(idx & 3));
        } else if (idx == 0x1f) {
            need(fs, 0xe);
            need(ft, 0x1);
        } else if (idx == 0x2e) {
            need(fs, 0xe);
            need(ft, 0xe);
        } else if (idx < 0x28 && idx != 0x2f) {
            need(fs, dest); /* ITOF FTOI ABS and the q / i forms read fs only */
        } else if (idx < 0x2f) {
            need(fs, dest);
            need(ft, dest);
        }
    }
    if (ibit)
        return;
    uint32_t op = l >> 25, ldest = (l >> 21) & 15, it = (l >> 16) & 31, is = (l >> 11) & 31;
    if (op == 0x01) { /* SQ */
        need(is, ldest);
    } else if (op == 0x40 && (l & 0x3c) == 0x3c) {
        uint32_t idx = ((l >> 6) & 0x1f) << 2 | (l & 3);
        uint32_t fsf = (l >> 21) & 3, ftf = (l >> 23) & 3;
        switch (idx) {
        case 0x30: case 0x35: case 0x37: need(is, ldest); break;                 /* MOVE SQI SQD */
        case 0x31: need(is, ((ldest << 1) | (ldest >> 3)) & 15); break;          /* MR32: x <- y ... */
        case 0x38: case 0x3a: need(is, FX(fsf)); need(it, FX(ftf)); break;      /* DIV RSQRT */
        case 0x39: need(it, FX(ftf)); break;                                      /* SQRT */
        case 0x3c: need(is, FX(fsf)); break;                                      /* MTIR */
        case 0x70: case 0x71: case 0x72: case 0x73: case 0x76: need(is, 0xe); break; /* ESADD.. ESUM */
        case 0x78: case 0x79: case 0x7a: need(is, FX(fsf)); break;                /* ESQRT ERSQRT ERCPR */
        default: break;
        }
    }
}

/* ---- PS2 floats --------------------------------------------------------------------------- */
static inline float F(uint32_t u)
{
    uint32_t e = u & 0x7f800000u;
    if (e == 0)
        u &= 0x80000000u;
    else if (e == 0x7f800000u)
        u = (u & 0x80000000u) | 0x7f7fffffu;
    float f;
    memcpy(&f, &u, 4);
    return f;
}

static inline uint32_t bitsof(float f)
{
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}

/* A result for component c (0 = x): clamped to the PS2 range; flags into *mac. */
static inline uint32_t result(float r, int c, uint32_t *mac)
{
    uint32_t u = bitsof(r), e = u & 0x7f800000u, sh = 3u - (uint32_t)c;
    if (e == 0x7f800000u) {
        u = (u & 0x80000000u) | 0x7f7fffffu;
        *mac |= 0x1000u << sh;
    } else if (e == 0 && (u & 0x7fffffu)) {
        u &= 0x80000000u;
        *mac |= 0x100u << sh | 1u << sh;
    }
    if (!(u & 0x7fffffffu))
        *mac |= 1u << sh;
    if (u >> 31)
        *mac |= 0x10u << sh;
    return u;
}

/* Clamp without flags (intermediate products). */
static inline float clampf(float r)
{
    uint32_t u = bitsof(r);
    if ((u & 0x7f800000u) == 0x7f800000u)
        return F(u);
    if (!(u & 0x7f800000u))
        return F(u & 0x80000000u);
    return r;
}

static uint32_t mac_to_status(uint32_t mac)
{
    return (mac & 0x000f ? 1u : 0) | (mac & 0x00f0 ? 2u : 0) | (mac & 0x0f00 ? 4u : 0) | (mac & 0xf000 ? 8u : 0);
}

/* ---- upper instructions --------------------------------------------------------------------- */
enum { A_ADD, A_SUB, A_MUL, A_MADD, A_MSUB, A_MAX, A_MIN };

static inline int has(uint32_t dest, int c) { return (dest >> (3 - c)) & 1; }

/* dst: VF index, or -1 for ACC. t: the second operand per component. */
static void arith(int op, int dst, uint32_t dest, int fs, const float t[4])
{
    uint32_t mac = 0, out[4];
    const uint32_t *s = vu.vf[fs];
    for (int c = 0; c < 4; c++) {
        if (!has(dest, c))
            continue;
        float a = F(s[c]), r;
        switch (op) {
        case A_ADD: r = a + t[c]; break;
        case A_SUB: r = a - t[c]; break;
        case A_MUL: r = a * t[c]; break;
        case A_MADD: { float p = clampf(a * t[c]); r = F(vu.acc[c]) + p; break; }
        case A_MSUB: { float p = clampf(a * t[c]); r = F(vu.acc[c]) - p; break; }
        case A_MAX: out[c] = bitsof(a > t[c] ? a : t[c]); continue;
        default: out[c] = bitsof(a < t[c] ? a : t[c]); continue;
        }
        out[c] = result(r, c, &mac);
    }
    uint32_t *d = dst < 0 ? vu.acc : vu.vf[dst];
    if (dst != 0)
        for (int c = 0; c < 4; c++)
            if (has(dest, c))
                d[c] = out[c];
    if (dst > 0)
        wrote(dst, dest);
    if (op != A_MAX && op != A_MIN)
        flags_push(0, mac, mac_to_status(mac), 0);
}

static void upper(uint32_t u)
{
    uint32_t dest = (u >> 21) & 15, ft = (u >> 16) & 31, fs = (u >> 11) & 31, fd = (u >> 6) & 31;
    uint32_t f = u & 0x3f;
    float t[4];
    if (f < 0x3c) {
        stall_on((int)fs);
        stall_on((int)ft);
        if (f < 0x1c) { /* broadcast: ADD SUB MADD MSUB MAX MINI MUL */
            static const int ops[7] = {A_ADD, A_SUB, A_MADD, A_MSUB, A_MAX, A_MIN, A_MUL};
            float b = F(vu.vf[ft][f & 3]);
            t[0] = t[1] = t[2] = t[3] = b;
            arith(ops[f >> 2], (int)fd, dest, (int)fs, t);
            return;
        }
        if (f < 0x28) { /* q / i forms */
            q_wait();
            q_commit();
            float v;
            int op;
            switch (f) {
            case 0x1c: v = F(vu.q); op = A_MUL; break;
            case 0x1d: v = F(vu.i); op = A_MAX; break;
            case 0x1e: v = F(vu.i); op = A_MUL; break;
            case 0x1f: v = F(vu.i); op = A_MIN; break;
            case 0x20: v = F(vu.q); op = A_ADD; break;
            case 0x21: v = F(vu.q); op = A_MADD; break;
            case 0x22: v = F(vu.i); op = A_ADD; break;
            case 0x23: v = F(vu.i); op = A_MADD; break;
            case 0x24: v = F(vu.q); op = A_SUB; break;
            case 0x25: v = F(vu.q); op = A_MSUB; break;
            case 0x26: v = F(vu.i); op = A_SUB; break;
            default: v = F(vu.i); op = A_MSUB; break;
            }
            t[0] = t[1] = t[2] = t[3] = v;
            arith(op, (int)fd, dest, (int)fs, t);
            return;
        }
        for (int c = 0; c < 4; c++)
            t[c] = F(vu.vf[ft][c]);
        switch (f) {
        case 0x28: arith(A_ADD, (int)fd, dest, (int)fs, t); return;
        case 0x29: arith(A_MADD, (int)fd, dest, (int)fs, t); return;
        case 0x2a: arith(A_MUL, (int)fd, dest, (int)fs, t); return;
        case 0x2b: arith(A_MAX, (int)fd, dest, (int)fs, t); return;
        case 0x2c: arith(A_SUB, (int)fd, dest, (int)fs, t); return;
        case 0x2d: arith(A_MSUB, (int)fd, dest, (int)fs, t); return;
        case 0x2e: { /* OPMSUB: fd.xyz = ACC - fs.yzx * ft.zxy */
            const uint32_t *s = vu.vf[fs];
            float tt[4] = {F(s[1]) * t[2], F(s[2]) * t[0], F(s[0]) * t[1], 0};
            uint32_t mac = 0, out[3];
            for (int c = 0; c < 3; c++)
                out[c] = result(F(vu.acc[c]) - clampf(tt[c]), c, &mac);
            if (fd)
                for (int c = 0; c < 3; c++)
                    if (has(dest, c))
                        vu.vf[fd][c] = out[c];
            wrote((int)fd, dest & 0xe);
            flags_push(0, mac, mac_to_status(mac), 0);
            return;
        }
        case 0x2f: arith(A_MIN, (int)fd, dest, (int)fs, t); return;
        default: return; /* undefined: treated as NOP */
        }
    }
    /* special table */
    uint32_t idx = ((u >> 6) & 0x1f) << 2 | (u & 3);
    if (idx == 0x2f || idx > 0x2f)
        return; /* NOP (and undefined encodings, e.g. the upper half of some LOI pairs) */
    stall_on((int)fs);
    stall_on((int)ft);
    if (idx < 0x10 || (idx >= 0x18 && idx < 0x1c)) { /* ADDA SUBA MADDA MSUBA MULA, broadcast */
        float b = F(vu.vf[ft][idx & 3]);
        t[0] = t[1] = t[2] = t[3] = b;
        static const int ops[4] = {A_ADD, A_SUB, A_MADD, A_MSUB};
        arith(idx >= 0x18 ? A_MUL : ops[idx >> 2], -1, dest, (int)fs, t);
        return;
    }
    if (idx >= 0x10 && idx < 0x18) { /* ITOF / FTOI: ft = conv(fs) */
        static const float scale[4] = {1.0f, 16.0f, 4096.0f, 32768.0f};
        const uint32_t *s = vu.vf[fs];
        uint32_t out[4];
        for (int c = 0; c < 4; c++) {
            if (!has(dest, c))
                continue;
            if (idx < 0x14) {
                out[c] = bitsof((float)(int32_t)s[c] / scale[idx & 3]);
            } else {
                double v = (double)F(s[c]) * scale[idx & 3];
                int32_t iv = v >= 2147483647.0 ? 0x7fffffff : v <= -2147483648.0 ? (int32_t)0x80000000 : (int32_t)v;
                out[c] = (uint32_t)iv;
            }
        }
        if (ft)
            for (int c = 0; c < 4; c++)
                if (has(dest, c))
                    vu.vf[ft][c] = out[c];
        wrote((int)ft, dest);
        return;
    }
    switch (idx) {
    case 0x1c: case 0x20: case 0x21: case 0x24: case 0x25: { /* MULAq ADDAq MADDAq SUBAq MSUBAq */
        q_wait();
        q_commit();
        t[0] = t[1] = t[2] = t[3] = F(vu.q);
        int op = idx == 0x1c ? A_MUL : idx == 0x20 ? A_ADD : idx == 0x21 ? A_MADD : idx == 0x24 ? A_SUB : A_MSUB;
        arith(op, -1, dest, (int)fs, t);
        return;
    }
    case 0x1e: case 0x22: case 0x23: case 0x26: case 0x27: { /* MULAi ADDAi MADDAi SUBAi MSUBAi */
        t[0] = t[1] = t[2] = t[3] = F(vu.i);
        int op = idx == 0x1e ? A_MUL : idx == 0x22 ? A_ADD : idx == 0x23 ? A_MADD : idx == 0x26 ? A_SUB : A_MSUB;
        arith(op, -1, dest, (int)fs, t);
        return;
    }
    case 0x1d: /* ABS ft = |fs| */
        if (ft)
            for (int c = 0; c < 4; c++)
                if (has(dest, c))
                    vu.vf[ft][c] = vu.vf[fs][c] & 0x7fffffffu;
        wrote((int)ft, dest);
        return;
    case 0x1f: { /* CLIPw.xyz fs, ft */
        float w = fabsf(F(vu.vf[ft][3]));
        uint32_t j = 0;
        for (int c = 0; c < 3; c++) {
            float v = F(vu.vf[fs][c]);
            if (v > w)
                j |= 1u << (c * 2);
            if (v < -w)
                j |= 2u << (c * 2);
        }
        flags_push(1, 0, 0, ((clip_latest() << 6) | j) & 0xffffffu);
        return;
    }
    case 0x28: case 0x29: case 0x2a: case 0x2c: case 0x2d: { /* ADDA MADDA MULA SUBA MSUBA */
        for (int c = 0; c < 4; c++)
            t[c] = F(vu.vf[ft][c]);
        int op = idx == 0x28 ? A_ADD : idx == 0x29 ? A_MADD : idx == 0x2a ? A_MUL : idx == 0x2c ? A_SUB : A_MSUB;
        arith(op, -1, dest, (int)fs, t);
        return;
    }
    case 0x2e: { /* OPMULA: ACC.xyz = fs.yzx * ft.zxy */
        const uint32_t *s = vu.vf[fs], *tt = vu.vf[ft];
        float r[3] = {F(s[1]) * F(tt[2]), F(s[2]) * F(tt[0]), F(s[0]) * F(tt[1])};
        uint32_t mac = 0;
        for (int c = 0; c < 3; c++) {
            uint32_t v = result(r[c], c, &mac);
            if (has(dest, c))
                vu.acc[c] = v;
        }
        flags_push(0, mac, mac_to_status(mac), 0);
        return;
    }
    default: return;
    }
}

/* ---- lower instructions ----------------------------------------------------------------------- */
/* A VF write by the lower half, applied after the upper half (which wins on the same register). */
static struct {
    int reg;
    uint32_t dest, v[4];
} lw;

static void lower_vf(int reg, uint32_t dest, const uint32_t v[4])
{
    lw.reg = reg;
    lw.dest = dest;
    memcpy(lw.v, v, 16);
}

static inline int32_t sext(uint32_t v, int bits) { return (int32_t)(v << (32 - bits)) >> (32 - bits); }

static void set_vi(uint32_t r, uint32_t v)
{
    if (r & 15)
        vu.vi[r & 15] = (uint16_t)v;
}

static void efu(uint32_t value, int latency)
{
    if (vu.p_ready > vu.cycle) /* one EFU operation at a time */
        vu.cycle = vu.p_ready;
    p_commit();
    vu.p_next = value;
    vu.p_ready = vu.cycle + (uint64_t)latency;
}

/* Returns a branch target (pair index) or -1. */
static int lower(uint32_t l, int pc, void (*kick)(uint32_t))
{
    uint32_t op = l >> 25, dest = (l >> 21) & 15;
    uint32_t it = (l >> 16) & 31, is = (l >> 11) & 31, id = (l >> 6) & 31;
    int32_t imm11 = sext(l & 0x7ff, 11);
    uint32_t v[4];
    int target = -1;
    if (op == 0x40) {
        uint32_t f = l & 0x3f;
        if (f < 0x3c) {
            switch (f) {
            case 0x30: set_vi(id, vu.vi[is & 15] + vu.vi[it & 15]); break; /* IADD */
            case 0x31: set_vi(id, vu.vi[is & 15] - vu.vi[it & 15]); break; /* ISUB */
            case 0x32: set_vi(it, vu.vi[is & 15] + (uint32_t)sext(id, 5)); break; /* IADDI */
            case 0x34: set_vi(id, vu.vi[is & 15] & vu.vi[it & 15]); break; /* IAND */
            case 0x35: set_vi(id, vu.vi[is & 15] | vu.vi[it & 15]); break; /* IOR */
            default: break;
            }
            return -1;
        }
        uint32_t idx = ((l >> 6) & 0x1f) << 2 | (l & 3);
        uint32_t fsf = (l >> 21) & 3, ftf = (l >> 23) & 3;
        switch (idx) {
        case 0x30: /* MOVE */
            stall_on((int)is);
            memcpy(v, vu.vf[is], 16);
            lower_vf((int)it, dest, v);
            break;
        case 0x31: /* MR32 */
            stall_on((int)is);
            v[0] = vu.vf[is][1]; v[1] = vu.vf[is][2]; v[2] = vu.vf[is][3]; v[3] = vu.vf[is][0];
            lower_vf((int)it, dest, v);
            break;
        case 0x34: /* LQI */
            memcpy(v, MEMQ(vu.vi[is & 15]), 16);
            lower_vf((int)it, dest, v);
            set_vi(is, vu.vi[is & 15] + 1u);
            break;
        case 0x35: /* SQI */
            stall_on((int)is);
            for (int c = 0; c < 4; c++)
                if (has(dest, c))
                    MEMQ(vu.vi[it & 15])[c] = vu.vf[is][c];
            set_vi(it, vu.vi[it & 15] + 1u);
            break;
        case 0x36: /* LQD */
            set_vi(is, vu.vi[is & 15] - 1u);
            memcpy(v, MEMQ(vu.vi[is & 15]), 16);
            lower_vf((int)it, dest, v);
            break;
        case 0x37: /* SQD */
            stall_on((int)is);
            set_vi(it, vu.vi[it & 15] - 1u);
            for (int c = 0; c < 4; c++)
                if (has(dest, c))
                    MEMQ(vu.vi[it & 15])[c] = vu.vf[is][c];
            break;
        case 0x38: case 0x39: case 0x3a: { /* DIV SQRT RSQRT */
            stall_on((int)is);
            stall_on((int)it);
            if (vu.q_ready > vu.cycle) /* the divider is busy */
                vu.cycle = vu.q_ready;
            q_commit();
            float a = F(vu.vf[is][fsf]), b = F(vu.vf[it][ftf]), r;
            uint32_t st = 0;
            if (idx == 0x39) {
                if (b < 0)
                    st |= 0x10; /* I */
                r = sqrtf(fabsf(b));
            } else {
                float den = idx == 0x3a ? sqrtf(fabsf(b)) : b;
                if (idx == 0x3a && b < 0)
                    st |= 0x10;
                if (den == 0) {
                    st |= a == 0 ? 0x10 : 0x20; /* I : D */
                    uint32_t sign = (bitsof(a) ^ bitsof(b)) & 0x80000000u;
                    r = F(sign | 0x7f7fffffu);
                } else {
                    r = a / den;
                }
            }
            vu.status = (vu.status & ~0x30u) | st | (st << 6);
            vu.q_next = result(r, 0, &(uint32_t){0});
            vu.q_ready = vu.cycle + (idx == 0x3a ? 13 : 7);
            vu.q_div_in_pair = 1;
            break;
        }
        case 0x3b: /* WAITQ */
            if (vu.q_ready > vu.cycle)
                vu.cycle = vu.q_ready;
            q_commit();
            break;
        case 0x3c: /* MTIR */
            stall_on((int)is);
            set_vi(it, vu.vf[is][fsf] & 0xffff);
            break;
        case 0x3d: /* MFIR */
            for (int c = 0; c < 4; c++)
                v[c] = (uint32_t)(int32_t)(int16_t)vu.vi[is & 15];
            lower_vf((int)it, dest, v);
            break;
        case 0x3e: { /* ILWR */
            int c = has(dest, 0) ? 0 : has(dest, 1) ? 1 : has(dest, 2) ? 2 : 3;
            set_vi(it, MEMQ(vu.vi[is & 15])[c] & 0xffff);
            break;
        }
        case 0x3f: /* ISWR */
            for (int c = 0; c < 4; c++)
                if (has(dest, c))
                    MEMQ(vu.vi[is & 15])[c] = vu.vi[it & 15];
            break;
        case 0x64: /* MFP: waits for the EFU like Q readers wait for the divider */
            if (vu.p_ready > vu.cycle)
                vu.cycle = vu.p_ready;
            p_commit();
            v[0] = v[1] = v[2] = v[3] = vu.p;
            lower_vf((int)it, dest, v);
            break;
        case 0x68: set_vi(it, vu1_top); break;  /* XTOP */
        case 0x69: set_vi(it, vu1_itop); break; /* XITOP */
        case 0x6c: kick(vu.vi[is & 15] & 0x3ffu); break; /* XGKICK */
        case 0x72: case 0x73: case 0x70: case 0x71: { /* ELENG ERLENG ESADD ERSADD */
            stall_on((int)is);
            const uint32_t *s = vu.vf[is];
            float x = F(s[0]), y = F(s[1]), z = F(s[2]);
            float sum = x * x + y * y + z * z;
            float r = idx == 0x72 ? sqrtf(sum) : idx == 0x73 ? 1.0f / sqrtf(sum) : idx == 0x70 ? sum : 1.0f / sum;
            efu(result(r, 0, &(uint32_t){0}), idx == 0x72 ? 18 : idx == 0x73 ? 24 : idx == 0x70 ? 11 : 18);
            break;
        }
        case 0x78: case 0x79: case 0x7a: { /* ESQRT ERSQRT ERCPR */
            stall_on((int)is);
            float a = F(vu.vf[is][fsf]);
            float r = idx == 0x78 ? sqrtf(fabsf(a)) : idx == 0x79 ? 1.0f / sqrtf(fabsf(a)) : 1.0f / a;
            efu(result(r, 0, &(uint32_t){0}), idx == 0x78 ? 12 : 18);
            break;
        }
        case 0x7b: /* WAITP */
            if (vu.p_ready > vu.cycle)
                vu.cycle = vu.p_ready;
            p_commit();
            break;
        default:
            fprintf(stderr, "[vu1] unhandled lower %08x at %04x\n", (unsigned)l, (unsigned)pc);
            break;
        }
        return -1;
    }
    switch (op) {
    case 0x00: /* LQ */
        memcpy(v, MEMQ(vu.vi[is & 15] + (uint32_t)imm11), 16);
        lower_vf((int)it, dest, v);
        break;
    case 0x01: /* SQ vf[is] -> (vi[it] + imm) */
        stall_on((int)is);
        for (int c = 0; c < 4; c++)
            if (has(dest, c))
                MEMQ(vu.vi[it & 15] + (uint32_t)imm11)[c] = vu.vf[is][c];
        break;
    case 0x04: { /* ILW */
        int c = has(dest, 0) ? 0 : has(dest, 1) ? 1 : has(dest, 2) ? 2 : 3;
        set_vi(it, MEMQ(vu.vi[is & 15] + (uint32_t)imm11)[c] & 0xffff);
        break;
    }
    case 0x05: /* ISW */
        for (int c = 0; c < 4; c++)
            if (has(dest, c))
                MEMQ(vu.vi[is & 15] + (uint32_t)imm11)[c] = vu.vi[it & 15];
        break;
    case 0x08: set_vi(it, vu.vi[is & 15] + (((l >> 10) & 0x7800) | (l & 0x7ff))); break; /* IADDIU */
    case 0x09: set_vi(it, vu.vi[is & 15] - (((l >> 10) & 0x7800) | (l & 0x7ff))); break; /* ISUBIU */
    case 0x10: flags_commit(); set_vi(1, (vu.clip & 0xffffff) == (l & 0xffffff)); break;           /* FCEQ */
    case 0x11: /* FCSET */
        while (flag_n) { /* settle the pipeline first */
            uint64_t at = flagq[(flag_head + flag_n - 1) % FLAGQ].at;
            if (at > vu.cycle)
                vu.cycle = at;
            flags_commit();
        }
        vu.clip = l & 0xffffff;
        break;
    case 0x12: flags_commit(); set_vi(1, (vu.clip & l & 0xffffff) != 0); break;                    /* FCAND */
    case 0x13: flags_commit(); set_vi(1, ((vu.clip | l) & 0xffffff) == 0xffffff); break;           /* FCOR */
    case 0x14: case 0x15: case 0x16: case 0x17: { /* FSEQ FSSET FSAND FSOR */
        uint32_t imm12 = ((l >> 10) & 0x800) | (l & 0x7ff);
        flags_commit();
        if (op == 0x14)
            set_vi(it, (vu.status & 0xfff) == imm12);
        else if (op == 0x15)
            vu.status = (vu.status & 0x3f) | (imm12 & 0xfc0);
        else if (op == 0x16)
            set_vi(it, vu.status & imm12);
        else
            set_vi(it, ((vu.status | imm12) & 0xfff) == 0xfff);
        break;
    }
    case 0x18: flags_commit(); set_vi(it, (vu.mac & 0xffff) == vu.vi[is & 15]); break;            /* FMEQ */
    case 0x1a: flags_commit(); set_vi(it, vu.mac & vu.vi[is & 15]); break;                        /* FMAND */
    case 0x1b: flags_commit(); set_vi(it, ((vu.mac | vu.vi[is & 15]) & 0xffff) == 0xffff); break; /* FMOR */
    case 0x1c: flags_commit(); set_vi(it, vu.clip & 0xfff); break;                                /* FCGET */
    case 0x20: target = (pc + 1 + imm11) & 0x7ff; break;                                           /* B */
    case 0x21: set_vi(it, (uint32_t)pc + 2); target = (pc + 1 + imm11) & 0x7ff; break;            /* BAL */
    case 0x24: target = vu.vi[is & 15] & 0x7ff; break;                                             /* JR */
    case 0x25: target = vu.vi[is & 15] & 0x7ff; set_vi(it, (uint32_t)pc + 2); break;              /* JALR */
    case 0x28: if (vu.vi[it & 15] == vu.vi[is & 15]) target = (pc + 1 + imm11) & 0x7ff; break;    /* IBEQ */
    case 0x29: if (vu.vi[it & 15] != vu.vi[is & 15]) target = (pc + 1 + imm11) & 0x7ff; break;    /* IBNE */
    case 0x2c: if ((int16_t)vu.vi[is & 15] < 0) target = (pc + 1 + imm11) & 0x7ff; break;         /* IBLTZ */
    case 0x2d: if ((int16_t)vu.vi[is & 15] > 0) target = (pc + 1 + imm11) & 0x7ff; break;         /* IBGTZ */
    case 0x2e: if ((int16_t)vu.vi[is & 15] <= 0) target = (pc + 1 + imm11) & 0x7ff; break;        /* IBLEZ */
    case 0x2f: if ((int16_t)vu.vi[is & 15] >= 0) target = (pc + 1 + imm11) & 0x7ff; break;        /* IBGEZ */
    default:
        fprintf(stderr, "[vu1] unhandled lower %08x at %04x\n", (unsigned)l, (unsigned)pc);
        break;
    }
    return target;
}

/* ---- the run loop ------------------------------------------------------------------------------ */
#define NPROG 64
static struct { int pc; unsigned runs; unsigned long long pairs; } prog[NPROG];
static unsigned long long pc_hist[2048]; /* debug: pairs executed per address (DOTR_VU1_PCHIST) */

void vu1_report(void)
{
    const char *h = getenv("DOTR_VU1_PCHIST");
    FILE *f = h ? fopen(h, "w") : NULL;
    if (f) {
        for (int k = 0; k < 2048; k++)
            if (pc_hist[k])
                fprintf(f, "%04x %llu\n", (unsigned)k, pc_hist[k]);
        fclose(f);
    }
    for (int k = 0; k < NPROG && prog[k].runs; k++)
        printf("[vu1] program %s%04x: %u runs, %llu pairs (%.0f a run)\n", prog[k].pc & 0x1000 ? "0 -> " : "",
               (unsigned)prog[k].pc & 0x7ff, prog[k].runs,
               prog[k].pairs, (double)prog[k].pairs / prog[k].runs);
}

void vu1_run(int start, void (*kick)(uint32_t))
{
    if (start >= 0)
        vu.pc = start & 0x7ff;
    int pc = vu.pc, branch = -1, ending = 0;
    unsigned long long n = 0;
    int k = 0;
    /* key: the entry point, or for the dispatcher at 0 the program it jumps to (ILW.x vi1, 0(vi0)) */
    int key = pc == 0 ? 0x1000 | (int)(MEMQ(0)[0] & 0x7ff) : pc;
    while (k < NPROG && prog[k].runs && prog[k].pc != key)
        k++;
    static long trace_run = -2;
    if (trace_run == -2) {
        const char *e = getenv("DOTR_VU1_TRACE_RUN"); /* debug: trace program run number N */
        trace_run = e ? atol(e) : -1;
    }
    int was_trace = vu1_trace;
    if ((long)vu1_programs == trace_run)
        vu1_trace = 1;
    int saved_round = fegetround();
    fesetround(FE_TOWARDZERO);
    const uint32_t *code = (const uint32_t *)vu1_micro;
    for (;;) {
        uint32_t l = code[pc * 2], u = code[pc * 2 + 1];
        pc_hist[pc]++;
        if (vu1_trace)
            printf("[vu1] %04x: %08x %08x\n", (unsigned)pc, (unsigned)u, (unsigned)l);
        vu.cycle++;
        n++;
        lw.reg = -1;
        vu.q_div_in_pair = 0;
        int target = -1;
        pair_stall(l, u, (int)(u >> 31));
        if (u >> 31) { /* I bit: the lower word is a constant for I, loaded after the upper op */
            upper(u);
            vu.i = l;
        } else {
            target = lower(l, pc, kick);
            uint32_t ufd = 0;
            upper(u);
            {
                uint32_t f = u & 0x3f;
                if (f < 0x3c)
                    ufd = (u >> 6) & 31;
                else {
                    uint32_t idx = ((u >> 6) & 0x1f) << 2 | (u & 3);
                    if ((idx >= 0x10 && idx < 0x18) || idx == 0x1d)
                        ufd = (u >> 16) & 31;
                }
            }
            if (lw.reg > 0 && (lw.reg != (int)ufd || !ufd)) {
                for (int c = 0; c < 4; c++)
                    if (has(lw.dest, c))
                        vu.vf[lw.reg][c] = lw.v[c];
                wrote(lw.reg, lw.dest);
            }
        }
        if (vu1_trace)
            printf("[vu1]   cyc %llu vi1 %04x vi2 %04x vi3 %04x vi5 %04x clip %06x stat %03x mac %04x q %08x\n",
                   (unsigned long long)vu.cycle, vu.vi[1], vu.vi[2], vu.vi[3], vu.vi[5], (unsigned)vu.clip,
                   (unsigned)vu.status, (unsigned)vu.mac, (unsigned)vu.q);
        int next = (pc + 1) & 0x7ff;
        if (branch >= 0) { /* this pair was the delay slot */
            next = branch;
            branch = -1;
        }
        if (target >= 0)
            branch = target;
        if (ending)
            { pc = next; break; }
        if ((u >> 30) & 1)
            ending = 1;
        pc = next;
        if (n > 50000000ull) {
            fprintf(stderr, "[vu1] runaway program from %04x\n", (unsigned)vu.pc);
            break;
        }
    }
    fesetround(saved_round);
    vu1_trace = was_trace;
    vu.pc = pc;
    vu1_programs++;
    vu1_pairs += (unsigned)n;
    if (k < NPROG) {
        prog[k].pc = key;
        prog[k].runs++;
        prog[k].pairs += n;
    }
}
