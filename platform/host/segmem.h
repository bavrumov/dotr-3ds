/* The PS2 address space as a table of 16 MB segments.
 *
 * wasm2c addresses linear memory as base + address, which needs one flat 1.8 GB block to cover the
 * PS2 map up to the scratchpad at 0x70000000. Neither the 3DS (about 64-80 MB for an application)
 * nor a careful host wants that, and almost all of it is never touched. Instead every access goes
 * through dotr_seg, indexed by the top 8 address bits: the host address of PS2 address A is
 * dotr_seg[A >> 24] + A. Each region the game uses (segmem.c) is a separate buffer, and the uncached
 * RAM mirrors at 0x20000000/0x30000000 are just more entries pointing at RAM.
 *
 * tools/patch_wasm2c.py routes wasm2c's MEM_ADDR/MEM_ADDR_MEMOP here. With DOTR_SEG_CHECK every
 * access is checked against its region and an access outside every region stops the run. */
#ifndef DOTR_SEGMEM_H
#define DOTR_SEGMEM_H

#include <stdint.h>

extern uintptr_t dotr_seg[256];

uint8_t *dotr_seg_checked(uint32_t address, uint32_t length);
void dotr_segmem_init(void);
void dotr_segmem_report(void);
uint32_t dotr_segmem_stack_low(uint32_t data_end, uint32_t stack_top);

#ifdef DOTR_SEG_CHECK
#define DOTR_SEG_ADDR(addr, n) dotr_seg_checked((uint32_t)(addr), (uint32_t)(n))
#else
#define DOTR_SEG_ADDR(addr, n) ((uint8_t *)(dotr_seg[(uint32_t)(addr) >> 24] + (uint32_t)(addr)))
#endif

/* Host pointer for a PS2 address (host code: disc reads, WASI imports, the ELF loader). */
static inline uint8_t *dotr_ptr(uint32_t address, uint32_t length)
{
    (void)length; /* checked builds only */
    return DOTR_SEG_ADDR(address, length);
}

#endif
