/* Main_Draw (listed in platform/overrides.txt): the decomp's own body, with each part of the frame's
 * drawing marked for the host's profiler (host_mark), so the game thread's time splits by part.
 * Each call below is redirected to (mark, the same function). */
#include "platform.h"
#include "dotr/ee/main_loop.h"

#define MARK(id, fn) (host_mark(id), fn)
#define SzView_Set_Pipe MARK(10, SzView_Set_Pipe)
#define SzBattle_DrawStage_Pipe MARK(11, SzBattle_DrawStage_Pipe)
/* On frames the host will not draw, parts the host names (host_draw_skip) are left out, as
 * RhModel_Draw leaves out model packets; never while a render frame (off-screen buffer) is open. */
static int skip(int id)
{
    return host_draw_skip(id) && !(*(volatile unsigned char *)0x325f40 & 1);
}
#define SKIP_PIPE(id, fn, p) (skip(id) ? (p) : (host_mark(id), fn(p)))
#define SKIP_VOID(id, fn) (skip(id) ? (void)0 : (host_mark(id), fn()))
#define SzDuel_DrawStage_Pipe(p) SKIP_PIPE(12, SzDuel_DrawStage_Pipe, p)
#define RhZSort_Finish_Pipe MARK(13, RhZSort_Finish_Pipe)
#define SzGame_ModeDraw() SKIP_VOID(14, SzGame_ModeDraw)
#define SzText_DoRequest MARK(15, SzText_DoRequest)
#define SzDuel_DrawStageAfter() SKIP_VOID(16, SzDuel_DrawStageAfter)
#define SzModel_DrawMotionBlur MARK(17, SzModel_DrawMotionBlur)
#define SzDuel_DrawUnit() SKIP_VOID(18, SzDuel_DrawUnit)
#define SzEffect_Draw MARK(19, SzEffect_Draw)
#define SzDuel_DrawAllCard() SKIP_VOID(20, SzDuel_DrawAllCard)
#define SzGame_ModeDrawAfter MARK(21, SzGame_ModeDrawAfter)
#define SzFade_DispAll MARK(22, SzFade_DispAll)
#define SzGame_ModeDrawLast MARK(23, SzGame_ModeDrawLast)
#include "src/ee/main_loop/func_00100850.c"
