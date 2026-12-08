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
int func_00185578(int mode, int timeout) { (void)mode; (void)timeout; return 0; } /* sceGsSyncPath: idle */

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

/* ---- memory card (campaign.md TkMc_*, save-data.md): no card in either slot ---- */
static int mc_last;
static int mc_cmd;
int func_00194380(int port, int slot, int *type, int *free, int *format)      /* sceMcGetInfo */
{
    (void)port;
    (void)slot;
    if (type) *type = 0;
    if (free) *free = 0;
    if (format) *format = 0;
    mc_last = -10;   /* no card (sceMcResNoFormat family: not a usable card) */
    mc_cmd = 1;      /* sceMcFuncNoCardInfo */
    return 0;
}
int func_00194248(int mode, int *command, int *result)                        /* sceMcSync */
{
    (void)mode;
    if (command) *command = mc_cmd;
    if (result) *result = mc_last;
    return 1;
}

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
