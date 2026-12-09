#include <stdint.h>
/* Kernel, SIF/IOP, DMA, GS, pad and memory-card calls of the library block that need a
 * particular answer headless. Every other library address gets a generated stub that returns 0
 * (bind_symbols.py), which is right for the graphics/sound/movie calls whose results are unused.
 * Names come from the decomp's docs and declarations (cited per routine). */
#include "platform.h"

#include <string.h>

/* ---- interrupts: AddIntcHandler 0x17b5c0, AddDmacHandler 0x17b5f0 (mpeg_read.h) ---- */
#define MAX_HANDLERS 16
static struct { int cause; dotr_fn handler; int dmac; } handlers[MAX_HANDLERS];

static int add_handler(int cause, dotr_fn handler, int dmac)
{
    for (int i = 0; i < MAX_HANDLERS; i++) {
        if (!handlers[i].handler) {
            handlers[i].cause = cause;
            handlers[i].handler = handler;
            handlers[i].dmac = dmac;
            if (dotr_verbose)
                dotr_log("[sys] Add%sHandler(cause %d, handler 0x%x) -> %d\n", dmac ? "Dmac" : "Intc",
                         cause, (unsigned)(uintptr_t)handler, i + 1);
            return i + 1;
        }
    }
    return -1;
}
int func_0017b5c0(int cause, dotr_fn handler, int next) { (void)next; return add_handler(cause, handler, 0); }
int func_0017b5f0(int cause, dotr_fn handler, int next) { (void)next; return add_handler(cause, handler, 1); }
static void remove_handler(int cause, int id, int dmac)
{
    if (id > 0 && id <= MAX_HANDLERS && handlers[id - 1].cause == cause && handlers[id - 1].dmac == dmac)
        handlers[id - 1].handler = 0;
}
void func_0017b610(int cause, int id) { remove_handler(cause, id, 0); } /* RemoveIntcHandler */
void func_0017b5e0(int cause, int id) { remove_handler(cause, id, 1); } /* RemoveDmacHandler */

void dotr_io_frame(void);

/* Once per frame: the vertical-blank interrupts (INTC causes 2 = start, 3 = end) and any deferred
 * CD completion. */
void dotr_platform_frame(void)
{
    for (int cause = 2; cause <= 3; cause++)
        for (int i = 0; i < MAX_HANDLERS; i++)
            if (handlers[i].handler && !handlers[i].dmac && handlers[i].cause == cause)
                handlers[i].handler(cause);
    dotr_io_frame();
    dotr_gfx_poll();
}

/* ---- threads and semaphores (the movie and sound helpers) ---- */
static int next_id = 1;
int func_0017b6e0(void *param) { (void)param; return ++next_id; } /* CreateThread */
int func_0017b7d0(void) { return 1; }                             /* GetThreadId */
int func_0017b8e0(void *sema) { (void)sema; return ++next_id; }   /* CreateSema */

/* ---- SIF / IOP (render-files.md RhFile_Init; other.md sound driver) ---- */
int func_00183a38(const char *image) { (void)image; return 1; } /* sceSifRebootIop: done */
int func_00183a00(void) { return 1; }                          /* sceSifSyncIop: done */
int func_00183538(const char *path, int argument_size, const char *arguments) /* sceSifLoadModule */
{
    (void)argument_size;
    (void)arguments;
    if (dotr_verbose)
        dotr_log("[sys] sceSifLoadModule %s (not loaded: no IOP)\n", path);
    return 0;
}
/* sceSifBindRpc(client, rpc id, mode): bound at once. Callers poll client->serve (offset 0x24)
 * until the IOP server answers; point it at a dummy so the poll ends. */
static int dummy_rpc_server[16];
int func_0017e8b0(int *client, int id, int mode)
{
    (void)mode;
    client[9] = (int)(intptr_t)dummy_rpc_server;
    if (dotr_verbose)
        dotr_log("[sys] sceSifBindRpc 0x%08x (no IOP: bound to a dummy server)\n", id);
    return 0;
}
/* sceSifCallRpc: the IOP sound driver is absent; the reply buffer reads back as zeros. */
int func_0017ea80(int *client, int fno, int mode, void *send, int ssize, void *recv, int rsize,
                  void *end, void *param)
{
    (void)client; (void)fno; (void)mode; (void)send; (void)ssize; (void)end; (void)param;
    if (recv && rsize > 0)
        memset(recv, 0, (size_t)rsize);
    return 0;
}
int func_0017bc80(int id) { (void)id; return -1; }             /* sceSifDmaStat: transfer finished */
int func_0017bca0(int *block, int count) { (void)block; (void)count; return 1; } /* sceSifSetDma: id */
int func_001828c0(int size) { (void)size; return 0x10000; }    /* sceSifAllocIopHeap: an IOP address */

/* ---- DMA / GS ---- */
int func_00186120(int channel)                                 /* sceDmaGetChan: register block */
{
    static const int base[10] = {0x10008000, 0x10009000, 0x1000a000, 0x1000b000, 0x1000b400,
                                 0x1000c000, 0x1000c400, 0x1000c800, 0x1000d000, 0x1000d400};
    return channel >= 0 && channel < 10 ? base[channel] : 0;
}

/* ---- pad (engine.md SzPad_*): a connected digital pad; the host says which buttons are held ---- */
int func_00192bb8(int port, int slot) { (void)port; (void)slot; return 6; }  /* scePadGetState: stable */
int func_00192cd0(int port, int slot) { (void)port; (void)slot; return 0; }  /* scePadGetReqState: complete */
int func_00192b38(int port, int slot, unsigned char *out)                    /* scePadRead */
{
    (void)slot;
    uint32_t held = host_pad(port);
    memset(out, 0, 32);
    out[1] = 0x41;  /* digital pad, one data word */
    out[2] = (unsigned char)~(held >> 8); /* buttons are active low */
    out[3] = (unsigned char)~held;
    out[4] = out[5] = out[6] = out[7] = 0x80;
    return 32;
}
/* scePadInfoMode: a digital pad (current id 4, no extended id) with no mode table, so SzPad_Status
 * goes straight to its ready phase and SzPad_VSync reads it. An id of 0 kept it in phase 0. */
int func_00192f98(int port, int slot, int term, int offs)
{
    (void)port;
    (void)slot;
    (void)offs;
    return term == 1 ? 4 : 0; /* 1 PAD_MODECURID, 2 PAD_MODECUREXID, 4 PAD_MODETABLE */
}
int func_001930d0(int port, int slot, int offs, int lock) { (void)port; (void)slot; (void)offs; (void)lock; return 1; } /* scePadSetMainMode */
int func_00193488(int port, int slot) { (void)port; (void)slot; return 0; }   /* scePadInfoPressMode */
int func_001934e8(int port, int slot) { (void)port; (void)slot; return 0; }   /* scePadEnterPressMode */

/* ---- memory card (campaign.md TkMc_* / TakuSave_* / TakuLoad_*): libmc on host files ----
 * Port 0 holds a card backed by a directory on the host (host_mc, platform/host/memcard.c); port 1
 * stays empty. libmc is asynchronous: each call starts a command and sceMcSync later reports the
 * command number and its result. Here every command finishes at once, so the call records both
 * and the game's next sceMcSync (always right after, in the same state step) sees it done.
 * Command numbers (the "reply" codes the game checks): 1 GetInfo, 2 Open, 3 Close, 4 Seek,
 * 5 Read, 6 Write, 10 Flush, 11 Mkdir, 12 Chdir, 13 GetDir, 16 Format, 17 Unformat. */
static int mc_cmd, mc_last;
static int mc_done(int cmd, int result)
{
    mc_cmd = cmd;
    mc_last = result;
    return 0; /* the request itself was accepted */
}
int func_00194380(int port, int slot, int *type, int *free, int *format)      /* sceMcGetInfo */
{
    (void)slot;
    int present = host_mc(1, port, 0, 0, 0, 0);
    if (type) *type = present ? 2 : 0;             /* 2: a PS2 memory card */
    if (free) *free = present ? 8000 : 0;          /* free space in KB (an empty 8 MB card) */
    if (format) *format = present ? 1 : 0;         /* formatted */
    return mc_done(1, 0);                          /* 0: the same card as last time */
}
int func_00194248(int mode, int *command, int *result)                        /* sceMcSync */
{
    (void)mode;
    if (command) *command = mc_cmd;
    if (result) *result = mc_last;
    return 1; /* finished */
}
void func_00193808(void) {}                                                   /* sceMcInit */
int func_00193ba8(int port, int slot, signed char *name, int mode)            /* sceMcOpen */
{
    (void)slot;
    return mc_done(2, host_mc(2, port, (uint32_t)(uintptr_t)name, mode, 0, 0));
}
int func_00193d18(int fd) { return mc_done(3, host_mc(3, 0, (uint32_t)fd, 0, 0, 0)); } /* sceMcClose */
int func_00193dd0(int fd, int offset, int origin, int unused)                 /* sceMcSeek */
{
    (void)unused;
    return mc_done(4, host_mc(4, 0, (uint32_t)fd, offset, origin, 0));
}
int func_00193f38(int fd, void *buffer, int size)                             /* sceMcRead */
{
    return mc_done(5, host_mc(5, 0, (uint32_t)fd, (int)(uintptr_t)buffer, size, 0));
}
int func_00194058(int fd, void *buffer, int size)                             /* sceMcWrite */
{
    return mc_done(6, host_mc(6, 0, (uint32_t)fd, (int)(uintptr_t)buffer, size, 0));
}
int func_00194a98(int fd) { return mc_done(10, host_mc(10, 0, (uint32_t)fd, 0, 0, 0)); } /* sceMcFlush */
int func_00193ce0(int port, int slot, char *name)                             /* sceMcMkdir */
{
    (void)slot;
    return mc_done(11, host_mc(11, port, (uint32_t)(uintptr_t)name, 0, 0, 0));
}
int func_00194758(int port, int slot, char *name, unsigned char *pwd)         /* sceMcChdir */
{
    (void)slot;
    if (pwd) *pwd = 0; /* the previous directory is not needed */
    return mc_done(12, host_mc(12, port, (uint32_t)(uintptr_t)name, 0, 0, 0));
}
int func_00194578(int port, int slot, char *name, unsigned mode, int maxent, unsigned char *table) /* sceMcGetDir */
{
    (void)slot;
    (void)mode;
    return mc_done(13, host_mc(13, port, (uint32_t)(uintptr_t)name, maxent, (int)(uintptr_t)table, 0));
}
int func_001948a8(int port, int slot) { (void)port; (void)slot; return mc_done(16, 0); } /* sceMcFormat */
int func_00194e90(int port, int slot) { (void)port; (void)slot; return mc_done(17, 0); } /* sceMcUnformat */

/* ---- movies: skipped until roadmap item 8 (offline transcode). The demultiplexer readMpeg feeds
 * (sceMpegDemuxPss) marks the decoder finished (videoDecGetState reads +0xa8; 3 = finished) and
 * takes all the data, so readMpeg leaves its loop after the first read and the caller goes on. ---- */
int func_0018dee8(void *decoder, void *data, int size, void *readbuf, int bufsize)
{
    (void)data;
    (void)readbuf;
    (void)bufsize;
    static int logged;
    if (!logged++)
        dotr_log("[sys] movie skipped (no decoder yet)\n");
    *(volatile int *)((char *)decoder + 0xa8) = 3;
    return size;
}
