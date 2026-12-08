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

/* The displayed frame buffer (DISPFB) as 0xAABBGGRR pixels, w x h (at most 640 x 512).
 * Returns 0 if no display is set yet. */
int gs_display(uint32_t *rgba, int *w, int *h);

/* Per-frame counters, reset by gs_stats_reset. */
struct gs_stats {
    unsigned kicks, tags, direct_qw, unpacks, mscal, mpg, image_qw;
    unsigned prims[8], pixels, clut_loads, giftags, zfail, afail, datefail;
};
extern struct gs_stats gs_stats;
void gs_stats_reset(void);
extern int gs_trace; /* print every primitive and transfer */
void gs_debug(void); /* print the display and draw registers */

#endif
