/* dotr-headless: native host for the wasm32 build of the decomp (translated to C by wasm2c).
 *
 * It instantiates the module over the PS2 address space (segmem.c: separate regions behind a
 * 16 MB segment table, the ELF's load segment copied to 0x100000), makes every function with a known PS2 address callable at that address (indirect
 * calls through code addresses stored in the game's data), serves the disc from the ISO image,
 * and runs the headless duel driver (platform/wasm/driver.c). */
#include "game.h"
#include "iso.h"
#include "segmem.h"
#include "wasm-rt.h"

#include <dirent.h>
#include <setjmp.h>
#ifdef __3DS__
#include <3ds.h>
#include <sys/iosupport.h>
#else
#include <execinfo.h>
#include <mach-o/dyld.h>
#endif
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

static void die(const char *msg)
{
    fprintf(stderr, "dotr-headless: %s\n", msg);
    exit(2);
}

static u64 host_ms(void)
{
#ifdef __3DS__
    return osGetTime();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000u + (u64)ts.tv_nsec / 1000000u;
#endif
}

static u64 host_us(void)
{
#ifdef __3DS__
    return svcGetSystemTick() / (SYSCLOCK_ARM11 / 1000000u);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000000u + (u64)ts.tv_nsec / 1000u;
#endif
}

/* ---- frame timing (host_frame) ---- */
#define FRAME_MAX 65536
#define FRAME_BUDGET_US 16667u
static u32 frame_us[FRAME_MAX];
static u8 frame_mode[FRAME_MAX];
static u32 frame_io_us[FRAME_MAX], frame_io_kb[FRAME_MAX];
static u32 io_us, io_bytes; /* disc reads since the last frame mark */
static int frame_count;
static u64 frame_last;

static int cmp_u32(const void *a, const void *b)
{
    u32 x = *(const u32 *)a, y = *(const u32 *)b;
    return x < y ? -1 : x > y;
}

static void frame_report(void)
{
    int n = frame_count;
    if (n == 0)
        return;
    static u32 sorted[FRAME_MAX];
    u64 sum = 0, io_sum = 0, kb_sum = 0;
    int over = 0, over2 = 0;
    for (int i = 0; i < n; i++) {
        io_sum += frame_io_us[i];
        kb_sum += frame_io_kb[i];
        sorted[i] = frame_us[i];
        sum += frame_us[i];
        over += frame_us[i] > FRAME_BUDGET_US;
        over2 += frame_us[i] > 2 * FRAME_BUDGET_US;
    }
    qsort(sorted, (size_t)n, sizeof sorted[0], cmp_u32);
#define PCT(p) (sorted[(int)((u64)(n - 1) * (p) / 1000)] / 1000.0)
    printf("[frames] %d frames, mean %.2f ms; p50 %.2f p90 %.2f p99 %.2f p99.9 %.2f max %.2f ms\n", n,
           sum / 1000.0 / n, PCT(500), PCT(900), PCT(990), PCT(999), PCT(1000));
#undef PCT
    printf("[frames] over 16.7 ms: %d (%.1f%%); over 33.3 ms: %d\n", over, 100.0 * over / n, over2);
    printf("[frames] disc reads: %llu KB in %.1f ms (%.0f KB/s)\n", (unsigned long long)kb_sum, io_sum / 1000.0,
           io_sum ? kb_sum * 1e6 / io_sum : 0.0);
    /* the 10 slowest, by frame number (match them against the [frame N] lines above) */
    u32 cut = sorted[n > 10 ? n - 10 : 0];
    printf("[frames] slowest (frame: total ms, of which disc ms / KB):\n");
    for (int i = 0, shown = 0; i < n && shown < 10; i++)
        if (frame_us[i] >= cut) {
            printf("[frames]  #%d: %.1f ms, disc %.1f ms / %u KB\n", i, frame_us[i] / 1000.0,
                   frame_io_us[i] / 1000.0, (unsigned)frame_io_kb[i]);
            shown++;
        }
}

/* ---- imports: env ---- */
void w2c_env_host_frame(struct w2c_env *env, u32 frame, u32 mode)
{
    (void)env;
    u64 now = host_us();
    int f = (int)frame;
    if (f >= 0 && f < FRAME_MAX) {
        frame_us[f] = (u32)(now - frame_last);
        frame_mode[f] = (u8)mode;
        frame_io_us[f] = io_us;
        frame_io_kb[f] = (io_bytes + 1023) / 1024;
        if (f + 1 > frame_count)
            frame_count = f + 1;
    }
    io_us = io_bytes = 0;
    frame_last = host_us(); /* leave the driver's own logging between frames out */
}
u32 w2c_env_host_disc_find(struct w2c_env *env, u32 path, u32 sector, u32 size)
{
    (void)env;
    uint32_t s, n;
    if (!iso_find((const char *)dotr_ptr(path, 1), &s, &n))
        return 0;
    memcpy(dotr_ptr(sector, 4), &s, 4);
    memcpy(dotr_ptr(size, 4), &n, 4);
    return 1;
}

u32 w2c_env_host_disc_read(struct w2c_env *env, u32 sector, u32 offset, u32 dst, u32 length)
{
    (void)env;
    u64 t0 = host_us();
    u32 n = (u32)iso_read(sector, offset, dotr_ptr(dst, length), length);
    io_us += (u32)(host_us() - t0);
    io_bytes += n;
    return n;
}

void w2c_env_host_write(struct w2c_env *env, u32 fd, u32 text, u32 length)
{
    (void)env;
    fwrite(dotr_ptr(text, length), 1, length, fd == 2 ? stderr : stdout);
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
        memcpy(&base, dotr_ptr(iovs + 8 * i, 4), 4);
        memcpy(&len, dotr_ptr(iovs + 8 * i + 4, 4), 4);
        fwrite(dotr_ptr(base, len), 1, len, fd == 2 ? stderr : stdout);
        total += len;
    }
    memcpy(dotr_ptr(written, 4), &total, 4);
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
    u64 ns = host_ms() * 1000000ull;
    memcpy(dotr_ptr(out, 8), &ns, 8);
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
#ifdef __3DS__
static jmp_buf trap_return;

void dotr_trap_handler(wasm_rt_trap_t code)
{
    fprintf(stderr, "dotr-headless: trap (%s)\n", wasm_rt_strerror(code));
    longjmp(trap_return, (int)code);
}
#else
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
#endif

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
        if (fread(dotr_ptr(vaddr, filesz), 1, filesz, f) != filesz)
            die("short ELF segment");
        memset(dotr_ptr(vaddr, memsz) + filesz, 0, memsz - filesz);
        printf("[host] loaded ELF segment 0x%06x-0x%06x (%u bytes from file)\n", (unsigned)vaddr,
               (unsigned)(vaddr + memsz), (unsigned)filesz);
    }
    fclose(f);
}

/* Index every function with a known PS2 address (dotr_fnmap, generated by bind_symbols.py) by
 * address / 4, for indirect calls through code addresses stored in the game's data
 * (DO_CALL_INDIRECT in the patched game-impl.h). */
void **dotr_code;
uint32_t dotr_code_limit;

static void build_call_table(void)
{
    wasm_rt_funcref_table_t *t = w2c_game_0x5F_indirect_function_table(&game);
    dotr_code = calloc(CODE_TABLE_SIZE / 4, sizeof *dotr_code);
    if (!dotr_code)
        die("out of memory for the call table");
    uint32_t map = *w2c_game_dotr_fnmap(&game), count;
    memcpy(&count, dotr_ptr(*w2c_game_dotr_fnmap_count(&game), 4), 4);
    if (t->size >= 0x00100000u)
        die("wasm function table overlaps the PS2 code addresses");
    unsigned placed = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t addr, index;
        memcpy(&addr, dotr_ptr(map + 8 * i, 4), 4);
        memcpy(&index, dotr_ptr(map + 8 * i + 4, 4), 4);
        if (addr < CODE_TABLE_SIZE && !(addr & 3) && addr >= t->size && index < t->size &&
            t->data[index].func) {
            dotr_code[addr >> 2] = (void *)t->data[index].func;
            placed++;
        }
    }
    dotr_code_limit = CODE_TABLE_SIZE;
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

/* The duel, with traps unwinding back here (its own frame, so nothing live across setjmp). */
static int run_duel(u32 duel, u32 ai0, u32 ai1, u32 deck0, u32 deck1, u32 frames, u32 verbose)
{
#ifdef __3DS__
    wasm_rt_trap_t trap = (wasm_rt_trap_t)setjmp(trap_return);
#else
    wasm_rt_trap_t trap = (wasm_rt_trap_t)sigsetjmp(trap_return, 1);
#endif
    if (trap != WASM_RT_TRAP_NONE) {
        fprintf(stderr, "dotr-headless: trap: %s\n", wasm_rt_strerror(trap));
        return 3;
    }
    return (int)w2c_game_dotr_run(&game, duel, ai0, ai1, deck0, deck1, frames, verbose);
}

static int run(int argc, char **argv)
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

    dotr_segmem_init(); /* before instantiation, which copies the module's data in */
    wasm_rt_init();
    struct w2c_env env;
    struct w2c_wasi__snapshot__preview1 wasi;
    wasm2c_game_instantiate(&game, &env, &wasi);
    uint32_t stack_top = game.w2c_0x5F_stack_pointer;
    if (stack_top > 0x08000000u + DOTR_MODULE_SIZE)
        die("module data and stack do not fit DOTR_MODULE_SIZE");
    dotr_segmem_report();
    load_elf(elf);
    build_call_table();

    w2c_game_dotr_srand(&game, seed);
    u64 start = host_ms();
    int result = run_duel((u32)duel, (u32)ai0, (u32)ai1, (u32)deck0, (u32)deck1, (u32)frames,
                          (u32)verbose);
    printf("[host] ran for %llu ms\n", (unsigned long long)(host_ms() - start));
    frame_report();
    w2c_game_dotr_report(&game);
    printf("[host] module stack: %u KB of %u KB used\n",
           (unsigned)((stack_top - dotr_segmem_stack_low(stack_top - DOTR_WASM_STACK, stack_top)) / 1024),
           (unsigned)(DOTR_WASM_STACK / 1024));
    return result;
}

#ifdef __3DS__
/* The wasm2c functions keep their locals on the native stack (the main thread's is 32 KB by
 * default). */
u32 __stacksize__ = 0x100000;

/* libctru splits the free app memory evenly between the heap and the linear (GPU) heap when both
 * sizes are 0. On an Old 3DS that leaves under 30 MB for malloc, and the PS2 RAM region alone is
 * 32 MB. The text console only needs linear memory for its framebuffers (about 1.5 MB). */
u32 __ctru_linear_heap_size = 4u << 20;

/* 3DS: the log goes to the top screen; the game files come from the SD card (DOTR_DEFAULT_ELF and
 * the .iso in DOTR_DEFAULT_ISO_DIR, sdmc:/3ds/dotr/ unless the build says otherwise). */
/* Everything written to stdout/stderr also goes to DOTR_LOG on the SD card, so a run can be read
 * back over ftpd (or from an emulator's SD folder) instead of off the screen. */
#define DOTR_LOG DOTR_SD_DIR "/dotr-headless.log"
static FILE *log_file;
static devoptab_t tee_out, tee_err;
static const devoptab_t *console_out, *console_err;

static ssize_t tee_write(const devoptab_t *console, struct _reent *r, void *fd, const char *ptr, size_t len)
{
    if (log_file) {
        fwrite(ptr, 1, len, log_file);
        fflush(log_file);
    }
    return console->write_r(r, fd, ptr, len);
}
static ssize_t tee_out_write(struct _reent *r, void *fd, const char *ptr, size_t len)
{
    return tee_write(console_out, r, fd, ptr, len);
}
static ssize_t tee_err_write(struct _reent *r, void *fd, const char *ptr, size_t len)
{
    return tee_write(console_err, r, fd, ptr, len);
}

int main(int argc, char **argv)
{
    gfxInitDefault();
    consoleInit(GFX_TOP, NULL);
    log_file = fopen(DOTR_LOG, "w");
    console_out = devoptab_list[STD_OUT];
    console_err = devoptab_list[STD_ERR];
    tee_out = *console_out;
    tee_out.write_r = tee_out_write;
    tee_err = *console_err;
    tee_err.write_r = tee_err_write;
    devoptab_list[STD_OUT] = &tee_out;
    devoptab_list[STD_ERR] = &tee_err;
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("[host] log: %s\n", log_file ? DOTR_LOG : "(could not open the log file)");
    bool new3ds = false;
    APT_CheckNew3DS(&new3ds);
    printf("[host] %s, heap %lu KB, linear heap %lu KB, app memory %lu KB\n",
           new3ds ? "New 3DS" : "Old 3DS", (unsigned long)(envGetHeapSize() / 1024),
           (unsigned long)(envGetLinearHeapSize() / 1024),
           (unsigned long)(osGetMemRegionSize(MEMREGION_APPLICATION) / 1024));
    int result = run(argc, argv);
    printf("\n[host] exit code %d. Press START to quit.\n", result);
    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_START)
            break;
        gspWaitForVBlank();
    }
    if (log_file)
        fclose(log_file);
    gfxExit();
    return result;
}
#else
int main(int argc, char **argv)
{
    return run(argc, argv);
}
#endif
