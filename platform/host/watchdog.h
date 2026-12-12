/* Progress marks for the 3DS hang watchdog (main.c): the last mark reached is reported if the
 * main thread stops making progress. Cheap enough to leave in hot paths. */
#ifndef DOTR_WATCHDOG_H
#define DOTR_WATCHDOG_H
extern const char *volatile wd_where;
extern volatile unsigned wd_tick;
/* The graphics files (gs.c, gs_hw.c, gs_c3d.c) define WD_RENDER first: their marks go to the render
 * thread's pair (gs_thread.c runs them on the 3DS's second core), so the two threads do not
 * overwrite each other's marks. */
extern const char *volatile wd_where_r;
extern volatile unsigned wd_tick_r;
#ifdef WD_RENDER
#define wd_where wd_where_r
#define wd_tick wd_tick_r
#endif
#define WD(s) (wd_where = (s), wd_tick++)
/* the game thread's mark while it runs the graphics path itself (no render queue): the profiler
 * then counts the render pair's mark instead */
extern const char wd_graphics[];
#define WD_GRAPHICS wd_graphics
#endif
