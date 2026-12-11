/* macOS model of the citro3D backend (gs_gpu.h): rasterizes the translated batches into a
 * 400 x 240 image the way the PICA200 setup in gs_c3d.c does (combiner, alpha test, depth test,
 * blending, perspective-correct texture coordinates, clamp/repeat, nearest/bilinear), so the GS
 * translation can be compared with the reference GS before it runs on the console. */
#ifndef __3DS__
#include "gs_gpu.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

struct stex {
    int w, h;
    uint32_t *px; /* 0xAABBGGRR, row 0 at t = 0 */
};

static uint32_t screen[GPU_W * GPU_H], shown[GPU_W * GPU_H];
static float screen_depth[GPU_W * GPU_H];
static uint32_t *color = screen; /* the bound target: the screen or an off-screen one */
static float *depth = screen_depth;
static struct gpu_vertex vbo[60000];

static void *tex_create(int w, int h, int fmt)
{
    (void)fmt;
    struct stex *t = calloc(1, sizeof *t);
    t->w = w;
    t->h = h;
    t->px = calloc((size_t)w * (size_t)h, 4);
    return t;
}

static void tex_strip(void *p, int y0, const uint32_t *rgba)
{
    struct stex *t = p;
    memcpy(&t->px[y0 * t->w], rgba, (size_t)t->w * 8 * 4);
}

#include <stdio.h>
static void tex_done(void *p)
{
    static int n;
    const char *dir = getenv("SIM_DUMPTEX"); /* debugging: write each decoded texture (RGB | A) */
    if (!dir)
        return;
    struct stex *t = p;
    char path[512];
    snprintf(path, sizeof path, "%s/tex_%03d_%dx%d.ppm", dir, n++, t->w, t->h);
    FILE *f = fopen(path, "wb");
    if (!f)
        return;
    fprintf(f, "P6\n%d %d\n255\n", t->w * 2, t->h);
    for (int y = 0; y < t->h; y++)
        for (int x = 0; x < t->w * 2; x++) {
            uint32_t c = t->px[y * t->w + (x % t->w)];
            uint8_t o[3] = {(uint8_t)c, (uint8_t)(c >> 8), (uint8_t)(c >> 16)};
            if (x >= t->w)
                o[0] = o[1] = o[2] = (uint8_t)(c >> 24);
            fwrite(o, 1, 3, f);
        }
    fclose(f);
}

static void tex_delete(void *p)
{
    struct stex *t = p;
    free(t->px);
    free(t);
}

static struct gpu_vertex *get_vbo(int *cap)
{
    *cap = (int)(sizeof vbo / sizeof vbo[0]);
    return vbo;
}

static int wrapc(int c, int n, int repeat)
{
    if (repeat)
        return c & (n - 1);
    return c < 0 ? 0 : c >= n ? n - 1 : c;
}

/* texel colour as floats 0..1 */
static void fetch(const struct stex *t, int x, int y, int ws, int wt, float o[4])
{
    uint32_t c = t->px[wrapc(y, t->h, wt) * t->w + wrapc(x, t->w, ws)];
    for (int i = 0; i < 4; i++)
        o[i] = (float)((c >> (i * 8)) & 255) / 255.0f;
}

static void sample(const struct stex *t, float s, float tt, int linear, int ws, int wt, float o[4])
{
    float u = s * (float)t->w - 0.5f, v = tt * (float)t->h - 0.5f;
    if (!linear) {
        fetch(t, (int)floorf(u + 0.5f), (int)floorf(v + 0.5f), ws, wt, o);
        return;
    }
    int x0 = (int)floorf(u), y0 = (int)floorf(v);
    float fx = u - (float)x0, fy = v - (float)y0, a[4], b[4], c[4], d[4];
    fetch(t, x0, y0, ws, wt, a);
    fetch(t, x0 + 1, y0, ws, wt, b);
    fetch(t, x0, y0 + 1, ws, wt, c);
    fetch(t, x0 + 1, y0 + 1, ws, wt, d);
    for (int i = 0; i < 4; i++)
        o[i] = (a[i] * (1 - fx) + b[i] * fx) * (1 - fy) + (c[i] * (1 - fx) + d[i] * fx) * fy;
}

static int test(int func, float a, float b)
{
    switch (func) {
    case GPU_T_NEVER: return 0;
    case GPU_T_ALWAYS: return 1;
    case GPU_T_EQUAL: return a == b;
    case GPU_T_NOTEQUAL: return a != b;
    case GPU_T_LESS: return a < b;
    case GPU_T_LEQUAL: return a <= b;
    case GPU_T_GREATER: return a > b;
    default: return a >= b;
    }
}

static float factor(int f, float as, float ad, float ac)
{
    switch (f) {
    case GPU_F_ZERO: return 0;
    case GPU_F_ONE: return 1;
    case GPU_F_SRC_ALPHA: return as;
    case GPU_F_ONE_MINUS_SRC_ALPHA: return 1 - as;
    case GPU_F_DST_ALPHA: return ad;
    case GPU_F_ONE_MINUS_DST_ALPHA: return 1 - ad;
    case GPU_F_CONST_ALPHA: return ac;
    default: return 1 - ac;
    }
}

int gs_sim_trace;
static float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

static void triangle(const struct gpu_state *st, const struct gpu_vertex *v)
{
    const struct stex *tex = st->tex;
    float x[3], y[3];
    for (int i = 0; i < 3; i++) {
        x[i] = v[i].x;
        y[i] = v[i].y;
    }
    float area = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
    if (area == 0)
        return;
    int minx = (int)floorf(fminf(x[0], fminf(x[1], x[2]))), maxx = (int)ceilf(fmaxf(x[0], fmaxf(x[1], x[2])));
    int miny = (int)floorf(fminf(y[0], fminf(y[1], y[2]))), maxy = (int)ceilf(fmaxf(y[0], fmaxf(y[1], y[2])));
    if (minx < 0) minx = 0;
    if (miny < 0) miny = 0;
    if (maxx > GPU_W) maxx = GPU_W;
    if (maxy > GPU_H) maxy = GPU_H;
    /* texels per pixel (affine estimate) picks the minification filter, as the PICA does */
    int linear = st->mag_linear;
    if (tex) {
        float dsdx = ((v[1].s - v[0].s) * (y[2] - y[0]) - (v[2].s - v[0].s) * (y[1] - y[0])) / area;
        float dtdy = ((v[2].t - v[0].t) * (x[1] - x[0]) - (v[1].t - v[0].t) * (x[2] - x[0])) / area;
        if (fabsf(dsdx) * (float)tex->w > 1.0f || fabsf(dtdy) * (float)tex->h > 1.0f)
            linear = getenv("SIM_NEAREST") ? 0 : 1; /* min filter is always linear */
    }
    float ac = st->const_alpha / 255.0f, aref = (float)st->aref;
    for (int py = miny; py < maxy; py++)
        for (int px = minx; px < maxx; px++) {
            float fx = (float)px + 0.5f, fy = (float)py + 0.5f;
            float b0 = ((x[1] - fx) * (y[2] - fy) - (x[2] - fx) * (y[1] - fy)) / area;
            float b1 = ((x[2] - fx) * (y[0] - fy) - (x[0] - fx) * (y[2] - fy)) / area;
            float b2 = 1 - b0 - b1;
            if (b0 < 0 || b1 < 0 || b2 < 0)
                continue;
            float p0 = b0 / v[0].w, p1 = b1 / v[1].w, p2 = b2 / v[2].w, ps = p0 + p1 + p2;
            p0 /= ps;
            p1 /= ps;
            p2 /= ps;
            float col[4], out[4];
            for (int i = 0; i < 4; i++)
                col[i] = (p0 * v[0].rgba[i] + p1 * v[1].rgba[i] + p2 * v[2].rgba[i]) / 255.0f;
            float z = v[0].z + b1 * (v[1].z - v[0].z) + b2 * (v[2].z - v[0].z); /* equal stays equal */
            if (tex) {
                float t[4];
                sample(tex, p0 * v[0].s + p1 * v[1].s + p2 * v[2].s, p0 * v[0].t + p1 * v[1].t + p2 * v[2].t,
                       linear, st->wrap_s, st->wrap_t, t);
                switch (st->comb) {
                case GPU_COMB_MODULATE:
                case GPU_COMB_MODULATE_RGB:
                    for (int i = 0; i < 3; i++)
                        out[i] = clamp01(t[i] * col[i] * 2);
                    out[3] = st->comb == GPU_COMB_MODULATE ? t[3] * col[3] : col[3];
                    break;
                default:
                    for (int i = 0; i < 3; i++)
                        out[i] = t[i];
                    out[3] = st->comb == GPU_COMB_DECAL ? t[3] : col[3];
                    break;
                }
            } else {
                memcpy(out, col, sizeof out);
            }
            if (gs_sim_trace && px == 18 && py == 185)
                printf("[probe] tri (%.1f,%.1f a%d) (%.1f,%.1f a%d) (%.1f,%.1f a%d)\n", x[0], y[0], v[0].rgba[3], x[1],
                       y[1], v[1].rgba[3], x[2], y[2], v[2].rgba[3]);
            if (gs_sim_trace && px == 18 && py == 185)
                printf("[probe] z %.9f d %.9f st %p comb %d out %.3f %.3f %.3f %.3f col %.3f %.3f %.3f %.3f\n", z, depth[py * GPU_W + px], (void *)st->tex,
                       st->comb, out[0], out[1], out[2], out[3], col[0], col[1], col[2], col[3]);
            if (!test(st->afunc, roundf(out[3] * 255), aref))
                continue;
            int i = py * GPU_W + px;
            if (!test(st->zfunc, z, depth[i])) {
                if (gs_sim_trace && px == 18 && py == 185)
                    printf("[probe] depth fail\n");
                continue;
            }
            if (st->zwrite)
                depth[i] = z;
            if (!st->cwrite)
                continue;
            uint32_t d = color[i];
            float dc[4];
            for (int k = 0; k < 4; k++)
                dc[k] = (float)((d >> (k * 8)) & 255) / 255.0f;
            if (st->blend) {
                float fs = factor(st->src, out[3], dc[3], ac), fd = factor(st->dst, out[3], dc[3], ac);
                for (int k = 0; k < 3; k++) {
                    float a = out[k] * fs, b = dc[k] * fd;
                    out[k] = clamp01(st->eq == GPU_EQ_ADD ? a + b : st->eq == GPU_EQ_SUB ? a - b : b - a);
                }
                if (st->aover)
                    out[3] = clamp01(out[3] + dc[3] * (1 - out[3]));
            }
            uint32_t o = 0;
            for (int k = 0; k < 4; k++)
                o |= (uint32_t)(st->cwrite >> k & 1 ? lroundf(clamp01(out[k]) * 255) : (long)((d >> (k * 8)) & 255)) << (k * 8);
            color[i] = o;
        }
}

/* SIM_NULL=1: rasterize nothing, so a run measures only the host's work (gs_hw, textures, VU1) */
static int sim_null(void)
{
    static int v = -1;
    if (v < 0)
        v = getenv("SIM_NULL") != NULL;
    return v;
}

static void draw(const struct gpu_state *st, int first, int count)
{
    if (sim_null())
        return;
    if (gs_sim_trace)
        printf("[sim] draw %d+%d tex %p comb %d blend %d eq %d src %d dst %d afunc %d aref %d z %d/%d cw %d "
               "v0 (%.1f,%.1f) st (%.3f,%.3f) rgba %02x%02x%02x%02x\n",
               first, count, st->tex, st->comb, st->blend, st->eq, st->src, st->dst, st->afunc, st->aref,
               st->zfunc, st->zwrite, st->cwrite, vbo[first].x, vbo[first].y, vbo[first].s, vbo[first].t,
               vbo[first].rgba[3], vbo[first].rgba[2], vbo[first].rgba[1], vbo[first].rgba[0]);
    for (int i = first; i + 2 < first + count; i += 3)
        triangle(st, &vbo[i]);
}

/* ---- 3D meshes: mesh.v.pica's arithmetic, then the GPU's clipping and rasterizing ---- */

static struct gpu_mesh_vertex mvbo[60000];

static struct gpu_mesh_vertex *get_mesh_vbo(int *cap)
{
    *cap = (int)(sizeof mvbo / sizeof mvbo[0]);
    return mvbo;
}

struct clipv {
    float c[4];  /* clip x, y, z, w */
    float tc[2]; /* texture coordinates as the shader outputs them (t flipped) */
    float col[4];
};

static float dp4(const float *a, const float *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3]; }
static float dp3(const float *a, const float *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

/* mesh.v.pica, line for line */
static void mesh_shade(const struct gpu_mesh_unif *u, const struct gpu_mesh_vertex *v, struct clipv *o)
{
    float x = dp4(u->pos[0], v->p), y = dp4(u->pos[1], v->p), zu = dp4(u->pos[2], v->p), w = dp4(u->pos[3], v->p);
    float t = zu * (1.0f / w);
    if (t < 0)
        t = 0;
    float neg_d = log2f(1.0f + t) * u->misc[0] - 1.0f;
    o->c[0] = x;
    o->c[1] = y;
    o->c[2] = neg_d * w;
    o->c[3] = w;
    for (int k = 0; k < 3; k++) {
        float l = dp3(u->light[k], v->n) * u->ka[k];
        if (l < 0)
            l = 0;
        l = l * u->kb[k] + u->amb[k];
        if (l > u->cmax[k])
            l = u->cmax[k];
        o->col[k] = floorf(l) * u->misc[2];
    }
    o->col[3] = u->misc[1];
    o->tc[0] = v->st[0] * u->tex[0] + u->tex[1];
    o->tc[1] = v->st[1] * u->tex[2] + u->tex[3];
}

static void lerpv(const struct clipv *a, const struct clipv *b, float f, struct clipv *o)
{
    for (int k = 0; k < 4; k++) {
        o->c[k] = a->c[k] + (b->c[k] - a->c[k]) * f;
        o->col[k] = a->col[k] + (b->col[k] - a->col[k]) * f;
    }
    for (int k = 0; k < 2; k++)
        o->tc[k] = a->tc[k] + (b->tc[k] - a->tc[k]) * f;
}

static float clamp255(float v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

/* clip space -> the 2D path's vertex (what gs.v.pica's input would have been) */
static void to_screen(const struct clipv *c, struct gpu_vertex *o)
{
    float w = c->c[3];
    o->x = (1.0f - c->c[1] / w) * 200.0f;
    o->y = (1.0f - c->c[0] / w) * 120.0f;
    o->z = -c->c[2] / w;
    o->w = w;
    o->s = c->tc[0];
    o->t = 1.0f - c->tc[1];
    for (int k = 0; k < 4; k++)
        o->rgba[k] = (uint8_t)lroundf(clamp255(c->col[k] * 255.0f));
}

/* Near-plane clipping (w > 0) in clip space, then the polygon as a fan. */
static void mesh_triangle(const struct gpu_state *st, const struct clipv *a, const struct clipv *b,
                          const struct clipv *c)
{
    const float eps = 1e-5f;
    const struct clipv *in[3] = {a, b, c};
    struct clipv poly[4];
    int n = 0;
    for (int i = 0; i < 3; i++) {
        const struct clipv *p = in[i], *q = in[(i + 1) % 3];
        int pin = p->c[3] > eps, qin = q->c[3] > eps;
        if (pin)
            poly[n++] = *p;
        if (pin != qin && n < 4)
            lerpv(p, q, (eps - p->c[3]) / (q->c[3] - p->c[3]), &poly[n++]);
    }
    for (int i = 1; i + 1 < n; i++) {
        struct gpu_vertex v[3];
        to_screen(&poly[0], &v[0]);
        to_screen(&poly[i], &v[1]);
        to_screen(&poly[i + 1], &v[2]);
        triangle(st, v);
    }
}

static void mesh_draw(const struct gpu_state *st, const struct gpu_mesh_unif *u, int prim, int first, int count)
{
    if (sim_null())
        return;
    static struct clipv cv[4096];
    if (count > 4096)
        count = 4096;
    for (int i = 0; i < count; i++)
        mesh_shade(u, &mvbo[first + i], &cv[i]);
    for (int i = 0; i + 2 < count; i += prim == GPU_PRIM_TRIANGLES ? 3 : 1) {
        if (prim == GPU_PRIM_FAN)
            mesh_triangle(st, &cv[0], &cv[i + 1], &cv[i + 2]);
        else
            mesh_triangle(st, &cv[i], &cv[i + 1], &cv[i + 2]);
    }
}

static void frame_begin(void)
{
    color = screen;
    depth = screen_depth;
    for (int i = 0; i < GPU_W * GPU_H; i++) {
        color[i] = 0xff000000u;
        depth[i] = 0;
    }
}

static void frame_end(void) { memcpy(shown, screen, sizeof shown); }

/* Off-screen targets: a texture whose texels are the target's pixels (row 0 at t = 0, as here) */
struct srt {
    struct stex t; /* first: sampled as a texture */
    float *depth;
};

static void *rt_create(void)
{
    struct srt *r = calloc(1, sizeof *r);
    r->t.w = GPU_W;
    r->t.h = GPU_H;
    r->t.px = calloc(GPU_W * GPU_H, 4);
    r->depth = calloc(GPU_W * GPU_H, sizeof *r->depth);
    return r;
}

static void rt_bind(void *p)
{
    struct srt *r = p;
    color = r ? r->t.px : screen;
    depth = r ? r->depth : screen_depth;
}

static void rt_coord(const void *p, float x, float y, float *s, float *t)
{
    (void)p;
    *s = x / GPU_W;
    *t = y / GPU_H;
}

static const struct gpu_backend backend = {tex_create, tex_strip, tex_done, tex_delete, get_vbo,
                                           draw, frame_begin, frame_end, NULL, get_mesh_vbo, mesh_draw,
                                           rt_create, rt_bind, rt_coord};

const struct gpu_backend *gs_sim_backend(void) { return &backend; }
const uint32_t *gs_sim_pixels(void) { return shown; }
#endif
