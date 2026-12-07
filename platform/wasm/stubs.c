/* Reporting for calls the platform does not implement:
 *  - dotr_stub_hit: every library address without an implementation gets a generated stub
 *    (bind_symbols.py) that calls this with its address and returns 0;
 *  - dotr_overlay_call: indirect calls into the overlay window (DATA/{C,B,M}MODULE.MRG code at
 *    0x01e00000), or to any address with no function, land here through the host's call table.
 * Each distinct address is counted, and logged the first time; dotr_report prints the totals. */
#include "platform.h"

#define SLOTS 1024
static struct { uint32_t address; uint32_t count; int kind; } seen[SLOTS];

static void count(uint32_t address, int kind)
{
    for (int i = 0; i < SLOTS; i++) {
        if (seen[i].count && seen[i].address == address && seen[i].kind == kind) {
            seen[i].count++;
            if (dotr_verbose >= 2)
                dotr_log("[%s] 0x%08x (hit %u)\n", kind ? "overlay" : "stub", address, seen[i].count);
            return;
        }
        if (!seen[i].count) {
            seen[i].address = address;
            seen[i].count = 1;
            seen[i].kind = kind;
            if (dotr_verbose)
                dotr_log("[%s] first call to 0x%08x\n", kind ? "overlay" : "stub", address);
            return;
        }
    }
}

void dotr_stub_hit(uint32_t address) { count(address, 0); }

DOTR_EXPORT(dotr_indirect_miss) void dotr_overlay_call(uint32_t address) { count(address, 1); }

extern uint32_t dotr_heap_high;

DOTR_EXPORT(dotr_report) void dotr_report(void)
{
    dotr_log("[report] heap high-water 0x%08x (%u KB used)\n", dotr_heap_high,
             (dotr_heap_high - 0x05000000u) / 1024);
    int stubs = 0, overlays = 0;
    for (int i = 0; i < SLOTS && seen[i].count; i++)
        seen[i].kind ? overlays++ : stubs++;
    dotr_log("[report] %d library stubs called:\n", stubs);
    for (int i = 0; i < SLOTS && seen[i].count; i++)
        if (!seen[i].kind)
            dotr_log("[report]   stub 0x%06x x%u\n", seen[i].address, seen[i].count);
    dotr_log("[report] %d overlay/unknown indirect call targets:\n", overlays);
    for (int i = 0; i < SLOTS && seen[i].count; i++)
        if (seen[i].kind)
            dotr_log("[report]   overlay 0x%08x x%u\n", seen[i].address, seen[i].count);
}

/* pool_table.h: on the host the effect-pool code asks this for the function an overlay's
 * dispatch word names (on the PS2 the word is called directly). Return the word itself: it is a
 * PS2 code address, and the host table makes such addresses callable (overlay ones are recorded). */
int (*dotr_pool_effect_function(int word))(int, int)
{
    return (int (*)(int, int))(uintptr_t)(uint32_t)word;
}
