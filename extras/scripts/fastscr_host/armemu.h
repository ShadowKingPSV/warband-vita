/* A32 + VFPv3 interpreter for running engine functions of libMBExpMobile.so on the host. Guest addresses
 * are host addresses (everything is mapped below 4 GB). Only what the script engine uses is there: anything
 * else stops the run with CPU_BAD and says where. */
#ifndef ARMEMU_H
#define ARMEMU_H
#include <stdint.h>
enum { CPU_OK, CPU_DONE, CPU_FAULT, CPU_BAD, CPU_STOP };
typedef struct {
    uint32_t r[16];
    union {
        uint32_t s[64];
        uint64_t d[32];
        float f[64];
        double df[32];
    } v;
    uint32_t n, z, c, q, vf; /* flags: n, z, c, vf as 0/1 */
    uint32_t fpscr;
    uint64_t icount, fcount; /* instructions; of them at 0x7... (fastscr_arm.c) */
    int why;
    uint32_t bad_pc, bad_addr;
} cpu_t;
extern uint8_t emu_page[1 << 20]; /* 1 = readable + writable guest page */
#define EMU_RET 0xffff0000u       /* return address that ends a run */
#define EMU_UDF 0xe7f0def0u       /* udf #xx0..xxF patched over an instruction: emu_trap */
/* patched instruction n (0..15) at pc: 0 = run `*insn` (the original word) now, 1 = pc was set by the trap, 2 = stop */
extern int (*emu_trap)(cpu_t *c, int n, uint32_t *insn);
/* pc in 0xffff1000..: imported function; does its work and returns (the caller returns to lr), 1 = stop, 2 = pc was set */
extern int (*emu_import)(cpu_t *c, int n);
void emu_run(cpu_t *c);
#endif
