/* The render queue: graphics on a second thread (3DS core 1). See gs_thread.c. */
#ifndef DOTR_GS_THREAD_H
#define DOTR_GS_THREAD_H

#include <stdint.h>

enum { GS_THREAD_OFF, GS_THREAD_INLINE, GS_THREAD_ON };
extern int gs_thread_mode;

/* Called on the render thread: at each game frame's end (finish it), and when the game thread
 * sets the next frame's draw flag. */
typedef void (*gs_thread_frame_fn)(void);
typedef void (*gs_thread_draw_fn)(int draw, int trace);
typedef void (*gs_thread_init_fn)(void);

/* Start the queue (bytes of ring). init runs on the render thread before anything else.
 * Returns 0 if the queue could not be set up (graphics stay on the caller's thread). */
int gs_thread_start(int mode, uint32_t bytes, gs_thread_frame_fn fn, gs_thread_draw_fn dfn, gs_thread_init_fn init);
void gs_thread_dma(uint32_t chan, uint32_t addr, uint32_t qwc); /* host_dma */
void gs_thread_frame(void);                 /* end of a game frame (at most one frame ahead: may wait) */
void gs_thread_set_draw(int draw, int trace); /* the next frame's draw flag */
void gs_thread_drain(void);                                     /* wait until all is replayed */
void gs_thread_sync(void); /* the game's sceGsSyncPath: by reference, wait until its kicks are walked */
extern int gs_thread_ref;  /* kicks by reference (default), not copied */
extern int gs_thread_swap; /* set before start: the render thread is the caller's, see below */
/* With gs_thread_swap: run fn (the game) on a new thread (3DS: core 1) while this thread renders;
 * returns fn's result once it has finished and everything is drawn. Otherwise just calls fn. */
int gs_thread_run_game(int (*fn)(void));
void gs_thread_stop(void);

extern volatile uint64_t gs_thread_busy_us;
uint64_t gs_thread_wait_us(void);
uint64_t gs_thread_copy_us(void);

#ifdef __3DS__
/* VFP RunFast for the calling thread: flush-to-zero (FPSCR bit 24) and default NaN (bit 25). The
 * ARM11's VFP hands any denormal operand or result to slow support code otherwise; the PS2's
 * floats have no denormals, so flushing them is also what the game expects. Returns the old FPSCR. */
static inline unsigned fpu_runfast(void)
{
    unsigned v;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(v));
    __asm__ volatile("vmsr fpscr, %0" ::"r"(v | (1u << 24) | (1u << 25)));
    return v;
}
#endif

#endif
