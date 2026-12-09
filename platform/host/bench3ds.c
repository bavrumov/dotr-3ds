/* 3DS GPU benchmark (hold R at launch): the costs the citro3D GS translation depends on, measured
 * on synthetic data (gradients and noise, nothing from the game).
 *
 *  1. GS local-memory uploads (IMAGE transfers through gs_dma), the generic per-pixel path vs
 *     the CT32 fast path: the title re-sends about 350 KB of textures every frame.
 *  2. CPU palette conversion of a 640x448 8-bit texture with a 256-entry CLUT, written straight
 *     into a GPU-tiled RGBA5551 texture (the PICA200 has no paletted formats).
 *  3. GPU: N alpha-blended full-screen textured quads per frame on the top screen.
 * Results go to the console and the log. */
#ifdef __3DS__
#include "gs.h"
#include "segmem.h"

#include <3ds.h>
#include <citro2d.h>
#include <citro3d.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static u64 now_us(void) { return svcGetSystemTick() / (SYSCLOCK_ARM11 / 1000000); }

/* Index of texel (x, y) in a GPU-tiled texture of width w: 8x8 tiles, Morton order inside. */
static inline u32 tiled(u32 x, u32 y, u32 w)
{
    u32 m = (x & 1) | (y & 1) << 1 | (x & 2) << 1 | (y & 2) << 2 | (x & 4) << 2 | (y & 4) << 3;
    return ((y >> 3) * (w >> 3) + (x >> 3)) * 64 + m;
}

/* A GIF IMAGE upload of w x h CT32 pixels at block bp, as the game sends it (BITBLTBUF, TRXPOS,
 * TRXREG, TRXDIR by A+D, then the IMAGE tag and data), built in PS2 memory at addr. */
static u32 build_upload(u32 addr, u32 bp, u32 w, u32 h, u32 seed)
{
    u64 *q = (u64 *)dotr_ptr(addr, 16 * 6 + w * h * 4);
    int n = 0;
    q[n++] = 0x1000000000008004ull; q[n++] = 0xe;              /* GIF tag: A+D x4 */
    q[n++] = (u64)bp << 32 | (u64)(w / 64) << 48; q[n++] = 0x50; /* BITBLTBUF, CT32 */
    q[n++] = 0; q[n++] = 0x51;                                    /* TRXPOS */
    q[n++] = (u64)w | (u64)h << 32; q[n++] = 0x52;                /* TRXREG */
    q[n++] = 0; q[n++] = 0x53;                                    /* TRXDIR host->local */
    u32 qw = w * h / 4;
    q[n++] = 0x0800000000008000ull | qw; q[n++] = 0;             /* GIF tag: IMAGE, EOP */
    u32 *d = (u32 *)&q[n];
    for (u32 i = 0; i < w * h; i++)
        d[i] = (seed += 0x9e3779b9u);
    return (u32)(n / 2) + qw;
}

void dotr_bench3ds(void)
{
    printf("\x1b[33m[bench]\x1b[0m GPU benchmark (synthetic data)\n");

    /* 1. uploads: 22 transfers of 64x64 CT32 (352 KB), as on the title screen */
    const u32 addr = 0x01800000u; /* scratch area in PS2 RAM (nothing runs) */
    u32 qwc = build_upload(addr, 0x2000, 64, 64, 1);
    for (int fast = 0; fast < 2; fast++) {
        gs_fast_uploads = fast;
        u64 t0 = now_us();
        for (int rep = 0; rep < 10; rep++)
            for (int i = 0; i < 22; i++)
                gs_dma(0x1000a000u, addr, qwc);
        printf("[bench] uploads, %s path: %.1f ms per 352 KB\n", fast ? "fast" : "generic",
               (now_us() - t0) / 10000.0);
    }
    gs_fast_uploads = 1;

    /* 2 and 3 need citro3D */
    C3D_Init(C3D_DEFAULT_CMDBUF_SIZE);
    C2D_Init(C2D_DEFAULT_MAX_OBJECTS);
    C2D_Prepare();
    C3D_RenderTarget *top = C2D_CreateScreenTarget(GFX_TOP, GFX_LEFT);

    C3D_Tex tex;
    if (!C3D_TexInit(&tex, 1024, 512, GPU_RGBA5551)) {
        printf("[bench] texture alloc failed\n");
        return;
    }
    u16 *texels = (u16 *)tex.data;
    static u8 index8[640 * 448];
    static u16 clut[256];
    for (int i = 0; i < 256; i++)
        clut[i] = (u16)(((i & 31) << 11) | (((i >> 2) & 31) << 6) | ((255 - i) >> 3) << 1 | 1);
    u32 seed = 7;
    for (int y = 0; y < 448; y++)
        for (int x = 0; x < 640; x++)
            index8[y * 640 + x] = (u8)((x + y) ^ ((seed = seed * 1103515245u + 12345u) >> 28));

    u64 t0 = now_us();
    for (int rep = 0; rep < 10; rep++) {
        for (u32 y = 0; y < 448; y++) {
            const u8 *src = &index8[y * 640];
            u32 ty = 511 - y; /* the GPU's texture rows run bottom-up */
            for (u32 x = 0; x < 640; x++)
                texels[tiled(x, ty, 1024)] = clut[src[x]];
        }
        GSPGPU_FlushDataCache(tex.data, tex.size);
    }
    printf("[bench] palette 640x448 -> tiled: %.1f ms\n", (now_us() - t0) / 10000.0);
    C3D_TexSetFilter(&tex, GPU_LINEAR, GPU_LINEAR);

    Tex3DS_SubTexture sub = {640, 448, 0.0f, 1.0f, 640.0f / 1024.0f, 1.0f - 448.0f / 512.0f};
    C2D_Image img = {&tex, &sub};
    C2D_ImageTint tint;
    C2D_PlainImageTint(&tint, C2D_Color32(255, 255, 255, 160), 1.0f);

    static const int layers[] = {1, 4, 16, 32};
    for (unsigned k = 0; k < sizeof layers / sizeof layers[0]; k++) {
        int n = layers[k], frames = 60;
        float gpu = 0;
        u64 t1 = now_us();
        for (int f = 0; f < frames; f++) {
            C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
            C2D_TargetClear(top, C2D_Color32(0, 0, 0, 255));
            C2D_SceneBegin(top);
            for (int i = 0; i < n; i++)
                C2D_DrawImageAt(img, (float)(i % 4), 0.0f, 0.5f, &tint, 400.0f / 640.0f, 240.0f / 448.0f);
            C3D_FrameEnd(0);
            if (f >= 2) /* the drawing time reported is the previous frame's */
                gpu += C3D_GetDrawingTime();
        }
        printf("[bench] GPU %2d full-screen quads: %.2f ms GPU, %.1f ms/frame\n", n,
               gpu / (frames - 2), (now_us() - t1) / 1000.0 / frames);
    }
    printf("[bench] done (vsync caps a frame at 16.7 ms)\n");
    C3D_TexDelete(&tex);
    C2D_Fini();
    C3D_Fini();
}
#endif
