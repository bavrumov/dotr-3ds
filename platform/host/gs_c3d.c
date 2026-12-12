/* citro3D backend for the GS translation (gs_gpu.h): draws to the top screen.
 *
 * Textures live in VRAM (the linear heap is too small for them): each is decoded in 8-row strips,
 * tiled (8x8 tiles, Morton order inside) into a linear staging ring, and copied over with the
 * GPU's texture copy, queued on citro3D's GX queue. The queue runs in order, so a copy lands before
 * any draw recorded after it. Copies are asynchronous: the ring is reused, and the queue (32
 * entries) emptied, only after a barrier that waits for everything queued. (C3D_SyncTextureCopy is
 * not synchronous inside a frame: it only queues.) Vertices go into one linear buffer per frame;
 * C3D_FrameBegin's sync makes the GPU finish the previous frame before it is reused. */
#ifdef __3DS__
#include "gs_gpu.h"

#include <3ds.h>
#include <citro3d.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gs_shbin.h"
#define WD_RENDER
#include "watchdog.h"

#define VCAP 12000 /* full buffers sync and start over (gs_hw restart_buffers) */
#define DISPLAY_TRANSFER_FLAGS                                                                     \
    (GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |               \
     GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) | \
     GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))

static C3D_RenderTarget *target;
static DVLB_s *dvlb;
static shaderProgram_s prog, mprog; /* gs.v.pica (2D, screen-space vertices), mesh.v.pica (VU1 batches) */
static C3D_AttrInfo attr2d, attrmesh;
static C3D_BufInfo buf2d, bufmesh;
static int bound = -1; /* 0: the 2D program is bound, 1: the mesh program */
static struct {
    int pos, light, ka, kb, amb, cmax, ktex, misc;
} mu; /* mesh.v.pica's uniform registers */
#define MCAP 20000
static struct gpu_mesh_vertex *mvbo;
static int mvbo_hi;
static struct gpu_vertex *vbo;
static u64 wait_ticks; /* CPU time spent waiting for the GPU or vsync */
static int vbo_hi; /* vertices written this frame (flushed before the GPU reads them) */

/* citro3D's context begins with its GX queue (citro3d internal.h); there's no public accessor */
extern u8 __C3D_Context[];
#define QUEUE ((gxCmdQueue_s *)__C3D_Context)

/* Textures live in linear (FCRAM) memory, which the GPU samples directly: the CPU tiles texels
 * straight into place. Uploading to VRAM through the GX copy engine wedged the GPU on hardware
 * when copies and mid-frame draws were mixed (watchdog: a copy or P3D never completing). */
struct ctex {
    C3D_Tex tex;
    int fmt;
};

static void flush_vbo(void)
{
    if (vbo_hi)
        GSPGPU_FlushDataCache(vbo, (u32)vbo_hi * sizeof *vbo);
    if (mvbo_hi)
        GSPGPU_FlushDataCache(mvbo, (u32)mvbo_hi * sizeof *mvbo);
}

static void bind_program(int which)
{
    if (bound == which)
        return;
    bound = which;
    C3D_BindProgram(which ? &mprog : &prog);
    C3D_SetAttrInfo(which ? &attrmesh : &attr2d);
    C3D_SetBufInfo(which ? &bufmesh : &buf2d);
}

static void *tex_create(int w, int h, int fmt)
{
    struct ctex *t = calloc(1, sizeof *t);
    if (!t)
        return NULL;
    if (!C3D_TexInit(&t->tex, (u16)w, (u16)h, fmt == GPU_FMT_RGBA8 ? GPU_RGBA8 : GPU_RGBA5551)) {
        free(t);
        return NULL;
    }
    t->fmt = fmt;
    return t;
}

/* Submit the draws recorded so far, wait until the GPU has run everything queued, and empty the
 * queue (before a texture still in use this frame is freed). Inside a frame the queue is stopped (C3D_FrameBegin stops it,
 * C3D_FrameEnd starts it), so start it first: waiting on a stopped queue returns at once. */
/* The frame's command buffer as C3D_FrameBegin set it up. GPUCMD_Split does not start the buffer
 * over: it moves its start past the part just submitted, so every mid-frame split leaves less room,
 * and a frame with enough splits (a full board: three monsters and both sides' cards) ran out and
 * stopped in GPUCMD_AddInternal (svcBreak). Once barrier() has waited for the GPU to finish the
 * submitted part, the whole buffer is free again. */
static u32 *cmd_base, cmd_size;
static void barrier(void)
{
    WD("barrier");
    flush_vbo();
    /* GX_CMDLIST_FLUSH: write the command list out of the CPU cache first (C3D_FrameEnd does).
     * Without it the GPU read part of a stale list and hung, at the first mid-frame barriers. */
    C3D_FrameSplit(GX_CMDLIST_FLUSH);
    u64 t0 = svcGetSystemTick();
    gxCmdQueueRun(QUEUE);
    gxCmdQueueWait(QUEUE, -1);
    wait_ticks += svcGetSystemTick() - t0;
    gxCmdQueueStop(QUEUE);
    gxCmdQueueClear(QUEUE); /* stays stopped, as citro3D expects inside a frame */
    u32 *a, size, offset;
    GPUCMD_GetBuffer(&a, &size, &offset);
    if (cmd_base && !offset && a != cmd_base) /* all submitted and finished: start over */
        GPUCMD_SetBuffer(cmd_base, cmd_size, 0);
}

static inline u32 morton(u32 x, u32 y)
{
    return (x & 1) | (y & 1) << 1 | (x & 2) << 1 | (y & 2) << 2 | (x & 4) << 2 | (y & 4) << 3;
}

static void tex_strip(void *p, int y0, const uint32_t *rgba)
{
    struct ctex *t = p;
    int w = t->tex.width;
    u32 bytes = (u32)w * 8 * (t->fmt == GPU_FMT_RGBA8 ? 4 : 2); /* one row of 8x8 tiles */
    u8 *dst = (u8 *)t->tex.data + (u32)(y0 >> 3) * bytes;
    if (t->fmt == GPU_FMT_RGBA8) {
        u32 *o = (u32 *)dst;
        for (u32 y = 0; y < 8; y++)
            for (u32 x = 0; x < (u32)w; x++)
                o[(x >> 3) * 64 + morton(x & 7, y)] = __builtin_bswap32(rgba[y * (u32)w + x]);
    } else {
        u16 *o = (u16 *)dst;
        for (u32 y = 0; y < 8; y++)
            for (u32 x = 0; x < (u32)w; x++) {
                u32 c = rgba[y * (u32)w + x];
                o[(x >> 3) * 64 + morton(x & 7, y)] =
                    (u16)(((c >> 3) & 31) << 11 | ((c >> 11) & 31) << 6 | ((c >> 19) & 31) << 1 | (c >> 31));
            }
    }
}

static void tex_done(void *p)
{
    struct ctex *t = p;
    GSPGPU_FlushDataCache(t->tex.data, t->tex.size); /* the GPU reads memory, not the CPU cache */
}

static void tex_delete(void *p)
{
    struct ctex *t = p;
    C3D_TexDelete(&t->tex);
    free(t);
}

static struct gpu_vertex *get_vbo(int *cap)
{
    *cap = VCAP;
    return vbo;
}

static const GPU_TESTFUNC tests[8] = {GPU_NEVER, GPU_ALWAYS, GPU_EQUAL, GPU_NOTEQUAL,
                                      GPU_LESS, GPU_LEQUAL, GPU_GREATER, GPU_GEQUAL};
static const GPU_BLENDFACTOR factors[8] = {GPU_ZERO, GPU_ONE, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA,
                                           GPU_DST_ALPHA, GPU_ONE_MINUS_DST_ALPHA, GPU_CONSTANT_ALPHA,
                                           GPU_ONE_MINUS_CONSTANT_ALPHA};
static const GPU_BLENDEQUATION eqs[3] = {GPU_BLEND_ADD, GPU_BLEND_SUBTRACT, GPU_BLEND_REVERSE_SUBTRACT};

static void apply_state(const struct gpu_state *st)
{
    C3D_TexEnv *env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    switch (st->comb) {
    case GPU_COMB_COLOR:
        C3D_TexEnvSrc(env, C3D_Both, GPU_PRIMARY_COLOR, 0, 0);
        C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
        break;
    case GPU_COMB_MODULATE:
    case GPU_COMB_MODULATE_RGB:
        C3D_TexEnvSrc(env, C3D_RGB, GPU_TEXTURE0, GPU_PRIMARY_COLOR, 0);
        C3D_TexEnvFunc(env, C3D_RGB, GPU_MODULATE);
        C3D_TexEnvScale(env, C3D_RGB, GPU_TEVSCALE_2);
        if (st->comb == GPU_COMB_MODULATE) {
            C3D_TexEnvSrc(env, C3D_Alpha, GPU_TEXTURE0, GPU_PRIMARY_COLOR, 0);
            C3D_TexEnvFunc(env, C3D_Alpha, GPU_MODULATE);
        } else {
            C3D_TexEnvSrc(env, C3D_Alpha, GPU_PRIMARY_COLOR, 0, 0);
            C3D_TexEnvFunc(env, C3D_Alpha, GPU_REPLACE);
        }
        break;
    default: /* DECAL */
        C3D_TexEnvSrc(env, C3D_RGB, GPU_TEXTURE0, 0, 0);
        C3D_TexEnvFunc(env, C3D_RGB, GPU_REPLACE);
        C3D_TexEnvSrc(env, C3D_Alpha, st->comb == GPU_COMB_DECAL ? GPU_TEXTURE0 : GPU_PRIMARY_COLOR, 0, 0);
        C3D_TexEnvFunc(env, C3D_Alpha, GPU_REPLACE);
        break;
    }
    if (st->tex) {
        struct ctex *t = st->tex;
        C3D_TexSetFilter(&t->tex, st->mag_linear ? GPU_LINEAR : GPU_NEAREST, GPU_LINEAR);
        C3D_TexSetWrap(&t->tex, st->wrap_s ? GPU_REPEAT : GPU_CLAMP_TO_EDGE,
                       st->wrap_t ? GPU_REPEAT : GPU_CLAMP_TO_EDGE);
        C3D_TexBind(0, &t->tex);
    }
    if (st->blend) {
        C3D_AlphaBlend(eqs[st->eq], GPU_BLEND_ADD, factors[st->src], factors[st->dst], GPU_ONE,
                       st->aover ? GPU_ONE_MINUS_SRC_ALPHA : GPU_ZERO);
        C3D_BlendingColor(st->const_alpha * 0x01010101u);
    } else {
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
    }
    C3D_AlphaTest(st->afunc != GPU_T_ALWAYS, tests[st->afunc], st->aref);
    C3D_DepthTest(true, tests[st->zfunc],
                  (GPU_WRITEMASK)((st->cwrite & GPU_WRITE_COLOR) | (st->zwrite ? GPU_WRITE_DEPTH : 0)));
}

/* citro3D's command buffer (C3D_DEFAULT_CMDBUF_SIZE) is emptied only at a frame end or a split;
 * a frame with very many draws (a third monster summoned) filled it, and GPUCMD_AddInternal
 * stops the program (svcBreak) when full. Near full: submit what is queued and wait (barrier
 * splits the list, which starts it over). */
static unsigned cmd_splits;
static void cmd_room(void)
{
    u32 *addr, size, offset;
    GPUCMD_GetBuffer(&addr, &size, &offset);
    if (size - offset < 4096) { /* words: well past one draw's state, uniforms and draw call */
        barrier();
        cmd_splits++;
    }
}
unsigned gs_c3d_cmd_splits(void) { return cmd_splits; }

static void draw(const struct gpu_state *st, int first, int count)
{
    cmd_room();
    const char *was = wd_where;
    WD("c3d draw");
    bind_program(0);
    apply_state(st);
    C3D_DrawArrays(GPU_TRIANGLES, first, count);
    WD(was);
    if (first + count > vbo_hi)
        vbo_hi = first + count;
}

static struct gpu_mesh_vertex *get_mesh_vbo(int *cap)
{
    *cap = MCAP;
    return mvbo;
}

static void unif(int loc, const float *v)
{
    C3D_FVec *o = C3D_FVUnifWritePtr(GPU_VERTEX_SHADER, loc, 1);
    o->x = v[0];
    o->y = v[1];
    o->z = v[2];
    o->w = v[3];
}

static void mesh_draw(const struct gpu_state *st, const struct gpu_mesh_unif *u, int prim, int first, int count)
{
    cmd_room();
    const char *was = wd_where;
    WD("c3d mesh");
    bind_program(1);
    apply_state(st);
    for (int i = 0; i < 4; i++)
        unif(mu.pos + i, u->pos[i]);
    for (int i = 0; i < 3; i++)
        unif(mu.light + i, u->light[i]);
    unif(mu.ka, u->ka);
    unif(mu.kb, u->kb);
    unif(mu.amb, u->amb);
    unif(mu.cmax, u->cmax);
    unif(mu.ktex, u->tex);
    unif(mu.misc, u->misc);
    C3D_DrawArrays(prim == GPU_PRIM_STRIP ? GPU_TRIANGLE_STRIP : prim == GPU_PRIM_FAN ? GPU_TRIANGLE_FAN : GPU_TRIANGLES,
                   first, count);
    if (first + count > mvbo_hi)
        mvbo_hi = first + count;
    WD(was);
}

static void sync(void) { barrier(); }

/* ---- render-to-texture ----
 * An off-screen target is a 256 x 512 RGBA8 texture in VRAM with its own depth buffer, drawn on
 * through a 240 x 400 viewport exactly like the (rotated) screen. Where a pixel of the screen's
 * layout lands in the texture is measured once at start-up (rt_calibrate: draw known rectangles,
 * read the texels back) rather than assumed: the mapping from screen pixel x, y to texel column and
 * row (in gs_c3d.c's own texture layout, row 0 first) is affine and kept in rtm. */
struct crt {
    struct ctex t; /* first: sampled as a texture */
    C3D_RenderTarget *rt;
    int fresh; /* not cleared yet */
};
#define RT_TW 256
#define RT_TH 512
static float rtm[6]; /* column = rtm[0] + rtm[1] x + rtm[2] y; row = rtm[3] + rtm[4] x + rtm[5] y */
static int rt_ok;
static struct crt *rt_spare; /* the calibration's target, handed out first */
static struct crt *rt_bound;

static struct crt *rt_alloc(void)
{
    struct crt *r = calloc(1, sizeof *r);
    if (!r)
        return NULL;
    if (!C3D_TexInitVRAM(&r->t.tex, RT_TW, RT_TH, GPU_RGBA8)) {
        free(r);
        return NULL;
    }
    r->t.fmt = GPU_FMT_RGBA8;
    r->rt = C3D_RenderTargetCreateFromTex(&r->t.tex, GPU_TEXFACE_2D, 0, GPU_RB_DEPTH24_STENCIL8);
    if (!r->rt) {
        C3D_TexDelete(&r->t.tex);
        free(r);
        return NULL;
    }
    r->fresh = 1;
    return r;
}

static void put_rect(struct gpu_vertex *o, float x0, float y0, float x1, float y1, u32 abgr)
{
    const float xy[6][2] = {{x0, y0}, {x1, y0}, {x0, y1}, {x1, y0}, {x1, y1}, {x0, y1}};
    for (int i = 0; i < 6; i++) {
        o[i].x = xy[i][0];
        o[i].y = xy[i][1];
        o[i].z = 0.5f;
        o[i].w = 1.0f;
        o[i].s = o[i].t = 0;
        memcpy(o[i].rgba, &abgr, 4);
    }
}

/* Bounding box of the texels matching (want: 1 red, 2 blue or red) */
static void rt_box(const u32 *px, int want, int box[4])
{
    box[0] = box[2] = 1 << 30;
    box[1] = box[3] = -1;
    for (int row = 0; row < RT_TH; row++)
        for (int col = 0; col < RT_TW; col++) {
            u32 p = px[((u32)(row >> 3) * (RT_TW / 8) + (u32)(col >> 3)) * 64 + morton((u32)col & 7, (u32)row & 7)];
            int r = (int)(p >> 24) > 128, b = (int)((p >> 8) & 255) > 128; /* stored as RRGGBBAA */
            if (want == 1 ? !r : !(r || b))
                continue;
            if (col < box[0]) box[0] = col;
            if (col > box[1]) box[1] = col;
            if (row < box[2]) box[2] = row;
            if (row > box[3]) box[3] = row;
        }
}

static void rt_calibrate(void)
{
    struct crt *r = rt_alloc();
    if (!r) {
        printf("[gpu] render-to-texture: no VRAM for a target\n");
        return;
    }
    C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
    C3D_RenderTargetClear(r->rt, C3D_CLEAR_ALL, 0, 0);
    C3D_FrameDrawOn(r->rt);
    C3D_SetViewport(0, 0, 240, 400);
    struct gpu_state st;
    memset(&st, 0, sizeof st);
    st.comb = GPU_COMB_COLOR;
    st.afunc = GPU_T_ALWAYS;
    st.zfunc = GPU_T_ALWAYS;
    st.cwrite = 15;
    put_rect(&vbo[0], 0, 0, GPU_W, GPU_H, 0xffff0000u); /* blue, everywhere */
    put_rect(&vbo[6], 0, 0, 100, 60, 0xff0000ffu);      /* red, the top left corner */
    draw(&st, 0, 12);
    flush_vbo();
    C3D_FrameEnd(0);
    C3D_FrameBegin(C3D_FRAME_SYNCDRAW); /* waits for the GPU to finish the frame above */
    C3D_FrameEnd(0);
    vbo_hi = 0;
    GSPGPU_InvalidateDataCache(r->t.tex.data, r->t.tex.size);
    int all[4], red[4];
    rt_box(r->t.tex.data, 2, all);
    rt_box(r->t.tex.data, 1, red);
    int w = all[1] - all[0] + 1, h = all[3] - all[2] + 1;
    int rw = red[1] - red[0] + 1, rh = red[3] - red[2] + 1;
    printf("[gpu] render-to-texture calibration: screen at columns %d-%d rows %d-%d, corner at %d-%d / %d-%d\n",
           all[0], all[1], all[2], all[3], red[0], red[1], red[2], red[3]);
    if (abs(w - 240) > 2 || abs(h - 400) > 2 || abs(rw - 60) > 2 || abs(rh - 100) > 2) {
        printf("[gpu] render-to-texture: unexpected layout, off\n");
        return; /* the target stays allocated but unused */
    }
    /* columns follow y, rows follow x; the corner (small x, y) says which end is 0 */
    int cup = red[0] - all[0] < all[1] - red[1], rup = red[2] - all[2] < all[3] - red[3];
    rtm[0] = cup ? (float)all[0] : (float)(all[1] + 1);
    rtm[1] = 0;
    rtm[2] = cup ? 1.0f : -1.0f;
    rtm[3] = rup ? (float)all[2] : (float)(all[3] + 1);
    rtm[4] = rup ? 1.0f : -1.0f;
    rtm[5] = 0;
    printf("[gpu] render-to-texture: column = %g %+g y, row = %g %+g x\n", rtm[0], rtm[2], rtm[3], rtm[4]);
    rt_ok = 1;
    r->fresh = 1;
    rt_spare = r;
}

static void *rt_create(void)
{
    if (!rt_ok)
        return NULL;
    if (rt_spare) {
        struct crt *r = rt_spare;
        rt_spare = NULL;
        return r;
    }
    return rt_alloc();
}

static void rt_bind(void *p)
{
    struct crt *r = p;
    if (rt_bound) /* write the target's framebuffer cache out before anything samples it */
        GPUCMD_AddWrite(GPUREG_FRAMEBUFFER_FLUSH, 1);
    rt_bound = r;
    if (!r) {
        C3D_FrameDrawOn(target);
        return;
    }
    if (r->fresh) {
        C3D_RenderTargetClear(r->rt, C3D_CLEAR_ALL, 0, 0);
        r->fresh = 0;
    }
    C3D_FrameDrawOn(r->rt);
    C3D_SetViewport(0, 0, 240, 400);
}

static void rt_coord(const void *p, float x, float y, float *s, float *t)
{
    (void)p;
    *s = (rtm[0] + rtm[1] * x + rtm[2] * y) * (1.0f / RT_TW);
    *t = (rtm[3] + rtm[4] * x + rtm[5] * y) * (1.0f / RT_TH);
}

/* Screenshots: the finished frame, copied out of VRAM before the next frame clears it, written
 * to the SD card as 240x400 RGBA (the render target's own rotated layout). */
static int shot_wanted;
static int shot_no;
static u32 *shot_buf; /* queued copy of the last frame, written once the GPU is done */
void gs_c3d_screenshot(void) { shot_wanted = 1; }

/* Capture inside the frame: citro3D queues the copy behind the frame's draws, and
 * C3D_FrameBegin's wait finishes it. The blocking form outside a frame clears the
 * queue, dropping citro3D's own copy to the screen, and hangs the frame pacing. */
static void queue_shot(void)
{
    shot_wanted = 0;
    shot_buf = linearAlloc(240 * 400 * 4);
    if (!shot_buf) {
        printf("[gpu] screenshot failed: no 375 KB of linear memory free\n");
        return;
    }
    C3D_SyncDisplayTransfer((u32 *)target->frameBuf.colorBuf, GX_BUFFER_DIM(240, 400), shot_buf,
                            GX_BUFFER_DIM(240, 400),
                            GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
                                GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) |
                                GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGBA8) |
                                GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO));
}

static void write_shot(void)
{
    GSPGPU_InvalidateDataCache(shot_buf, 240 * 400 * 4);
    char name[64];
    FILE *f;
    for (;;) { /* the first unused number: earlier runs' screenshots are kept */
        snprintf(name, sizeof name, "sdmc:/3ds/dotr/shot_%03d.rgba", shot_no++);
        f = fopen(name, "rb");
        if (!f || shot_no > 999)
            break;
        fclose(f);
    }
    if (f)
        fclose(f);
    f = fopen(name, "wb");
    if (f) {
        size_t ok = fwrite(shot_buf, 4, 240 * 400, f);
        fclose(f);
        printf("[gpu] screenshot %s%s\n", name, ok == 240 * 400 ? "" : " (write failed)");
    } else {
        printf("[gpu] screenshot failed: cannot create %s\n", name);
    }
    linearFree(shot_buf);
    shot_buf = NULL;
}

static void frame_begin(void)
{
    WD("C3D_FrameBegin");
    u64 t0 = svcGetSystemTick();
    C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
    wait_ticks += svcGetSystemTick() - t0;
    GPUCMD_GetBuffer(&cmd_base, &cmd_size, NULL);
    WD("frame_begin done");
    if (shot_buf)
        write_shot();
    C3D_RenderTargetClear(target, C3D_CLEAR_ALL, 0x000000ff, 0);
    C3D_FrameDrawOn(target);
    rt_bound = NULL;
    vbo_hi = 0;
    mvbo_hi = 0;
}

static void frame_end(void)
{
    if (rt_bound)
        rt_bind(NULL);
    flush_vbo();
    if (shot_wanted && !shot_buf)
        queue_shot();
    WD("C3D_FrameEnd");
    C3D_FrameEnd(0);
    WD("frame_end done");
}

static const struct gpu_backend backend = {tex_create, tex_strip, tex_done, tex_delete, get_vbo,
                                           draw, frame_begin, frame_end, sync, get_mesh_vbo, mesh_draw,
                                           rt_create, rt_bind, rt_coord};

const struct gpu_backend *gs_c3d_backend(void)
{
    C3D_Init(C3D_DEFAULT_CMDBUF_SIZE);
    target = C3D_RenderTargetCreate(240, 400, GPU_RB_RGBA8, GPU_RB_DEPTH24_STENCIL8);
    C3D_RenderTargetSetOutput(target, GFX_TOP, GFX_LEFT, DISPLAY_TRANSFER_FLAGS);
    dvlb = DVLB_ParseFile((u32 *)gs_shbin, gs_shbin_size);
    shaderProgramInit(&prog);
    shaderProgramSetVsh(&prog, &dvlb->DVLE[0]);
    shaderProgramInit(&mprog);
    shaderProgramSetVsh(&mprog, &dvlb->DVLE[1]);
    shaderInstance_s *msh = mprog.vertexShader;
    mu.pos = shaderInstanceGetUniformLocation(msh, "pos");
    mu.light = shaderInstanceGetUniformLocation(msh, "light");
    mu.ka = shaderInstanceGetUniformLocation(msh, "ka");
    mu.kb = shaderInstanceGetUniformLocation(msh, "kb");
    mu.amb = shaderInstanceGetUniformLocation(msh, "amb");
    mu.cmax = shaderInstanceGetUniformLocation(msh, "cmax");
    mu.ktex = shaderInstanceGetUniformLocation(msh, "ktex");
    mu.misc = shaderInstanceGetUniformLocation(msh, "misc");
    AttrInfo_Init(&attr2d);
    AttrInfo_AddLoader(&attr2d, 0, GPU_FLOAT, 4);         /* x, y, z, w */
    AttrInfo_AddLoader(&attr2d, 1, GPU_FLOAT, 2);         /* s, t */
    AttrInfo_AddLoader(&attr2d, 2, GPU_UNSIGNED_BYTE, 4); /* rgba */
    AttrInfo_Init(&attrmesh);
    AttrInfo_AddLoader(&attrmesh, 0, GPU_FLOAT, 4); /* position */
    AttrInfo_AddLoader(&attrmesh, 1, GPU_FLOAT, 3); /* normal */
    AttrInfo_AddLoader(&attrmesh, 2, GPU_FLOAT, 2); /* s, t */
    vbo = linearAlloc(VCAP * sizeof *vbo);
    mvbo = linearAlloc(MCAP * sizeof *mvbo);
    BufInfo_Init(&buf2d);
    BufInfo_Add(&buf2d, vbo, sizeof *vbo, 3, 0x210);
    BufInfo_Init(&bufmesh);
    BufInfo_Add(&bufmesh, mvbo, sizeof *mvbo, 3, 0x210);
    bind_program(0);
    C3D_CullFace(GPU_CULL_NONE);
    rt_calibrate();
    return &backend;
}

/* GPU time of the last frame, ms */
float gs_c3d_gpu_ms(void) { return C3D_GetDrawingTime(); }
#endif

/* For the watchdog: the GPU command queue's counters (queued, submitted, completed). */
void gs_c3d_queue_state(unsigned *num, unsigned *cur, unsigned *last)
{
    *num = QUEUE->numEntries;
    *cur = QUEUE->curEntry;
    *last = QUEUE->lastEntry;
}

/* For the watchdog: describe the queued GX commands ("P3D 4096", "copy 65536 ...") into buf. */
void gs_c3d_queue_dump(char *buf, unsigned size)
{
    unsigned used = 0;
    buf[0] = 0;
    for (unsigned i = 0; i < QUEUE->numEntries && used + 48 < size; i++) {
        const u32 *d = QUEUE->entries[i].data;
        switch (d[0] & 0xff) {
        case 1: used += snprintf(buf + used, size - used, " %u:P3D %lu", i, (unsigned long)d[2]); break;
        case 2: used += snprintf(buf + used, size - used, " %u:fill", i); break;
        case 3: used += snprintf(buf + used, size - used, " %u:display", i); break;
        case 4:
            used += snprintf(buf + used, size - used, " %u:copy %lu %08lx->%08lx", i, (unsigned long)d[3],
                             (unsigned long)d[1], (unsigned long)d[2]);
            break;
        default: used += snprintf(buf + used, size - used, " %u:cmd%lu", i, (unsigned long)(d[0] & 0xff)); break;
        }
    }
}

/* For the watchdog, once, on a hang: save the first unfinished P3D command list and this frame's
 * vertex buffers to the SD card, with a header of their addresses (decoded on the Mac:
 * tools/pica_dump.py). The GPU reads physical addresses; the header maps them back. */
void gs_c3d_hang_dump(void (*save)(const char *path, const void *p, unsigned n))
{
    gxCmdQueue_s *q = QUEUE;
    for (unsigned i = q->lastEntry; i < q->numEntries; i++) {
        const u32 *d = q->entries[i].data;
        if ((d[0] & 0xff) != 1)
            continue;
        u32 hdr[8] = {0x504943u, d[1], osConvertVirtToPhys((void *)d[1]), d[2], (u32)vbo,
                      osConvertVirtToPhys(vbo), (u32)mvbo, osConvertVirtToPhys(mvbo)};
        save("/3ds/dotr/hang_hdr.bin", hdr, sizeof hdr);
        save("/3ds/dotr/hang_cmd.bin", (const void *)d[1], d[2]);
        save("/3ds/dotr/hang_vbo.bin", vbo, (unsigned)vbo_hi * sizeof *vbo);
        save("/3ds/dotr/hang_mvbo.bin", mvbo, (unsigned)mvbo_hi * sizeof *mvbo);
        return;
    }
}

void gxCmdQueueInterrupt(GSPGPU_Event irq); /* libctru's queue handler: global, not in its headers */

/* For the watchdog: if everything was sent and only the last command never reported done,
 * deliver its completion interrupt by hand. Returns 1 if it did. */
int gs_c3d_queue_kick(void)
{
    gxCmdQueue_s *q = QUEUE;
    if (!q->numEntries || q->curEntry != q->numEntries || q->lastEntry + 1 != q->numEntries)
        return 0;
    switch (q->entries[q->lastEntry].data[0] & 0xff) {
    case 1: gxCmdQueueInterrupt(GSPGPU_EVENT_P3D); break;
    case 2: gxCmdQueueInterrupt(GSPGPU_EVENT_PSC0); break;
    case 3:
    case 4: gxCmdQueueInterrupt(GSPGPU_EVENT_PPF); break;
    default: gxCmdQueueInterrupt(GSPGPU_EVENT_DMA); break;
    }
    return 1;
}

/* Microseconds spent waiting for the GPU (and vsync) since the last call. */
unsigned gs_c3d_wait_us(void)
{
    u64 t = wait_ticks;
    wait_ticks = 0;
    return (unsigned)(t / (SYSCLOCK_ARM11 / 1000000));
}
