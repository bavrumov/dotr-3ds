/* The 13 VU0 routines the decomp keeps as whole-function assembly (asm/ee/vu0/func_XXXXXXXX.s), in C.
 *
 * They work on matrix state that lives in VU0 macro-mode registers between calls: the current
 * matrix in vf28-vf31 (one row per register), and for the Ex variants a normal matrix in vf24-vf26
 * plus vf27. Here those registers are a static array. Rows are vectors; a matrix-vector product
 * is v.x * row0 + v.y * row1 + v.z * row2 + v.w * row3 (vmulax/vmadday/vmaddaz/vmaddw).
 * The push/pop stack is the game's own: gRhGeom_rgl with a 112-byte stride (7 quadwords; the Ex
 * push writes 8, overlapping the next entry, as the original does) and its depth in data_0032a220. */
#include "platform.h"

#include <math.h>
#include <string.h>

typedef float vec4[4];
/* vf0-vf31, shared with the decomp's own host-branch VU0 code (see placeholder_symbols.txt). */
extern vec4 dotr_rh_geom_ops_vf[32];
#define vf dotr_rh_geom_ops_vf

extern unsigned char gRhGeom_rgl[];
extern int data_0032a220;
extern float vecNormal[4];

static void load(vec4 *dst, const float *src, int rows) { memcpy(dst, src, sizeof(vec4) * (size_t)rows); }
static void store(float *dst, const vec4 *src, int rows) { memcpy(dst, src, sizeof(vec4) * (size_t)rows); }

static void identity(vec4 *m)
{
    memset(m, 0, sizeof(vec4) * 4);
    m[0][0] = m[1][1] = m[2][2] = m[3][3] = 1.0f;
}

/* out = v.x * m[0] + v.y * m[1] + v.z * m[2] + v.w * m[3] */
static void apply(float *out, const vec4 *m, const float *v)
{
    float r[4];
    for (int i = 0; i < 4; i++)
        r[i] = m[0][i] * v[0] + m[1][i] * v[1] + m[2][i] * v[2] + m[3][i] * v[3];
    memcpy(out, r, sizeof r);
}

/* RhGeom_SetMatrix 0x20ba90: load the current matrix, or the identity for null. */
void RhGeom_SetMatrix(float *m)
{
    if (m)
        load(&vf[28], m, 4);
    else
        identity(&vf[28]);
}

/* RhGeom_GetMatrix 0x20bad0 */
void RhGeom_GetMatrix(float *out) { store(out, &vf[28], 4); }

/* RhGeom_PushMatrix 0x20baf0: save the current matrix, then load the argument if non-null. */
void RhGeom_PushMatrix(float *m)
{
    store((float *)(gRhGeom_rgl + data_0032a220 * 112), &vf[28], 4);
    if (m)
        load(&vf[28], m, 4);
    data_0032a220++;
}

/* RhGeom_PopMatrix 0x20bb50 */
void RhGeom_PopMatrix(void)
{
    data_0032a220--;
    load(&vf[28], (float *)(gRhGeom_rgl + data_0032a220 * 112), 4);
}

/* RhGeom_UnitMatrix 0x20bbb0: identity into the current matrix (null) or at the argument. */
void RhGeom_UnitMatrix(float *out)
{
    if (out) {
        vec4 m[4];
        identity(m);
        store(out, m, 4);
    } else {
        identity(&vf[28]);
    }
}

/* RhGeom_MulMatrix 0x20bc00: null a: current = b x current (each row of b through the current
 * matrix); else a = b x a. */
void RhGeom_MulMatrix(float *a, float *b)
{
    vec4 src[4], bm[4], r[4];
    load(src, a ? a : &vf[28][0], 4);
    load(bm, b, 4);
    for (int i = 0; i < 4; i++)
        apply(r[i], src, bm[i]);
    if (a)
        store(a, r, 4);
    else
        load(&vf[28], &r[0][0], 4);
}

/* RhGeom_MulMatrixRev 0x20bcf0: the operands the other way: null a: current = current x b
 * (each row of the current matrix through b); else a = a x b. */
void RhGeom_MulMatrixRev(float *a, float *b)
{
    vec4 src[4], bm[4], r[4];
    load(src, a ? a : &vf[28][0], 4);
    load(bm, b, 4);
    for (int i = 0; i < 4; i++)
        apply(r[i], bm, src[i]);
    if (a)
        store(a, r, 4);
    else
        load(&vf[28], &r[0][0], 4);
}

/* RhGeom_MulMatrixVector 0x20cdd0: out = v through m, or through the current matrix for null m
 * (the FPU path computes the same products). */
void RhGeom_MulMatrixVector(float *out, float *m, float *v)
{
    vec4 mm[4];
    if (m) {
        load(mm, m, 4);
        apply(out, mm, v);
    } else {
        apply(out, &vf[28], v);
    }
}

/* RhGeom_MulMatrixVectorArray 0x20cf00: count vectors of 16 bytes. */
void RhGeom_MulMatrixVectorArray(float *out, float *m, float *in, int count)
{
    vec4 mm[4];
    const vec4 *use = &vf[28];
    if (m) {
        load(mm, m, 4);
        use = mm;
    }
    for (int i = 0; i < count; i++)
        apply(out + 4 * i, use, in + 4 * i);
}

/* RhGeomEx_SetMatrixForPointLight 0x20da70: rows 0-2 of the current matrix scaled by
 * vecNormal.x / |row| (vrsqrt) into vf24-vf26 (xyz), w cleared. */
void RhGeomEx_SetMatrixForPointLight(void)
{
    for (int r = 0; r < 3; r++) {
        float *row = vf[28 + r];
        float len2 = row[0] * row[0] + row[1] * row[1] + row[2] * row[2];
        float q = vecNormal[0] / sqrtf(len2);
        vf[24 + r][0] = row[0] * q;
        vf[24 + r][1] = row[1] * q;
        vf[24 + r][2] = row[2] * q;
        vf[24 + r][3] = 0.0f;
    }
}

/* RhGeomEx_GetMatrix 0x20db00: vf28-vf31 then vf24-vf26. */
void RhGeomEx_GetMatrix(float *out)
{
    store(out, &vf[28], 4);
    store(out + 16, &vf[24], 3);
}

/* RhGeomEx_PushMatrix 0x20db20: vf28-vf31 and vf24-vf27 (8 quadwords) at the stack entry. */
void RhGeomEx_PushMatrix(void)
{
    float *e = (float *)(gRhGeom_rgl + data_0032a220 * 112);
    store(e, &vf[28], 4);
    store(e + 16, &vf[24], 4);
    data_0032a220++;
}

/* RhGeomEx_PopMatrix 0x20db80 */
void RhGeomEx_PopMatrix(void)
{
    data_0032a220--;
    float *e = (float *)(gRhGeom_rgl + data_0032a220 * 112);
    load(&vf[28], e, 4);
    load(&vf[24], e + 16, 4);
}
