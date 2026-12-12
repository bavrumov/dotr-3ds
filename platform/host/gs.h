/* Host side of the graphics path: DMA chains (VIF1 / GIF), the GIF packet decoder and a software
 * GS (local memory with the real page/block/column layouts, transfers, CLUTs and the drawing
 * pipeline). The wasm side hands every DMA kick over through the host_dma import.
 *
 * This is the reference renderer: exact and slow. The 3DS will translate the same GS stream to
 * citro3D draws; this one is what that translation gets checked against. */
#ifndef DOTR_GS_H
#define DOTR_GS_H

#include <stdint.h>

void gs_init(void);
/* qwc quadwords at addr to the channel at chan (0x10009000 VIF1, 0x1000a000 GIF); qwc 0: chain. */
void gs_dma(uint32_t chan, uint32_t addr, uint32_t qwc);
/* What gs_dma does with one packet (VIF1 or GIF) and with a tag's TTE words; the render queue
 * (gs_thread.c) replays captured chains through these. */
void gs_send(int vif1, const uint32_t *q, uint32_t qwc);
void gs_vif_word(uint32_t w);
#include <stddef.h>
extern int (*gs_defer_src_ok)(const void *p, size_t bytes); /* also deferrable: sources it accepts */
void gs_flush_pending_range(const void *lo, const void *hi); /* write out deferred uploads sourced there */

/* The displayed frame buffer (DISPFB) as 0xAABBGGRR pixels, w x h (at most 640 x 512).
 * Returns 0 if no display is set yet. */
int gs_display(uint32_t *rgba, int *w, int *h);

/* The frame buffer drawn this frame, sampled to dw x dh. Returns 0 if there is none yet. */
int gs_display_drawn(uint32_t *rgba, int dw, int dh);

/* 0: keep transfers, CLUT loads and register state but skip rasterizing (frames not shown). */
extern int gs_draw;

/* 1: run VU1 microcode (MSCAL) in the interpreter; 0: VU1 work is unpacked but not run. */
/* 1: skip host -> local transfers that bring what VRAM already holds (see gs.c). */
extern int gs_upload_skip;
struct gs_upload_stats {
    unsigned long long transfers, words, skipped, skipped_words; /* transfers that came in one piece */
    /* deferred (not written to VRAM until something reads it raw), pages written out later, pages
     * whose source had changed by then (left stale) */
    unsigned long long deferred, deferred_words, written_out, lost;
};
extern struct gs_upload_stats gs_upload_stats;
/* 1: whole-page uploads from main RAM are deferred (see trx_defer in gs.c) */
extern int gs_upload_defer;
/* 1: an upload from unchanged RAM pages reuses its checksum (segmem.h dotr_dirty) */
extern int gs_upload_unread_ok;
extern unsigned long long gs_upload_unread;
void gs_dirty_frame_end(void); /* each frame end: fold the written-page flags into their epochs */

extern int gs_vu1;
/* 1: VU1 batches go to the GPU's vertex shader (vu1_hle.c, gs_hw.c); used when gs_vu1 is 0. */
extern int gs_vu1_hle;
/* 1: compare the fast path's decoding (vu1_hle.c) with what the interpreter kicks (DOTR_VU1_CHECK). */
extern int gs_vu1_check;
/* 1: skipped frames build no vertices and defer CLUT loads; gs_frame_draw replays them when a drawn
 * frame begins (call it after setting gs_draw = 1) */
extern int gs_skip_work;
void gs_frame_draw(void);

/* 1: CT32 uploads take the fast path (the generic one stays for checking). */
extern int gs_fast_uploads;

/* Called every few primitives while drawing (3DS: sample the buttons during long frames). */
extern void (*gs_poll_hook)(void);

/* Per-frame counters, reset by gs_stats_reset. */
struct gs_stats {
    unsigned kicks, tags, direct_qw, unpacks, mscal, mpg, image_qw;
    unsigned prims[8], pixels, clut_loads, giftags, zfail, afail, datefail;
};
extern struct gs_stats gs_stats;
void gs_stats_reset(void);
#include <stdio.h>
extern FILE *gs_giflog[3], *gs_giflog_all; /* debug: when set, raw GIF data per path (1, 2, 3) is written here */
extern int gs_trace; /* print every primitive and transfer */
void gs_debug(void); /* print the display and draw registers */

#endif
