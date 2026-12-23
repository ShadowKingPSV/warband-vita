/*
 * opwidth.c -- script operations stored only as wide as their block needs.
 *
 * Every operation of every script, trigger, dialog line, menu and mission is a 152-byte record: opcode at
 * +0, parameter count at +8, 16 parameters of 8 bytes from +16 and, at +144, the index its block jumps to
 * (Statement_block::parse). Native has 77,581 of them = 11.5 MB, a big mod twice as many; nearly all have
 * four parameters or fewer.
 *
 * Here a record is 16 + 8 * W bytes, W = the widest operation of its Statement_block, at least 3. The size sits in the
 * block at +9 (padding after the "parsed" byte at +8), the jump index in the record at +12 (padding).
 *  - Statement_block::read (0xca808) is replaced: it reads into full records first, then copies.
 *  - parse (0x1ae3a8, called by run_aux alone) is replaced; its stub also stores the size at [sp, #8] of
 *    run_aux's frame (bytes 4..27 of the frame are not used by run_aux), where run_aux's own
 *    "mov rX, #152" now read it.
 *  - run_op, do_end_try, check_loop_condition and create_debug_text load it from the block.
 *  - Tableau_material's copy constructor copies a block: done here.
 * A scan of the whole library: nothing else steps over the records; Operation::run copies what it needs
 * from the one it is given. nativescr.c and strigspread.c use port_op_size(blk).
 * All or nothing: every word is checked before one is written. Off: ux0:data/warband/noopwidth.
 */
#include <kubridge.h>
#include <psp2/kernel/clib.h>
#include <so_util/so_util.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "bootcuts.h"
#include "opwidth.h"

extern so_module so_mod;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);

#define FULL 152
#define JUMP 12

int opwidth_on;
static unsigned blocks, records, bytes;
static uint8_t *tmp; /* full records of the block being read */
static int tmp_n;

typedef void (*rd_fn)(void *stream, void *out);
static void *(*op_new)(uint32_t);
static void (*op_del)(void *);

/* Statement_block: +0 records, +4 count, +8 parsed. The stream's vtable: +64 int, +68 int64, +76 opcode */
static void read_hook(uint8_t *blk, void *st) {
    const uintptr_t *vt = *(const uintptr_t *const *)st;
    rd_fn rd_int = (rd_fn)vt[16], rd_i64 = (rd_fn)vt[17], rd_code = (rd_fn)vt[19];
    blk[8] = 0;
    blk[10] = blk[11] = 0; /* fastscr.c: not looked at yet */
    if (*(void **)blk) {
        op_del(*(void **)blk);
        *(void **)blk = NULL;
    }
    rd_int(st, blk + 4);
    int n = *(int *)(blk + 4);
    if (n <= 0)
        return;
    if (n > tmp_n) {
        free(tmp);
        tmp_n = n + 64;
        tmp = malloc((size_t)tmp_n * FULL);
        if (!tmp) {
            sceClibPrintf("[ops] no memory for %d operations\n", n);
            tmp_n = 0;
            *(int *)(blk + 4) = 0;
            return;
        }
    }
    int w = 3; /* the loops read parameters 1 to 3 without looking at the count */
    for (int i = 0; i < n; i++) {
        uint8_t *op = tmp + i * FULL;
        rd_code(st, op);
        rd_int(st, op + 8);
        int k = *(int *)(op + 8);
        for (int j = 0; j < k; j++) {
            int64_t rest; /* more than 16 would run into the next record; the game has none */
            rd_i64(st, j < 16 ? op + 16 + 8 * j : (void *)&rest);
        }
        if (k > w)
            w = k > 16 ? 16 : k;
    }
    const int size = 16 + 8 * w;
    uint8_t *ops = op_new((uint32_t)n * size);
    for (int i = 0; i < n; i++) {
        const uint8_t *s = tmp + i * FULL;
        uint8_t *d = ops + i * size;
        int k = *(const int *)(s + 8);
        k = k < 0 ? 0 : k > w ? w : k;
        memcpy(d, s, 12);
        *(int *)(d + JUMP) = -1;
        memcpy(d + 16, s + 16, 8 * k);
        memset(d + 16 + 8 * k, 0, 8 * (w - k));
    }
    *(void **)blk = ops;
    blk[9] = (uint8_t)size;
    blocks++;
    records += n;
    bytes += n * size;
}

/* parse: once per block, before its first run. The jump index of an operation = where the run goes on when
 * it fails (or a loop is over): the next else_try or the end of its try, or the end of the block. */
void opwidth_parse(uint8_t *blk) __attribute__((used, target("arm")));
void opwidth_parse(uint8_t *blk) {
    if (blk[8])
        return;
    uint8_t *ops = *(uint8_t **)blk;
    const int n = *(int *)(blk + 4), size = blk[9];
    int start[256], part[256], d = 0; /* first operation of each open try, of its current part */
#define J(i) (*(int *)(ops + (i) * size + JUMP))
    for (int i = 0; i < n; i++) {
        uint32_t c = *(const uint32_t *)(ops + i * size);
        if (c == 4 || c == 6 || c == 7 || c == 11 || c == 12 || c == 15) {
            if (d < 256) {
                start[d] = part[d] = i;
                d++;
            }
        } else if (c == 3) {
            if (d < 1) {
                sceClibPrintf("[ops] operation %d: try_end without a try\n", i);
                continue;
            }
            d--;
            for (int k = start[d]; k < i; k++)
                if (J(k) < 0)
                    J(k) = i;
        } else if (c == 5) {
            if (d < 1) {
                sceClibPrintf("[ops] operation %d: else_try without a try\n", i);
                continue;
            }
            for (int k = part[d - 1] + 1; k < i; k++)
                if (J(k) < 0)
                    J(k) = i;
            part[d - 1] = i;
        }
    }
    for (int i = 0; i < n; i++)
        if (J(i) < 0)
            J(i) = n;
#undef J
    blk[8] = 1;
}

/* bl from run_aux: sp is run_aux's own */
__attribute__((naked, target("arm"))) static void parse_stub(void) {
    __asm__ volatile("ldrb r1, [r0, #9]\n\t"
                     "str r1, [sp, #8]\n\t"
                     "ldr pc, 1f\n\t"
                     "1: .word opwidth_parse\n");
}

/* Tableau_material: its block at +184 (records, count, parsed) */
static void (*tab_orig)(uint8_t *dst, uint8_t *src);
static void tab_hook(uint8_t *dst, uint8_t *src) {
    int n = *(int *)(src + 188);
    *(int *)(src + 188) = 0; /* the constructor then leaves the records alone */
    tab_orig(dst, src);
    *(int *)(src + 188) = n;
    *(int *)(dst + 188) = n;
    if (n <= 0 || !*(void **)(src + 184))
        return;
    int size = src[193];
    uint8_t *ops = op_new((uint32_t)n * size);
    memcpy(ops, *(void **)(src + 184), n * size);
    *(void **)(dst + 184) = ops;
    dst[193] = (uint8_t)size;
    dst[194] = dst[195] = 0;
}

/* loading is done: every block of the module has been read */
void opwidth_loaded(void) {
    free(tmp);
    tmp = NULL;
    tmp_n = 0;
    if (opwidth_on)
        sceClibPrintf("[ops] %u operations in %u blocks: %u KB, as 152 B records %u KB\n", records, blocks,
                      bytes / 1024, records * FULL / 1024);
}

void opwidth_patch(void) {
    static const struct {
        uint32_t off, was, now;
    } p[] = {
        { 0x1ace78, 0xE3A00098, 0xE5D80009 }, /* do_end_try: ldrb r0, [r8, #9] */
        { 0x1ad084, 0xE3A01098, 0xE5D81009 }, /*   ldrb r1, [r8, #9] */
        { 0x1ad2c8, 0xE5900000, 0x95928004 }, /* check_loop_condition: ldrls r8, [r2, #4] */
        { 0x1ad2cc, 0x95928004, 0xE5D02009 }, /*   ldrb r2, [r0, #9] */
        { 0x1ad2d0, 0xE3A02098, 0xE5900000 }, /*   ldr r0, [r0] */
        { 0x1ad320, 0xE3A02098, 0xE1A00000 }, /*   r2 still holds it at the three jump table targets */
        { 0x1ad410, 0xE3A02098, 0xE1A00000 },
        { 0x1ad4bc, 0xE3A02098, 0xE1A00000 },
        { 0x1aed40, 0xE3A02098, 0xE5D02009 }, /* create_debug_text: ldrb r2, [r0, #9] */
        { 0x1ae73c, 0xE3A02098, 0xE5D52009 }, /* run_op: ldrb r2, [r5, #9] */
        { 0x1ad89c, 0xE3A05098, 0xE59D5008 }, /* run_aux: ldr r5, [sp, #8] */
        { 0x1ada94, 0xE3A05098, 0xE59D5008 },
        { 0x1adc94, 0xE3A00013, 0xE59D0008 }, /*   arguments of a script call: was index * 19 * 8 */
        { 0x1adcb0, 0xE0830180, 0xE0830000 }, /*   add r0, r3, r0 */
        { 0x1ade9c, 0xE3A05098, 0xE59D5008 },
        { 0x1adfe0, 0xE3A09098, 0xE59D9008 }, /*   ldr r9, [sp, #8] */
        { 0x1ae1c4, 0xE3A05098, 0xE59D5008 },
        { 0x1adb90, 0xE5900090, 0xE590000C }, /*   the jump index */
        { 0x1add38, 0xE5900090, 0xE590000C },
        { 0x1ae1dc, 0xE5900090, 0xE590000C },
    };
    static const uint32_t rx[2] = { 0xE92D4FF0, 0xE24DD004 }, px[2] = { 0xE92D4FF0, 0xE24DD0A4 },
                          tx[2] = { 0xE92D4BF0, 0xE1A08001 };
    if (port_flag("noopwidth")) {
        sceClibPrintf("[ops] full records (noopwidth)\n");
        return;
    }
    const uintptr_t tb = so_mod.text_base;
    int ok = !memcmp((void *)(tb + 0xca808), rx, 8) && !memcmp((void *)(tb + 0x1ae3a8), px, 8) &&
             !memcmp((void *)(tb + 0x2672b4), tx, 8) && *(uint32_t *)(tb + 0x1ad7a4) == 0xEB0002FF;
    for (unsigned i = 0; i < sizeof(p) / sizeof(p[0]); i++)
        ok = ok && *(const uint32_t *)(tb + p[i].off) == p[i].was;
    if (ok)
        tab_orig = (void *)make_trampoline(tb + 0x2672b4, (uintptr_t)&tab_hook, tx);
    if (!ok || !tab_orig) {
        sceClibPrintf("[ops] full records (code not as expected)\n");
        return;
    }
    op_new = (void *)(tb + 0x352714);
    op_del = (void *)(tb + 0x352dec);
    for (unsigned i = 0; i < sizeof(p) / sizeof(p[0]); i++) {
        kuKernelCpuUnrestrictedMemcpy((void *)(tb + p[i].off), &p[i].now, 4);
        kuKernelFlushCaches((void *)(tb + p[i].off), 4);
    }
    hook_addr(tb + 0xca808, (uintptr_t)&read_hook);
    hook_addr(tb + 0x1ae3a8, (uintptr_t)&parse_stub);
    opwidth_on = 1;
    sceClibPrintf("[ops] records as wide as their block needs\n");
}
