/* Sound: the game's music and sound effects, played by the host instead of the PS2's IOP sound
 * driver (KCEJEAST.IRX, not run). The game side is platform/wasm/override_sound.c (host_snd).
 *
 * Music: SOUND/BGM/xx/nnnn.PCM, a 2048-byte header and then 16-bit stereo samples at 48 kHz
 * (the EE library's _iDecodeLPCM reads them as left/right pairs). SOUND/BGM/PCMLIST.BIN lists the
 * songs, 16 bytes each: byte size, id, loop start / 4, loop end / 4 (0: plays once).
 *
 * Effects: a bank file (SOUND/SYSTEM/SYSTEMn.GRP, SOUND/CARD/CARDnn.GRP) is the driver's
 * SD_SEBANK (its debug types in the IRX): int count, int SPU size, then 8 bytes an effect
 * (volume, time, priority, voice group, u16 pitch, u16 offset), and from byte 2048 PS-ADPCM, the
 * effect at offset * 16. Pitch is a note (high byte) and a fine tune in 128ths (low 7 bits):
 * MIDI_Note2Pitch with centre 60, so note 60 plays at 48 kHz.
 *
 * 3DS: ndsp, channel 0 music (fed from the disc image by a thread), 1..SE_VOICES effects.
 * Elsewhere: no output, unless DOTR_SND_WAV=file, which mixes one 1/60 s of sound each game
 * frame into a WAV file (to check the sound without the console). */
#include "sound.h"
#include "iso.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __3DS__
#include <3ds.h>
#endif

int snd_verbose = 1; /* log songs and banks (rare events) */

#define SE_VOICES 12
#define BGM_RATE 48000
#define BGM_GAIN 0.6f /* headroom: music and effects together stay under full scale */
#define SE_GAIN 0.7f

/* ---- disc access of its own (the game thread reads the disc through iso.c meanwhile) ---- */
static FILE *disc;
static int disc_read(uint64_t pos, void *dst, size_t len)
{
    if (!disc || fseeko(disc, (off_t)pos, SEEK_SET) != 0)
        return 0;
    return (int)fread(dst, 1, len, disc);
}

/* ---- music ---- */
static struct song {
    uint32_t size, id, loop_start, loop_end;
} songs[256];
static int nsongs;

static struct {
    int id;              /* playing song, -1 none */
    uint64_t base;       /* its samples' byte position in the image */
    uint32_t size, loop_start, loop_end, pos; /* bytes */
    float vol, fade;     /* volume, and its change a second (< 0 fading out) */
    int ended;
} bgm = {.id = -1};

#ifdef __3DS__
static LightLock lock;
#define LOCK() LightLock_Lock(&lock)
#define UNLOCK() LightLock_Unlock(&lock)
#else
#define LOCK() (void)0
#define UNLOCK() (void)0
#endif

/* Reads up to n stereo frames of the playing song into out (zeros after its end); call locked. */
static void bgm_fill(int16_t *out, int n)
{
    int done = 0;
    while (done < n && bgm.id >= 0 && !bgm.ended) {
        uint32_t end = bgm.loop_end ? bgm.loop_end : bgm.size;
        if (bgm.pos >= end) {
            if (bgm.loop_end && bgm.loop_start < bgm.loop_end)
                bgm.pos = bgm.loop_start;
            else {
                bgm.ended = 1;
                break;
            }
        }
        uint32_t want = (uint32_t)(n - done) * 4u, left = end - bgm.pos;
        if (want > left)
            want = left & ~3u;
        if (!want) {
            bgm.pos = end;
            continue;
        }
        int got = disc_read(bgm.base + bgm.pos, out + done * 2, want);
        if (got <= 0) {
            bgm.ended = 1;
            break;
        }
        bgm.pos += (uint32_t)got;
        done += got / 4;
    }
    memset(out + done * 2, 0, (size_t)(n - done) * 4u);
}

/* One step of the fade over dt seconds; call locked. Returns the volume. */
static float bgm_step(float dt)
{
    if (bgm.fade) {
        bgm.vol += bgm.fade * dt;
        if (bgm.vol <= 0) {
            bgm.vol = 0;
            bgm.fade = 0;
            bgm.id = -1; /* faded out: stopped */
        } else if (bgm.vol >= 1) {
            bgm.vol = 1;
            bgm.fade = 0;
        }
    }
    return bgm.vol;
}

static const struct song *find_song(int id)
{
    for (int i = 0; i < nsongs; i++)
        if ((int)songs[i].id == id)
            return &songs[i];
    return NULL;
}

/* ---- effect banks ---- */
static struct bank {
    int group;           /* loaded group id, -1 none */
    uint8_t *data;       /* the whole file */
    uint32_t size;
    int count;
} banks[4] = {{.group = -1}, {.group = -1}, {.group = -1}, {.group = -1}};

static void bank_load(int slot, int group)
{
    struct bank *b = &banks[slot];
    if (b->group == group && b->data)
        return;
    free(b->data);
    b->data = NULL;
    b->group = group;
    b->count = 0;
    char path[64];
    if (slot == 0)
        snprintf(path, sizeof path, "SOUND/SYSTEM/SYSTEM%d.GRP", group);
    else if (slot == 1)
        snprintf(path, sizeof path, "SOUND/CARD/CARD%02d.GRP", group);
    else
        snprintf(path, sizeof path, "SOUND/MONSTER/M%03d/M%03d.GRP", group, group);
    uint32_t sector, size;
    if (!iso_find(path, &sector, &size) || size < 2048) {
        if (snd_verbose)
            printf("[snd] bank %d: %s not on the disc\n", slot, path);
        return;
    }
    b->data = malloc(size);
    LOCK(); /* the music thread reads the image too */
    int got = b->data ? disc_read((uint64_t)sector * 2048u, b->data, size) : 0;
    UNLOCK();
    if (got != (int)size) {
        free(b->data);
        b->data = NULL;
        return;
    }
    b->size = size;
    memcpy(&b->count, b->data, 4);
    if (b->count < 0 || b->count > 254)
        b->count = 0;
    if (snd_verbose)
        printf("[snd] bank %d: %s, %d effects\n", slot, path, b->count);
}

/* PS-ADPCM, 16-byte blocks of 28 samples: decodes the effect from block offset on to its end
 * flag. Returns the samples (malloc'd, or allocated by alloc), their count and the loop start
 * (-1: plays once). */
static int16_t *adpcm_decode(const uint8_t *p, const uint8_t *end, int *count, int *loop,
                             void *(*alloc)(size_t))
{
    static const int f0[5] = {0, 60, 115, 98, 122}, f1[5] = {0, 0, -52, -55, -60};
    int blocks = 0, lp = -1, looping = 0;
    for (const uint8_t *q = p; q + 16 <= end; q += 16) {
        if ((q[1] & 4) && lp < 0)
            lp = blocks;
        blocks++;
        if (q[1] & 1) {
            looping = (q[1] & 2) != 0;
            break;
        }
    }
    int16_t *out = alloc((size_t)blocks * 28u * 2u);
    if (!out)
        return NULL;
    int s1 = 0, s2 = 0, n = 0;
    for (int k = 0; k < blocks; k++, p += 16) {
        int shift = p[0] & 15, filter = p[0] >> 4;
        if (filter > 4)
            filter = 0;
        for (int i = 0; i < 28; i++) {
            int nib = (p[2 + i / 2] >> ((i & 1) * 4)) & 15;
            int s = (int16_t)(nib << 12) >> shift;
            s += (s1 * f0[filter] + s2 * f1[filter] + 32) >> 6;
            if (s > 32767) s = 32767;
            if (s < -32768) s = -32768;
            out[n++] = (int16_t)s;
            s2 = s1;
            s1 = s;
        }
    }
    *count = n;
    *loop = looping ? (lp < 0 ? 0 : lp * 28) : -1;
    return out;
}

/* ---- effect voices ---- */
static struct voice {
    int on, slot, number;
    unsigned age;
    int16_t *pcm;
    int count, loop;
    float rate, gl, gr;
    double pos; /* software mixer */
#ifdef __3DS__
    ndspWaveBuf wb[2];
#endif
} voices[SE_VOICES];
static unsigned voice_age;

#ifdef __3DS__
static int ndsp_on;
static void *lin_alloc(size_t n) { return linearAlloc(n); }
static void voice_free(struct voice *v)
{
    int ch = (int)(v - voices) + 1;
    ndspChnWaveBufClear(ch);
    if (v->pcm)
        linearFree(v->pcm);
    v->pcm = NULL;
    v->on = 0;
}
static int voice_busy(struct voice *v) { return v->on && ndspChnIsPlaying((int)(v - voices) + 1); }
#else
static void *lin_alloc(size_t n) { return malloc(n); }
static void voice_free(struct voice *v)
{
    free(v->pcm);
    v->pcm = NULL;
    v->on = 0;
}
static int voice_busy(struct voice *v) { return v->on; }
#endif

static void se_play(int slot, int number, int pan)
{
    struct bank *b = &banks[slot];
    if (!b->data || number < 0 || number >= b->count)
        return;
    const uint8_t *e = b->data + 8 + number * 8;
    int vol = e[0];
    unsigned pitch = (unsigned)e[4] | (unsigned)e[5] << 8, offset = (unsigned)e[6] | (unsigned)e[7] << 8;
    const uint8_t *p = b->data + 2048 + (size_t)offset * 16u;
    if (p + 16 > b->data + b->size)
        return;
    /* a free voice, else the oldest */
    struct voice *v = NULL;
    for (int i = 0; i < SE_VOICES; i++)
        if (!voice_busy(&voices[i])) {
            v = &voices[i];
            break;
        }
    if (!v) {
        v = &voices[0];
        for (int i = 1; i < SE_VOICES; i++)
            if (voices[i].age < v->age)
                v = &voices[i];
    }
    voice_free(v);
    int count, loop;
    int16_t *pcm = adpcm_decode(p, b->data + b->size, &count, &loop, lin_alloc);
    if (!pcm || count <= 0)
        return;
    float note = (float)(pitch >> 8) + (float)(pitch & 0x7f) / 128.0f;
    v->pcm = pcm;
    v->count = count;
    v->loop = loop;
    v->rate = (float)BGM_RATE * powf(2.0f, (note - 60.0f) / 12.0f);
    float g = (float)vol / 127.0f * SE_GAIN;
    v->gl = pan == 1 ? 0.0f : g;
    v->gr = pan == 0 ? 0.0f : g;
    v->slot = slot;
    v->number = number;
    v->age = ++voice_age;
    v->pos = 0;
    v->on = 1;
#ifdef __3DS__
    if (!ndsp_on)
        return;
    int ch = (int)(v - voices) + 1;
    ndspChnReset(ch);
    ndspChnSetInterp(ch, NDSP_INTERP_LINEAR);
    ndspChnSetFormat(ch, NDSP_FORMAT_MONO_PCM16);
    ndspChnSetRate(ch, v->rate);
    float mix[12] = {0};
    mix[0] = v->gl;
    mix[1] = v->gr;
    ndspChnSetMix(ch, mix);
    DSP_FlushDataCache(pcm, (u32)count * 2u);
    memset(v->wb, 0, sizeof v->wb);
    int intro = loop > 0 ? loop : (loop == 0 ? 0 : count);
    int k = 0;
    if (intro > 0) {
        v->wb[k].data_pcm16 = pcm;
        v->wb[k].nsamples = (u32)intro;
        ndspChnWaveBufAdd(ch, &v->wb[k++]);
    }
    if (loop >= 0) {
        v->wb[k].data_pcm16 = pcm + loop;
        v->wb[k].nsamples = (u32)(count - loop);
        v->wb[k].looping = true;
        ndspChnWaveBufAdd(ch, &v->wb[k]);
    }
#endif
}

static void se_stop(int slot, int number)
{
    for (int i = 0; i < SE_VOICES; i++)
        if (voices[i].on && voices[i].slot == slot && (number < 0 || voices[i].number == number))
            voice_free(&voices[i]);
}

/* ---- music start/stop (the game thread) ---- */
static void bgm_start(int id)
{
    const struct song *s = find_song(id);
    char path[64];
    snprintf(path, sizeof path, "SOUND/BGM/%02d/%04d.PCM", (id % 1000) / 10, id);
    uint32_t sector, size;
    if (!s || !iso_find(path, &sector, &size)) {
        if (snd_verbose)
            printf("[snd] song %d: not found\n", id);
        return;
    }
    LOCK();
    if (bgm.id == id && !bgm.ended) { /* already playing: back to full volume */
        bgm.fade = 2.0f;
        UNLOCK();
        return;
    }
    bgm.id = id;
    bgm.base = (uint64_t)sector * 2048u + 2048u;
    bgm.size = s->size;
    bgm.loop_start = s->loop_start;
    bgm.loop_end = s->loop_end;
    bgm.pos = 0;
    bgm.vol = 1.0f;
    bgm.fade = 0;
    bgm.ended = 0;
    UNLOCK();
    if (snd_verbose)
        printf("[snd] song %d (%s), %u bytes, loop %u..%u\n", id, path, (unsigned)s->size, (unsigned)s->loop_start,
               (unsigned)s->loop_end);
}

static void bgm_stop(int fade)
{
    LOCK();
    if (fade > 0 && bgm.id >= 0)
        bgm.fade = -256.0f / (float)fade; /* fade 256: one second */
    else
        bgm.id = -1;
    UNLOCK();
}

int snd_cmd(int op, int a, int b, int c)
{
    switch (op) {
    case SND_BGM:
        if (b) /* play */
            bgm_start(a);
        else /* prepare: the driver fades the current song out (SD_iPreparePreBlockOnIOP) */
            bgm_stop(256);
        return 1;
    case SND_BGM_STOP:
        bgm_stop(a);
        return 1;
    case SND_SE_BANK:
        if (a >= 0 && a < 4)
            bank_load(a, b);
        return a >= 0 && a < 4 && banks[a].data != NULL;
    case SND_SE_PLAY:
        if (a >= 0 && a < 4)
            se_play(a, b, c);
        return 1;
    case SND_SE_STOP:
        se_stop(a, b);
        return 1;
    }
    return 0;
}

/* ---- output ---- */
#ifdef __3DS__
#define BGM_BUFS 4
#define BGM_FRAMES 4096
static ndspWaveBuf bgm_wb[BGM_BUFS];
static int16_t *bgm_mem;
static Thread bgm_thread;
static volatile int bgm_quit;

static void bgm_main(void *arg)
{
    (void)arg;
    float mix[12] = {0};
    while (!bgm_quit) {
        for (int i = 0; i < BGM_BUFS; i++) {
            ndspWaveBuf *w = &bgm_wb[i];
            if (w->status != NDSP_WBUF_FREE && w->status != NDSP_WBUF_DONE)
                continue;
            LOCK();
            bgm_fill(w->data_pcm16, BGM_FRAMES);
            float vol = bgm_step((float)BGM_FRAMES / BGM_RATE);
            UNLOCK();
            mix[0] = mix[1] = vol * BGM_GAIN;
            ndspChnSetMix(0, mix);
            DSP_FlushDataCache(w->data_pcm16, BGM_FRAMES * 4);
            ndspChnWaveBufAdd(0, w);
        }
        svcSleepThread(20 * 1000 * 1000);
    }
}
#endif

static FILE *wav;
static uint32_t wav_frames;

void snd_init(const char *iso_path)
{
    disc = fopen(iso_path, "rb");
    uint32_t sector, size;
    if (disc && iso_find("SOUND/BGM/PCMLIST.BIN", &sector, &size)) {
        uint8_t buf[4096];
        if (size > sizeof buf)
            size = sizeof buf;
        if (disc_read((uint64_t)sector * 2048u, buf, size) == (int)size)
            for (uint32_t o = 0; o + 16 <= size && nsongs < 256; o += 16) {
                struct song s;
                memcpy(&s, buf + o, 16);
                if (!s.size)
                    continue;
                s.loop_start <<= 2;
                s.loop_end <<= 2;
                songs[nsongs++] = s;
            }
    }
#ifdef __3DS__
    LightLock_Init(&lock);
    Result rc = ndspInit();
    ndsp_on = R_SUCCEEDED(rc);
    printf("[snd] %d songs; ndsp %s (rc %08lx)%s\n", nsongs, ndsp_on ? "on" : "off", (unsigned long)rc,
           ndsp_on ? "" : ": no sound (needs /3ds/dspfirm.cdc, dumped by DSP1)");
    if (!ndsp_on)
        return;
    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    ndspChnReset(0);
    ndspChnSetInterp(0, NDSP_INTERP_LINEAR);
    ndspChnSetFormat(0, NDSP_FORMAT_STEREO_PCM16);
    ndspChnSetRate(0, BGM_RATE);
    bgm_mem = linearAlloc(BGM_BUFS * BGM_FRAMES * 4);
    memset(bgm_wb, 0, sizeof bgm_wb);
    for (int i = 0; i < BGM_BUFS; i++) {
        bgm_wb[i].data_pcm16 = bgm_mem + i * BGM_FRAMES * 2;
        bgm_wb[i].nsamples = BGM_FRAMES;
        bgm_wb[i].status = NDSP_WBUF_FREE;
    }
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    bgm_thread = threadCreate(bgm_main, NULL, 16 * 1024, prio - 2 > 0x18 ? prio - 2 : 0x18, 0, false);
#else
    const char *w = getenv("DOTR_SND_WAV");
    if (w && (wav = fopen(w, "wb"))) {
        uint8_t hdr[44] = {0};
        fwrite(hdr, 1, 44, wav);
    }
    if (snd_verbose)
        printf("[snd] %d songs%s\n", nsongs, wav ? "; mixing into a WAV file" : "");
#endif
}

/* Software mix of one game frame (1/60 s) into the WAV file (not the 3DS). */
void snd_frame(void)
{
    if (!wav)
        return;
    enum { N = BGM_RATE / 60 };
    int16_t music[N * 2];
    float mixl[N], mixr[N];
    bgm_fill(music, N);
    float vol = bgm_step((float)N / BGM_RATE) * BGM_GAIN;
    for (int i = 0; i < N; i++) {
        mixl[i] = music[2 * i] * vol;
        mixr[i] = music[2 * i + 1] * vol;
    }
    for (int k = 0; k < SE_VOICES; k++) {
        struct voice *v = &voices[k];
        if (!v->on)
            continue;
        double step = v->rate / BGM_RATE;
        for (int i = 0; i < N; i++) {
            int j = (int)v->pos;
            if (j >= v->count) {
                if (v->loop < 0) {
                    voice_free(v);
                    break;
                }
                v->pos -= v->count - v->loop;
                j = (int)v->pos;
            }
            float s = v->pcm[j];
            mixl[i] += s * v->gl;
            mixr[i] += s * v->gr;
            v->pos += step;
        }
    }
    int16_t out[N * 2];
    for (int i = 0; i < N; i++) {
        float l = mixl[i], r = mixr[i];
        out[2 * i] = (int16_t)(l > 32767 ? 32767 : l < -32768 ? -32768 : l);
        out[2 * i + 1] = (int16_t)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
    }
    fwrite(out, 4, N, wav);
    wav_frames += N;
}

void snd_exit(void)
{
#ifdef __3DS__
    if (ndsp_on) {
        bgm_quit = 1;
        threadJoin(bgm_thread, U64_MAX);
        threadFree(bgm_thread);
        for (int i = 0; i < SE_VOICES; i++)
            voice_free(&voices[i]);
        ndspChnWaveBufClear(0);
        ndspExit();
        linearFree(bgm_mem);
    }
#endif
    if (wav) {
        uint32_t data = wav_frames * 4u;
        uint8_t h[44];
        memcpy(h, "RIFF", 4);
        uint32_t v = 36 + data;
        memcpy(h + 4, &v, 4);
        memcpy(h + 8, "WAVEfmt ", 8);
        v = 16; memcpy(h + 16, &v, 4);
        uint16_t s = 1; memcpy(h + 20, &s, 2);
        s = 2; memcpy(h + 22, &s, 2);
        v = BGM_RATE; memcpy(h + 24, &v, 4);
        v = BGM_RATE * 4; memcpy(h + 28, &v, 4);
        s = 4; memcpy(h + 32, &s, 2);
        s = 16; memcpy(h + 34, &s, 2);
        memcpy(h + 36, "data", 4);
        memcpy(h + 40, &data, 4);
        fseek(wav, 0, SEEK_SET);
        fwrite(h, 1, 44, wav);
        fclose(wav);
        wav = NULL;
    }
    if (disc)
        fclose(disc);
    disc = NULL;
}
