/*
 * opwidth.c -- script operations stored only as wide as the module needs.
 *
 * Every operation of every script, trigger, dialog line, menu and mission is a 152-byte record: opcode at
 * +0, parameter count at +8, 16 parameters of 8 bytes from +16 and, at +144, the index the operation's
 * block jumps to (Statement_block::parse). No operation of Native has more than 6 parameters: of 60,000
 * records (9 MB; a big mod has twice as many) more than half is never used.
 *
 * Here a record is 16 + 8 * W bytes, W = the module's widest operation, and the jump index sits at +12
 * (padding). Statement_block::read is replaced, every place that steps over the records gets the new size:
 * run_aux, run_op, do_end_try, check_loop_condition, create_debug_text, parse and Tableau_material's copy
 * constructor (a scan of the whole library: nothing else touches the array; Operation::run copies what it
 * needs from the record it is given). nativescr.c and strigspread.c use port_op_size / port_op_jump.
 *
 * W is learned: a module's first start keeps the 152 bytes, counts, and writes opwidth/<module>.txt when
 * loading is done: "<key> <W>", key = the sizes of the module's text files and of the two game archives.
 * Another key (module updated) = learned again. A record wider than W cannot be stored: its rest is dropped,
 * the file deleted and the log says so (only if the key failed to see a change). Off: noopwidth.
 */
#include <kubridge.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <so_util/so_util.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bootcuts.h"

extern so_module so_mod;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);
const char *port_module(void);

#define OW_DIR "ux0:data/warband/opwidth"
#define OW_VER 1u

int port_op_size = 152, port_op_jump = 144;
static int width = 16, widest, dropped, ready;
static unsigned blocks, records;
static uint32_t key;
static char path[160];

typedef void (*rd_fn)(void *stream, void *out);
static void *(*op_new)(uint32_t);
static void (*op_del)(void *);

/* Statement_block: +0 records, +4 count, +8 parsed. The stream's vtable: +64 int, +68 int64, +76 opcode */
static void read_hook(uint8_t *blk, void *st) {
    const uintptr_t *vt = *(const uintptr_t *const *)st;
    rd_fn rd_int = (rd_fn)vt[16], rd_i64 = (rd_fn)vt[17], rd_code = (rd_fn)vt[19];
    blk[8] = 0;
    if (*(void **)blk) {
        op_del(*(void **)blk);
        *(void **)blk = NULL;
    }
    rd_int(st, blk + 4);
    int n = *(int *)(blk + 4);
    if (!n)
        return;
    const int size = port_op_size, jump = port_op_jump;
    uint8_t *ops = op_new(n > 0 ? (uint32_t)n * size : 0xffffffffu);
    for (int i = 0; i < n; i++)
        *(int *)(ops + i * size + jump) = -1;
    *(void **)blk = ops;
    blocks++;
    for (int i = 0; i < n; i++) {
        uint8_t *op = ops + i * size;
        rd_code(st, op);
        rd_int(st, op + 8);
        int k = *(int *)(op + 8);
        if (k > widest)
            widest = k;
        for (int j = 0; j < k; j++) {
            int64_t rest;
            rd_i64(st, j < width ? op + 16 + 8 * j : (void *)&rest);
        }
        if (k > width) {
            *(int *)(op + 8) = width;
            if (!dropped++) {
                sceClibPrintf("[ops] an operation with %d parameters, records hold %d: %s deleted, restart the game\n",
                              k, width, path);
                sceIoRemove(path);
            }
        }
        records++;
    }
}

/* an ARM data-processing immediate, 0xffffffff when v does not fit */
static uint32_t imm(uint32_t v) {
    for (uint32_t r = 0; r < 16; r++) {
        uint32_t x = r ? (v << (2 * r)) | (v >> (32 - 2 * r)) : v;
        if (x < 256)
            return r << 8 | x;
    }
    return 0xffffffffu;
}

static uint32_t make_key(const char *mod) {
    static const char *const f[] = { "scripts", "triggers", "simple_triggers", "conversation", "menus",
                                     "mission_templates", "presentations", "tableau_materials", "item_kinds1",
                                     "scene_props", "map_icons", "skins" };
    static const char *const o[] = { "main.40", "patch.60" };
    uint32_t h = 0x811c9dc5u ^ OW_VER;
    char p[256];
    SceIoStat st;
    for (unsigned i = 0; i < sizeof(f) / sizeof(f[0]) + 2; i++) {
        if (i < sizeof(f) / sizeof(f[0]))
            sceClibSnprintf(p, sizeof(p), "ux0:data/warband/patch/Modules/%s/%s.txt", mod, f[i]);
        else
            sceClibSnprintf(p, sizeof(p), "ux0:data/warband/%s.com.taleworlds.mbwarband.obb",
                            o[i - sizeof(f) / sizeof(f[0])]);
        memset(&st, 0, sizeof(st));
        uint32_t s = sceIoGetstat(p, &st) < 0 ? 0 : (uint32_t)st.st_size;
        for (int k = 0; k < 32; k += 8)
            h = (h ^ (s >> k & 255)) * 16777619u;
    }
    return h;
}

/* loading is done: every block of the module has been read */
void opwidth_loaded(void) {
    if (!ready || dropped)
        return;
    ready = 0;
    sceClibPrintf("[ops] %u operations in %u blocks, widest %d parameters, %u KB (%d B each; 152 B: %u KB)\n", records,
                  blocks, widest, records * port_op_size / 1024, port_op_size, records * 152 / 1024);
    if (port_op_size != 152 || widest < 1 || widest > 12)
        return;
    char b[32];
    int n = sceClibSnprintf(b, sizeof(b), "%08x %d\n", (unsigned)key, widest < 6 ? 6 : widest);
    sceIoMkdir(OW_DIR, 0777);
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0)
        return;
    int w = sceIoWrite(fd, b, n);
    if (sceIoClose(fd) < 0 || w != n)
        sceIoRemove(path);
}

typedef struct {
    uint32_t off, was, now;
} word;

void opwidth_patch(void) {
    if (port_flag("noopwidth")) {
        sceClibPrintf("[ops] full records (noopwidth)\n");
        return;
    }
    uintptr_t tb = so_mod.text_base;
    static const uint32_t rx[2] = { 0xE92D4FF0, 0xE24DD004 };
    uintptr_t rf = tb + 0xca808;
    if (memcmp((void *)rf, rx, 8)) {
        sceClibPrintf("[ops] full records (code not as expected)\n");
        return;
    }
    const char *mod = port_module();
    sceClibSnprintf(path, sizeof(path), "%s/%s.txt", OW_DIR, mod);
    key = make_key(mod);
    int w = 0;
    char b[32];
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd >= 0) {
        int n = sceIoRead(fd, b, sizeof(b) - 1);
        sceIoClose(fd);
        b[n > 0 ? n : 0] = 0;
        char *e;
        uint32_t k = strtoul(b, &e, 16);
        if (e != b && k == key)
            w = strtol(e, NULL, 10);
    }
    op_new = (void *)(tb + 0x352714);
    op_del = (void *)(tb + 0x352dec);
    if (w >= 6 && w <= 12) {
        const uint32_t s = 16 + 8 * (uint32_t)w, j = 12, neg = 0u - (j + s);
        const word p[] = {
            { 0x1ace78, 0xE3A00098, 0xE3A00000 | imm(s) },  /* do_end_try */
            { 0x1ad084, 0xE3A01098, 0xE3A01000 | imm(s) },
            { 0x1ad2d0, 0xE3A02098, 0xE3A02000 | imm(s) },  /* check_loop_condition */
            { 0x1ad320, 0xE3A02098, 0xE3A02000 | imm(s) },
            { 0x1ad410, 0xE3A02098, 0xE3A02000 | imm(s) },
            { 0x1ad4bc, 0xE3A02098, 0xE3A02000 | imm(s) },
            { 0x1aed40, 0xE3A02098, 0xE3A02000 | imm(s) },  /* create_debug_text */
            { 0x1ae73c, 0xE3A02098, 0xE3A02000 | imm(s) },  /* run_op */
            { 0x1ad89c, 0xE3A05098, 0xE3A05000 | imm(s) },  /* run_aux */
            { 0x1ada94, 0xE3A05098, 0xE3A05000 | imm(s) },
            { 0x1ade9c, 0xE3A05098, 0xE3A05000 | imm(s) },
            { 0x1adfe0, 0xE3A09098, 0xE3A09000 | imm(s) },
            { 0x1ae1c4, 0xE3A05098, 0xE3A05000 | imm(s) },
            { 0x1adb90, 0xE5900090, 0xE5900000 | j },       /* its reads of the jump index */
            { 0x1add38, 0xE5900090, 0xE5900000 | j },
            { 0x1ae1dc, 0xE5900090, 0xE5900000 | j },
            { 0x1ae42c, 0xE3A02098, 0xE3A02000 | imm(s) },  /* parse */
            { 0x1ae430, 0xE3E0308F, 0xE3E03000 | (j - 1) }, /* -144 */
            { 0x1ae43c, 0xE2422098, 0xE2422000 | imm(s) },
            { 0x1ae488, 0xE30F6ED8, 0xE3006000 | (neg >> 12 & 15) << 16 | (neg & 0xfff) }, /* low half of -(144 + 152) */
            { 0x1ae48c, 0xE3A02098, 0xE3A02000 | imm(s) },
            { 0x1ae4a4, 0xE2422098, 0xE2422000 | imm(s) },
            { 0x1ae60c, 0xE3A00098, 0xE3A00000 | imm(s) },
            { 0x1ae674, 0xE3A02090, 0xE3A02000 | j },
            { 0x1ae68c, 0xE2822098, 0xE2822000 | imm(s) },
            { 0x267310, 0xE3A00098, 0xE3A00000 | imm(s) },  /* Tableau_material(const Tableau_material &) */
            { 0x267330, 0xE3E00097, 0xE3E00000 | imm(s - 1) },
            { 0x267340, 0xE2477098, 0xE2477000 | imm(s) },
            { 0x267348, 0xE5821090, 0xE5821000 | j },
            { 0x267368, 0xE3A02094, 0xE3A02000 | imm(s) },
            { 0x26737c, 0xE2860098, 0xE2860000 | imm(s) },
            { 0x267380, 0xE2871098, 0xE2871000 | imm(s) },
            { 0x267384, 0xE3A02094, 0xE3A02000 | imm(s) },
            { 0x267398, 0xE3A04E13, 0xE3A04000 | imm(2 * s) },
            { 0x2673a0, 0xE2844098, 0xE2844000 | imm(s) },
            { 0x2673b4, 0xE3A02094, 0xE3A02000 | imm(s) },
        };
        const unsigned np = sizeof(p) / sizeof(p[0]);
        int ok = imm(s) != 0xffffffffu && imm(s - 1) != 0xffffffffu && imm(2 * s) != 0xffffffffu;
        for (unsigned i = 0; i < np; i++)
            ok = ok && *(const uint32_t *)(tb + p[i].off) == p[i].was;
        if (ok) {
            for (unsigned i = 0; i < np; i++) {
                kuKernelCpuUnrestrictedMemcpy((void *)(tb + p[i].off), &p[i].now, 4);
                kuKernelFlushCaches((void *)(tb + p[i].off), 4);
            }
            width = w;
            port_op_size = (int)s;
            port_op_jump = (int)j;
        } else
            sceClibPrintf("[ops] full records (code not as expected)\n");
    }
    hook_addr(rf, (uintptr_t)&read_hook);
    ready = 1;
    sceClibPrintf("[ops] %s: %d bytes for each script operation%s\n", mod, port_op_size,
                  port_op_size == 152 ? " (width not known yet, learned on this start)" : "");
}
