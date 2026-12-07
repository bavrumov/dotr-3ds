/* Math and conversion routines of the library block, identified from the decomp's docs and
 * declarations (math-prims.md, effects.md, camera.md and the headers that name each address).
 * The EE FPU has no infinities, NaNs or denormals and its float-to-int conversion saturates;
 * the conversions below saturate the same way. Trigonometry uses wasi-libc's float routines. */
#include "platform.h"

#include <math.h>
#include <stdint.h>

static int32_t sat_f2i(float x)
{
    if (x != x)
        return 0;
    if (x >= 2147483648.0f)
        return 0x7fffffff;
    if (x <= -2147483648.0f)
        return (int32_t)0x80000000;
    return (int32_t)x;
}

int func_001a22c0(float x) { return sat_f2i(x); }                     /* fptosi (__fixsfsi) */
int func_001a23b0(float x)                                            /* fptoui (__fixunssfsi) */
{
    if (!(x > 0.0f))
        return 0;
    if (x >= 4294967296.0f)
        return -1;
    return (int)(uint32_t)x;
}

float func_001a6a88(float x) { return sinf(x); }                      /* sinf */
float func_001a6898(float x) { return cosf(x); }                      /* cosf */
float func_001a6b70(float x) { return sinf(x); }                      /* "apparently sinf" (other.md) */
float func_001a6c00(float x) { return asinf(x); }                     /* asinf (RhGeom_GetVectorScalor) */
float func_001a6c18(float y, float x) { return atan2f(y, x); }        /* atan2f */
float func_001a6c30(float x, float y) { return fmodf(x, y); }         /* fmodf: wraps angles by 2 pi */
float func_001a6c48(float x, float y) { return powf(x, y); }          /* powf */
float func_001a6c60(float x) { return sqrtf(x); }                     /* sqrtf */
double func_001a6be8(double x, double y) { return pow(x, y); }        /* pow */

/* libgcc soft-double and 64-bit helpers, at the addresses the docs give. */
long long func_001a0660(long long a, long long b) { return b ? a / b : 0; } /* __divdi3 */
long long func_001a0cf8(long long a, long long b) { return b ? a % b : 0; } /* __moddi3 */
double func_001a1e70(long long v) { return (double)v; }               /* __floatdidf */
float func_001a1f18(long long v) { return (float)v; }                 /* __floatdisf */
double func_001a2858(double a, double b) { return a + b; }            /* dpadd */
double func_001a2918(double a, double b) { return a * b; }            /* dpmul */
double func_001a2370(float x) { return x; }                           /* fptodp */
double func_001a2eb0(long long v) { return (double)v; }               /* litodp */
long long func_001a2f68(double x) { return (long long)x; }            /* dptoli */
float func_001a3038(double x) { return (float)x; }                    /* dptofp */
