/* Platform layer compiled to wasm32 together with the decomp.
 *
 * The decomp's C runs in a wasm32 linear memory whose addresses are the PS2's: 32-bit pointers,
 * PS2 main RAM at 0-32 MB (the ELF is loaded at 0x100000 by the host), the EE/GS register windows
 * at 0x10000000/0x12000000 and the scratchpad at 0x70000000, all plain memory. This file declares
 * the few services the native host provides (imports from module "env") and shared helpers. */
#ifndef DOTR_PLATFORM_H
#define DOTR_PLATFORM_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#define DOTR_IMPORT(name) __attribute__((import_module("env"), import_name(#name)))
#define DOTR_EXPORT(name) __attribute__((export_name(#name)))

/* ---- host services (platform/host/main.c) ---- */
DOTR_IMPORT(host_write) void host_write(int fd, const char *text, int length);
/* Looks a disc path up in the ISO9660 image ("cdrom0:\\DATA\\X.MRG;1", "./MERGE/x.mrg", ...).
 * Returns 1 and the first sector and byte size, or 0. */
DOTR_IMPORT(host_disc_find) int host_disc_find(const char *path, uint32_t *sector, uint32_t *size);
/* Copies length bytes from disc byte position sector * 2048 + offset to dst; returns bytes read. */
DOTR_IMPORT(host_disc_read) int host_disc_read(uint32_t sector, uint32_t offset, void *dst, uint32_t length);
/* Memory card port 0 on host files (platform/host/memcard.c): op is the libmc command number
 * (1 card present?, 2 open, 3 close, 4 seek, 5 read, 6 write, 10 flush, 11 mkdir, 12 chdir,
 * 13 getdir); the arguments are the command's, PS2 addresses as integers. libmc results:
 * >= 0 success, -4 no such entry (or mkdir: exists), -5 access denied. */
DOTR_IMPORT(host_mc) int host_mc(int op, int port, uint32_t a, int b, int c, int d);
DOTR_IMPORT(host_exit) void host_exit(int code);
/* Sound (platform/host/sound.c): op HOST_SND_BGM (a song id, b 0 prepare / 1 play),
 * HOST_SND_BGM_STOP (a: fade length, 256 a second; 0 at once), HOST_SND_SE_BANK (a bank 0-3, b its
 * group id), HOST_SND_SE_PLAY (a bank, b effect number, c pan: -1 centre, 0 left, 1 right),
 * HOST_SND_SE_STOP (a bank, b effect number or -1 for all). */
enum { HOST_SND_BGM = 1, HOST_SND_BGM_STOP, HOST_SND_SE_BANK, HOST_SND_SE_PLAY, HOST_SND_SE_STOP };
DOTR_IMPORT(host_snd) int host_snd(int op, int a, int b, int c);
/* Marks the end of a game frame (frame -1 marks the start of the first one); the host times the
 * frames and reports the distribution at exit. Returns non-zero when the user asked to stop. */
DOTR_IMPORT(host_frame) int host_frame(int frame, int mode);
/* Buttons held on pad port, active high, in the game's layout: (pad byte 2 << 8) | pad byte 3, i.e.
 * 0x0800 START, 0x1000 up, 0x2000 right, 0x4000 down, 0x8000 left, 0x0100 SELECT,
 * 0x0004 L1, 0x0008 R1, 0x0001 L2, 0x0002 R2, 0x0010 triangle, 0x0020 circle, 0x0040 cross,
 * 0x0080 square. */
DOTR_IMPORT(host_pad) uint32_t host_pad(int port);
/* The game's frame speed for the next frame (SzGame_SetFrameSpeed: vertical syncs a frame takes;
 * model animation, camera moves and their sound cues advance by it), given the top mode. */
/* Profiler mark: the game thread's time from here on counts as part id (main.c mark_names). */
DOTR_IMPORT(host_mark) void host_mark(int id);
/* Non-zero when Main_Draw's part id (a host_mark id) may be left out of this frame: the frame
 * will not be drawn and the host allows it for that part. */
DOTR_IMPORT(host_draw_skip) int host_draw_skip(int id);
DOTR_IMPORT(host_frame_speed) int host_frame_speed(int top);
/* Non-zero when the frame being built will be drawn. The host draws only some frames when the
 * console is slow; on the others the game may leave out work that only feeds drawing. */
DOTR_IMPORT(host_draw_wanted) int host_draw_wanted(void);
/* A DMA transfer from memory on the channel whose registers start at chan (0x10009000 VIF1,
 * 0x1000a000 GIF): qwc quadwords at addr, or with qwc 0 a source chain whose first tag is at addr.
 * The host walks it and draws what reaches the GS. */
DOTR_IMPORT(host_dma) void host_dma(uint32_t chan, uint32_t addr, uint32_t qwc);
/* The GS sync (sceGsSyncPath): returns once the host has finished reading every transfer kicked so
 * far, so the game may reuse those buffers (the host may read them on another thread). */
DOTR_IMPORT(host_gs_sync) void host_gs_sync(void);

/* ---- logging ---- */
void dotr_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void dotr_vlog(const char *fmt, va_list ap);
extern int dotr_verbose; /* 0 quiet, 1 platform events, 2 every stub hit */

/* ---- platform state shared between the files ---- */
void dotr_platform_frame(void); /* once per frame: vertical-sync interrupts and callbacks */
void dotr_overlay_call(uint32_t address);
void dotr_heap_init(void);
void dotr_gfx_poll(void); /* gfx.c: hand a pending D1_CHCR kick to the host */

/* Function pointers in wasm are table indices; the host places every function with a known PS2
 * address at the table index equal to that address, so both kinds of value can be called. */
typedef int (*dotr_fn)(int);

#endif
