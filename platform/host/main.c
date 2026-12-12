/* dotr-headless: native host for the wasm32 build of the decomp (translated to C by wasm2c).
 *
 * It instantiates the module over the PS2 address space (segmem.c: separate regions behind a
 * 16 MB segment table, the ELF's load segment copied to 0x100000), makes every function with a known PS2 address callable at that address (indirect
 * calls through code addresses stored in the game's data), serves the disc from the ISO image,
 * and runs the headless duel driver (platform/wasm/driver.c). */
#include "game.h"
#include "gs_thread.h"
#include "gs.h"
#include "vu1.h"
#include "vu1_hle.h"
#include "gs_gpu.h"
#include "iso.h"
#include "sound.h"
#include "memcard.h"
#include "segmem.h"
#include "watchdog.h"
#include "wasm-rt.h"

#include <dirent.h>
#include <setjmp.h>
#ifdef __3DS__
#include <3ds.h>
#include <malloc.h>
#include <sys/iosupport.h>
#else
#include <execinfo.h>
#include <mach-o/dyld.h>
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifndef DOTR_DEFAULT_ELF
#define DOTR_DEFAULT_ELF ""
#endif
#ifndef DOTR_DEFAULT_ISO_DIR
#define DOTR_DEFAULT_ISO_DIR ""
#endif

#define PS2_RAM_SIZE 0x02000000u
#define CODE_TABLE_SIZE 0x00290000u /* game code ends below 0x290000 (ELF_MAP.md) */

struct w2c_env { int unused; };
struct w2c_wasi__snapshot__preview1 { int unused; };

static w2c_game game;

static void die(const char *msg)
{
    fprintf(stderr, "dotr-headless: %s\n", msg);
    exit(2);
}

static u64 host_ms(void)
{
#ifdef __3DS__
    return osGetTime();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000u + (u64)ts.tv_nsec / 1000000u;
#endif
}

static u64 host_us(void)
{
#ifdef __3DS__
    return svcGetSystemTick() / (SYSCLOCK_ARM11 / 1000000u);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000000u + (u64)ts.tv_nsec / 1000u;
#endif
}

/* ---- frame timing (host_frame) ---- */
#define FRAME_MAX 65536
#define FRAME_BUDGET_US 16667u
static u32 frame_us[FRAME_MAX];
static u8 frame_mode[FRAME_MAX];
static u32 frame_io_us[FRAME_MAX], frame_io_kb[FRAME_MAX];
static u32 io_us, io_bytes; /* disc reads since the last frame mark */
static int frame_count;
static u64 frame_last;

static int cmp_u32(const void *a, const void *b)
{
    u32 x = *(const u32 *)a, y = *(const u32 *)b;
    return x < y ? -1 : x > y;
}

static void frame_report(void)
{
    int n = frame_count;
    if (n == 0)
        return;
    static u32 sorted[FRAME_MAX];
    u64 sum = 0, io_sum = 0, kb_sum = 0;
    int over = 0, over2 = 0;
    for (int i = 0; i < n; i++) {
        io_sum += frame_io_us[i];
        kb_sum += frame_io_kb[i];
        sorted[i] = frame_us[i];
        sum += frame_us[i];
        over += frame_us[i] > FRAME_BUDGET_US;
        over2 += frame_us[i] > 2 * FRAME_BUDGET_US;
    }
    qsort(sorted, (size_t)n, sizeof sorted[0], cmp_u32);
#define PCT(p) (sorted[(int)((u64)(n - 1) * (p) / 1000)] / 1000.0)
    printf("[frames] %d frames, mean %.2f ms; p50 %.2f p90 %.2f p99 %.2f p99.9 %.2f max %.2f ms\n", n,
           sum / 1000.0 / n, PCT(500), PCT(900), PCT(990), PCT(999), PCT(1000));
#undef PCT
    printf("[frames] over 16.7 ms: %d (%.1f%%); over 33.3 ms: %d\n", over, 100.0 * over / n, over2);
    printf("[frames] disc reads: %llu KB in %.1f ms (%.0f KB/s)\n", (unsigned long long)kb_sum, io_sum / 1000.0,
           io_sum ? kb_sum * 1e6 / io_sum : 0.0);
    /* the 10 slowest, by frame number (match them against the [frame N] lines above) */
    u32 cut = sorted[n > 10 ? n - 10 : 0];
    printf("[frames] slowest (frame: total ms, of which disc ms / KB):\n");
    for (int i = 0, shown = 0; i < n && shown < 10; i++)
        if (frame_us[i] >= cut) {
            printf("[frames]  #%d: %.1f ms, disc %.1f ms / %u KB\n", i, frame_us[i] / 1000.0,
                   frame_io_us[i] / 1000.0, (unsigned)frame_io_kb[i]);
            shown++;
        }
}

/* ---- pad input (host_pad) ----
 * macOS: a script, --input "F:MASK[/HOLD],...": from frame F hold the buttons MASK (hex, the
 * host_pad layout in platform/wasm/platform.h) for HOLD frames (default 4). 3DS: the real buttons.
 * Port 1 never has buttons held. */
#define INPUT_MAX 256
static struct { int frame, hold; u32 mask; } input_script[INPUT_MAX];
static int input_count;
static int cur_frame; /* the frame being run (host_frame(f) ends frame f) */
static int pace_60; /* 3DS boot mode: hold each frame to 1/60 s so a person can press buttons */

static int parse_input(const char *spec)
{
    while (*spec && input_count < INPUT_MAX) {
        char *end;
        int f = (int)strtol(spec, &end, 10);
        if (*end != ':')
            return 0;
        u32 mask = (u32)strtoul(end + 1, &end, 16);
        int hold = 4;
        if (*end == '/')
            hold = (int)strtol(end + 1, &end, 10);
        input_script[input_count].frame = f;
        input_script[input_count].mask = mask;
        input_script[input_count].hold = hold;
        input_count++;
        if (*end == ',')
            end++;
        else if (*end)
            return 0;
        spec = end;
    }
    return 1;
}

#ifdef __3DS__
static u32 pad_3ds;
static u32 pad_from_3ds(u32 k)
{
    u32 b = 0;
    if (k & (KEY_DUP | KEY_CPAD_UP)) b |= 0x1000;
    if (k & (KEY_DRIGHT | KEY_CPAD_RIGHT)) b |= 0x2000;
    if (k & (KEY_DDOWN | KEY_CPAD_DOWN)) b |= 0x4000;
    if (k & (KEY_DLEFT | KEY_CPAD_LEFT)) b |= 0x8000;
    if (k & KEY_START) b |= 0x0800;
    if (k & KEY_SELECT) b |= 0x0100;
    /* A = cross (the USA build confirms with cross), B = circle, X = triangle, Y = square */
    if (k & KEY_A) b |= 0x0040;
    if (k & KEY_B) b |= 0x0020;
    if (k & KEY_X) b |= 0x0010;
    if (k & KEY_Y) b |= 0x0080;
    if (k & KEY_L) b |= 0x0004;
    if (k & KEY_R) b |= 0x0008;
    if (k & KEY_ZL) b |= 0x0001; /* New 3DS only */
    if (k & KEY_ZR) b |= 0x0002;
    return b;
}
#endif

/* host_draw_wanted: the game may skip building 3D models' packets on frames that are not drawn.
 * Kept whole when the VU1 interpreter or the check runs (they decode every frame) and with
 * DOTR_NO_MODEL_SKIP. */
static int model_skip = 1;
/* The game thread's draw flag for the frame being run. gs_draw is the graphics side's: the same
 * without the render queue, and set from the queue's frame records with it (gs_thread.c). */
static int main_draw = 1;
/* host_mark: the game thread's profiler label (the driver's frame parts, Main_Draw's parts). */
static const char *const mark_names[24] = {
    "g load model", "g pad+sound", "g file", "g mode act", "g view req", "g unit req", "g draw setup",
    "g flip", "g vsync+pad", "g between", "g view pipe", "g battle stage", "g duel stage", "g zsort",
    "g mode draw", "g text", "g stage after", "g motion blur", "g draw units", "g effects", "g cards",
    "g mode draw after", "g fades", "g mode draw last"};
const char *game_label = "game";
/* host_draw_skip: Main_Draw parts left out of undrawn frames, a mask of host_mark ids
 * (DOTR_DRAW_SKIP=hex on macOS). */
/* Default: the duel stage (12), its second pass (16), units (18) and cards (20). Tutorial, 59
 * frames: the game's flow unchanged; cards and the second pass change no pixel; the stage and
 * units only shift where an animation (a highlight's pulse, a leader's turn) is in its cycle.
 * Leaving out the mode's own drawing (14, 21) breaks frames and the flow. */
#define DRAW_SKIP_DEFAULT 0x151000u
unsigned draw_skip_mask = DRAW_SKIP_DEFAULT;
u32 w2c_env_host_draw_wanted(struct w2c_env *env);
u32 w2c_env_host_draw_skip(struct w2c_env *env, u32 id)
{
    (void)env;
    return id < 32 && (draw_skip_mask >> id & 1) && !w2c_env_host_draw_wanted(env);
}
void w2c_env_host_mark(struct w2c_env *env, u32 id)
{
    (void)env;
    game_label = id < 24 ? mark_names[id] : "game";
    WD(game_label);
}

/* host_frame_speed: 1 everywhere; DOTR_FRAME_SPEED=n (macOS) gives n in duels and the campaign. */
int frame_speed_cfg = 1;
u32 w2c_env_host_frame_speed(struct w2c_env *env, u32 top)
{
    (void)env;
    return (top == 1 || top == 11) ? (u32)frame_speed_cfg : 1;
}

u32 w2c_env_host_draw_wanted(struct w2c_env *env)
{
    (void)env;
    return main_draw || !model_skip || gs_vu1 || !gs_vu1_hle || gs_vu1_check;
}

u32 w2c_env_host_pad(struct w2c_env *env, u32 port)
{
    (void)env;
    if (port != 0)
        return 0;
    u32 b = 0;
    for (int i = 0; i < input_count; i++)
        if (cur_frame >= input_script[i].frame && cur_frame < input_script[i].frame + input_script[i].hold)
            b |= input_script[i].mask;
#ifdef __3DS__
    b |= pad_3ds;
#endif
    return b;
}

/* ---- graphics (gs.c): DMA kicks, and frame dumps for checking the renderer ----
 * --dump DIR writes the displayed frame as DIR/frame_NNNNN.ppm for the frames in --dump-frames
 * (a list "F,F,..." or "every:N"), with a [gs] line of that frame's counters. */
static const char *dump_dir;
static int dump_every;
#define DUMP_MAX 64
static int dump_list[DUMP_MAX], dump_count;
static uint32_t *dump_px; /* 640 x 512, allocated on first dump */
static int trace_frame = -1; /* --gs-trace F: print frame F's primitives */

/* GPU translation on (gs_hw.c): always on the 3DS (citro3D); on macOS with --gpu-sim, which draws
 * through a model of the 3DS pipeline instead of the reference GS. */
static int gpu_on;
static uint32_t peek_addr; /* --peek ADDR: print that PS2 byte every 1000 frames (debugging) */
static int no_draw; /* --no-draw: rasterize only the frames --dump-frames asks for */
#ifdef __3DS__
float gs_c3d_gpu_ms(void);
void gs_c3d_screenshot(void);
void gs_c3d_queue_state(unsigned *num, unsigned *cur, unsigned *last);
void gs_c3d_queue_dump(char *buf, unsigned size);
int gs_c3d_queue_kick(void);
void gs_c3d_hang_dump(void (*save)(const char *path, const void *p, unsigned n));
unsigned gs_c3d_wait_us(void);
static double gpu_ms_sum, gpu_ms_max;

#endif

/* GS time per frame, split by whether the frame was rasterized. */
static u32 gs_us_frame;
static u64 gs_us_draw, gs_us_nodraw;
int gs_frames_draw; static int gs_frames_nodraw;
static u32 gs_us_draw_max;

void w2c_env_host_gs_sync(struct w2c_env *env)
{
    (void)env;
    u64 t0 = host_us();
    gs_thread_sync();
    gs_us_frame += (u32)(host_us() - t0);
}

void w2c_env_host_dma(struct w2c_env *env, u32 chan, u32 addr, u32 qwc)
{
    (void)env;
    u64 t0 = host_us();
    if (gs_thread_mode) {
        gs_thread_dma(chan, addr, qwc);
    } else {
        WD(WD_GRAPHICS);
        gs_dma(chan, addr, qwc);
    }
    gs_us_frame += (u32)(host_us() - t0);
    WD(game_label);
}

static void gs_report(void)
{
    vu1_report();
    printf("[gs] uploads: %llu transfers, %.1f MB; skipped as identical: %llu (%.1f MB); checksums reused "
           "(source pages unwritten) %llu\n",
           gs_upload_stats.transfers, (double)gs_upload_stats.words * 4 / 1048576.0, gs_upload_stats.skipped,
           (double)gs_upload_stats.skipped_words * 4 / 1048576.0, gs_upload_unread);
    {
        extern unsigned long long gs_unpack_skipped;
        printf("[gs] deferred uploads: %llu (%.1f MB); pages written out later %llu, lost %llu (source changed); "
               "batch UNPACKs skipped on undrawn frames %llu\n",
               gs_upload_stats.deferred, (double)gs_upload_stats.deferred_words * 4 / 1048576.0,
               gs_upload_stats.written_out, gs_upload_stats.lost, gs_unpack_skipped);
    }
    if (gs_vu1_check)
        vu1_hle_check_report();
    {
        extern unsigned gs_unpack_kinds[64][4];
        static const char *fmt[16] = {"S-32", "S-16", "S-8", "?", "V2-32", "V2-16", "V2-8", "?",
                                      "V3-32", "V3-16", "V3-8", "?", "V4-32", "V4-16", "V4-8", "V4-5"};
        for (int k = 0; k < 16; k++)
            for (int m = 0; m < 4; m++)
                if (gs_unpack_kinds[k][m])
                    printf("[vif] unpack %s%s%s: %u\n", fmt[k], m & 1 ? " masked" : "", m & 2 ? " unsigned" : "",
                           gs_unpack_kinds[k][m]);
    }
#ifndef __3DS__
    {
        const char *dump = getenv("DOTR_VU1_DUMP"); /* debug: VU1 micro and data memory at exit */
        FILE *f = dump ? fopen(dump, "wb") : NULL;
        if (f) {
            fwrite(vu1_micro, 1, VU1_MICRO_SIZE, f);
            fwrite(vu1_mem, 1, VU1_MEM_SIZE, f);
            fclose(f);
        }
    }
#endif
    if (gs_frames_draw)
        printf("[gs] %d drawn frames: mean %.1f ms, max %.1f\n", gs_frames_draw,
               gs_us_draw / 1000.0 / gs_frames_draw, gs_us_draw_max / 1000.0);
    if (gs_frames_nodraw)
        printf("[gs] %d undrawn frames: mean %.2f ms\n", gs_frames_nodraw,
               gs_us_nodraw / 1000.0 / gs_frames_nodraw);
    if (gpu_on) {
        const struct gs_hw_stats *h = &gs_hw_stats;
        int n = gs_frames_draw ? gs_frames_draw : 1;
        printf("[gpu] %u batches, %u vertices (%.0f and %.0f a frame), dropped %u, off-screen %u "
               "(%u reads of them skipped), fog %u, mid-frame syncs %u (buffers full %u)\n",
               h->batches, h->verts, (double)h->batches / n, (double)h->verts / n, h->dropped, h->offscreen,
               h->rtt_skipped, h->fog, h->syncs, h->restarts);
        printf("[gpu] meshes: %u draws, %u vertices (%.0f and %.0f a frame), %u not drawn; VU1 batches %u, "
               "%u not decoded; %u triangles non-finite, %u clipped\n",
               h->meshes, h->mesh_verts, (double)h->meshes / n, (double)h->mesh_verts / n, h->mesh_other,
               vu1_hle_batches, vu1_hle_unknown, h->mesh_bad, gs_hw_mesh_clipped);
        printf("[gpu] VU1 batches that reused the previous batch's state: %u\n", h->mesh_state_reused);
        {
            extern unsigned long long gs_wr_stat[2][4][2];
            static const char *why[3] = {"partial/odd transfer", "not deferrable", "deferred page written out"};
            for (int d = 0; d < 2; d++) for (int w = 0; w < 3; w++)
                printf("[gs] upload writes %s frames, %s: %llu, %.1f MB\n", d ? "drawn" : "skipped", why[w], gs_wr_stat[d][w][0], gs_wr_stat[d][w][1] * 4 / 1048576.0);
            extern unsigned long long gs_up_stat[2][2][2];
            for (int d = 0; d < 2; d++) for (int t = 0; t < 2; t++)
                printf("[vif] unpacks %s frames, %s: %llu, %.1f MB\n", d ? "drawn" : "skipped", t ? "double-buffered" : "fixed address", gs_up_stat[d][t][0], gs_up_stat[d][t][1] * 4 / 1048576.0);
            extern unsigned long long vu1_hle_skin_verts, vu1_hle_skin_bones, vu1_hle_skin_batches;
            printf("[gpu] skinned (bone-animated) batches %llu, vertices %llu (%.0f a frame), bones per vertex %.2f\n",
                   vu1_hle_skin_batches, vu1_hle_skin_verts, (double)vu1_hle_skin_verts / n,
                   vu1_hle_skin_verts ? (double)vu1_hle_skin_bones / (double)vu1_hle_skin_verts : 0.0);
            extern unsigned long long vu1_hle_skin_ticks, vu1_hle_skin_loads, gs_hw_mesh_ticks;
#ifdef __3DS__
            const double tick_ns = 1e9 / SYSCLOCK_ARM11, cyc = 1.0; /* a tick is a CPU cycle */
#else
            const double tick_ns = 1.0, cyc = 0.268; /* ns; as 268 MHz cycles */
#endif
            {
                unsigned long long t0 = 0, t1 = 0;
#ifdef __3DS__
                t0 = svcGetSystemTick();
                for (int i = 0; i < 1000; i++)
                    (void)svcGetSystemTick();
                t1 = svcGetSystemTick();
#endif
                printf("[time] reading the clock costs %.0f cycles\n", (double)(t1 - t0) / 1000.0);
            }
            printf("[time] skinning %.0f ms, %.0f %s a bone, %.2f matrix loads a bone; mesh path %.0f ms, %.0f %s a batch, "
                   "%.0f a vertex\n",
                   vu1_hle_skin_ticks * tick_ns / 1e6,
                   vu1_hle_skin_bones ? vu1_hle_skin_ticks * cyc / (double)vu1_hle_skin_bones : 0.0,
                   tick_ns == 1.0 ? "268MHz-cycles(ns based)" : "cycles",
                   vu1_hle_skin_bones ? (double)vu1_hle_skin_loads / (double)vu1_hle_skin_bones : 0.0,
                   gs_hw_mesh_ticks * tick_ns / 1e6,
                   vu1_hle_batches ? gs_hw_mesh_ticks * cyc / (double)vu1_hle_batches : 0.0,
                   tick_ns == 1.0 ? "268MHz-cycles(ns based)" : "cycles",
                   h->mesh_verts ? gs_hw_mesh_ticks * cyc / (double)h->mesh_verts : 0.0);
        }
        printf("[gpu] textures: %u hits, %u found by contents, %u decoded (%u texels, %.1f ms), "
               "hashing %.1f ms, %u evicted, %u failed; %u live, %u KB; at most %u KB in one frame\n",
               h->tex_hits, h->tex_rehash, h->tex_new, h->texels, h->decode_us / 1000.0, h->hash_us / 1000.0,
               h->tex_evict, h->tex_fail, h->tex_live, h->tex_bytes / 1024, h->frame_tex_max / 1024);
        printf("[gpu] texture decode split: tiling %.1f ms, cache flush %.1f ms (the rest reads texels)\n",
               h->tile_us / 1000.0, h->flush_us / 1000.0);
#ifdef __3DS__
        printf("[gpu] GPU drawing time: mean %.2f ms, max %.2f ms\n", gpu_ms_sum / n, gpu_ms_max);
        extern unsigned gs_c3d_cmd_splits(void);
        printf("[gpu] command buffer near full: %u splits\n", gs_c3d_cmd_splits());
#endif
    }
}

#ifdef __3DS__
/* Buttons seen held at any sample since the game last read the pad. A drawn frame can take far
 * longer than a button tap, so sampling only at frame boundaries misses presses; the latch makes
 * every press last at least one game frame (its release then gives the game its edge). */
static u32 keys_latch;
static void poll_keys(void)
{
    hidScanInput();
    keys_latch |= hidKeysHeld();
}
#endif

static int dump_wanted(int f)
{
    if (!dump_dir)
        return 0;
    if (dump_every)
        return f % dump_every == 0;
    for (int i = 0; i < dump_count; i++)
        if (dump_list[i] == f)
            return 1;
    return 0;
}

static void dump_frame(int f)
{
    const struct gs_stats *s = &gs_stats;
    printf("[gs] frame %d: kicks %u tags %u direct %u qw, image %u qw, unpack %u mscal %u mpg %u, "
           "giftags %u, prims pt %u ln %u tri %u/%u/%u spr %u, px %u, clut %u, fail z %u a %u da %u\n",
           f, s->kicks, s->tags, s->direct_qw, s->image_qw, s->unpacks, s->mscal, s->mpg, s->giftags,
           s->prims[0], s->prims[1] + s->prims[2], s->prims[3], s->prims[4], s->prims[5], s->prims[6],
           s->pixels, s->clut_loads, s->zfail, s->afail, s->datefail);
    gs_debug();
#ifndef __3DS__
    if (gpu_on) {
        char gpath[1024];
        snprintf(gpath, sizeof gpath, "%s/frame_%05d_gpu.ppm", dump_dir, f);
        FILE *g = fopen(gpath, "wb");
        if (g) {
            const uint32_t *px = gs_sim_pixels();
            fprintf(g, "P6\n%d %d\n255\n", GPU_W, GPU_H);
            for (int i = 0; i < GPU_W * GPU_H; i++) {
                uint8_t c[3] = {(uint8_t)px[i], (uint8_t)(px[i] >> 8), (uint8_t)(px[i] >> 16)};
                fwrite(c, 1, 3, g);
            }
            fclose(g);
        }
        return;
    }
#endif
    int w, h;
    if (!dump_px && !(dump_px = malloc(640 * 512 * sizeof *dump_px)))
        return;
    if (!gs_display(dump_px, &w, &h)) {
        printf("[gs] frame %d: no display buffer yet\n", f);
        return;
    }
    char path[1024];
    snprintf(path, sizeof path, "%s/frame_%05d.ppm", dump_dir, f);
    FILE *out = fopen(path, "wb");
    if (!out)
        return;
    fprintf(out, "P6\n%d %d\n255\n", w, h);
    for (int i = 0; i < w * h; i++) {
        uint8_t px[3] = {(uint8_t)dump_px[i], (uint8_t)(dump_px[i] >> 8), (uint8_t)(dump_px[i] >> 16)};
        fwrite(px, 1, 3, out);
    }
    fclose(out);
}

#ifdef __3DS__
/* Automatic frame skipping: the game's logic advances one step per frame, so a slow drawn frame
 * slows the whole game. A clock advances 1/60 s per game frame; while the game is behind it, the
 * next frame's drawing is skipped (the logic and the GS state, transfers and palettes, still run;
 * the screen keeps the last picture), up to SKIP_MAX in a row so the picture keeps moving. Long
 * stalls (disc loads) reset the clock instead of being caught up. SELECT+R fast-forwards: the
 * game runs flat out and one frame in FAST_EVERY is drawn. */
#define SKIP_MAX 6
#define FAST_EVERY 15
static int draw_next_frame(int fast)
{
    static u64 clock;
    static int skipped;
    u64 t = host_us();
    clock += FRAME_BUDGET_US;
    if (!clock || fast)
        clock = t;
    else if (t > clock + 200000) /* a long stall (disc load, or a very slow frame): don't try to catch it up */
        clock = t - 200000;
    int draw = fast ? skipped + 1 >= FAST_EVERY : t <= clock || skipped >= SKIP_MAX;
    skipped = draw ? 0 : skipped + 1;
    return draw;
}
#endif

#ifdef __3DS__
/* Sampling profiler: a thread above the main thread's priority, on the same core, wakes every
 * millisecond and counts the progress mark (WD) the main thread last passed. Reported with the
 * perf line as "[prof]": share of the samples per section (waits for the GPU or vsync show as
 * the section that waits: barrier, C3D_FrameBegin, C3D_FrameEnd). */
#define PROF_SLOTS 48
static struct { const char *where; unsigned n; } prof[PROF_SLOTS], prof_r[PROF_SLOTS];
static volatile unsigned prof_total, prof_lost, prof_total_r;
static void prof_count(typeof(prof[0]) *tab, const char *w, volatile unsigned *total)
{
    unsigned k = 0;
    while (k < PROF_SLOTS && tab[k].where && tab[k].where != w)
        k++;
    if (k == PROF_SLOTS) {
        prof_lost++;
        return;
    }
    tab[k].where = w;
    tab[k].n++;
    (*total)++;
}
static volatile int prof_quit;
static Thread prof_thread;
static void prof_main(void *arg)
{
    (void)arg;
    while (!prof_quit) {
        svcSleepThread(1000 * 1000LL);
        const char *w = wd_where;
        if (w == wd_graphics) /* the game thread runs the graphics path itself: its own marks */
            w = wd_where_r;
        prof_count(prof, w, &prof_total);
        if (gs_thread_mode == GS_THREAD_ON) /* the render thread on core 1 */
            prof_count(prof_r, wd_where_r, &prof_total_r);
    }
}
static void prof_report_tab(typeof(prof[0]) *tab, volatile unsigned *ptotal, const char *name)
{
    unsigned total = *ptotal;
    if (!total)
        return;
    char line[768];
    int used = snprintf(line, sizeof line, "[prof] %s%u samples:", name, total);
    unsigned done[PROF_SLOTS] = {0};
    for (int r = 0; r < 24; r++) { /* the largest first */
        int best = -1;
        for (int k = 0; k < PROF_SLOTS && tab[k].where; k++)
            if (!done[k] && tab[k].n && (best < 0 || tab[k].n > tab[best].n))
                best = k;
        if (best < 0 || used > (int)sizeof line - 48)
            break;
        done[best] = 1;
        used += snprintf(line + used, sizeof line - (size_t)used, " %s %.1f%%", tab[best].where,
                         100.0 * tab[best].n / total);
    }
    printf("%s\n", line);
    for (int k = 0; k < PROF_SLOTS; k++)
        tab[k].n = 0;
    *ptotal = 0;
}
static void prof_report(void)
{
    prof_report_tab(prof, &prof_total, gs_thread_mode == GS_THREAD_ON ? "game thread, " : "");
    prof_report_tab(prof_r, &prof_total_r, "render thread (core 1), ");
}
static void prof_start(void) { prof_thread = threadCreate(prof_main, NULL, 8 * 1024, 0x18, -2, false); }
static void prof_stop(void)
{
    prof_quit = 1;
    if (prof_thread) {
        threadJoin(prof_thread, U64_MAX);
        threadFree(prof_thread);
    }
}

/* A timing line every PERF_EVERY frames, so a crash or a hard power-off still leaves numbers:
 * mean and worst frame, and where the mean went (game logic, GS translation on the CPU, of it
 * texture decoding, waiting for the GPU or vsync, disc), plus the GPU's own drawing time. */
#define PERF_EVERY 600
static struct { u64 total, gs, wait, disc; u32 worst; double gpu; int n, drawn; } perf;
static void hud_frame(u32 total_us, int drawn);
static void perf_frame(u32 total_us, u32 gs_us, u32 disc_us, float gpu_ms, int drawn)
{
    hud_frame(total_us, drawn);
    perf.drawn += drawn;
    static u32 dec_before;
    perf.total += total_us;
    perf.gs += gs_us;
    perf.wait += gs_c3d_wait_us();
    perf.disc += disc_us;
    perf.gpu += gpu_ms; /* per frame, so "gpu" is the GPU's share of the mean frame */
    if (total_us > perf.worst)
        perf.worst = total_us;
    if (++perf.n < PERF_EVERY)
        return;
    double n = perf.n;
    u32 dec = gs_hw_stats.decode_us + gs_hw_stats.hash_us;
    if (gs_thread_mode == GS_THREAD_ON) { /* two threads: the game's frame, and the renderer's busy time */
        static u64 copy_before, waitq_before, busy_before;
        u64 copy = gs_thread_copy_us(), waitq = gs_thread_wait_us(), busy = gs_thread_busy_us;
        printf("[perf] %d fr, %d drawn: %.1f ms (max %.0f); game thread: game %.1f, queue copy %.1f, waiting for "
               "renderer %.1f, disc %.1f; render thread busy %.1f (tex %.1f, gpu/vsync wait %.1f); gpu %.1f\n",
               perf.n, perf.drawn, perf.total / 1e3 / n, perf.worst / 1e3,
               (double)(perf.total - perf.gs - perf.disc) / 1e3 / n, (copy - copy_before) / 1e3 / n,
               (waitq - waitq_before) / 1e3 / n, perf.disc / 1e3 / n, (busy - busy_before) / 1e3 / n,
               (dec - dec_before) / 1e3 / n, perf.wait / 1e3 / n, perf.gpu / n);
        copy_before = copy;
        waitq_before = waitq;
        busy_before = busy;
        dec_before = dec;
        memset(&perf, 0, sizeof perf);
        prof_report();
        return;
    }
    printf("[perf] %d fr, %d drawn: %.1f ms (max %.0f); game %.1f, gs %.1f (tex %.1f), wait %.1f, "
           "disc %.1f; gpu %.1f\n",
           perf.n, perf.drawn, perf.total / 1e3 / n, perf.worst / 1e3,
           (double)(perf.total - perf.gs - perf.disc) / 1e3 / n, (double)(perf.gs - perf.wait) / 1e3 / n,
           (dec - dec_before) / 1e3 / n, perf.wait / 1e3 / n, perf.disc / 1e3 / n, perf.gpu / n);
    dec_before = dec;
    memset(&perf, 0, sizeof perf);
    prof_report();
}
#endif

#ifndef __3DS__
/* DOTR_PROF=1 (Mac): the 3DS's sampling profiler, every 100 us, kept apart for drawn and skipped
 * frames (the 3DS draws one frame in seven). Shares are of all samples, so drawn + skipped = 100%;
 * the Mac is ~270x faster, but where the time goes is close to the 3DS's. */
#include <pthread.h>
#define MPROF_SLOTS 64
static struct { const char *where; unsigned long long n; } mprof[2][MPROF_SLOTS];
static unsigned long long mprof_total;
static volatile int mprof_quit;
static pthread_t mprof_thread;
static int mprof_on;
static void *mprof_main(void *arg)
{
    (void)arg;
    while (!mprof_quit) {
        usleep(100);
        const char *w = wd_where;
        if (w == wd_graphics)
            w = wd_where_r;
        if (!w)
            continue;
        int d = main_draw ? 1 : 0, k = 0;
        while (k < MPROF_SLOTS && mprof[d][k].where && mprof[d][k].where != w)
            k++;
        if (k == MPROF_SLOTS)
            continue;
        mprof[d][k].where = w;
        mprof[d][k].n++;
        mprof_total++;
    }
    return NULL;
}
static void mac_prof_start(void)
{
    mprof_on = getenv("DOTR_PROF") != NULL;
    if (mprof_on)
        pthread_create(&mprof_thread, NULL, mprof_main, NULL);
}
static void mac_prof_stop(void)
{
    if (!mprof_on)
        return;
    mprof_quit = 1;
    pthread_join(mprof_thread, NULL);
    for (int d = 1; d >= 0; d--) {
        unsigned long long sum = 0;
        for (int k = 0; k < MPROF_SLOTS && mprof[d][k].where; k++)
            sum += mprof[d][k].n;
        printf("[prof] %s frames: %.1f%% of samples:", d ? "drawn" : "skipped", 100.0 * sum / (mprof_total ? mprof_total : 1));
        int done[MPROF_SLOTS] = {0};
        for (int r = 0; r < 24; r++) {
            int best = -1;
            for (int k = 0; k < MPROF_SLOTS && mprof[d][k].where; k++)
                if (!done[k] && (best < 0 || mprof[d][k].n > mprof[d][best].n))
                    best = k;
            if (best < 0)
                break;
            done[best] = 1;
            printf(" %s %.1f%%", mprof[d][best].where, 100.0 * mprof[d][best].n / mprof_total);
        }
        printf("\n");
    }
}
#endif

/* ---- imports: env ---- */
/* The render queue's callbacks (gs_thread.c), on the render thread. */
static volatile float render_gpu_ms; /* the GPU time of the frame it last finished */
static void render_frame_end(void)
{
    float g = 0;
    if (gs_draw) {
        gs_hw_frame();
#ifdef __3DS__
        g = gs_c3d_gpu_ms();
        gpu_ms_sum += g;
        if (g > gpu_ms_max)
            gpu_ms_max = g;
#endif
    }
    render_gpu_ms = g;
    gs_stats_reset();
    gs_dirty_frame_end();
}
static void render_set_draw(int draw, int trace)
{
    gs_draw = draw;
    if (draw)
        gs_frame_draw();
    gs_trace = trace;
}

u32 w2c_env_host_snd(struct w2c_env *env, u32 op, u32 a, u32 b, u32 c)
{
    (void)env;
    return (u32)snd_cmd((int)op, (int)a, (int)b, (int)c);
}

u32 w2c_env_host_frame(struct w2c_env *env, u32 frame, u32 mode)
{
    (void)env;
    snd_frame();
    u64 now = host_us();
    int f = (int)frame;
    WD("host_frame");
    if (gs_thread_mode) { /* the renderer finishes the frame; this may wait for the one before */
        u64 t0 = host_us();
        gs_thread_frame();
        gs_us_frame += (u32)(host_us() - t0);
    }
    if (gpu_on) {
#ifdef __3DS__
        float g = gs_thread_mode ? render_gpu_ms : 0;
#endif
        if (gs_draw && !gs_thread_mode) { /* a skipped frame leaves the GPU frame open: the screen keeps the last picture */
            u64 t0 = host_us();
            WD(WD_GRAPHICS);
            gs_hw_frame();
            gs_us_frame += (u32)(host_us() - t0);
#ifdef __3DS__
            g = gs_c3d_gpu_ms();
            gpu_ms_sum += g;
            if (g > gpu_ms_max)
                gpu_ms_max = g;
#endif
        }
#ifdef __3DS__
        static u64 perf_prev;
        if (f >= 0 && perf_prev) /* wall time from the last frame mark: game, GS and waits */
            perf_frame((u32)(now - perf_prev), gs_us_frame, io_us, g, main_draw);
        perf_prev = now;
#endif
    }
    if (f >= 0 && dump_wanted(f)) {
        gs_thread_drain();
        dump_frame(f);
    }
    if (f >= 0) {
        if (main_draw) {
            gs_us_draw += gs_us_frame;
            gs_frames_draw++;
            if (gs_us_frame > gs_us_draw_max)
                gs_us_draw_max = gs_us_frame;
        } else {
            gs_us_nodraw += gs_us_frame;
            gs_frames_nodraw++;
        }
    }
    gs_us_frame = 0;
    if (!gs_thread_mode) /* threaded: the render thread does it as it finishes the frame */
        gs_dirty_frame_end();
    int next_trace = trace_frame >= 0 && f + 1 == trace_frame;
    if (!gs_thread_mode) {
        gs_stats_reset();
        gs_trace = next_trace;
    }
#ifndef __3DS__
    { /* debug: DOTR_GIF_LOG=prefix with DOTR_GIF_LOG_FRAME=N writes prefix.p1/.p2/.p3 for frame N */
        static int log_frame = -2;
        if (log_frame == -2)
            log_frame = getenv("DOTR_GIF_LOG_FRAME") ? atoi(getenv("DOTR_GIF_LOG_FRAME")) : -1;
        if (gs_giflog[0]) {
            for (int k = 0; k < 3; k++) {
                fclose(gs_giflog[k]);
                gs_giflog[k] = NULL;
            }
            fclose(gs_giflog_all);
            gs_giflog_all = NULL;
        }
        if (log_frame >= 0 && f + 1 == log_frame && getenv("DOTR_GIF_LOG"))
            for (int k = 0; k < 3; k++) {
                char path[1024];
                snprintf(path, sizeof path, "%s.p%d", getenv("DOTR_GIF_LOG"), k + 1);
                gs_giflog[k] = fopen(path, "wb");
            }
        if (log_frame >= 0 && f + 1 == log_frame && getenv("DOTR_GIF_LOG")) {
            char path[1024];
            snprintf(path, sizeof path, "%s.all", getenv("DOTR_GIF_LOG"));
            gs_giflog_all = fopen(path, "wb");
        }
        if (log_frame >= 0 && f + 1 == log_frame && getenv("DOTR_GIF_LOG")) { /* and VRAM at the frame start */
            extern const uint32_t *gs_vram_words;
            char path[1024];
            snprintf(path, sizeof path, "%s.vram", getenv("DOTR_GIF_LOG"));
            FILE *vf = fopen(path, "wb");
            if (vf) {
                fwrite(gs_vram_words, 4, 1 << 20, vf);
                fclose(vf);
            }
        }
    }
#endif
#ifndef __3DS__
    {
        extern int gs_sim_trace;
        gs_sim_trace = gpu_on && gs_trace;
    }
#endif
    if (f >= 0 && f < FRAME_MAX) {
        frame_us[f] = (u32)(now - frame_last);
        frame_mode[f] = (u8)mode;
        frame_io_us[f] = io_us;
        frame_io_kb[f] = (io_bytes + 1023) / 1024;
        if (f + 1 > frame_count)
            frame_count = f + 1;
    }
    io_us = io_bytes = 0;
    cur_frame = f + 1;
    if (no_draw) {
        static int every = -1; /* DOTR_DRAW_EVERY=7: also draw every 7th frame, as the 3DS's frame skip does */
        if (every < 0)
            every = getenv("DOTR_DRAW_EVERY") ? atoi(getenv("DOTR_DRAW_EVERY")) : 0;
        main_draw = dump_wanted(f + 1) || dump_wanted(f + 2) || (every > 0 && (f + 1) % every == 0);
    }
    if (peek_addr && f % 1000 == 0)
        printf("[peek] frame %d: 0x%08x = 0x%02x\n", f, (unsigned)peek_addr, *(uint8_t *)dotr_ptr(peek_addr, 1));
#ifdef __3DS__
    if (pace_60 && !gpu_on) { /* with the GPU on, C3D_FrameBegin holds frames to 60 Hz */
        u64 target = frame_last + FRAME_BUDGET_US;
        u64 t = host_us();
        if (t < target)
            svcSleepThread((s64)(target - t) * 1000);
    }
    hidScanInput();
    u32 keys = hidKeysHeld() | keys_latch;
    keys_latch = 0;
    static u32 keys_before;
    if (gpu_on && (keys & ~keys_before & KEY_TOUCH)) { /* tap the touch screen: save the frame */
        printf("[frame %5d] screenshot requested\n", f);
        gs_c3d_screenshot();
    }
    if ((keys & (KEY_SELECT | KEY_L)) == (KEY_SELECT | KEY_L) &&
        (keys_before & (KEY_SELECT | KEY_L)) != (KEY_SELECT | KEY_L)) { /* test switch: cycle the models */
        static const char *const what[3] = {"all drawn", "board and monster models hidden", "all 3D models hidden"};
        vu1_hle_models = (vu1_hle_models + 1) % 3;
        printf("[frame %5d] models: %s\n", f, what[vu1_hle_models]);
    }
    if ((keys & (KEY_SELECT | KEY_X)) == (KEY_SELECT | KEY_X) &&
        (keys_before & (KEY_SELECT | KEY_X)) != (KEY_SELECT | KEY_X)) { /* test switch: undrawn-frame skips */
        draw_skip_mask = draw_skip_mask ? 0 : DRAW_SKIP_DEFAULT;
        printf("[frame %5d] undrawn frames: %s\n", f, draw_skip_mask ? "stage, units, cards skipped" : "built in full");
    }
    keys_before = keys;
    if ((keys & (KEY_SELECT | KEY_L)) == (KEY_SELECT | KEY_L)) /* not passed to the game */
        keys &= ~(u32)(KEY_SELECT | KEY_L);
    if ((keys & (KEY_SELECT | KEY_X)) == (KEY_SELECT | KEY_X))
        keys &= ~(u32)(KEY_SELECT | KEY_X);
    int fast = (keys & (KEY_SELECT | KEY_R)) == (KEY_SELECT | KEY_R);
    if (fast) /* the fast-forward combination is not passed to the game */
        keys &= ~(u32)(KEY_SELECT | KEY_R);
    if (gpu_on)
        main_draw = draw_next_frame(fast);
    pad_3ds = pad_from_3ds(keys);
    int stop = !aptMainLoop() || (keys & (KEY_L | KEY_R | KEY_START)) == (KEY_L | KEY_R | KEY_START);
#else
    int stop = 0;
#endif
#ifdef __3DS__
    if (f == 200) { /* how much main heap is left once the title is loaded */
        struct mallinfo mi = mallinfo();
        printf("[host] heap at frame 200: %u KB in use, %u KB free of %u KB\n", (unsigned)(mi.uordblks / 1024),
               (unsigned)((envGetHeapSize() - mi.uordblks) / 1024), (unsigned)(envGetHeapSize() / 1024));
    }
#endif
    if (gs_thread_mode)
        gs_thread_set_draw(main_draw, next_trace);
    else {
        gs_draw = main_draw;
        if (gs_draw)
            gs_frame_draw();
    }
    frame_last = host_us(); /* leave the driver's own logging (and pacing) between frames out */
    WD(game_label);
    return (u32)stop;
}
u32 w2c_env_host_disc_find(struct w2c_env *env, u32 path, u32 sector, u32 size)
{
    (void)env;
    uint32_t s, n;
    if (!iso_find((const char *)dotr_ptr(path, 1), &s, &n))
        return 0;
    memcpy(dotr_ptr(sector, 4), &s, 4);
    memcpy(dotr_ptr(size, 4), &n, 4);
    dotr_mark(sector, 4);
    dotr_mark(size, 4);
    return 1;
}

/* libmc commands for the memory card (memcard.c); see host_mc in platform/wasm/platform.h */
u32 w2c_env_host_mc(struct w2c_env *env, u32 op, u32 port, u32 a, u32 b, u32 c, u32 d)
{
    (void)env;
    (void)d;
    int r;
    switch (op) {
    case 1: r = dotr_mc_present((int)port); break;
    case 2: r = dotr_mc_open((int)port, (const char *)dotr_ptr(a, 1), (int)b); break;
    case 3: r = dotr_mc_close((int)a); break;
    case 4: r = dotr_mc_seek((int)a, (int)b, (int)c); break;
    case 5: r = dotr_mc_read((int)a, dotr_ptr(b, c), (int)c); dotr_mark(b, c); break;
    case 6: r = dotr_mc_write((int)a, dotr_ptr(b, c), (int)c); break;
    case 10: r = dotr_mc_flush((int)a); break;
    case 11: r = dotr_mc_mkdir((int)port, (const char *)dotr_ptr(a, 1)); break;
    case 12: r = dotr_mc_chdir((int)port, (const char *)dotr_ptr(a, 1)); break;
    case 13: r = dotr_mc_getdir((int)port, (const char *)dotr_ptr(a, 1), (int)b, c ? dotr_ptr(c, 64 * b) : NULL); dotr_mark(c, 64 * b); break;
    default: r = -1; break;
    }
    static const char *const names[14] = {0, 0, "open", "close", "seek", "read", "write", 0, 0, 0,
                                          "flush", "mkdir", "chdir", "getdir"};
    int named = op == 2 || op >= 11;
    if (op != 1 && op < 14 && names[op]) /* the save/load steps, in the log */
        printf("[mc] %s %s-> %d\n", names[op], named ? (const char *)dotr_ptr(a, 1) : "", r);
    return (u32)r;
}

u32 w2c_env_host_disc_read(struct w2c_env *env, u32 sector, u32 offset, u32 dst, u32 length)
{
    (void)env;
    u64 t0 = host_us();
    WD("disc");
    u32 n = (u32)iso_read(sector, offset, dotr_ptr(dst, length), length);
    dotr_mark(dst, length);
    WD(game_label);
    io_us += (u32)(host_us() - t0);
    io_bytes += n;
    return n;
}

void w2c_env_host_write(struct w2c_env *env, u32 fd, u32 text, u32 length)
{
    (void)env;
    fwrite(dotr_ptr(text, length), 1, length, fd == 2 ? stderr : stdout);
    fflush(fd == 2 ? stderr : stdout);
}

/* ---- imports: the few WASI calls wasi-libc's stdio pulls in ---- */
u32 w2c_wasi__snapshot__preview1_fd_write(struct w2c_wasi__snapshot__preview1 *w, u32 fd, u32 iovs,
                                          u32 count, u32 written)
{
    (void)w;
    u32 total = 0;
    for (u32 i = 0; i < count; i++) {
        u32 base, len;
        memcpy(&base, dotr_ptr(iovs + 8 * i, 4), 4);
        memcpy(&len, dotr_ptr(iovs + 8 * i + 4, 4), 4);
        fwrite(dotr_ptr(base, len), 1, len, fd == 2 ? stderr : stdout);
        total += len;
    }
    memcpy(dotr_ptr(written, 4), &total, 4);
    dotr_mark(written, 4);
    return 0;
}
u32 w2c_wasi__snapshot__preview1_fd_close(struct w2c_wasi__snapshot__preview1 *w, u32 fd)
{
    (void)w;
    (void)fd;
    return 0;
}
u32 w2c_wasi__snapshot__preview1_fd_seek(struct w2c_wasi__snapshot__preview1 *w, u32 fd, u64 offset,
                                         u32 whence, u32 result)
{
    (void)w;
    (void)fd;
    (void)offset;
    (void)whence;
    (void)result;
    return 70; /* ESPIPE */
}
u32 w2c_wasi__snapshot__preview1_clock_time_get(struct w2c_wasi__snapshot__preview1 *w, u32 id,
                                                u64 precision, u32 out)
{
    (void)w;
    (void)id;
    (void)precision;
    u64 ns = host_ms() * 1000000ull;
    memcpy(dotr_ptr(out, 8), &ns, 8);
    dotr_mark(out, 8);
    return 0;
}

/* ---- indirect calls with no function (patched into game-impl.h by tools/patch_wasm2c.py) ----
 * Calls through an address in the overlay window (0x01e00000, DATA/{C,B,M}MODULE.MRG code that is not
 * decompiled) or any other address without a function are recorded and return 0. */
static u64 indirect_noop(void *instance)
{
    (void)instance;
    return 0;
}

/* Effect functions in the overlay window are called by the effect pool (SzEffect_EntryCallback,
 * the per-frame effect update) with the convention that 8 means "finished: destroy the slot".
 * Headless, an effect has nothing to draw, so it finishes on its first call; returning 0 would keep
 * the slot in use and the duel waiting on it (SzEffect_IsUse) for ever. */
static u32 indirect_effect_done(void *instance)
{
    (void)instance;
    return 8;
}

void *dotr_indirect_fallback(uint32_t index)
{
    w2c_game_dotr_indirect_miss(&game, index);
    if (index >= 0x01e00000u && index < 0x01f00000u)
        return (void *)indirect_effect_done;
    return (void *)indirect_noop;
}

/* ---- traps: wasm-rt calls this (WASM_RT_TRAP_HANDLER) before unwinding to the driver's caller.
 * Prints the native call stack, symbolised with atos: wasm2c names each function w2c_game_<name>
 * after the decomp's function, so the stack reads as the game's own call chain. ---- */
#ifdef __3DS__
static jmp_buf trap_return;

void dotr_trap_handler(wasm_rt_trap_t code)
{
    fprintf(stderr, "dotr-headless: trap (%s)\n", wasm_rt_strerror(code));
    longjmp(trap_return, (int)code);
}
#else
static sigjmp_buf trap_return;

void dotr_trap_handler(wasm_rt_trap_t code)
{
    void *frames[48];
    int n = backtrace(frames, 48);
    fprintf(stderr, "dotr-headless: trap (%s); call stack:\n", wasm_rt_strerror(code));
    char cmd[4096];
    int len = snprintf(cmd, sizeof cmd, "atos -o '%s' -l 0x%lx", _dyld_get_image_name(0),
                       (unsigned long)_dyld_get_image_header(0));
    for (int i = 1; i < n && len < (int)sizeof cmd - 24; i++)
        len += snprintf(cmd + len, sizeof cmd - (size_t)len, " %p", frames[i]);
    fflush(stderr);
    if (system(cmd) != 0)
        backtrace_symbols_fd(frames, n, 2);
    siglongjmp(trap_return, (int)code);
}
#endif

static void load_elf(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "dotr-headless: cannot open the game executable %s\n", path);
        exit(2);
    }
    unsigned char eh[52];
    if (fread(eh, 1, sizeof eh, f) != sizeof eh || memcmp(eh, "\x7f" "ELF", 4) != 0)
        die("not an ELF file");
    uint32_t phoff;
    uint16_t phentsize, phnum;
    memcpy(&phoff, eh + 28, 4);
    memcpy(&phentsize, eh + 42, 2);
    memcpy(&phnum, eh + 44, 2);
    for (unsigned i = 0; i < phnum; i++) {
        unsigned char ph[32];
        fseek(f, (long)(phoff + i * phentsize), SEEK_SET);
        if (fread(ph, 1, sizeof ph, f) != sizeof ph)
            die("short ELF program header");
        uint32_t type, offset, vaddr, filesz, memsz;
        memcpy(&type, ph, 4);
        memcpy(&offset, ph + 4, 4);
        memcpy(&vaddr, ph + 8, 4);
        memcpy(&filesz, ph + 16, 4);
        memcpy(&memsz, ph + 20, 4);
        if (type != 1 || filesz == 0) /* the overlay placeholders at 0x01e00000 have no bytes */
            continue;
        if ((uint64_t)vaddr + memsz > PS2_RAM_SIZE)
            die("ELF segment outside PS2 RAM");
        fseek(f, (long)offset, SEEK_SET);
        if (fread(dotr_ptr(vaddr, filesz), 1, filesz, f) != filesz)
            die("short ELF segment");
        memset(dotr_ptr(vaddr, memsz) + filesz, 0, memsz - filesz);
        dotr_mark(vaddr, memsz);
        printf("[host] loaded ELF segment 0x%06x-0x%06x (%u bytes from file)\n", (unsigned)vaddr,
               (unsigned)(vaddr + memsz), (unsigned)filesz);
    }
    fclose(f);
}

/* Index every function with a known PS2 address (dotr_fnmap, generated by bind_symbols.py) by
 * address / 4, for indirect calls through code addresses stored in the game's data
 * (DO_CALL_INDIRECT in the patched game-impl.h). */
void **dotr_code;
uint32_t dotr_code_limit;

static void build_call_table(void)
{
    wasm_rt_funcref_table_t *t = w2c_game_0x5F_indirect_function_table(&game);
    dotr_code = calloc(CODE_TABLE_SIZE / 4, sizeof *dotr_code);
    if (!dotr_code)
        die("out of memory for the call table");
    uint32_t map = *w2c_game_dotr_fnmap(&game), count;
    memcpy(&count, dotr_ptr(*w2c_game_dotr_fnmap_count(&game), 4), 4);
    if (t->size >= 0x00100000u)
        die("wasm function table overlaps the PS2 code addresses");
    unsigned placed = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t addr, index;
        memcpy(&addr, dotr_ptr(map + 8 * i, 4), 4);
        memcpy(&index, dotr_ptr(map + 8 * i + 4, 4), 4);
        if (addr < CODE_TABLE_SIZE && !(addr & 3) && addr >= t->size && index < t->size &&
            t->data[index].func) {
            dotr_code[addr >> 2] = (void *)t->data[index].func;
            placed++;
        }
    }
    dotr_code_limit = CODE_TABLE_SIZE;
    printf("[host] call table: %u functions placed at their PS2 addresses\n", placed);
}

static char *find_iso(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d)
        return NULL;
    struct dirent *e;
    char *found = NULL;
    while ((e = readdir(d))) {
        size_t n = strlen(e->d_name);
        if (n > 4 && !strcasecmp(e->d_name + n - 4, ".iso")) {
            found = malloc(strlen(dir) + n + 2);
            sprintf(found, "%s/%s", dir, e->d_name);
            break;
        }
    }
    closedir(d);
    return found;
}

static void usage(void)
{
    puts("usage: dotr-headless [options]\n"
         "  --elf PATH       game executable (default: the decomp's out/ntsc-u/SLUS_205.15)\n"
         "  --iso PATH       disc image (default: the .iso in the configured disc directory)\n"
         "  --duel N         duel number, menu number 1 (default 0)\n"
         "  --ai0 N --ai1 N  controller of side 0 / 1: 1-21 named opponents, 22 generic AI (default 22, 22)\n"
         "  --deck0 N --deck1 N  constant deck 0-50 for each side (default 27, 28)\n"
         "  --frames N       give up after N frames (default 200000; boot: 3600, 0 = forever)\n"
         "  --boot           run the real game flow (start-up, title, menus) instead of a duel\n"
         "  --input SPEC     scripted pad 0 input: F:MASK[/HOLD],... (hex mask, see platform.h)\n"
         "  --seed N         random seed (default 1)\n"
         "  --dump DIR       write displayed frames to DIR/frame_NNNNN.ppm (see --dump-frames)\n"
         "  --dump-frames L  frames to dump: F,F,... or every:N (default every:60)\n"
         "  -v / -vv         log platform events / every stub call");
}

/* The duel, with traps unwinding back here (its own frame, so nothing live across setjmp). */
static int run_duel(u32 duel, u32 ai0, u32 ai1, u32 deck0, u32 deck1, u32 frames, u32 verbose)
{
#ifdef __3DS__
    wasm_rt_trap_t trap = (wasm_rt_trap_t)setjmp(trap_return);
#else
    wasm_rt_trap_t trap = (wasm_rt_trap_t)sigsetjmp(trap_return, 1);
#endif
    if (trap != WASM_RT_TRAP_NONE) {
        fprintf(stderr, "dotr-headless: trap: %s\n", wasm_rt_strerror(trap));
        return 3;
    }
    return (int)w2c_game_dotr_run(&game, duel, ai0, ai1, deck0, deck1, frames, verbose);
}

static int run_boot(u32 frames, u32 verbose)
{
#ifdef __3DS__
    wasm_rt_trap_t trap = (wasm_rt_trap_t)setjmp(trap_return);
#else
    wasm_rt_trap_t trap = (wasm_rt_trap_t)sigsetjmp(trap_return, 1);
#endif
    if (trap != WASM_RT_TRAP_NONE) {
        fprintf(stderr, "dotr-headless: trap: %s (frame %d)\n", wasm_rt_strerror(trap), cur_frame);
        return 3;
    }
    return (int)w2c_game_dotr_boot(&game, frames, verbose);
}

static struct { int boot, frames, verbose, duel, ai0, ai1, deck0, deck1; } game_args;
static int run_game(void) /* the game's thread when graphics have their own (gs_thread_run_game) */
{
    WD(game_label);
    return game_args.boot ? run_boot((u32)game_args.frames, (u32)game_args.verbose)
                          : run_duel((u32)game_args.duel, (u32)game_args.ai0, (u32)game_args.ai1,
                                     (u32)game_args.deck0, (u32)game_args.deck1, (u32)game_args.frames,
                                     (u32)game_args.verbose);
}

static int run(int argc, char **argv)
{
    const char *elf = DOTR_DEFAULT_ELF, *iso = NULL;
    int duel = 0, ai0 = 22, ai1 = 22, deck0 = 27, deck1 = 28, frames = -1, verbose = 0, boot = 0;
    unsigned seed = 1;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--elf") && v) elf = argv[++i];
        else if (!strcmp(a, "--iso") && v) iso = argv[++i];
        else if (!strcmp(a, "--duel") && v) duel = atoi(argv[++i]);
        else if (!strcmp(a, "--ai0") && v) ai0 = atoi(argv[++i]);
        else if (!strcmp(a, "--ai1") && v) ai1 = atoi(argv[++i]);
        else if (!strcmp(a, "--deck0") && v) deck0 = atoi(argv[++i]);
        else if (!strcmp(a, "--deck1") && v) deck1 = atoi(argv[++i]);
        else if (!strcmp(a, "--frames") && v) frames = atoi(argv[++i]);
        else if (!strcmp(a, "--boot")) boot = 1;
        else if (!strcmp(a, "--input") && v) {
            if (!parse_input(argv[++i])) die("bad --input");
        }
        else if (!strcmp(a, "--dump") && v) dump_dir = argv[++i];
        else if (!strcmp(a, "--gs-trace") && v) trace_frame = atoi(argv[++i]);
        else if (!strcmp(a, "--dump-frames") && v) {
            const char *l = argv[++i];
            if (!strncmp(l, "every:", 6))
                dump_every = atoi(l + 6);
            else
                for (char *e; *l && dump_count < DUMP_MAX; l = *e ? e + 1 : e)
                    dump_list[dump_count++] = (int)strtol(l, &e, 10);
        }
        else if (!strcmp(a, "--gpu-sim")) gpu_on = 1;
        else if (!strcmp(a, "--mc") && v) dotr_mc_dir = argv[++i]; /* memory card directory */
        else if (!strcmp(a, "--peek") && v) peek_addr = (uint32_t)strtoul(argv[++i], NULL, 0); /* debug */
        else if (!strcmp(a, "--no-draw")) no_draw = 1, gs_draw = 0, main_draw = 0; /* logic and GS state only, except dumped frames */
        else if (!strcmp(a, "--seed") && v) seed = (unsigned)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(a, "-v")) verbose = 1;
        else if (!strcmp(a, "-vv")) verbose = 2;
        else if (!strcmp(a, "-vvv")) verbose = 3;
        else { usage(); return a[0] == '-' && a[1] == 'h' ? 0 : 2; }
    }
    if (frames < 0)
        frames = boot ? 3600 : 200000;
    if (dump_dir && !dump_every && !dump_count)
        dump_every = 60;
    pace_60 = boot;
    if (!iso && !(iso = find_iso(DOTR_DEFAULT_ISO_DIR)))
        die("no disc image: pass --iso PATH");
    if (!iso_open(iso))
        die("cannot open the disc image as ISO9660");
    snd_init(iso);

    dotr_segmem_init(); /* before instantiation, which copies the module's data in */
    gs_init();
    if (getenv("DOTR_SLOW_UPLOADS")) /* debug: the generic per-pixel upload path */
        gs_fast_uploads = 0;
    if (getenv("DOTR_VU1_CHECK")) /* compare the VU1 fast path's decoding with the interpreter */
        gs_vu1_check = 1;
    if (getenv("DOTR_NO_MODEL_SKIP")) /* compare: build 3D models on frames that are not drawn too */
        model_skip = 0;
    if (getenv("DOTR_NO_DEFER")) /* compare: write every upload at once */
        gs_upload_defer = 0;
    if (getenv("DOTR_NO_UNREAD")) /* compare: checksum every upload's source again */
        gs_upload_unread_ok = 0;
    if (getenv("DOTR_DRAW_SKIP"))
        draw_skip_mask = (unsigned)strtoul(getenv("DOTR_DRAW_SKIP"), 0, 16);
    if (getenv("DOTR_FRAME_SPEED"))
        frame_speed_cfg = atoi(getenv("DOTR_FRAME_SPEED"));
    if (getenv("DOTR_MODELS")) /* the SELECT+L test switch: 1 no board or monster models, 2 no models */
        vu1_hle_models = atoi(getenv("DOTR_MODELS"));
    if (getenv("DOTR_SKIP_WORK")) /* 0: skipped frames do the vertex and CLUT work too */
        gs_skip_work = atoi(getenv("DOTR_SKIP_WORK"));
    if (getenv("DOTR_VU1_HLE")) { /* the 3DS's VU1 path (needs --gpu-sim to draw anything) */
        gs_vu1 = 0;
        gs_vu1_hle = 1;
    }
#ifdef __3DS__
    gs_poll_hook = poll_keys;
    gpu_on = 1;
    gs_hw_init(gs_c3d_backend());
    { /* the texture cache: what the linear heap has left, less room for the screenshot buffer,
       * citro3D's command buffers and allocator slack */
        u32 lin = linearSpaceFree(), budget = lin > (3u << 20) + (640u << 10) ? lin - (640u << 10) : 3u << 20;
        if (budget > (6u << 20))
            budget = 6u << 20;
        if (!getenv("GS_HW_BUDGET_KB"))
            gs_hw_set_tex_budget(budget);
        printf("[gpu] linear heap free %lu KB; texture cache %lu KB\n", (unsigned long)(lin >> 10), (unsigned long)(budget >> 10));
    }
#else
    if (gpu_on)
        gs_hw_init(gs_sim_backend());
#endif
    { /* DOTR_GS_THREAD: 0 graphics on the game thread, 1 through the queue on it (a check), 2 on two
       * threads: the game on a new one (3DS: core 1, 80% of it is ours) and graphics on this one
       * (core 0), with kicks by reference (gs_thread.c). Default: 2 on the 3DS (hold Y at launch for
       * one core), 0 on the Mac. DOTR_GS_SWAP=0: the old layout (graphics on the new thread);
       * DOTR_GS_COPY=1: the old copying queue (it lost on the O3DS: 108-119 vs 68-104 ms a frame). */
#ifdef __3DS__
        int mode = GS_THREAD_ON;
#else
        int mode = GS_THREAD_OFF;
#endif
        if (getenv("DOTR_GS_THREAD"))
            mode = atoi(getenv("DOTR_GS_THREAD"));
        gs_thread_swap = !getenv("DOTR_GS_SWAP") || atoi(getenv("DOTR_GS_SWAP"));
        uint32_t ring = getenv("DOTR_GS_COPY") ? 4u << 20 : 256u << 10; /* by reference: 32 bytes a kick */
        if (mode && gpu_on && gs_thread_start(mode, ring, render_frame_end, render_set_draw, NULL) &&
            gs_thread_mode == GS_THREAD_ON)
            gs_poll_hook = NULL; /* the buttons belong to the game thread */
    }
    wasm_rt_init();
    struct w2c_env env;
    struct w2c_wasi__snapshot__preview1 wasi;
    wasm2c_game_instantiate(&game, &env, &wasi);
    uint32_t stack_top = game.w2c_0x5F_stack_pointer;
    if (stack_top > 0x08000000u + DOTR_MODULE_SIZE)
        die("module data and stack do not fit DOTR_MODULE_SIZE");
    dotr_segmem_report();
    load_elf(elf);
    build_call_table();

    w2c_game_dotr_srand(&game, seed);
#ifndef __3DS__
    mac_prof_start();
#endif
    u64 start = host_ms();
    game_args.boot = boot, game_args.frames = frames, game_args.verbose = verbose, game_args.duel = duel;
    game_args.ai0 = ai0, game_args.ai1 = ai1, game_args.deck0 = deck0, game_args.deck1 = deck1;
    int result = gs_thread_run_game(run_game);
    gs_thread_stop();
    snd_exit();
#ifndef __3DS__
    mac_prof_stop();
#endif
    printf("[host] ran for %llu ms\n", (unsigned long long)(host_ms() - start));
    frame_report();
    gs_report();
    w2c_game_dotr_report(&game);
    printf("[host] module stack: %u KB of %u KB used\n",
           (unsigned)((stack_top - dotr_segmem_stack_low(stack_top - DOTR_WASM_STACK, stack_top)) / 1024),
           (unsigned)(DOTR_WASM_STACK / 1024));
    return result;
}

const char *volatile wd_where; /* see watchdog.h */
const char *volatile wd_where_r;
volatile unsigned wd_tick_r;
const char wd_graphics[] = "(graphics)";
volatile unsigned wd_tick;

#ifdef __3DS__
/* The wasm2c functions keep their locals on the native stack (the main thread's is 32 KB by
 * default). */
u32 __stacksize__ = 0x100000;

/* libctru splits the free app memory evenly between the heap and the linear (GPU) heap when both
 * sizes are 0. On an Old 3DS that leaves under 30 MB for malloc, and the PS2 RAM region alone is
 * 32 MB. Linear memory holds the framebuffers (about 1.5 MB), the GPU textures (a 4 MB cache),
 * the vertex buffer and citro3D's command buffer. */
u32 __ctru_linear_heap_size = 8u << 20;

/* 3DS: the log goes to the top screen; the game files come from the SD card (DOTR_DEFAULT_ELF and
 * the .iso in DOTR_DEFAULT_ISO_DIR, sdmc:/3ds/dotr/ unless the build says otherwise). */
/* Everything written to stdout/stderr also goes to DOTR_LOG on the SD card, so a run can be read
 * back over ftpd (or from an emulator's SD folder) instead of off the screen. */
#define DOTR_LOG DOTR_SD_DIR "/dotr-headless.log"
#define DOTR_LOG_PREV DOTR_SD_DIR "/dotr-headless.prev.log"
static FILE *log_file;
static devoptab_t tee_out, tee_err;
static const devoptab_t *console_out, *console_err;

/* The bottom screen's pinned header (row 0: live speed, rows 1-4: controls) and the scrolling log. */
static PrintConsole con_header, con_bottom;
static int hud_ready;
static LightLock con_lock; /* the game and render threads both print */
/* Row 0, once a second: frames shown per second, mean ms per frame, game frames per second. Written
 * straight to the console (not the log, no scrolling): well under 0.1 ms a frame. */
static void hud_frame(u32 total_us, int drawn)
{
    static u64 us;
    static int frames, shown;
    us += total_us;
    frames++;
    shown += drawn;
    if (us < 1000000 || !hud_ready)
        return;
    char line[64];
    int n = snprintf(line, sizeof line, "\x1b[1;1H\x1b[32m%4.1f fps shown %4.0f ms %4.1f game fps\x1b[0m",
                     shown * 1e6 / (double)us, us / 1e3 / frames, frames * 1e6 / (double)us);
    LightLock_Lock(&con_lock);
    consoleSelect(&con_header);
    console_out->write_r(_REENT, NULL, line, (size_t)n);
    consoleSelect(&con_bottom);
    LightLock_Unlock(&con_lock);
    us = 0;
    frames = shown = 0;
}

static ssize_t tee_write(const devoptab_t *console, struct _reent *r, void *fd, const char *ptr, size_t len)
{
    const char *was = wd_where;
    WD("log write");
    LightLock_Lock(&con_lock);
    if (log_file) {
        fwrite(ptr, 1, len, log_file);
        fflush(log_file);
        fsync(fileno(log_file)); /* commit to the card: a crash shouldn't lose the log's tail */
    }
    ssize_t n = console->write_r(r, fd, ptr, len);
    LightLock_Unlock(&con_lock);
    WD(was);
    return n;
}
static ssize_t tee_out_write(struct _reent *r, void *fd, const char *ptr, size_t len)
{
    return tee_write(console_out, r, fd, ptr, len);
}
static ssize_t tee_err_write(struct _reent *r, void *fd, const char *ptr, size_t len)
{
    return tee_write(console_err, r, fd, ptr, len);
}

/* Hang watchdog: the main thread leaves progress marks (WD in watchdog.h). If they stop for 3 s,
 * this thread reports the last mark and the GPU queue's counters on the bottom screen and in
 * watchdog.txt. It writes through the console and the FS service directly, not stdio, in case
 * the main thread is stuck holding a stdio lock. */
#define WD_FILE "/3ds/dotr/watchdog.txt"
static Handle wd_file;
static u64 wd_off;
static volatile int wd_quit;
static Thread wd_thread;

static void wd_say(const char *msg)
{
    size_t n = strlen(msg);
    console_out->write_r(_REENT, NULL, msg, n);
    if (wd_file) {
        u32 done;
        FSFILE_Write(wd_file, &done, wd_off, msg, n, FS_WRITE_FLUSH);
        wd_off += done;
    }
}

/* Write a whole file through the FS service (the watchdog avoids stdio). */
static void wd_save(const char *path, const void *p, unsigned n)
{
    FS_Archive sd;
    Handle f;
    if (R_FAILED(FSUSER_OpenArchive(&sd, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, ""))))
        return;
    if (R_SUCCEEDED(FSUSER_OpenFile(&f, sd, fsMakePath(PATH_ASCII, path), FS_OPEN_WRITE | FS_OPEN_CREATE, 0))) {
        u32 done;
        FSFILE_SetSize(f, 0);
        FSFILE_Write(f, &done, 0, p, n, FS_WRITE_FLUSH);
        FSFILE_Close(f);
    }
    FSUSER_CloseArchive(sd);
}

static void wd_main(void *arg)
{
    (void)arg;
    unsigned seen = wd_tick + wd_tick_r, kicks = 0;
    int still = 0;
    static char msg[1200];
    while (!wd_quit) {
        svcSleepThread(500 * 1000 * 1000LL);
        unsigned t = wd_tick + wd_tick_r;
        if (t != seen) {
            if (still >= 2)
                wd_say("[watchdog] running again\n");
            seen = t;
            still = 0;
            continue;
        }
        if (++still % 20 == 2) { /* after 1 s, then every 10 s */
            unsigned num, cur, last;
            gs_c3d_queue_state(&num, &cur, &last);
            int n = snprintf(msg, sizeof msg,
                             "[watchdog] stuck %d s at \"%s\" / render \"%s\", frame %d; GPU queue: %u queued, %u sent, %u done:",
                             still / 2, wd_where ? wd_where : "?", wd_where_r ? wd_where_r : "?", cur_frame, num, cur, last);
            gs_c3d_queue_dump(msg + n, sizeof msg - n - 2);
            strcat(msg, "\n");
            wd_say(msg);
            static int dumped;
            if (!dumped) { /* the stuck GPU work, for decoding on the Mac */
                dumped = 1;
                gs_c3d_hang_dump(wd_save);
                wd_say("[watchdog] saved the stuck command list: hang_hdr/cmd/vbo/mvbo.bin\n");
            }
            /* Test: if only the last command's completion is missing, deliver it. If the game
             * then runs on with the right picture, the interrupt was lost, not the work. */
            if (gs_c3d_queue_kick()) {
                snprintf(msg, sizeof msg, "[watchdog] delivered the missing completion (%u so far)\n", ++kicks);
                wd_say(msg);
            }
        }
    }
}

static void wd_start(void)
{
    FS_Archive sd;
    if (R_SUCCEEDED(FSUSER_OpenArchive(&sd, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, "")))) {
        if (R_FAILED(FSUSER_OpenFile(&wd_file, sd, fsMakePath(PATH_ASCII, WD_FILE),
                                     FS_OPEN_WRITE | FS_OPEN_CREATE, 0)))
            wd_file = 0;
        else
            FSFILE_SetSize(wd_file, 0);
        FSUSER_CloseArchive(sd);
    }
    wd_thread = threadCreate(wd_main, NULL, 16 * 1024, 0x18, -2, false);
}

static void wd_stop(void)
{
    wd_quit = 1;
    if (wd_thread) {
        threadJoin(wd_thread, U64_MAX);
        threadFree(wd_thread);
    }
    if (wd_file)
        FSFILE_Close(wd_file);
}

int main(int argc, char **argv)
{
    unsigned fpscr_was = fpu_runfast();
    /* (framebuffers stay in linear memory: an app may not write VRAM, and the bottom screen's
     * console draws into its framebuffer with the CPU) */
    gfxInitDefault();
    /* Top screen: the game (present_top). Bottom screen: a short controls card, then the log
     * (40 columns, so the longer log lines wrap; the full log is in the file). Keep the card in
     * step with docs/controls.md and pad_from_3ds. */
    PrintConsole header, bottom;
    consoleInit(GFX_BOTTOM, &header); /* rows 0-5: speed and the controls, pinned; the log scrolls below */
    consoleSetWindow(&header, 0, 0, 40, 6);
    printf("\x1b[32mspeed: measuring...\x1b[0m\n"
           "\x1b[33mDotR 3DS\x1b[0m A=cross B=circle X=tri Y=sq\n"
           "L/R=L1/R1 ZL/ZR=L2/R2 \x1b[33mL+R+START\x1b[0m quit\n"
           "\x1b[33mSEL+R\x1b[0m fast \x1b[33mSEL+L\x1b[0m models \x1b[33mSEL+X\x1b[0m skip\n"
           "hold at launch: L duel R bench Y 1-core\n"
           "----------------------------------------");
    bottom = header;
    consoleSetWindow(&bottom, 0, 6, 40, 24);
    consoleSelect(&bottom);
    con_header = header;
    con_bottom = bottom;
    consoleSelect(&con_bottom);
    remove(DOTR_LOG_PREV); /* keep the previous run's log: a hang needs a relaunch to read it */
    rename(DOTR_LOG, DOTR_LOG_PREV);
    log_file = fopen(DOTR_LOG, "w");
    console_out = devoptab_list[STD_OUT];
    console_err = devoptab_list[STD_ERR];
    tee_out = *console_out;
    tee_out.write_r = tee_out_write;
    tee_err = *console_err;
    tee_err.write_r = tee_err_write;
    LightLock_Init(&con_lock);
    devoptab_list[STD_OUT] = &tee_out;
    devoptab_list[STD_ERR] = &tee_err;
    hud_ready = 1;
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("[host] log: %s\n", log_file ? DOTR_LOG : "(could not open the log file)");
    bool new3ds = false;
    APT_CheckNew3DS(&new3ds);
    printf("[host] %s, heap %lu KB, linear heap %lu KB, app memory %lu KB\n",
           new3ds ? "New 3DS" : "Old 3DS", (unsigned long)(envGetHeapSize() / 1024),
           (unsigned long)(envGetLinearHeapSize() / 1024),
           (unsigned long)(osGetMemRegionSize(MEMREGION_APPLICATION) / 1024));
    printf("[host] FPSCR was %08x; RunFast (flush-to-zero, default NaN) on\n", fpscr_was);
    wd_start();
    prof_start();
    dotr_mc_dir = DOTR_SD_DIR "/mc0"; /* memory card port 0 */
    /* The real game flow by default, until L+R+START; hold L at launch for the AI-vs-AI test duel. */
    hidScanInput();
    if (hidKeysHeld() & KEY_R) {
        /* GPU benchmark: needs the PS2 address space (for the GS upload path) and the GS. */
        void dotr_bench3ds(void);
        dotr_segmem_init();
        gs_init();
        dotr_bench3ds();
        printf("\n[host] benchmark done. Press START to quit.\n");
        while (aptMainLoop()) {
            hidScanInput();
            if (hidKeysDown() & KEY_START)
                break;
            gspWaitForVBlank();
        }
        if (log_file)
            fclose(log_file);
        gfxExit();
        return 0;
    }
    int duel_test = (hidKeysHeld() & KEY_L) != 0;
    if (hidKeysHeld() & KEY_Y) { /* compare: everything on one core */
        setenv("DOTR_GS_THREAD", "0", 1);
        printf("[host] Y held: one core (game and graphics on core 0)\n");
    }
    char *boot_argv[] = {argc > 0 ? argv[0] : (char *)"dotr-headless", (char *)"--boot", (char *)"--frames",
                         (char *)"0", NULL};
    printf("[host] %s\n", duel_test ? "L held: AI-vs-AI test duel"
                                     : "booting the game; A = cross, B = circle; L+R+START quits");
    int result = duel_test ? run(argc, argv) : run(4, boot_argv);
    prof_stop();
    wd_stop();
    printf("\n[host] exit code %d. Press START to quit.\n", result);
    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_START)
            break;
        gspWaitForVBlank();
    }
    if (log_file)
        fclose(log_file);
    gfxExit();
    return result;
}
#else
int main(int argc, char **argv)
{
    return run(argc, argv);
}
#endif
