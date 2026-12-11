/* The PS2 address space as separate regions behind a 16 MB segment table (see segmem.h).
 * Also the wasm-rt memory API: the module's declared linear memory is never allocated, because
 * every access goes through the table instead. */
#include "segmem.h"

#include "wasm-rt.h"

#include <stdio.h>
#include <stdlib.h>

#ifndef DOTR_MODULE_SIZE
#define DOTR_MODULE_SIZE 0x01100000u /* module data from 0x08000000, then its stack (CMakeLists.txt) */
#endif

struct region {
    const char *name;
    uint32_t start, size;
    uint8_t *host;
};

/* Every PS2 address the game, the platform layer and the wasm module touch. Keep in step with
 * the memory map in CMakeLists.txt and the heap bounds in platform/wasm/libc.c. */
static struct region regions[] = {
    {"PS2 RAM", 0x00000000u, 0x02000000u, NULL},
    {"platform heap", 0x05000000u, 0x00200000u, NULL}, /* libc.c HEAP_END */
    {"module data and stack", 0x08000000u, DOTR_MODULE_SIZE, NULL},
    {"host placeholders", 0x0f000000u, 0x00060000u, NULL},
    {"EE registers", 0x10000000u, 0x00010000u, NULL},
    {"GS registers", 0x12000000u, 0x00002000u, NULL},
    {"scratchpad", 0x70000000u, 0x00004000u, NULL},
};
#define NREGIONS (sizeof regions / sizeof regions[0])
/* the uncached (0x20000000) and accelerated (0x30000000) views of RAM */
static const uint32_t ram_mirrors[] = {0x20000000u, 0x30000000u};

uintptr_t dotr_seg[256];
uint8_t dotr_dirty[8192];
static struct region *seg_region[256];

static void fail(const char *what, uint32_t a)
{
    fprintf(stderr, "dotr: %s 0x%08x\n", what, (unsigned)a);
    exit(2);
}

void dotr_segmem_init(void)
{
    for (unsigned i = 0; i < NREGIONS; i++) {
        struct region *r = &regions[i];
        r->host = calloc(1, r->size);
        if (!r->host)
            fail("out of memory for region at", r->start);
        for (uint32_t s = r->start >> 24; s <= (r->start + r->size - 1) >> 24; s++) {
            dotr_seg[s] = (uintptr_t)r->host - r->start;
            seg_region[s] = r;
        }
    }
    for (unsigned i = 0; i < sizeof ram_mirrors / sizeof ram_mirrors[0]; i++)
        for (uint32_t s = 0; s < regions[0].size >> 24; s++) {
            dotr_seg[(ram_mirrors[i] >> 24) + s] = (uintptr_t)regions[0].host - ram_mirrors[i];
            seg_region[(ram_mirrors[i] >> 24) + s] = &regions[0];
        }
}

/* DOTR_SEG_CHECK builds: the access must lie inside one region. */
uint8_t *dotr_seg_checked(uint32_t a, uint32_t n)
{
    struct region *r = seg_region[a >> 24];
    if (r) {
        uint32_t off = (uint32_t)(dotr_seg[a >> 24] + a - (uintptr_t)r->host);
        if (off < r->size && n <= r->size - off)
            return r->host + off;
    }
    fail("memory access outside every mapped region at", a);
    return NULL;
}

void dotr_segmem_report(void)
{
    uint32_t total = 0;
    for (unsigned i = 0; i < NREGIONS; i++)
        total += regions[i].size;
    printf("[host] PS2 address space: %u regions, %u KB allocated\n", (unsigned)NREGIONS, (unsigned)(total / 1024));
}

/* Lowest byte of the module's stack the run has written (the stack grows down to the data). */
uint32_t dotr_segmem_stack_low(uint32_t data_end, uint32_t stack_top)
{
    uint8_t *p = dotr_ptr(data_end, stack_top - data_end);
    uint32_t i = 0;
    while (i < stack_top - data_end && p[i] == 0)
        i++;
    return data_end + i;
}

/* ---- wasm-rt memory API: nothing to allocate ---- */
void wasm_rt_allocate_memory(wasm_rt_memory_t *memory, uint64_t initial_pages, uint64_t max_pages,
                             bool is64, uint32_t page_size)
{
    memory->data = NULL;
    memory->data_end = NULL;
    memory->size = initial_pages * page_size;
    memory->pages = initial_pages;
    memory->max_pages = max_pages;
    memory->is64 = is64;
    memory->page_size = page_size;
}

uint64_t wasm_rt_grow_memory(wasm_rt_memory_t *memory, uint64_t delta)
{
    (void)memory;
    (void)delta;
    return (uint64_t)-1; /* the module never grows its memory (no memory.grow in the build) */
}

void wasm_rt_free_memory(wasm_rt_memory_t *memory)
{
    (void)memory;
}
