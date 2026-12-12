/* Sound (sound.c): the game's music and effects on ndsp (3DS) or a WAV file (DOTR_SND_WAV). */
#ifndef DOTR_SOUND_H
#define DOTR_SOUND_H

enum { SND_BGM = 1, SND_BGM_STOP, SND_SE_BANK, SND_SE_PLAY, SND_SE_STOP }; /* platform.h HOST_SND_* */
extern int snd_verbose;
void snd_init(const char *iso_path);
int snd_cmd(int op, int a, int b, int c);
void snd_frame(void);
void snd_exit(void);

#endif
