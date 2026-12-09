/* VU1 interpreter: runs the game's own VU1 microcode (uploaded by VIF1 MPG) on the data VIF1
 * UNPACKs into VU1 memory, and hands XGKICK packets to the GS as PATH1.
 *
 * This is the reference: faithful, not fast. It models what the microcode can observe of the
 * pipeline (Q and P latency, flag latency, branch delay slots, upper/lower ordering within an
 * instruction pair) and the PS2's non-IEEE floats (no infinities or NaNs, denormals are zero,
 * truncating rounding). The 3DS will run per-program replacements checked against it. */
#ifndef DOTR_VU1_H
#define DOTR_VU1_H

#include <stdint.h>

#define VU1_MEM_SIZE 16384   /* data memory: 1024 quadwords */
#define VU1_MICRO_SIZE 16384 /* micro memory: 2048 instruction pairs */

extern uint8_t vu1_mem[VU1_MEM_SIZE];
extern uint8_t vu1_micro[VU1_MICRO_SIZE];

/* TOP and ITOP as the VIF sets them before each MSCAL (XTOP/XITOP read them). */
extern uint32_t vu1_top, vu1_itop;

/* Run from instruction pair pc (MSCAL) or from where the last program stopped (pc < 0, MSCNT)
 * until an E-bit. XGKICKs go to kick(addr in quadwords). */
void vu1_run(int pc, void (*kick)(uint32_t qaddr));

/* Counters for the [gs] lines: programs run, instruction pairs executed. */
extern unsigned vu1_programs, vu1_pairs;

/* Per-program statistics (start pc -> runs and pairs), printed by vu1_report. */
void vu1_report(void);

extern int vu1_trace; /* print every executed pair with its register writes */

#endif
