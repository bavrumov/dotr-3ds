/* Progress marks for the 3DS hang watchdog (main.c): the last mark reached is reported if the
 * main thread stops making progress. Cheap enough to leave in hot paths. */
#ifndef DOTR_WATCHDOG_H
#define DOTR_WATCHDOG_H
extern const char *volatile wd_where;
extern volatile unsigned wd_tick;
#define WD(s) (wd_where = (s), wd_tick++)
#endif
