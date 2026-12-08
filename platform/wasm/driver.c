/* Headless driver: start the game as main() does, set up an AI-vs-AI duel the way the campaign's
 * practice duel does (Taku_Camp_Go_Rensyu_Duel, campaign.md), and run frames until it ends.
 *
 * One frame is Main_LoopProc (main.md) without drawing: pads, sound, file requests, the current
 * mode (SzGame_ModeAct, which calls SzDuel_Act once a frame in a duel), view and unit requests,
 * then the vertical-sync work. Main_Draw and RhBase_FlipBuffer are skipped, so the frame speed is
 * fixed at 1. The duel block layout read here is GAME_DATA.md's "The duel block". */
#include "platform.h"
#include <stdint.h>

/* Game functions (decomp); prototypes as this driver calls them. */
extern int SzMem_Init(void);
extern int Main_Init(void);
extern void SzPad_Status(void);
extern void SzSound_VSync(void);
extern void SzFile_DoRequest(void);
extern void SzGame_ModeAct(void);
extern void SzView_DoRequest(int, int);
extern void SzDuel_DoUnitRequest(void);
extern void SzGame_SetFrameSpeed(int);
extern int Main_VSync(void);
extern int SzGame_AddFrameCount(void);
extern void SzPad_Act(void);
extern void SzGame_ModeDraw(void);
extern void ExInitPrim(void);
extern void ExTermPrim(void);
extern void SzDuel_DrawAllCard(void);
extern void SzGame_ModeDrawAfter(void);
extern void SzFade_DispAll(void);
extern void SzGame_ModeDrawLast(void);
extern int SzFile_InqRequestEx(void);
extern int SzFade_GetRestCount(int);
extern int SzModel_IsModelReady(int);
extern int SzModel_IsModelStandby(int);
extern int SzModel_GetModelType(int);
extern void *SzDuel_GetUnit(int, int);
extern int SzDuel_GetUnitCtlRateC(int, int);
extern int SzDuel_GetUnitCtlGoalC(int, int);
extern int SzDuel_GetUnitCtlRateM(int, int);
extern int SzDuel_GetUnitCtlGoalM(int, int);
extern int SzEffect_IsUse2(int, int);
extern void *SzText_GetItem(int group, int id);
extern int *SzDuel_GetWindowTexture(int);
extern int RhBase_FlipBuffer(void);
extern int SzGame_GetMode(int);
extern void lMain_LoadModel(void);
extern int SzGame_SetMenuNum(int index, int value);
extern int SzData_SetupFromConstDeck(int side, int deck);
extern int SzData_SetOption(int side, int which, int flag);
extern int SzData_GetOption(int side, int which);
extern void SzGame_Goto(int mode, int argument);
extern int SzDuel_GetLP(int side);
extern int SzDuel_GetPlayer(int side);
extern int func_0019b0f8(const char *name, const char *value, int overwrite); /* setenv */

/* main()'s environment pairs (strings in the ELF at 0x2b8f00..). */
extern char data_002b8f00[], data_002b8f05[], data_002b8f07[], data_002b8f0d[], data_002b8f13[],
    data_002b8f18[], data_002b8f1f[], data_002b8f27[], data_002b8f2c[], data_002b8f32[];

/* gSzDuel_dl (0x317490): per-side records of 848 bytes; control fields after them. */
#define DUEL ((volatile unsigned char *)0x317490)
#define PHASE (DUEL[3415])        /* duel phase: 0-18 set-up, 19-98 main, 84-98 endings */
#define TURN_SIDE (DUEL[0xd54])   /* side byte SzDuel_InitTurn stores (0x3181e4) */

static const char *phase_name(int p)
{
    if (p <= 18) return "set-up";
    if (p >= 20 && p <= 23) return "standby";
    if (p == 24) return "cursor";
    if (p >= 29 && p <= 31) return "decide";
    if (p >= 35 && p <= 38) return "surrender";
    if (p >= 39 && p <= 46) return "options/graveyard";
    if (p == 55) return "move";
    if (p >= 63 && p <= 70) return "hand";
    if (p >= 84 && p <= 98) return "ending";
    return "main";
}

static void frame(void)
{
    if (SzGame_GetMode(1) == 1)
        lMain_LoadModel();
    SzPad_Status();
    SzSound_VSync();
    SzFile_DoRequest();
    SzGame_ModeAct();
    SzView_DoRequest(-1, -1);
    SzDuel_DoUnitRequest();
    /* The parts of Main_Draw that carry state: the mode's 2D draw (duel windows and message
     * boxes), the cards (their session loads the window textures the fades wait on), the fades
     * (SzGame_ModeAct waits for them) and the last mode draw. The 3D stage, model and effect
     * passes are skipped (headless; RhModel's multi-motion setup also
     * traps here, see the KB). Packets land in plain memory and are never shown. */
    SzGame_ModeDraw();
    ExInitPrim();
    SzDuel_DrawAllCard(); /* also starts the card session that loads the window textures */
    ExTermPrim();
    SzGame_ModeDrawAfter();
    SzFade_DispAll();
    SzGame_ModeDrawLast();
    RhBase_FlipBuffer();
    SzGame_SetFrameSpeed(1);
    dotr_platform_frame();
    Main_VSync();
    SzGame_AddFrameCount();
    SzPad_Act();
}

/* Returns 0 when a duel finished with a winner, 1 on time-out, 2 if start-up failed. */
DOTR_EXPORT(dotr_run)
int dotr_run(int duel, int controller0, int controller1, int deck0, int deck1, int max_frames, int verbose)
{
    dotr_verbose = verbose;
    dotr_heap_init();

    /* main(): memory manager and the environment, then Main_Init. */
    SzMem_Init();
    func_0019b0f8(data_002b8f00, data_002b8f05, 1);
    func_0019b0f8(data_002b8f07, data_002b8f05, 1);
    func_0019b0f8(data_002b8f0d, data_002b8f05, 1);
    func_0019b0f8(data_002b8f13, data_002b8f18, 1);
    func_0019b0f8(data_002b8f1f, data_002b8f18, 1);
    func_0019b0f8(data_002b8f27, data_002b8f18, 1);
    func_0019b0f8(data_002b8f2c, data_002b8f32, 1);
    if (verbose >= 3) { /* self-test of the string path the file layer uses */
        extern char *func_00197548(const char *);
        extern int func_0019b648(char *, const char *, ...);
        extern int SzMem_StrDup(const char *);
        char buf[128];
        const char *home = func_00197548("HOME");
        const char *fmt = (const char *)0x2cf9f5; /* "%s/Merge/Monster.Mrg" */
        func_0019b648(buf, fmt, home);
        dotr_log("[selftest] HOME=%s fmt=%s -> '%s' dup '%s'\n", home ? home : "(null)", fmt, buf,
                 (char *)SzMem_StrDup(buf));
    }
    dotr_log("[driver] Main_Init\n");
    if (!Main_Init()) {
        dotr_log("[driver] Main_Init failed\n");
        return 2;
    }
    dotr_log("[driver] Main_Init done; mode %d\n", SzGame_GetMode(0));

    /* As Taku_Camp_Go_Rensyu_Duel: menu numbers 1 (duel), 2 (side), 3 and 4 (controllers),
     * the two constant decks, then switch to the duel mode. */
    SzGame_SetMenuNum(1, duel);
    SzGame_SetMenuNum(2, 0);
    SzGame_SetMenuNum(3, controller0);
    SzGame_SetMenuNum(4, controller1);
    SzData_SetupFromConstDeck(0, deck0);
    SzData_SetupFromConstDeck(1, deck1);
    SzGame_Goto(1, 0);
    dotr_log("[driver] duel %d: side 0 controller %d deck %d, side 1 controller %d deck %d\n",
             duel, controller0, deck0, controller1, deck1);

    int last_phase = -1, last_turn = -1, last_mode = -99, turns = 0, entered = 0, phase_since = 0;
    int last_lp[2] = {-1, -1};
    host_frame(-1, SzGame_GetMode(0));
    for (int f = 0; f < max_frames; f++) {
        frame();
        int mode = SzGame_GetMode(0);
        host_frame(f, mode);
        if (verbose >= 3 && f % 500 == 100) { /* text items: entries per group, and (3, 6) */
            const struct { int source, file; short bits, id; } *item = (const void *)0x3229a0;
            int per[10] = {0};
            for (int i = 0; i < 1024; i++)
                if (item[i].source)
                    per[((unsigned short)item[i].bits >> 3) % 10]++;
            const int *e = (const int *)SzText_GetItem(3, 6);
            for (int i = 0; i < 1024; i++)
                if ((unsigned)item[i].source - 0x912000u < 0x11e800u)
                    dotr_log("[frame %5d]   item %d: source 0x%08x file 0x%08x bits 0x%04x id %d\n", f, i,
                             (unsigned)item[i].source, (unsigned)item[i].file, (unsigned short)item[i].bits,
                             item[i].id);
            const unsigned *t = (const unsigned *)0x912000;
            dotr_log("[frame %5d]   TEXSYS @0x912000: %08x %08x %08x %08x  next @+0x%x: %08x %08x %08x\n", f,
                     t[0], t[1], t[2], t[3], t[2], t[t[2] / 4], t[t[2] / 4 + 1], t[t[2] / 4 + 2]);
            for (int k = 0; k < 6; k++) {
                const int *z = (const int *)SzText_GetItem(0, k);
                if (z)
                    dotr_log("[frame %5d]   text (0,%d) source 0x%08x\n", f, k, (unsigned)z[0]);
            }
            dotr_log("[frame %5d] text items per group %d %d %d %d %d %d %d %d %d %d; (3,6) %s 0x%08x\n",
                     f, per[0], per[1], per[2], per[3], per[4], per[5], per[6], per[7], per[8], per[9],
                     e ? "present" : "absent", e ? (unsigned)e[0] : 0u);
        }
        if (verbose && mode == 1 && f - phase_since > 300 && f % 500 == 0) {
            const unsigned char *d = (const unsigned char *)0x317490;
            const unsigned *w = (const unsigned *)(d + 0xc64);
            dotr_log("[frame %5d] duel gates: c64 %08x c68 %08x c6c %08x c70 %08x c74 %08x c78 %08x"
                     " flags d65 %02x d66 %02x d67 %02x\n", f, w[0], w[1], w[2], w[3], w[4], w[5],
                     d[0xd65], d[0xd66], d[0xd67]);
            {
                int side = d[0xd55], id = d[0xd56];
                dotr_log("[frame %5d] acting unit %d/%d: rate C %d/%d M %d/%d\n", f, side, id,
                         SzDuel_GetUnitCtlRateC(side, id), SzDuel_GetUnitCtlGoalC(side, id),
                         SzDuel_GetUnitCtlRateM(side, id), SzDuel_GetUnitCtlGoalM(side, id));
                const unsigned char *u = (const unsigned char *)SzDuel_GetUnit(side, id);
                if (u)
                    dotr_log("[frame %5d]   unit slot %d model %d (standby %d, waiting %d, type %d)"
                             " pairs 0x%02x status 0x%02x modelflags 0x%02x\n", f, u[0x45], u[0x46],
                             SzModel_IsModelStandby(u[0x46]), SzModel_IsModelReady(u[0x46]),
                             SzModel_GetModelType(u[0x46]), u[0x56], u[0x57], u[0x58]);
            }
            dotr_log("[frame %5d]   option 3D battle %d, d38 %d, d54 %d\n", f, SzData_GetOption(0, 1), d[0xd38],
                     d[0xd54]);
            int ready = 0, standby = 0, typed = 0;
            for (int i = 0; i < 84; i++) {
                ready += SzModel_IsModelReady(i) != 0;
                standby += SzModel_IsModelStandby(i) != 0;
                typed += SzModel_GetModelType(i) > 0;
            }
            dotr_log("[frame %5d] models: %d typed, %d waiting to load, %d standby\n", f, typed, ready, standby);
            for (int i = 0; i < 84; i++)
                if (SzModel_IsModelReady(i))
                    dotr_log("[frame %5d]   model %d type %d waiting\n", f, i, SzModel_GetModelType(i));
        }
        if (verbose && (mode < 0 || (mode == 1 && f - phase_since > 300)) && f % 500 == 0) {
            const unsigned char *g = (const unsigned char *)0x317250, *fl = (const unsigned char *)0x31c050;
            dotr_log("[frame %5d] menu wait: stage byte 0x%02x target %d fade0 %d/%d bits 0x%02x"
                     " fade1 %d/%d bits 0x%02x file busy %d mc kind %d state %d fade0 rest %d phase %d"
                     " last busy %d enabled %d window tex 6 0x%x effect use %d %d %d\n", f, g[0x22c],
                     (signed char)g[0x220], fl[5], fl[6], fl[7], fl[12 + 5], fl[12 + 6], fl[12 + 7],
                     SzFile_InqRequestEx(), (g[0x22d] >> 3) & 7, g[0x22e] & 7, SzFade_GetRestCount(0),
                     ((const unsigned char *)0x317490)[3415], g[0x228], (g[0x22e] >> 4) & 1,
                     (unsigned)(uintptr_t)SzDuel_GetWindowTexture(6), SzEffect_IsUse2(0, -1),
                     SzEffect_IsUse2(1, -1), SzEffect_IsUse2(2, -1));
        }
        if (mode != last_mode) {
            dotr_log("[frame %5d] game mode %d\n", f, mode);
            last_mode = mode;
        }
        if (mode != 1)
            continue;
        if (!entered) {
            entered = 1;
            dotr_log("[frame %5d] duel started: controllers %d vs %d\n", f, SzDuel_GetPlayer(0),
                     SzDuel_GetPlayer(1));
        }
        int phase = PHASE, turn = TURN_SIDE;
        int lp0 = SzDuel_GetLP(0) & 0xffff, lp1 = SzDuel_GetLP(1) & 0xffff;
        if (phase >= 19 && turn != last_turn) {
            turns++;
            dotr_log("[frame %5d] turn %d, side %d; LP %d / %d\n", f, turns, turn, lp0, lp1);
            last_turn = turn;
        }
        if (phase != last_phase) {
            if (verbose)
                dotr_log("[frame %5d] phase %d (%s)\n", f, phase, phase_name(phase));
            last_phase = phase;
            phase_since = f;
        }
        if (lp0 != last_lp[0] || lp1 != last_lp[1]) {
            dotr_log("[frame %5d] LP %d / %d\n", f, lp0, lp1);
            last_lp[0] = lp0;
            last_lp[1] = lp1;
        }
        if (phase >= 84 && phase <= 98) {
            int winner = lp0 == 0 && lp1 > 0 ? 1 : lp1 == 0 && lp0 > 0 ? 0 : -1;
            dotr_log("[driver] duel over at frame %d after %d turns (phase %d): ", f, turns, phase);
            if (winner >= 0)
                dotr_log("winner side %d (controller %d); final LP %d / %d\n", winner,
                         SzDuel_GetPlayer(winner), lp0, lp1);
            else
                dotr_log("no LP knock-out; final LP %d / %d\n", lp0, lp1);
            return 0;
        }
    }
    dotr_log("[driver] stopped after %d frames without an ending\n", max_frames);
    return 1;
}
