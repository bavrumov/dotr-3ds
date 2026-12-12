/* The game's sound gate (SzSound_*, listed in platform/overrides.txt), on the host's sound
 * (host_snd, platform/host/sound.c) instead of the IOP driver (KCEJEAST.IRX), which the port
 * does not run. The decomp's gate turns itself off when the SDDIR variable is unset (it is, as
 * no driver answers); these versions are always on.
 *
 * What the game asks for, as the gate and the EE-side library (sound_control) pass it on:
 * - BGM: SzSound_PlayBGM(id, 0) prepares song id (SOUND/BGM/xx/id.PCM), the caller waits while
 *   SzSound_IsLoadingBGM(), then SzSound_PlayBGM(id, 1) starts it; SzSound_StopBGM(n) fades out
 *   (n > 0) or stops.
 * - Sound effects: four banks (0 system, 1 card, 2 and 3 the two sides' monsters) loaded by
 *   SzSound_TransferSEGrp(bank, group id); SzSound_PlaySE(bank, number) plays an effect of the
 *   bank once, SzSound_StereoPlaySE(bank, a, b) a left/right pair, SzSound_StopSE(bank, n) stops
 *   one (-1: all of the bank). */
#include "platform.h"

static int se_group[4] = {-1, -1, -1, -1};

void SzSound_Init(void)
{
    for (int i = 0; i < 4; i++)
        se_group[i] = -1;
}

void SzSound_Term(void) { host_snd(HOST_SND_BGM_STOP, 0, 0, 0); }

int SzSound_IsStandby(void) { return 1; }

void SzSound_VSync(void) {}

int SzSound_SetOutput(int flag)
{
    (void)flag;
    return 1;
}

int SzSound_TransferSEGrp(int index, int id, int force)
{
    if (index < 0 || index >= 4)
        return 0;
    if (!force && id == se_group[index])
        return 1;
    se_group[index] = id;
    host_snd(HOST_SND_SE_STOP, index, -1, 0);
    return host_snd(HOST_SND_SE_BANK, index, id, 0);
}

/* The driver is never busy loading a bank (host banks load at once). */
int SzSound_IsPlaySE(void) { return 1; }

int SzSound_PlaySE(int index, int number)
{
    if (index < 0 || index >= 4 || se_group[index] < 0)
        return 0;
    host_snd(HOST_SND_SE_PLAY, index, number & 0x7fff, -1);
    return 1;
}

int SzSound_StereoPlaySE(int index, int a, int b)
{
    if (index < 0 || index >= 4 || se_group[index] < 0)
        return 0;
    host_snd(HOST_SND_SE_PLAY, index, a & 0x7fff, 0);
    host_snd(HOST_SND_SE_PLAY, index, b & 0x7fff, 1);
    return 1;
}

int SzSound_StopSE(int index, int value)
{
    if (index < 0 || index >= 4 || se_group[index] < 0)
        return 0;
    host_snd(HOST_SND_SE_STOP, index, value, 0);
    return 1;
}

int SzSound_PlayBGM(int id, int play)
{
    host_snd(HOST_SND_BGM, id, play, 0);
    return 1;
}

int SzSound_IsLoadingBGM(void) { return 0; }

int SzSound_StopBGM(int value)
{
    host_snd(HOST_SND_BGM_STOP, value > 0 ? value : 0, 0, 0);
    return 1;
}
