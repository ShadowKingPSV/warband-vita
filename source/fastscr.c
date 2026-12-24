/*
 * fastscr.c -- a C interpreter for the module system's operations, any module.
 *
 * The engine runs a Statement_block with run_aux (0x1ad754) -> run_op (0x1ae708) -> Operation::run
 * (0x1555e0): per operation some 200 instructions of prologue, parameter copies and epilogue around a few
 * that do the work, on a 24 KB stack frame. Here the control operations and the frequent simple ones are done directly from the
 * engine's records; every other operation goes to run_op with our locals, so it is the engine's own code,
 * messages included. An operation whose operands are unusual (unknown party, slot number >= 2^20, divisor 0)
 * goes there too: nothing has been written by then.
 *
 * Engine facts (disassembly; checked against the engine's machine code by extras/scripts/fastscr_test.sh):
 *  - A condition's value ^ neg: true -> next operation; with this_or_next also the chain byte is set, and the
 *    operations up to and including the first one without this_or_next are skipped. False -> next operation with this_or_next, else
 *    the block goes on at the operation's jump index, or returns 0 outside any try. Operations that
 *    are no conditions count as true (neg on one makes it fail: left to the engine).
 *  - Loops: the counter is an int32 kept apart from the loop variable; the bounds are read again every round.
 *    The end of the loop is an operation of its own: it steps the counter, then tests.
 *  - An operation that fails goes to its jump index: an else_try (entered) or the try_end. An else_try
 *    reached from above jumps to the try_end.
 *  - call_script: script id out of range or depth > 255 fails silently; the arguments are evaluated by the caller.
 *  - The error byte (a_flags[2]) is cleared by every operation run_op runs, not by the control operations;
 *    while it is set run_aux posts "At <script>." after each operation. Kept: see `pend`.
 *  - Global variables are read as int32 and written sign-extended; registers and locals are int64.
 *  - run_aux does not clear the locals. Here those a block uses start at 0.
 *
 * Per block (once): eligible if all of it can be followed here: balanced try/end, no loop kinds
 * other than range / backwards / parties / agents, writable destinations, no this_or_next in front of a control operation. The
 * decision is in the block's padding (+10; +11 = number of locals), the handler of each operation in the
 * record's padding (+4: bits 0-7 handler, 8-31 its argument). No other memory. Not eligible: the engine's
 * run_aux runs the block; its call_script comes back here through perfgame2.c's hook.
 *
 * Stack: one frame here is under 1.5 KB, the engine's run_aux is 3 KB.
 *
 * nativescr.c goes first: a call_script to one of its scripts runs its C version.
 *
 * Verify mode (ux0:data/warband/fastscr_verify): a block made only of operations that can be undone (and
 * the blocks it calls) runs here with its writes logged, is undone, then the engine runs it and its result stays; differences:
 * "[fast] MISMATCH <script> <operation> ...". Off altogether: ux0:data/warband/nofastscr.
 */
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "fastscr.h"

#ifdef FS_HOST
#include "fastscr_host.h"
#else
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <so_util/so_util.h>
#include "bootcuts.h"
#include "longscript.h"
#include "nativescr.h"
#include "opwidth.h"
#include "strigspread.h"
extern so_module so_mod;
void opwidth_parse(uint8_t *blk);
float sqrtf_vfp(float x); /* perfgame2.c: the engine's sqrtf */
#define LOG sceClibPrintf
#define SNPRINTF sceClibSnprintf
#define NOW() sceKernelGetProcessTimeLow()
#define SQRTF sqrtf_vfp
#define EP(v) ((uint8_t *)(uintptr_t)(uint32_t)(v))
#define FS_TRACE(blk, k)
#endif

/* counts and the minute line are for test builds */
#ifndef WARBAND_RELEASE
#define FS_STATS 1
#endif

#define likely(x) __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)
#define INL static inline __attribute__((always_inline))
#define OUTL static __attribute__((noinline))

typedef uint32_t __attribute__((may_alias)) u32a;
typedef int32_t __attribute__((may_alias)) i32a;
typedef int64_t __attribute__((may_alias)) i64a;
typedef float __attribute__((may_alias)) f32a;

/* ---- engine layout ---------------------------------------------------------------------------- */
#define U32(p, o) (*(const u32a *)((const uint8_t *)(p) + (o)))
#define I32(p, o) (*(const i32a *)((const uint8_t *)(p) + (o)))
#define I64(p, o) (*(i64a *)((uint8_t *)(p) + (o)))
#define F32(p, o) (*(const f32a *)((const uint8_t *)(p) + (o)))
#define PTR(p, o) EP(U32(p, o))
#define I32W(p, o) (*(i32a *)((uint8_t *)(p) + (o)))

#define G_PTAB 2000
#define G_PCOUNT 0x1408c
#define G_PCHUNK 0x1409c
#define G_PIDN 0x140a8
#define G_TROOPS 0x140d4
#define G_NTROOPS 0x140d8
#define G_FACS 0x14120
#define G_NFACS 0x14124
#define G_SCENES 0x14128
#define G_NSCENES 0x1412c
#define G_QUESTS 0x14134
#define G_NQUESTS 0x14138
#define G_HOURS 0x14380
#define P_SZ 23824
#define P_ACTIVE 4
#define P_ID 8
#define P_POS 304
#define P_FAC 496
#define P_STK 568
#define P_NSTK 580
#define P_ATT 612
#define P_TEMPL 524
#define P_ICON 560 /* byte */
#define P_AIBEH 644
#define P_AIOBJ 648
#define P_AT 704 /* 8: in the town or castle of the next word */
#define P_TERRAIN 21284
#define P_SLOTS 21376
#define T_SZ 4040
#define T_FLAGS 584
#define T_FAC 612
#define T_LEVEL 712
#define T_MOUNT 4008 /* the horse it rides, < 0 none */
#define F_SZ 3228
#define F_REL 300
#define M_AGEND 4 /* mission: agent pool end (loops), count for the id check, chunks */
#define M_AGN 8
#define M_AGCHUNK 24
#define A_SZ 24240
#define A_ACTIVE 4
#define A_SLOTS 260
#define TEAM_SLOTS 45668
#define B_TRES 0x770
#define B_GLOB 0x80c
#define B_REGS 0x818
#define SCR_SZ 308
#define SCR_BLK 152

/* record: opcode +0, handler +4 (ours), parameter count +8, jump index +12, parameters +16 */
#define OP_H 4
#define OP_N 8
#define OP_J 12
#define OP_P 16
#define B_PARSED 8
#define B_STATE 10
#define B_NLOC 11
#define NLOC 128
#define NEG 0x80000000u
#define ORN 0x40000000u
#define CODE(oc) ((oc) & 0x0fffffffu)
#define MAXLOOP 16
#define MAXTRY 100 /* the engine's stack holds 127 */

typedef int (*run_op_t)(void *blk, int64_t *locals, const int *k, const int *ctx);
typedef int (*run_aux_t)(void *blk, int ctx, int depth, const int *np, const int64_t *p, int unused);
typedef void (*ensure_t)(void *vec, const int *n);

static uint8_t *a_cur_game, *a_basic, *a_smgr, *a_flags, *a_seed, *a_curop, *a_mission;
static uint8_t *a_items, *a_nitems, *a_ptempl, *a_nptempl;
static run_op_t f_run_op;
static run_aux_t f_run_aux;
static ensure_t f_ensure;
static void (*f_parse)(uint8_t *blk);           /* the engine's (opwidth off) */
static void (*f_error)(const char *msg);        /* 0x1553fc: message, sets the error byte */
static void (*f_at)(const uint8_t *blk);        /* "At <script>." */

static int on, verify;
int fastscr_busy;

/* ---- handlers ---------------------------------------------------------------------------------- */
#define HANDLERS(X)                                                                                                 \
    X(ENG) X(TRY) X(ELSE) X(END) X(FOR) X(FORB) X(FORP) X(FORA) X(EFOR) X(EFORB) X(EFORP) X(EFORA) X(CALL) X(SP)    \
    X(SPN) X(GE) X(EQ) X(GT) X(BETW) X(PACT) X(HERO) X(VSET) X(VGET) X(VEQ) X(VGE) X(SET) X(ADD) X(SUB) X(MUL)      \
    X(DIV) X(MOD) X(MIN) X(MAX) X(CLAMP) X(ABS) X(OR) X(AND) X(SADD) X(SSUB) X(SMUL) X(SDIV) X(SMOD) X(SOR) X(SAND) \
    X(RND) X(RNDR) X(LEVEL) X(TFAC) X(TTYPE) X(REL) X(PFAC) X(HOURS) X(DIST) X(NCOMP) X(NPRIS) X(STACK) X(PWORD)    \
    X(COUNT) X(TRES) X(PICON) X(PSIZE) X(TOWN) X(INTOWN) X(MOUNT) X(TGUAR)
#define X(n) H_##n,
enum { HANDLERS(X) H_N };
#undef X
/* what a slot operation's object is (argument of VSET, VGET, VEQ, VGE) */
enum { K_TROOP, K_PARTY, K_FACTION, K_SCENE, K_PTEMPL, K_AGENT, K_QUEST, K_ITEM, K_TEAM };

typedef struct {
    uint16_t code;
    uint8_t h, need; /* parameters it must have */
    uint16_t arg;
    uint8_t kind; /* 0 no destination, 1 writes parameter 0, 2 condition */
} opdef;
#define SLOTS(base, h, need, kind)                                                                              \
    { base + 0, h, need, K_TROOP, kind }, { base + 1, h, need, K_PARTY, kind },                                 \
        { base + 2, h, need, K_FACTION, kind }, { base + 3, h, need, K_SCENE, kind },                           \
        { base + 4, h, need, K_PTEMPL, kind }, { base + 5, h, need, K_AGENT, kind },                            \
        { base + 6, h, need, K_QUEST, kind }, { base + 7, h, need, K_ITEM, kind },                              \
        { base + 9, h, need, K_TEAM, kind }
static const opdef defs[] = {
    { 30, H_GE, 2, 0, 2 },
    { 31, H_EQ, 2, 0, 2 },
    { 32, H_GT, 2, 0, 2 },
    { 33, H_BETW, 3, 0, 2 },
    { 131, H_INTOWN, 1, 0, 2 },
    { 132, H_PACT, 1, 0, 2 },
    { 152, H_MOUNT, 1, 0, 2 },
    { 153, H_TGUAR, 1, 4, 2 }, /* troop_is_guarantee_ranged */
    { 154, H_TGUAR, 1, 1, 2 }, /* troop_is_guarantee_horse */
    SLOTS(500, H_VSET, 3, 0),
    SLOTS(520, H_VGET, 3, 1),
    SLOTS(540, H_VEQ, 3, 2),
    SLOTS(560, H_VGE, 3, 2),
    { 1506, H_TTYPE, 2, 0, 1 },
    { 1507, H_HERO, 1, 0, 2 },
    { 1608, H_PWORD, 2, P_TERRAIN, 1 },
    { 1609, H_PWORD, 2, P_TEMPL, 1 },
    { 1631, H_COUNT, 3, 0, 1 },
    { 1632, H_COUNT, 3, 1, 1 },
    { 1650, H_NCOMP, 2, 0, 1 },
    { 1651, H_NPRIS, 2, 0, 1 },
    { 1652, H_STACK, 3, 4, 1 },  /* troop id */
    { 1653, H_STACK, 3, 0, 1 },  /* size */
    { 1654, H_STACK, 3, 16, 1 }, /* wounded */
    { 1665, H_TOWN, 2, 0, 1 },
    { 1681, H_PICON, 2, 0, 1 },
    { 1694, H_PWORD, 2, P_ATT, 1 },
    { 2075, H_TRES, 1, 0, 0 },
    { 2105, H_ADD, 2, 0, 1 },
    { 2106, H_SUB, 2, 0, 1 },
    { 2107, H_MUL, 2, 0, 1 },
    { 2108, H_DIV, 2, 0, 1 },
    { 2109, H_MOD, 2, 0, 1 },
    { 2110, H_MIN, 2, 0, 1 },
    { 2111, H_MAX, 2, 0, 1 },
    { 2112, H_CLAMP, 3, 0, 1 },
    { 2113, H_ABS, 1, 0, 1 },
    { 2114, H_OR, 2, 0, 1 },
    { 2115, H_AND, 2, 0, 1 },
    { 2116, H_SOR, 3, 0, 1 },
    { 2117, H_SAND, 3, 0, 1 },
    { 2119, H_SMOD, 3, 0, 1 },
    { 2120, H_SADD, 3, 0, 1 },
    { 2121, H_SSUB, 3, 0, 1 },
    { 2122, H_SMUL, 3, 0, 1 },
    { 2123, H_SDIV, 3, 0, 1 },
    { 2133, H_SET, 2, 0, 1 },
    { 2135, H_RND, 2, 0, 1 },
    { 2136, H_RNDR, 3, 0, 1 },
    { 2156, H_PSIZE, 2, 0, 1 },
    { 2171, H_LEVEL, 2, 0, 1 },
    { 2173, H_TFAC, 2, 0, 1 },
    { 2190, H_REL, 3, 0, 1 },
    { 2204, H_PFAC, 2, 0, 1 },
    { 2270, H_HOURS, 1, 0, 1 },
    { 2281, H_DIST, 3, 0, 1 },
    { 2290, H_PWORD, 2, P_AIBEH, 1 },
    { 2291, H_PWORD, 2, P_AIOBJ, 1 },
};
#define NDEFS ((int)(sizeof(defs) / sizeof(defs[0])))

static const opdef *def_of(uint32_t code) { /* defs is sorted */
    int a = 0, b = NDEFS - 1;
    while (a <= b) {
        int m = (a + b) / 2;
        if (defs[m].code == code)
            return &defs[m];
        if (defs[m].code < code)
            a = m + 1;
        else
            b = m - 1;
    }
    return NULL;
}

/* parameter word: kind of value */
INL uint32_t ptag(const uint8_t *p) {
    uint32_t hi = U32(p, 4);
    return hi & NEG ? 0 : (hi >> 24) & 127;
}
static int p_readable(const uint8_t *p, int *nloc) {
    uint32_t t = ptag(p), lo = U32(p, 0);
    if (t == 17) {
        if (lo >= NLOC)
            return 0;
        if ((int)lo >= *nloc)
            *nloc = (int)lo + 1;
    }
    return t != 1 || lo < 128;
}
static int p_writable(const uint8_t *p, int *nloc) {
    uint32_t t = ptag(p);
    return (t == 17 || t == 1 || (t == 2 && U32(p, 0) < (1u << 20))) && p_readable(p, nloc);
}

/* decides whether the block can run here and writes the handlers; 1 or 2 (not eligible) */
static int classify(uint8_t *blk) {
    uint8_t *ops = PTR(blk, 0);
    const int n = I32(blk, 4), sz = port_op_size(blk);
    int st[MAXTRY], d = 0, loops = 0, nloc = 0, orn = 0, state = 2;
    if (n < 1 || n >= 1 << 24)
        return blk[B_STATE] = 2;
    for (int k = 0; k < n; k++) {
        uint8_t *op = ops + k * sz;
        const uint8_t *p = op + OP_P;
        const uint32_t oc = U32(op, 0), c = CODE(oc);
        const int np = I32(op, OP_N);
        uint32_t h = H_ENG, arg = (uint32_t)k;
        if (np < 0 || np > 16)
            goto out;
        /* every local an operation names must exist, for the engine's operations too */
        for (int i = 0; i < np; i++)
            if (!p_readable(p + 8 * i, &nloc))
                goto out;
        if (c < 30) {
            if (orn) /* a chain into a control operation */
                goto out;
            if (oc != c && c != 1 && c < 20)
                goto out;
            switch (c) {
            case 4:
                h = H_TRY;
                arg = 0;
                break;
            case 6:
            case 7:
                h = c == 6 ? H_FOR : H_FORB;
                if (np < 3)
                    goto out;
                break;
            case 11:
            case 12:
                h = c == 11 ? H_FORP : H_FORA;
                if (np < 1)
                    goto out;
                break;
            case 5:
                if (!d)
                    goto out;
                h = H_ELSE;
                break;
            case 3: {
                if (!d)
                    goto out;
                int s = st[--d];
                uint32_t sh = U32(ops + s * sz, OP_H) & 255;
                h = sh == H_TRY ? H_END : sh - H_FOR + H_EFOR;
                arg = (uint32_t)s;
                if (sh != H_TRY)
                    loops--;
                break;
            }
            case 1:
                if (np < 1)
                    goto out;
                h = H_CALL;
                break;
            case 21:
            case 22:
                h = H_SP;
                arg = c - 21;
                break;
            case 23:
                h = H_SPN;
                if (np < 2)
                    goto out;
                break;
            default:
                goto out;
            }
            if (h == H_TRY || (h >= H_FOR && h <= H_FORA)) {
                if (d >= MAXTRY)
                    goto out;
                st[d++] = k;
                if (h != H_TRY) {
                    if (loops >= MAXLOOP)
                        goto out;
                    arg = (uint32_t)loops++;
                }
            }
            if ((h >= H_FOR && h <= H_FORA) || h == H_SP || h == H_SPN)
                if (np < 1 || !p_writable(p, &nloc))
                    goto out;
        } else {
            const opdef *f = def_of(c);
            if (f && np >= f->need && (f->kind == 2 || oc == c) && (f->kind != 1 || p_writable(p, &nloc))) {
                h = f->h;
                arg = f->arg;
            }
            orn = (oc & ORN) != 0;
        }
        *(u32a *)(op + OP_H) = h | arg << 8;
    }
    if (!d && !orn)
        state = 1;
out:
    blk[B_NLOC] = (uint8_t)nloc;
    return blk[B_STATE] = (uint8_t)state;
}

/* the jump indices exist after the engine's parse (first run of the block) */
static void parse(uint8_t *blk) {
    if (opwidth_on) {
        opwidth_parse(blk);
        return;
    }
    if (!blk[B_PARSED])
        f_parse(blk);
    uint8_t *ops = PTR(blk, 0);
    for (int k = 0, n = I32(blk, 4); k < n; k++) /* full records: the engine keeps it behind the parameters */
        *(i32a *)(ops + k * 152 + OP_J) = I32(ops, k * 152 + 144);
}

/* ---- write log (verify mode) ------------------------------------------------------------------- */
enum { W_NONE, W_FULL, W_OP, W_BLOCK, W_ERR, W_UNINIT };
enum { L_CELL, L_VEC, L_SEED }; /* an int64 at a, element i of the vector at a, the random seed */
typedef struct {
    uint8_t *a;
    int32_t i;
    uint16_t kind, k; /* k: operation */
    const uint8_t *blk;
    int64_t old, now;
} wlog;
#define WLOG_MAX 4096
static wlog *wl;
static int wl_n, v_abort;

INL int64_t vec_get(const uint8_t *vec, uint32_t i) {
    uint8_t *b = PTR(vec, 0);
    return i < (uint32_t)(PTR(vec, 4) - b) >> 3 ? I64(b, 8 * i) : 0;
}
INL void vec_set(uint8_t *vec, uint32_t i, int64_t v) {
    if (unlikely(i >= (uint32_t)(PTR(vec, 4) - PTR(vec, 0)) >> 3)) {
        int n = (int)i + 1;
        f_ensure(vec, &n);
    }
    I64(PTR(vec, 0), 8 * i) = v;
}
static int64_t wl_cur(const wlog *w) {
    return w->kind == L_VEC ? vec_get(w->a, (uint32_t)w->i) : w->kind == L_CELL ? I64(w->a, 0) : (int64_t)U32(w->a, 0);
}
OUTL int wl_add(int kind, uint8_t *a, uint32_t i, const uint8_t *blk, int k) {
    if (wl_n >= WLOG_MAX) {
        v_abort = W_FULL;
        return 0;
    }
    wlog *w = &wl[wl_n++];
    w->a = a;
    w->i = (int32_t)i;
    w->kind = (uint16_t)kind;
    w->k = (uint16_t)k;
    w->blk = blk;
    w->old = wl_cur(w);
    return 1;
}
static void wl_undo(void) {
    while (wl_n > 0) {
        wlog *w = &wl[--wl_n];
        if (w->kind == L_VEC)
            vec_set(w->a, (uint32_t)w->i, w->old);
        else if (w->kind == L_CELL)
            I64(w->a, 0) = w->old;
        else
            *(u32a *)w->a = (uint32_t)w->old;
    }
}
/* operations left to the engine that a verified run may contain: 1 = changes nothing but its parameter 0,
 * 2 = a condition without effects (the same list as nscr_gen.py's), 0 = none of these */
static int undoable(uint32_t c) {
    static const uint16_t val[] = { 424, 526, 710, 1602, 1609, 1665, 1680, 2170, 2172, 2290, 2291 },
                          cnd[] = { 130, 131, 200, 546, 1508 };
    for (unsigned i = 0; i < sizeof(val) / sizeof(val[0]); i++)
        if (val[i] == c)
            return 1;
    for (unsigned i = 0; i < sizeof(cnd) / sizeof(cnd[0]); i++)
        if (cnd[i] == c)
            return 2;
    return 0;
}

/* ---- parameters -------------------------------------------------------------------------------- */
INL int64_t glob_get(uint32_t i) {
    uint8_t *b = PTR(a_basic, B_GLOB);
    return i < (uint32_t)(PTR(a_basic, B_GLOB + 4) - b) >> 3 ? (int64_t)I32(b, 8 * i) : 0; /* a negative index too */
}
/* registers, globals, negative and tagged constants (locals and plain constants: ev) */
OUTL int64_t ev_other(uint32_t lo, uint32_t hi) {
    uint32_t t = hi >> 24;
    if (t == 2)
        return glob_get(lo);
    if (t == 1)
        return I64(a_basic, B_REGS + 8 * lo);
    if (!(hi & NEG))
        hi &= 0x00ffffffu;
    return (int64_t)((uint64_t)hi << 32 | lo);
}
OUTL void put_other(const uint8_t *p, int64_t v) {
    uint32_t lo = U32(p, 0);
    if (U32(p, 4) >> 24 == 1)
        I64(a_basic, B_REGS + 8 * lo) = v;
    else
        vec_set(a_basic + B_GLOB, lo, (int64_t)(int32_t)v);
}
/* a parameter the engine takes the low word of; tags with bit 7 clear only, so hi >> 24 is the tag */
INL int64_t ev(const uint8_t *p, const int64_t *L) {
    uint32_t lo = U32(p, 0), hi = U32(p, 4), t = hi >> 24;
    if (t == 17)
        return L[lo];
    if (t == 0)
        return (int64_t)((uint64_t)hi << 32 | lo);
    return ev_other(lo, hi);
}

/* verify mode: a local must have been set; a write is logged */
OUTL int64_t rd_v(const uint8_t *q, const int64_t *L, const uint32_t *asg) {
    if (U32(q, 4) >> 24 == 17 && !(asg[U32(q, 0) >> 5] >> (U32(q, 0) & 31) & 1))
        v_abort = W_UNINIT;
    return ev(q, L);
}
OUTL void put_log(const uint8_t *q, const uint8_t *blk, int k, uint32_t *asg) {
    uint32_t t = U32(q, 4) >> 24, lo = U32(q, 0);
    if (t == 17)
        asg[lo >> 5] |= 1u << (lo & 31);
    else if (v_abort)
        return;
    else if (t == 1)
        wl_add(L_CELL, a_basic + B_REGS + 8 * lo, 0, blk, k);
    else
        wl_add(L_VEC, a_basic + B_GLOB, lo, blk, k);
}
/* the engine may run operation k inside a verified run */
OUTL int x_allowed(const uint8_t *op, const uint8_t *blk, int k, const int64_t *L, uint32_t *asg) {
    int kind = undoable(CODE(U32(op, 0))), nl = 0;
    const uint8_t *p = op + OP_P;
    if (!kind || (kind == 1 && (I32(op, OP_N) < 1 || !p_writable(p, &nl)))) {
        v_abort = def_of(CODE(U32(op, 0))) ? W_ERR : W_OP;
        return 0;
    }
    for (int i = kind == 1; i < I32(op, OP_N); i++)
        rd_v(p + 8 * i, L, asg);
    if (kind == 1)
        put_log(p, blk, k, asg);
    return !v_abort;
}

/* ---- objects ----------------------------------------------------------------------------------- */
INL int plookup(const uint8_t *g, uint32_t id) { /* pool index, -1 unknown */
    const uint8_t *t = g + G_PTAB;
    uint32_t h = id;
    if (likely(id < 10007u)) {
        if (likely(U32(t, 8 * h) == id))
            return I32(t, 8 * h + 4);
    } else {
        h = id % 10007u;
        if (U32(t, 8 * h) == id)
            return I32(t, 8 * h + 4);
    }
    for (int n = 1; n < 1000; n++) {
        h += 79;
        if (h >= 10007u)
            h -= 10007u;
        if (U32(t, 8 * h) == id)
            return I32(t, 8 * h + 4);
    }
    return -1;
}
INL uint8_t *pat(const uint8_t *g, int idx) {
    return PTR(PTR(g, G_PCHUNK), 4 * (idx >> 4)) + (idx & 15) * P_SZ;
}
/* the engine's check of a party id (0x196858): NULL where it posts an error */
OUTL uint8_t *pvalid(uint32_t id) {
    const uint8_t *g = PTR(a_cur_game, 0);
    if (id >= U32(g, G_PIDN))
        return NULL;
    int idx = plookup(g, id);
    if (idx < 0)
        return NULL;
    uint8_t *p = pat(g, idx);
    return I32(p, P_ACTIVE) == 1 ? p : NULL;
}
static int32_t pnext(int idx) { /* id of the first active party from pool index idx on, or the end mark */
    const uint8_t *g = PTR(a_cur_game, 0);
    for (int n = I32(g, G_PCOUNT); idx < n; idx++) {
        uint8_t *p = pat(g, idx);
        if (I32(p, P_ACTIVE) == 1)
            return I32(p, P_ID);
    }
    return I32(g, G_PIDN);
}
INL uint8_t *tat(uint32_t i) { /* troop, NULL: out of range */
    const uint8_t *g = PTR(a_cur_game, 0);
    return (int32_t)i >= 0 && (int32_t)i < I32(g, G_NTROOPS) ? PTR(g, G_TROOPS) + i * T_SZ : NULL;
}
INL uint8_t *agent_at(const uint8_t *m, uint32_t i) {
    return PTR(PTR(m, M_AGCHUNK), 4 * (i >> 4)) + (i & 15) * A_SZ;
}
static int32_t anext(int32_t i) { /* first agent in use from i on, or the end */
    const uint8_t *m = PTR(a_mission, 0);
    int n = I32(m, M_AGEND);
    while (i < n && !I32(agent_at(m, (uint32_t)i), A_ACTIVE))
        i++;
    return i;
}
/* the slot vector (begin, end) of an object, NULL where the engine posts an error */
OUTL uint8_t *slots_other(uint32_t kind, uint32_t id) {
    const uint8_t *g = PTR(a_cur_game, 0);
    uint8_t *base;
    int32_t n;
    uint32_t sz, off;
    switch (kind) {
    case K_FACTION:
        base = PTR(g, G_FACS), n = I32(g, G_NFACS), sz = F_SZ, off = 840;
        break;
    case K_SCENE:
        base = PTR(g, G_SCENES), n = I32(g, G_NSCENES), sz = 17576, off = 17416;
        break;
    case K_QUEST:
        base = PTR(g, G_QUESTS), n = I32(g, G_NQUESTS), sz = 3288, off = 3276;
        break;
    case K_ITEM:
        base = PTR(a_items, 0), n = I32(a_nitems, 0), sz = 3120, off = 500;
        break;
    case K_PTEMPL:
        base = PTR(a_ptempl, 0), n = I32(a_nptempl, 0), sz = 432, off = 416;
        break;
    case K_AGENT: {
        const uint8_t *m = PTR(a_mission, 0);
        if (!U32(a_mission, 0) || (int32_t)id < 0 || (int32_t)id >= I32(m, M_AGN))
            return NULL;
        uint8_t *a = agent_at(m, id);
        return I32(a, A_ACTIVE) ? a + A_SLOTS : NULL;
    }
    default: /* K_TEAM */
        return id < 8 && U32(a_mission, 0) ? PTR(a_mission, 0) + id * 48 + TEAM_SLOTS : NULL;
    }
    return (int32_t)id >= 0 && (int32_t)id < n ? base + id * sz + off : NULL;
}
INL uint8_t *slots_of(uint32_t kind, int64_t id) {
    if (kind == K_PARTY) {
        uint8_t *p = pvalid((uint32_t)id);
        return likely(p) ? p + P_SLOTS : NULL;
    }
    if (kind == K_TROOP) {
        uint8_t *t = tat((uint32_t)id);
        return likely(t) ? t + 4024 : NULL;
    }
    if (kind == K_TEAM && id >> 32) /* the only one whose high word the engine looks at */
        return NULL;
    return slots_other(kind, (uint32_t)id);
}

/* ---- arithmetic -------------------------------------------------------------------------------- */
INL int32_t round_half(float v) { /* (int)floorf(v), +1 when the rest is > 0.5 or unordered */
    float f = floorf(v);
    int32_t i = (int32_t)f;
    if (!(v - f <= 0.5f))
        i++;
    return i;
}
/* no divide instruction on this processor: 32-bit operands through the VFP (exact: the quotient of two int32
 * is never closer to the next integer than a double can tell) */
INL int64_t div64(int64_t a, int64_t b) {
    int32_t x = (int32_t)a, y = (int32_t)b;
    if (likely(x == a && y == b && y != -1))
        return (int32_t)((double)x / (double)y);
    return a / b;
}
INL uint32_t seed_next(void) { /* the engine's rand(): 0..32767 */
    uint32_t s = U32(a_seed, 0) * 214013u + 2531011u;
    *(u32a *)a_seed = s;
    return (s >> 16) & 0x7fff;
}
INL int prisoner_from(const uint8_t *p) { /* stacks before the first prisoner stack */
    const uint8_t *s = PTR(p, P_STK);
    int n = I32(p, P_NSTK), i = 0;
    while (i < n && !(s[32 * i + 8] & 1))
        i++;
    return i;
}

/* ---- statistics -------------------------------------------------------------------------------- */
#ifdef FS_STATS
#define SC_MAX 2404
static uint32_t st_calls, st_ops, st_eng, st_noteli;
static uint16_t st_code[SC_MAX];
static uint32_t st_t;
static void report(void) {
    uint32_t now = NOW();
    if (now - st_t < 60000000u)
        return;
    st_t = now;
    char b[300];
    int len = 0;
    b[0] = 0;
    for (int k = 0; k < 10; k++) {
        int m = 0;
        for (int i = 1; i < SC_MAX; i++)
            if (st_code[i] > st_code[m])
                m = i;
        if (!st_code[m])
            break;
        len += SNPRINTF(b + len, sizeof(b) - len, " %d x%u%s", m, (unsigned)st_code[m], st_code[m] == 65535 ? "+" : "");
        st_code[m] = 0;
    }
    LOG("[fast] last minute: %u blocks run in C (%u by the engine), %u operations in C, %u through the engine; most often:%s\n",
        (unsigned)st_calls, (unsigned)st_noteli, (unsigned)st_ops, (unsigned)st_eng, b);
    memset(st_code, 0, sizeof(st_code));
    st_calls = st_ops = st_eng = st_noteli = 0;
}
#define COUNT() (nops++)
#define FLUSH() (st_ops += nops)
#else
#define COUNT() ((void)0)
#define FLUSH() ((void)0)
#endif

/* ---- the interpreter --------------------------------------------------------------------------- */
static int core_n(uint8_t *blk, int ctx, int depth, int np, const int64_t *par);
static int core_v(uint8_t *blk, int ctx, int depth, int np, const int64_t *par);

static int ready(uint8_t *blk) { /* 1: can run here */
    if (unlikely(I32(blk, 4) < 1)) /* never read: its other bytes mean nothing */
        return 0;
    if (!opwidth_on && !blk[B_PARSED]) /* nobody clears the state byte when the engine reads the block again */
        blk[B_STATE] = 0;
    if (unlikely(blk[B_STATE] != 1)) {
        if (blk[B_STATE] || classify(blk) != 1)
            return 0;
        if (!opwidth_on)
            parse(blk); /* the engine may have run it before */
    }
    if (unlikely(!blk[B_PARSED]))
        parse(blk);
    return 1;
}
static int verified(uint8_t *blk, int ctx, int depth, int np, const int64_t *a, int *res);

/* call_script: the block of script id. v: inside a logged run */
static int call_blk(uint8_t *blk, int id, int ctx, int depth, int np, const int64_t *a, const int v) {
    if (v) {
        if (ready(blk))
            return core_v(blk, ctx, depth, np, a);
        v_abort = W_BLOCK;
        return 0;
    }
#ifndef FS_HOST
    if (unlikely(ss_late_on) && ss_late(blk, ctx, depth, np, a)) /* its turn comes in a later frame */
        return 1;
#endif
    int scope = 0;
    if (nscr_has(id)) {
        int r = 0, n = nscr_pre(blk, ctx, depth, &np, a, &r);
        scope = n == 3;
        if (n == 1)
            return r;
        if (n == 2) { /* nativescr's verify mode compares with the engine */
            r = f_run_aux(blk, ctx, depth, &np, a, 0);
            nscr_post(r);
            return r;
        }
    }
    int r;
    if (unlikely(!ready(blk))) {
        r = f_run_aux(blk, ctx, depth, &np, a, 0); /* through the hook, which counts it */
        if (scope)
            nscr_leave();
        return r;
    }
    if (unlikely(verify) && !scope && verified(blk, ctx, depth, np, a, &r))
        return r;
    /* what perfgame2.c's hook does around a run */
    int sp = sp_on ? sp_enter(blk, 0) : 0;
#ifndef WARBAND_RELEASE
    int ls = longscript_enter(blk);
#endif
    r = core_n(blk, ctx, depth, np, a);
#ifndef WARBAND_RELEASE
    longscript_leave(ls);
#endif
    if (sp)
        sp_leave(sp);
    if (scope)
        nscr_leave();
    (void)id;
    return r;
}

OUTL void sp_error(int code, int idx) { /* store_script_param of a parameter the caller did not give */
    char b[96];
    SNPRINTF(b, sizeof(b), "SCRIPT ERROR ON OPCODE %d: Invalid Script Parameter ID: %d", code, idx);
    f_error(b);
}

#define CORE core_n
#define V 0
#include "fastscr_core.h"
#undef CORE
#undef V
#define CORE core_v
#define V 1
#include "fastscr_core.h"
#undef CORE
#undef V

/* ---- verify mode ------------------------------------------------------------------------------- */
#define NGLOBMAX 8192
#define VSKIP 1024
static int64_t *v_globc, v_regsc[128];
static struct {
    const uint8_t *blk;
    uint32_t n;
} v_skip[VSKIP]; /* blocks whose runs had to stop: tried again only now and then */
static uint32_t v_n, v_bad, v_stop, v_why[6], v_us, v_us_eng, v_said, v_said_t;

static int glob_n(void) {
    int n = (int)((PTR(a_basic, B_GLOB + 4) - PTR(a_basic, B_GLOB)) >> 3);
    return n < NGLOBMAX ? n : NGLOBMAX;
}
static int script_no(const uint8_t *blk) { /* index in scripts.txt, -1: a trigger, menu, dialog ... */
    uint32_t o = (uint32_t)(blk - PTR(a_smgr, 0) - SCR_BLK);
    return o % SCR_SZ == 0 && (int)(o / SCR_SZ) < I32(a_smgr, 4) ? (int)(o / SCR_SZ) : -1;
}
static void mismatch(const uint8_t *blk, int k, const char *what, int i, int64_t c, int64_t e) {
    v_bad++;
    uint32_t now = NOW();
    if (now - v_said_t > 60000000u) {
        v_said_t = now;
        v_said = 0;
    }
    if (v_said++ < 20)
        LOG("[fast] MISMATCH %d %d %s %d C %lld engine %lld opcode %d\n", script_no(blk), k, what, i, (long long)c,
            (long long)e, k >= 0 ? (int)CODE(U32(PTR(blk, 0) + k * port_op_size(blk), 0)) : -1);
}
/* 1: the block ran here and then in the engine, *res = the engine's result; 0: not checked */
static int verified(uint8_t *blk, int ctx, int depth, int np, const int64_t *a, int *res) {
    const uint32_t h = ((uint32_t)(uintptr_t)blk >> 2) % VSKIP;
    if (v_skip[h].blk == blk && v_skip[h].n > 3 && ++v_skip[h].n % 64)
        return 0;
    uint32_t t0 = NOW();
    v_abort = W_NONE;
    wl_n = 0;
    fastscr_busy = 2;
    int rc = core_v(blk, ctx, depth, np, a);
    fastscr_busy = 0;
    uint32_t t1 = NOW();
    if (v_abort) {
        wl_undo();
        v_stop++;
        v_why[v_abort]++;
        if (v_skip[h].blk != blk) {
            v_skip[h].blk = blk;
            v_skip[h].n = 0;
        }
        v_skip[h].n++;
        return 0;
    }
    for (int i = 0; i < wl_n; i++)
        wl[i].now = wl_cur(&wl[i]);
    const int n = wl_n, ngc = glob_n();
    memcpy(v_regsc, a_basic + B_REGS, sizeof(v_regsc));
    memcpy(v_globc, PTR(a_basic, B_GLOB), 8u * (unsigned)ngc);
    int64_t tres = I64(a_basic, B_TRES);
    uint32_t seed = U32(a_seed, 0);
    wl_undo();

    uint32_t t2 = NOW();
    fastscr_busy = 1;
    int r = f_run_aux(blk, ctx, depth, &np, a, 0);
    fastscr_busy = 0;
    v_us += t1 - t0;
    v_us_eng += NOW() - t2;
    v_n++;
    if (r != rc)
        mismatch(blk, -1, "result", 0, rc, r);
    for (int i = 0; i < n; i++) { /* what the run here wrote */
        const wlog *w = &wl[i];
        if (w->kind == L_VEC && w->a != a_basic + B_GLOB && wl_cur(w) != w->now)
            mismatch(w->blk, w->k, "slot", w->i, w->now, wl_cur(w));
    }
    /* what either of them wrote: the last operation here that wrote it, or none */
#define WHO(cond_)                          \
    const wlog *f = NULL;                   \
    for (int j = 0; j < n; j++)             \
        if (cond_)                          \
            f = &wl[j]
    for (int i = 0; i < 128; i++)
        if (I64(a_basic, B_REGS + 8 * i) != v_regsc[i]) {
            WHO(wl[j].a == a_basic + B_REGS + 8 * i);
            mismatch(f ? f->blk : blk, f ? f->k : -1, "reg", i, v_regsc[i], I64(a_basic, B_REGS + 8 * i));
        }
    const int nge = glob_n();
    for (int i = 0; i < ngc || i < nge; i++) {
        int64_t c = i < ngc ? v_globc[i] : 0, e = i < nge ? I64(PTR(a_basic, B_GLOB), 8 * i) : 0;
        if (c != e) {
            WHO(wl[j].a == a_basic + B_GLOB && wl[j].i == i);
            mismatch(f ? f->blk : blk, f ? f->k : -1, "global", i, c, e);
        }
    }
    if (I64(a_basic, B_TRES) != tres)
        mismatch(blk, -1, "trigger result", 0, tres, I64(a_basic, B_TRES));
    if (U32(a_seed, 0) != seed)
        mismatch(blk, -1, "random seed", 0, seed, U32(a_seed, 0));
    wl_n = 0;
    *res = r;
    return 1;
}

static uint32_t v_line_t;
static void verify_line(void) {
    uint32_t now = NOW();
    if (now - v_line_t < 60000000u)
        return;
    v_line_t = now;
    LOG("[fast] verify: %u runs compared, %u mismatches, C %u ms, engine %u ms; %u runs not comparable (operation with effects %u, "
        "script left to the engine %u, invalid operand %u, local read before set %u, log full %u)\n",
        (unsigned)v_n, (unsigned)v_bad, (unsigned)(v_us / 1000), (unsigned)(v_us_eng / 1000), (unsigned)v_stop,
        (unsigned)v_why[W_OP], (unsigned)v_why[W_BLOCK], (unsigned)v_why[W_ERR], (unsigned)v_why[W_UNINIT],
        (unsigned)v_why[W_FULL]);
}

/* ---- entry ------------------------------------------------------------------------------------- */
static const uint8_t *tab;
static int tab_n;
/* a new script table: decide for all of its scripts now, for the line */
static void table(void) {
    tab = PTR(a_smgr, 0);
    tab_n = I32(a_smgr, 4);
    int ok = 0, ops = 0, okops = 0, eng = 0;
    for (int i = 0; i < tab_n; i++) {
        uint8_t *b = (uint8_t *)(uintptr_t)tab + i * SCR_SZ + SCR_BLK;
        const int n = I32(b, 4), sz = port_op_size(b);
        b[B_STATE] = 0;
        int e = n < 1 || classify(b) == 1; /* an empty script: nothing to run */
        ok += e;
        ops += n;
        if (e)
            okops += n;
        for (int k = 0; e && k < n; k++)
            eng += (U32(PTR(b, 0) + k * sz, OP_H) & 255) == H_ENG;
        if (!opwidth_on)
            b[B_STATE] = 0; /* `ready` also has to fetch the jump indices */
    }
    if (tab_n < 1)
        return;
    LOG("[fast] %d of %d scripts run in C: %d of their %d operations here, %d through the engine\n", ok, tab_n,
        okops - eng, okops, eng);
    if (ok < tab_n)
        LOG("[fast] left to the engine: %d scripts, %d operations\n", tab_n - ok, ops - okops);
}

int fastscr_run(uint8_t *blk, int ctx, int depth, const int *np, const int64_t *params, int *res) {
    if (!on || fastscr_busy == 1 || nscr_checking())
        return 0;
    if (unlikely(fastscr_busy)) { /* an engine operation of a logged run runs a script (skill levels) */
        if (!ready(blk))
            v_abort = W_BLOCK;
        *res = v_abort ? 0 : core_v(blk, ctx, depth, *np, params);
        return 1;
    }
    if (unlikely(PTR(a_smgr, 0) != tab || I32(a_smgr, 4) != tab_n))
        table();
    /* full records: nobody clears the state byte of blocks outside the script table */
    if (!opwidth_on && script_no(blk) < 0)
        return 0;
    if (!ready(blk)) {
#ifdef FS_STATS
        st_noteli++;
#endif
        return 0;
    }
    static uint32_t rk;
    if (!(++rk & 255)) {
#ifdef FS_STATS
        report();
#endif
        if (verify)
            verify_line();
    }
    if (unlikely(verify) && verified(blk, ctx, depth, *np, params, res))
        return 1;
    *res = core_n(blk, ctx, depth, *np, params);
    return 1;
}

/* the engine code this file repeats, without the words opwidth.c replaces: run_aux's operation table and loop head,
 * set_param, run_op, the ends of Operation::run, and for each operation in defs its table entry and first word */
#define CODE_SUM 0xae4e04ddu
static uint32_t code_sum(const uint32_t *t) {
    static const uint32_t at[] = { 0x1ad8c0, 0x1ad8c4, 0x1ad938, 0x1ad93c, 0x1ad940, 0x1ad944, 0x1ad948, 0x1ad958, 0x1ad95c,
                                   0x1ace30, 0x1ad2a8, 0x1ae1b8, 0x1ae710, 0x155208, 0x1553fc, 0x155834, 0x157e8c,
                                   0x1946cc, 0x193c5c };
    uint32_t h = 0x811c9dc5u;
    for (unsigned i = 0; i < sizeof(at) / sizeof(at[0]) + 2u * (unsigned)NDEFS; i++) {
        unsigned d = i - (unsigned)(sizeof(at) / sizeof(at[0]));
        uint32_t a = i < sizeof(at) / sizeof(at[0]) ? at[i] : 0x155838u + 4u * (defs[d / 2].code - 30u);
        if (i >= sizeof(at) / sizeof(at[0]) && (d & 1))
            a = 0x155838u + t[a / 4];
        h = (h ^ t[a / 4]) * 16777619u;
    }
    return h;
}

#ifndef FS_HOST
static const char *(*e_charp)(const void *);
static void (*e_sctor)(void *, const char *), (*e_sdtor)(void *);
static void (*e_post)(void *wm, const void *s, const int *color, const uint8_t *flag);
static uint8_t *a_wm, *a_log;
/* run_aux's own message while the error byte is set (0x1ae224..0x1ae2ac) */
static void at(const uint8_t *blk) {
    char b[512];
    uint64_t s[20]; /* rglString, 144 bytes */
    const int color = (int)0xffff5555u;
    const uint8_t no = 0;
    SNPRINTF(b, sizeof(b), "At %s.", e_charp(blk + 12));
    e_sctor(s, b);
    e_post(a_wm, s, &color, &no);
    e_sdtor(s);
    ((void (*)(void *, const char *))PTR(PTR(a_log, 0), 16))(a_log, b);
}

void fastscr_init(int hooked) {
    if (port_flag("nofastscr")) {
        LOG("[fast] script operations by the engine (nofastscr)\n");
        return;
    }
    uint32_t bad = code_sum((const uint32_t *)so_mod.text_base) ^ CODE_SUM;
#define SYM(v, name) v = (void *)so_symbol(&so_mod, name)
    SYM(a_cur_game, "cur_game");
    SYM(a_basic, "basic_game");
    SYM(a_smgr, "script_manager");
    SYM(a_seed, "vc_rand_seed");
    SYM(a_curop, "current_opcode");
    SYM(a_mission, "cur_mission");
    SYM(a_items, "item_kinds");
    SYM(a_nitems, "num_item_kinds");
    SYM(a_ptempl, "party_templates");
    SYM(a_nptempl, "num_party_templates");
    SYM(a_wm, "rgl_window_manager");
    SYM(a_log, "rgl_log");
    SYM(f_ensure, "_ZN11Custom_data11ensure_sizeERKi");
    SYM(e_charp, "_ZNK9rglString6char_pEv");
    SYM(e_sctor, "_ZN9rglStringC1EPKc");
    SYM(e_sdtor, "_ZN9rglStringD1Ev");
    SYM(e_post, "_ZN17rglWindow_manager17post_message_lineERK9rglStringRKiRKb");
    uint8_t *cbn = (uint8_t *)so_symbol(&so_mod, "current_block_no");
    a_flags = cbn ? cbn + 4 : NULL; /* 0x3d9e38: +1 this_or_next chain, +2 error, +12 operation index */
    f_run_op = (run_op_t)(so_mod.text_base + 0x1ae708);
    f_run_aux = (run_aux_t)(so_mod.text_base + 0x1ad754); /* through perfgame2.c's hook */
    f_parse = (void (*)(uint8_t *))(so_mod.text_base + 0x1ae3a8);
    f_error = (void (*)(const char *))(so_mod.text_base + 0x1553fc);
    f_at = at;
    if (bad || !hooked || !a_cur_game || !a_basic || !a_smgr || !a_seed || !a_curop || !a_mission || !a_items ||
        !a_nitems || !a_ptempl || !a_nptempl || !a_wm || !a_log || !f_ensure || !e_charp || !e_sctor || !e_sdtor ||
        !e_post || !a_flags) {
        LOG("[fast] script operations by the engine: %s (%08X)\n",
            bad ? "code not as expected" : hooked ? "symbols missing" : "run_aux not hooked", (unsigned)bad);
        return;
    }
    if (port_flag("fastscr_verify")) {
        wl = malloc(WLOG_MAX * sizeof(*wl));
        v_globc = malloc(NGLOBMAX * 8);
        verify = wl && v_globc;
    }
    on = 1;
    LOG("[fast] script operations in C%s (nofastscr, fastscr_verify)\n",
        verify ? ", VERIFY mode: the engine runs every comparable block again" : "");
}
#endif
#ifndef FS_HOST
int fastscr_plain(void) {
    return on && !verify;
}
int fastscr_late(uint8_t *blk, int ctx, int depth, int np, const int64_t *a) {
    if (unlikely(PTR(a_smgr, 0) != tab || I32(a_smgr, 4) != tab_n))
        table();
    int id = script_no(blk);
    return id < 0 ? 0 : call_blk(blk, id, ctx, depth, np, a, 0);
}
#endif
#ifdef FS_HOST
void fastscr_host_setup(uint8_t *const *a, void *const *f, int verify_on) {
    a_cur_game = a[0], a_basic = a[1], a_smgr = a[2], a_flags = a[3], a_seed = a[4], a_curop = a[5], a_mission = a[6];
    a_items = a[7], a_nitems = a[8], a_ptempl = a[9], a_nptempl = a[10];
    f_run_op = (run_op_t)f[0];
    f_run_aux = (run_aux_t)f[1];
    f_ensure = (ensure_t)f[2];
    f_parse = (void (*)(uint8_t *))f[3];
    f_error = (void (*)(const char *))f[4];
    f_at = (void (*)(const uint8_t *))f[5];
    wl = malloc(WLOG_MAX * sizeof(*wl));
    v_globc = malloc(NGLOBMAX * 8);
    verify = verify_on;
    on = 1;
}
uint32_t fastscr_code_sum(const uint8_t *text, uint32_t *want) {
    *want = CODE_SUM;
    return code_sum((const uint32_t *)(const void *)text);
}
void fastscr_host_reset(void) { /* after a run that was cut short */
    fastscr_busy = 0;
}
int fastscr_eligible(uint8_t *blk) {
    return I32(blk, 4) < 1 || blk[B_STATE] == 1;
}
void fastscr_op_info(const uint8_t *op, int *in_c) {
    *in_c = CODE(U32(op, 0)) < 30 || (U32(op, OP_H) ? (U32(op, OP_H) & 255) != H_ENG : def_of(CODE(U32(op, 0))) != NULL);
}
void fastscr_verify_counts(unsigned *n, unsigned *bad, unsigned *stopped) {
    *n = v_n, *bad = v_bad, *stopped = v_stop;
}
#endif
