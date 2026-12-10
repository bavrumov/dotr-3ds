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
#include "watchdog.h"

#define VCAP 30000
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
#define MCAP 30000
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
        C3D_AlphaBlend(eqs[st->eq], GPU_BLEND_ADD, factors[st->src], factors[st->dst], GPU_ONE, GPU_ZERO);
        C3D_BlendingColor(st->const_alpha * 0x01010101u);
    } else {
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
    }
    C3D_AlphaTest(st->afunc != GPU_T_ALWAYS, tests[st->afunc], st->aref);
    C3D_DepthTest(true, tests[st->zfunc],
                  (GPU_WRITEMASK)((st->cwrite ? GPU_WRITE_COLOR : 0) | (st->zwrite ? GPU_WRITE_DEPTH : 0)));
}

static void draw(const struct gpu_state *st, int first, int count)
{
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
    if (!shot_buf)
        return;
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
    snprintf(name, sizeof name, "sdmc:/3ds/dotr/shot_%03d.rgba", shot_no++);
    FILE *f = fopen(name, "wb");
    if (f) {
        fwrite(shot_buf, 4, 240 * 400, f);
        fclose(f);
        printf("[gpu] screenshot %s\n", name);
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
    WD("frame_begin done");
    if (shot_buf)
        write_shot();
    C3D_RenderTargetClear(target, C3D_CLEAR_ALL, 0x000000ff, 0);
    C3D_FrameDrawOn(target);
    vbo_hi = 0;
    mvbo_hi = 0;
}

static void frame_end(void)
{
    flush_vbo();
    if (shot_wanted && !shot_buf)
        queue_shot();
    WD("C3D_FrameEnd");
    C3D_FrameEnd(0);
    WD("frame_end done");
}

static const struct gpu_backend backend = {tex_create, tex_strip, tex_done, tex_delete, get_vbo,
                                           draw, frame_begin, frame_end, sync, get_mesh_vbo, mesh_draw};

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
