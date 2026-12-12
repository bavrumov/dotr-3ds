/* Replacements for the decomp functions listed in platform/overrides.txt. */
#include "platform.h"

/* RhModel_Draw: the decomp's own body, whose two packet builders (the normal and the fast method)
 * run only on frames the host will draw (host_draw_wanted). The host shows about one frame in
 * seven on the Old 3DS, yet the game builds every frame's drawing, and the 3D models' bone
 * matrices and VU1 packets were the largest part of the game's own time. The rest of the function
 * (the model's sample depth, its view-volume test) still runs every frame. */
#define lRhModel_DrawNormalMethod dotr_model_normal
#define lRhModel_DrawFastMethod dotr_model_fast
#include "src/ee/model_draw/func_0020f4e0.c"
#undef lRhModel_DrawNormalMethod
#undef lRhModel_DrawFastMethod

/* Skip a model's packet: the frame is not drawn, and the model is not being drawn into a render
 * frame (an off-screen buffer the game pastes back; what reaches it there carries over). */
static int skip_model(void)
{
    /* RhBase_AssignRenderFrame's busy bit: bit 0 of byte 0x20 of data_00325f20 (the module's
     * addresses are the PS2's) */
    return !host_draw_wanted() && !(*(volatile unsigned char *)0x325f40 & 1);
}

DotrModelAddress dotr_model_normal(struct DotrModelDraw *draw, int lit)
{
    if (skip_model())
        return (DotrModelAddress)DOTR_MODEL_PAD->unknown_c0; /* the cursor RhModel_Draw recorded */
    return lRhModel_DrawNormalMethod(draw, lit);
}

DotrModelAddress dotr_model_fast(struct DotrModelDraw *draw)
{
    if (skip_model())
        return (DotrModelAddress)DOTR_MODEL_PAD->unknown_c0;
    return lRhModel_DrawFastMethod(draw);
}
