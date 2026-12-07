/* Disc file I/O of the library block, reading the real disc image through the host.
 *
 * File-system calls (render-files.md RhFile_*, engine.md lSzFile_DoRequestMain):
 *   0x17fa98 sceOpen(path, flags)        0x17fd20 sceClose(fd)
 *   0x17fea0 sceLseek(fd, offset, whence) 0x1800d8 sceRead(fd, buffer, size)  (started with NOWAIT)
 *   0x180608 sceIoctl(fd, 1, &result)     result 0 once the read has finished
 *   0x180348 sceWrite(fd, data, size)     (debug screenshots only; discarded)
 * Reads complete synchronously, so sceIoctl always reports them finished.
 *
 * CD calls (RhFile_Init, lRhFile_CdCallback, sound streaming):
 *   0x190ff0 sceCdSearchFile  0x191d18 sceCdRead  0x191a58 sceCdDiskReady  0x191ef8 sceCdGetError
 *   0x190a90 sceCdCallback    0x192090 sceCdStRead 0x191fc0 sceCdStSeek     0x191f90 sceCdStStart */
#include "platform.h"

#include <string.h>

#define MAX_FILES 32
static struct { int used; uint32_t sector, size, pos; } files[MAX_FILES];

int func_0017fa98(const char *path, int flags)
{
    uint32_t sector, size;
    if (!host_disc_find(path, &sector, &size)) {
        if (dotr_verbose)
            dotr_log("[io] sceOpen %s: not on disc\n", path);
        return -1;
    }
    for (int fd = 1; fd < MAX_FILES; fd++) {
        if (!files[fd].used) {
            files[fd].used = 1;
            files[fd].sector = sector;
            files[fd].size = size;
            files[fd].pos = 0;
            if (dotr_verbose >= 2)
                dotr_log("[io] sceOpen %s -> fd %d (%u bytes)\n", path, fd, size);
            return fd;
        }
    }
    return -1;
}

int func_0017fd20(int fd)
{
    if (fd > 0 && fd < MAX_FILES)
        files[fd].used = 0;
    return 0;
}

int func_0017fea0(int fd, int offset, int whence)
{
    if (fd <= 0 || fd >= MAX_FILES || !files[fd].used)
        return -1;
    int64_t base = whence == 0 ? 0 : whence == 1 ? files[fd].pos : files[fd].size;
    int64_t pos = base + offset;
    if (pos < 0)
        return -1;
    files[fd].pos = (uint32_t)pos;
    return (int)pos;
}

int func_001800d8(int fd, int buffer, int size)
{
    if (fd <= 0 || fd >= MAX_FILES || !files[fd].used || size < 0)
        return -1;
    uint32_t left = files[fd].pos < files[fd].size ? files[fd].size - files[fd].pos : 0;
    uint32_t n = (uint32_t)size < left ? (uint32_t)size : left;
    n = (uint32_t)host_disc_read(files[fd].sector, files[fd].pos, (void *)(uintptr_t)buffer, n);
    files[fd].pos += n;
    return (int)n;
}

int func_00180608(int fd, int request, int *result)
{
    (void)fd;
    (void)request;
    if (result)
        *result = 0;
    return 0;
}

int func_00180348(int fd, const void *data, int size)
{
    (void)fd;
    (void)data;
    return size;
}

/* ---- CD ---- */
struct cd_file { uint32_t sector; uint32_t size; char name[16]; unsigned char date[8]; };
static void (*cd_callback)(int);
static int cd_pending;

int func_00190ff0(struct cd_file *file, const char *name)
{
    uint32_t sector, size;
    if (!host_disc_find(name, &sector, &size))
        return 0;
    file->sector = sector;
    file->size = size;
    return 1;
}

int func_00191d18(int sector, int count, int buffer, void *mode)
{
    (void)mode;
    host_disc_read((uint32_t)sector, 0, (void *)(uintptr_t)buffer, (uint32_t)count * 2048u);
    cd_pending = 1; /* completion callback is delivered at the next frame (dotr_platform_frame) */
    return 1;
}

int func_00191a58(int mode) { (void)mode; return 2; }  /* sceCdDiskReady: ready */
int func_00191ef8(void) { return 0; }                  /* sceCdGetError: none */
void func_00190a90(void (*callback)(int)) { cd_callback = callback; }

int func_00192090(int sectors, int buffer, int mode, int *error)   /* sceCdStRead: no stream data */
{
    (void)buffer;
    (void)mode;
    if (error)
        *error = 0;
    return sectors;
}
int func_00191fc0(int position, void *mode) { (void)position; (void)mode; return 1; } /* sceCdStSeek */
int func_00191f90(int a, int b, int c) { (void)a; (void)b; (void)c; return 1; }     /* sceCdStInit */

void dotr_io_frame(void)
{
    if (cd_pending && cd_callback) {
        cd_pending = 0;
        cd_callback(1);
    }
}
