/* Force-included into the decomp's host tests on non-x86 Linux (e.g. arm64 Docker on a Mac).
 * The tests ask mmap for MAP_32BIT memory because the game code stores pointers in 32-bit words.
 * arm64 has no MAP_32BIT, so emulate it: try fixed hints below 4 GiB with MAP_FIXED_NOREPLACE. */
#ifndef DOTR3DS_MAP32_H
#define DOTR3DS_MAP32_H
#if defined(__linux__) && !defined(__x86_64__)
#include <sys/mman.h>
#include <stdint.h>
#define MAP_32BIT 0x40000000 /* private marker, stripped below */
static inline void *dotr3ds_mmap(void *addr, size_t len, int prot, int flags, int fd, long off)
{
    if (flags & MAP_32BIT) {
        static uintptr_t next = 0x10000000u;
        flags &= ~MAP_32BIT;
        for (; next < 0xf0000000u; next += 0x100000u) {
            void *p = mmap((void *)next, len, prot, flags | MAP_FIXED_NOREPLACE, fd, off);
            if (p != MAP_FAILED) { next += (len + 0xfffffu) & ~(uintptr_t)0xfffffu; return p; }
        }
        return MAP_FAILED;
    }
    return mmap(addr, len, prot, flags, fd, off);
}
#define mmap dotr3ds_mmap
#endif
#endif
