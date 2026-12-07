/* dotr-headless: native host for the wasm32 build of the decomp (translated to C by wasm2c).
 *
 * It instantiates the module, makes its linear memory the PS2 address space (the ELF's load
 * segment copied to 0x100000, the uncached RAM mirrors at 0x20000000/0x30000000 mapped onto the
 * same pages), makes every function with a known PS2 address callable at that address (indirect
 * calls through code addresses stored in the game's data), serves the disc from the ISO image,
 * and runs the headless duel driver (platform/wasm/driver.c). */
#include "game.h"
#include "iso.h"
#include "wasm-rt.h"

#include <dirent.h>
#include <setjmp.h>
#include <execinfo.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifndef DOTR_DEFAULT_ELF
#define DOTR_DEFAULT_ELF ""
#endif
#ifndef DOTR_DEFAULT_ISO_DIR
#define DOTR_DEFAULT_ISO_DIR ""
#endif

#define PS2_RAM_SIZE 0x02000000u
#define CODE_TABLE_SIZE 0x00290000u /* game code ends below 0x290000 (ELF_MAP.md) */

struct w2c_env { int unused; };
struct w2c_wasi__snapshot__preview1 { int unused; };

static w2c_game game;
static uint8_t *mem;

static void die(const char *msg)
{
    fprintf(stderr, "dotr-headless: %s\n", msg);
    exit(2);
}

/* ---- imports: env ---- */
u32 w2c_env_host_disc_find(struct w2c_env *env, u32 path, u32 sector, u32 size)
{
    (void)env;
    uint32_t s, n;
    if (!iso_find((const char *)mem + path, &s, &n))
        return 0;
    memcpy(mem + sector, &s, 4);
    memcpy(mem + size, &n, 4);
    return 1;
}

u32 w2c_env_host_disc_read(struct w2c_env *env, u32 sector, u32 offset, u32 dst, u32 length)
{
    (void)env;
    return (u32)iso_read(sector, offset, mem + dst, length);
}

void w2c_env_host_write(struct w2c_env *env, u32 fd, u32 text, u32 length)
{
    (void)env;
    fwrite(mem + text, 1, length, fd == 2 ? stderr : stdout);
    fflush(fd == 2 ? stderr : stdout);
}

/* ---- imports: the few WASI calls wasi-libc's stdio pulls in ---- */
u32 w2c_wasi__snapshot__preview1_fd_write(struct w2c_wasi__snapshot__preview1 *w, u32 fd, u32 iovs,
                                          u32 count, u32 written)
{
    (void)w;
    u32 total = 0;
    for (u32 i = 0; i < count; i++) {
        u32 base, len;
        memcpy(&base, mem + iovs + 8 * i, 4);
        memcpy(&len, mem + iovs + 8 * i + 4, 4);
        fwrite(mem + base, 1, len, fd == 2 ? stderr : stdout);
        total += len;
    }
    memcpy(mem + written, &total, 4);
    return 0;
}
u32 w2c_wasi__snapshot__preview1_fd_close(struct w2c_wasi__snapshot__preview1 *w, u32 fd)
{
    (void)w;
    (void)fd;
    return 0;
}
u32 w2c_wasi__snapshot__preview1_fd_seek(struct w2c_wasi__snapshot__preview1 *w, u32 fd, u64 offset,
                                         u32 whence, u32 result)
{
    (void)w;
    (void)fd;
    (void)offset;
    (void)whence;
    (void)result;
    return 70; /* ESPIPE */
}
u32 w2c_wasi__snapshot__preview1_clock_time_get(struct w2c_wasi__snapshot__preview1 *w, u32 id,
                                                u64 precision, u32 out)
{
    (void)w;
    (void)id;
    (void)precision;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    u64 ns = (u64)ts.tv_sec * 1000000000ull + (u64)ts.tv_nsec;
    memcpy(mem + out, &ns, 8);
    return 0;
}

/* ---- indirect calls with no function (patched into game-impl.h by tools/patch_wasm2c.py) ----
 * Calls through an address in the overlay window (0x01e00000, DATA/{C,B,M}MODULE.MRG code that is not
 * decompiled) or any other address without a function are recorded and return 0. */
static u64 indirect_noop(void *instance)
{
    (void)instance;
    return 0;
}

/* Effect functions in the overlay window are called by the effect pool (SzEffect_EntryCallback,
 * the per-frame effect update) with the convention that 8 means "finished: destroy the slot".
 * Headless, an effect has nothing to draw, so it finishes on its first call; returning 0 would keep
 * the slot in use and the duel waiting on it (SzEffect_IsUse) for ever. */
static u32 indirect_effect_done(void *instance)
{
    (void)instance;
    return 8;
}

void *dotr_indirect_fallback(uint32_t index)
{
    w2c_game_dotr_indirect_miss(&game, index);
    if (index >= 0x01e00000u && index < 0x01f00000u)
        return (void *)indirect_effect_done;
    return (void *)indirect_noop;
}

/* ---- traps: wasm-rt calls this (WASM_RT_TRAP_HANDLER) before unwinding to the driver's caller.
 * Prints the native call stack, symbolised with atos: wasm2c names each function w2c_game_<name>
 * after the decomp's function, so the stack reads as the game's own call chain. ---- */
static sigjmp_buf trap_return;

void dotr_trap_handler(wasm_rt_trap_t code)
{
    void *frames[48];
    int n = backtrace(frames, 48);
    fprintf(stderr, "dotr-headless: trap (%s); call stack:\n", wasm_rt_strerror(code));
    char cmd[4096];
    int len = snprintf(cmd, sizeof cmd, "atos -o '%s' -l 0x%lx", _dyld_get_image_name(0),
                       (unsigned long)_dyld_get_image_header(0));
    for (int i = 1; i < n && len < (int)sizeof cmd - 24; i++)
        len += snprintf(cmd + len, sizeof cmd - (size_t)len, " %p", frames[i]);
    fflush(stderr);
    if (system(cmd) != 0)
        backtrace_symbols_fd(frames, n, 2);
    siglongjmp(trap_return, (int)code);
}

/* ---- PS2 address space ---- */
static void map_mirror(uint32_t at)
{
    mach_vm_address_t target = (mach_vm_address_t)(uintptr_t)(mem + at);
    vm_prot_t cur, max;
    kern_return_t kr = mach_vm_remap(mach_task_self(), &target, PS2_RAM_SIZE, 0,
                                     VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(),
                                     (mach_vm_address_t)(uintptr_t)mem, FALSE, &cur, &max,
                                     VM_INHERIT_NONE);
    if (kr != KERN_SUCCESS)
        die("could not map the uncached RAM mirror");
}

static void load_elf(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "dotr-headless: cannot open the game executable %s\n", path);
        exit(2);
    }
    unsigned char eh[52];
    if (fread(eh, 1, sizeof eh, f) != sizeof eh || memcmp(eh, "\x7f" "ELF", 4) != 0)
        die("not an ELF file");
    uint32_t phoff;
    uint16_t phentsize, phnum;
    memcpy(&phoff, eh + 28, 4);
    memcpy(&phentsize, eh + 42, 2);
    memcpy(&phnum, eh + 44, 2);
    for (unsigned i = 0; i < phnum; i++) {
        unsigned char ph[32];
        fseek(f, (long)(phoff + i * phentsize), SEEK_SET);
        if (fread(ph, 1, sizeof ph, f) != sizeof ph)
            die("short ELF program header");
        uint32_t type, offset, vaddr, filesz, memsz;
        memcpy(&type, ph, 4);
        memcpy(&offset, ph + 4, 4);
        memcpy(&vaddr, ph + 8, 4);
        memcpy(&filesz, ph + 16, 4);
        memcpy(&memsz, ph + 20, 4);
        if (type != 1 || filesz == 0) /* the overlay placeholders at 0x01e00000 have no bytes */
            continue;
        if ((uint64_t)vaddr + memsz > PS2_RAM_SIZE)
            die("ELF segment outside PS2 RAM");
        fseek(f, (long)offset, SEEK_SET);
        if (fread(mem + vaddr, 1, filesz, f) != filesz)
            die("short ELF segment");
        memset(mem + vaddr + filesz, 0, memsz - filesz);
        printf("[host] loaded ELF segment 0x%06x-0x%06x (%u bytes from file)\n", vaddr, vaddr + memsz,
               filesz);
    }
    fclose(f);
}

/* Grow the function table to cover the game's code addresses and put each function with a known
 * PS2 address (dotr_fnmap, generated by bind_symbols.py) at the index equal to that address. */
static void build_call_table(void)
{
    wasm_rt_funcref_table_t *t = w2c_game_0x5F_indirect_function_table(&game);
    uint32_t old = t->size;
    wasm_rt_funcref_t *data = calloc(CODE_TABLE_SIZE, sizeof *data);
    if (!data)
        die("out of memory for the call table");
    memcpy(data, t->data, old * sizeof *data);
    t->data = data;
    t->size = t->max_size = CODE_TABLE_SIZE;
    uint32_t map = *w2c_game_dotr_fnmap(&game), count;
    memcpy(&count, mem + *w2c_game_dotr_fnmap_count(&game), 4);
    unsigned placed = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t addr, index;
        memcpy(&addr, mem + map + 8 * i, 4);
        memcpy(&index, mem + map + 8 * i + 4, 4);
        if (addr < CODE_TABLE_SIZE && addr >= old && index < old && data[index].func) {
            data[addr] = data[index];
            placed++;
        }
    }
    printf("[host] call table: %u functions placed at their PS2 addresses\n", placed);
}

static char *find_iso(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d)
        return NULL;
    struct dirent *e;
    char *found = NULL;
    while ((e = readdir(d))) {
        size_t n = strlen(e->d_name);
        if (n > 4 && !strcasecmp(e->d_name + n - 4, ".iso")) {
            found = malloc(strlen(dir) + n + 2);
            sprintf(found, "%s/%s", dir, e->d_name);
            break;
        }
    }
    closedir(d);
    return found;
}

static void usage(void)
{
    puts("usage: dotr-headless [options]\n"
         "  --elf PATH       game executable (default: the decomp's out/ntsc-u/SLUS_205.15)\n"
         "  --iso PATH       disc image (default: the .iso in the configured disc directory)\n"
         "  --duel N         duel number, menu number 1 (default 0)\n"
         "  --ai0 N --ai1 N  controller of side 0 / 1: 1-21 named opponents, 22 generic AI (default 22, 22)\n"
         "  --deck0 N --deck1 N  constant deck 0-50 for each side (default 27, 28)\n"
         "  --frames N       give up after N frames (default 200000)\n"
         "  --seed N         random seed (default 1)\n"
         "  -v / -vv         log platform events / every stub call");
}

int main(int argc, char **argv)
{
    const char *elf = DOTR_DEFAULT_ELF, *iso = NULL;
    int duel = 0, ai0 = 22, ai1 = 22, deck0 = 27, deck1 = 28, frames = 200000, verbose = 0;
    unsigned seed = 1;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--elf") && v) elf = argv[++i];
        else if (!strcmp(a, "--iso") && v) iso = argv[++i];
        else if (!strcmp(a, "--duel") && v) duel = atoi(argv[++i]);
        else if (!strcmp(a, "--ai0") && v) ai0 = atoi(argv[++i]);
        else if (!strcmp(a, "--ai1") && v) ai1 = atoi(argv[++i]);
        else if (!strcmp(a, "--deck0") && v) deck0 = atoi(argv[++i]);
        else if (!strcmp(a, "--deck1") && v) deck1 = atoi(argv[++i]);
        else if (!strcmp(a, "--frames") && v) frames = atoi(argv[++i]);
        else if (!strcmp(a, "--seed") && v) seed = (unsigned)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(a, "-v")) verbose = 1;
        else if (!strcmp(a, "-vv")) verbose = 2;
        else if (!strcmp(a, "-vvv")) verbose = 3;
        else { usage(); return a[0] == '-' && a[1] == 'h' ? 0 : 2; }
    }
    if (!iso && !(iso = find_iso(DOTR_DEFAULT_ISO_DIR)))
        die("no disc image: pass --iso PATH");
    if (!iso_open(iso))
        die("cannot open the disc image as ISO9660");

    wasm_rt_init();
    struct w2c_env env;
    struct w2c_wasi__snapshot__preview1 wasi;
    wasm2c_game_instantiate(&game, &env, &wasi);
    wasm_rt_memory_t *m = w2c_game_memory(&game);
    mem = m->data;
    if (m->size < 0x70010000u)
        die("linear memory does not cover the scratchpad");
    map_mirror(0x20000000u);
    map_mirror(0x30000000u);
    load_elf(elf);
    build_call_table();

    w2c_game_dotr_srand(&game, seed);
    int result;
    wasm_rt_trap_t trap = (wasm_rt_trap_t)sigsetjmp(trap_return, 1);
    if (trap == WASM_RT_TRAP_NONE) {
        result = (int)w2c_game_dotr_run(&game, (u32)duel, (u32)ai0, (u32)ai1, (u32)deck0, (u32)deck1,
                                        (u32)frames, (u32)verbose);
    } else {
        fprintf(stderr, "dotr-headless: trap: %s\n", wasm_rt_strerror(trap));
        result = 3;
    }
    w2c_game_dotr_report(&game);
    return result;
}
