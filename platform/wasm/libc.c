/* C library routines of the Sony/GCC block (0x17b48c-0x1a6c80) that the game calls, implemented
 * with wasi-libc where it has the same routine. Each is defined under the name the decomp gives its
 * address (func_XXXXXXXX); bind_symbols.py points every other view of the address here.
 * Identifications come from the decomp's docs and call sites (cited per routine). */
#include "platform.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

int dotr_verbose = 1;

void dotr_vlog(const char *fmt, va_list ap)
{
    char buf[1024];
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    if (n > (int)sizeof buf - 1)
        n = sizeof buf - 1;
    host_write(1, buf, n);
}

void dotr_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    dotr_vlog(fmt, ap);
    va_end(ap);
}

/* ---- memory (docs: engine.md SzMem_*, object_seeds, cardsave call sites) ---- */
void *func_00198948(void *dst, int value, int count) { return memset(dst, value, (size_t)count); } /* memset */
void func_00195108(void *dst, int count) { memset(dst, 0, (size_t)count); }                     /* bzero */
void *func_00198790(void *dst, const void *src, int count) { return memcpy(dst, src, (size_t)count); } /* memcpy */
void *func_0019c2b8(void *dst, const void *src, int count) { return memmove(dst, src, (size_t)count); } /* memcpy (28-byte ring records) */

/* ---- heap (malloc 0x197bc0, free 0x197c18, memalign 0x197990) ----
 * A first-fit allocator over 8 MB outside the PS2 map (0x05000000-0x05800000; a duel uses about
 * 128 KB), so game-visible addresses stay clear of RAM and the register windows. The host backs
 * exactly this range (platform/host/segmem.c). */
#define HEAP_BASE 0x05000000u
#define HEAP_END  0x05800000u
struct block { uint32_t size; uint32_t free; uint32_t pad[2]; }; /* 16-byte header */
static int heap_ready;
uint32_t dotr_heap_high = HEAP_BASE; /* end of the highest block ever handed out */

void dotr_heap_init(void)
{
    struct block *b = (struct block *)(uintptr_t)HEAP_BASE;
    b->size = HEAP_END - HEAP_BASE - sizeof *b;
    b->free = 1;
    heap_ready = 1;
}

static void *heap_alloc(uint32_t align, uint32_t size)
{
    if (!heap_ready)
        dotr_heap_init();
    if (align < 16)
        align = 16;
    size = (size + 15u) & ~15u;
    for (uintptr_t p = HEAP_BASE; p < HEAP_END;) {
        struct block *b = (struct block *)p;
        uintptr_t data = p + sizeof *b;
        uintptr_t aligned = (data + align - 1) & ~(uintptr_t)(align - 1);
        uint32_t lead = (uint32_t)(aligned - data);
        if (b->free && b->size >= size + lead) {
            if (lead) { /* split off a free block in front so the header sits just before aligned */
                if (lead < sizeof *b + 16) {
                    aligned += align;
                    lead += align;
                    if (b->size < size + lead) {
                        p = data + b->size;
                        continue;
                    }
                }
                struct block *nb = (struct block *)(aligned - sizeof *b);
                nb->size = b->size - lead;
                nb->free = 1;
                b->size = lead - sizeof *b;
                b = nb;
                data = aligned;
            }
            if (b->size >= size + sizeof *b + 16) {
                struct block *rest = (struct block *)(data + size);
                rest->size = b->size - size - sizeof *b;
                rest->free = 1;
                b->size = size;
            }
            b->free = 0;
            if (data + b->size > dotr_heap_high)
                dotr_heap_high = (uint32_t)(data + b->size);
            return (void *)data;
        }
        p = data + b->size;
    }
    dotr_log("[platform] heap exhausted (align %u size %u)\n", align, size);
    return 0;
}

int func_00197bc0(int size)
{
    int r = (int)(uintptr_t)heap_alloc(16, (uint32_t)size);
    if (dotr_verbose >= 3)
        dotr_log("[heap] malloc(%d) = 0x%08x\n", size, r);
    return r;
}
int func_00197990(int alignment, int size)
{
    int r = (int)(uintptr_t)heap_alloc((uint32_t)alignment, (uint32_t)size);
    if (dotr_verbose >= 3)
        dotr_log("[heap] memalign(%d, %d) = 0x%08x\n", alignment, size, r);
    return r;
}
void func_00197c18(int address)
{
    if (dotr_verbose >= 3)
        dotr_log("[heap] free(0x%08x)\n", address);
    if (address)
        ((struct block *)(uintptr_t)(address - (int)sizeof(struct block)))->free = 1;
}

/* ---- strings (engine.md lSzFile_SetReadRequestParam; render-files.md) ---- */
int func_0019bef0(const char *s) { return (int)strlen(s); }                              /* strlen */
char *func_0019bdd8(char *d, const char *s) { return strcpy(d, s); }                      /* strcpy */
char *func_0019b9d0(char *d, const char *s) { return strcat(d, s); }                      /* strcat */
char *func_0019c478(const char *s, int c) { return strrchr(s, c); }                       /* strrchr */
char *func_001976d8(const char *s, int c) { return strchr(s, c); }                        /* index: tail call into strchr */
int func_0019c028(const char *a, const char *b, int n) { return strncasecmp(a, b, (size_t)n); } /* strncasecmp */
int func_0019b8f8(const char *a, const char *b) { return strcasecmp(a, b); }              /* strcasecmp (ctype upper bit, +0x20) */
int func_0019bc90(const char *a, const char *b) { return strcmp(a, b); }                  /* strcmp (word-wise) */
int func_0019c100(const char *a, const char *b, int n) { return strncmp(a, b, (size_t)n); } /* strncmp */
char *func_0019d430(char *s, const char *delim) { return strtok(s, delim); }             /* strtok */
int func_0019d9e0(int c) { return toupper(c); }                                          /* toupper */
int func_001950a0(const char *s) { return atoi(s); }                                     /* atoi */
int func_00195070(int v) { return v < 0 ? -v : v; }                                      /* abs */

/* ---- formatted I/O ---- */
int func_0019b648(char *buf, const char *fmt, ...)                                       /* sprintf */
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsprintf(buf, fmt, ap);
    va_end(ap);
    return n;
}

int func_0019b6e0(const char *str, const char *fmt, ...)                                 /* sscanf */
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsscanf(str, fmt, ap);
    va_end(ap);
    return n;
}

static int game_printf(const char *fmt, va_list ap)
{
    if (dotr_verbose >= 2) {
        host_write(1, "[game] ", 7);
        dotr_vlog(fmt, ap);
    }
    return 0;
}

int func_00199b50(const char *fmt, ...)                                                  /* printf */
{
    va_list ap;
    va_start(ap, fmt);
    int n = game_printf(fmt, ap);
    va_end(ap);
    return n;
}

int func_0017da98(const char *fmt, ...)                                                  /* scePrintf */
{
    va_list ap;
    va_start(ap, fmt);
    int n = game_printf(fmt, ap);
    va_end(ap);
    return n;
}

/* ---- environment: setenv 0x19b0f8 (main), getenv 0x197548 (SzFile_GetEnv) ---- */
static struct { char name[16]; char value[48]; } env[16];

int func_0019b0f8(const char *name, const char *value, int overwrite)
{
    for (int i = 0; i < 16; i++) {
        if (env[i].name[0] && !strcmp(env[i].name, name)) {
            if (overwrite)
                strncpy(env[i].value, value, sizeof env[i].value - 1);
            return 0;
        }
    }
    for (int i = 0; i < 16; i++) {
        if (!env[i].name[0]) {
            strncpy(env[i].name, name, sizeof env[i].name - 1);
            strncpy(env[i].value, value, sizeof env[i].value - 1);
            return 0;
        }
    }
    return -1;
}

char *func_00197548(const char *name)
{
    /* Headless: CDVD is reported unset. With it the game reads mapped disc files by sector and
     * completes them from a CD interrupt that a single-threaded run cannot deliver while a blocking
     * read spins (SzFile_Read); without it every read goes through sceOpen/sceRead, which the
     * platform completes synchronously. Costs only the per-monster sound groups (M###.GRP). */
    if (!strcmp(name, "CDVD"))
        return 0;
    for (int i = 0; i < 16; i++)
        if (env[i].name[0] && !strcmp(env[i].name, name))
            return env[i].value;
    return 0;
}

/* ---- qsort 0x199bc0 (duel.md: lSzDuel_SortBag / SortDeck) ---- */
void func_00199bc0(void *base, int count, int size, int (*compare)(const void *, const void *))
{
    qsort(base, (size_t)count, (size_t)size, compare);
}

/* ---- rand 0x19a5c8: newlib's generator (the EE SDK's C library is newlib) ---- */
static uint64_t rand_state = 1;
int func_0019a5c8(void)
{
    rand_state = rand_state * 6364136223846793005ull + 1;
    return (int)((rand_state >> 32) & 0x7fffffff);
}
DOTR_EXPORT(dotr_srand) void dotr_srand(uint32_t seed) { rand_state = seed; }
