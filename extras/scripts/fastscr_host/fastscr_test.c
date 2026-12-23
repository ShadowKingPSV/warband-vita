/* fastscr_test.c -- source/fastscr.c against the engine itself, on the host.
 *
 *   fastscr_test <libMBExpMobile.so> <rounds> <seed> <mode> <Modules/X> [<Modules/Y> ...]
 *   mode: 0 full 152-byte records, 1 records as wide as needed (opwidth.c), 2 = 1 + verify mode, 3 = 1 with
 *   fastscr.c as the ARM code of the Vita build in the emulator as well, 4 = 3 without the check of the order of
 *   operations: counts instructions
 *
 * The reference is the engine's machine code (Statement_block::run_aux and everything it calls) in armemu.c, not a
 * second reading of it. Every script of the module is run `rounds` times on random worlds (parties, troops,
 * factions, slots, agents, registers, globals, random seed, arguments): once by the engine, once by fastscr.c
 * from the same state. Compared: every byte of the world and of basic_game, the random seed, chain and
 * error bytes, current operation, messages posted, the result, and the order of all operations
 * run (hash over block and index).
 *
 * Operations fastscr.c leaves to the engine run the engine's code too where the synthetic world has what they need
 * (real_op below); the others (battles, menus, texts) are replaced on both sides by the same pseudo-random act: write
 * the first parameter, be true or false, set the error byte, remove a party, run another script.
 * Troop, party ... constants of the module are folded into the size of the small world.
 */
#include "armemu.h"
#include <math.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

int fastscr_run(uint8_t *blk, int ctx, int depth, const int *np, const int64_t *params, int *res);
void fastscr_host_setup(uint8_t *const *a, void *const *f, int verify_on);
int fastscr_eligible(uint8_t *blk);
void fastscr_host_reset(void);
uint32_t fastscr_code_sum(const uint8_t *text, uint32_t *want);
void fastscr_op_info(const uint8_t *op, int *in_c);
void fastscr_verify_counts(unsigned *n, unsigned *bad, unsigned *stopped);
#include "fastscr_arm.h" /* ARM_FILE_*, ARM_SETUP_*, ...: made by the .sh */
#include "opwidth_gen.h" /* struct owp[], opwidth_parse(): cut out of source/opwidth.c by the .sh */

#define IMG 0x20000000u
#define STK 0x30000000u
#define STKSZ 0x800000u
#define ARN 0x40000000u
#define ARNSZ 0x800000u
#define OPS 0x50000000u
#define OPSSZ 0x4000000u
#define SCRA 0x60000000u
#define SCRASZ 0x400000u
#define HP(a) ((uint8_t *)(uintptr_t)(uint32_t)(a))
#define W32(a, v) (*(uint32_t *)HP(a) = (uint32_t)(v))
#define R32(a) (*(uint32_t *)HP(a))
#define W64(a, v) (*(int64_t *)HP(a) = (int64_t)(v))
#define R64(a) (*(int64_t *)HP(a))

int opwidth_on, fh_ncheck;
uint32_t fh_now;
static int quiet, log_bad;
int fh_log(const char *f, ...) {
    va_list a;
    if (strstr(f, "MISMATCH"))
        log_bad++;
    if (quiet > 0 && !strstr(f, "MISMATCH"))
        return 0;
    if (log_bad > 40)
        return 0;
    va_start(a, f);
    vprintf(f, a);
    va_end(a);
    return 0;
}

/* ---- random ---- */
static uint64_t rs;
static uint32_t rnd(void) {
    rs = rs * 6364136223846793005ull + 1442695040888963407ull;
    return (uint32_t)(rs >> 33);
}
static uint32_t rn(uint32_t n) {
    return rnd() % n;
}
static int64_t pool[4096]; /* constants the script at hand uses: values made of them get through its conditions */
static uint32_t npool;
static int64_t rval(void) {
    uint32_t k = rn(100);
    if (npool && rn(2))
        return pool[rn(npool)] + (rn(6) ? 0 : (int)rn(3) - 1);
    if (k < 55) return rn(20);
    if (k < 65) return -1;
    if (k < 75) return rn(3);
    if (k < 85) return rn(400);
    if (k < 90) return -(int64_t)rn(300);
    if (k < 95) return (int64_t)rnd() * 3 - 1000000000;
    if (k < 97) return (int64_t)((uint64_t)rnd() << 32 | rnd());
    if (k < 98) return INT64_MIN;
    return k < 99 ? INT32_MIN : INT32_MAX;
}

/* ---- image ---- */
static struct {
    char name[96];
    uint32_t v;
} *sym;
static int nsym;
static char imp[600][64]; /* from ARMIMP: fastscr_arm.c's */
static int nimp;
static uint32_t symv(const char *n) {
    for (int i = 0; i < nsym; i++)
        if (!strcmp(sym[i].name, n))
            return IMG + sym[i].v;
    printf("no symbol %s\n", n);
    exit(1);
}
static uint32_t import(const char *n) {
    for (int i = 0; i < nimp; i++)
        if (!strcmp(imp[i], n))
            return 0xffff1000u + 4 * (uint32_t)i;
    snprintf(imp[nimp], 64, "%s", n);
    return 0xffff1000u + 4 * (uint32_t)nimp++;
}
static void map(uint32_t a, uint32_t sz) {
    if (mmap(HP(a), sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE | MAP_NORESERVE, -1, 0) != HP(a)) {
        printf("cannot map %08x\n", a);
        exit(1);
    }
    memset(emu_page + (a >> 12), 1, sz >> 12);
}
static void load_so(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(1); }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    uint8_t *d = malloc((size_t)n);
    if (fread(d, 1, (size_t)n, f) != (size_t)n) exit(1);
    fclose(f);
    map(IMG, 0x27a0000);
    uint32_t ph = *(uint32_t *)(d + 28), dyn = 0;
    for (int i = 0; i < *(uint16_t *)(d + 44); i++) {
        uint32_t *p = (uint32_t *)(d + ph + 32 * (uint32_t)i);
        if (p[0] == 1) {
            memcpy(HP(IMG + p[2]), d + p[1], p[4]);
        }
        if (p[0] == 2) dyn = p[2];
    }
    uint32_t D[64] = { 0 };
    for (uint32_t *q = (uint32_t *)HP(IMG + dyn); q[0]; q += 2)
        if (q[0] < 64) D[q[0]] = q[1];
    uint32_t cnt = R32(IMG + D[4] + 4);
    sym = calloc(cnt, sizeof(*sym));
    for (uint32_t i = 0; i < cnt; i++) {
        uint32_t s = IMG + D[6] + 16 * i;
        if (*(uint16_t *)HP(s + 14)) {
            snprintf(sym[nsym].name, 96, "%s", (char *)HP(IMG + D[5] + R32(s)));
            sym[nsym++].v = R32(s + 4);
        }
    }
    for (int t = 0; t < 2; t++) {
        uint32_t a = t ? D[23] : D[17], sz = t ? D[2] : D[18];
        for (uint32_t i = 0; i < sz; i += 8) {
            uint32_t o = IMG + R32(IMG + a + i), inf = R32(IMG + a + i + 4), s = IMG + D[6] + 16 * (inf >> 8);
            if ((inf & 255) == 23) { W32(o, R32(o) + IMG); continue; }
            uint32_t v;
            const char *nm = (char *)HP(IMG + D[5] + R32(s));
            if (*(uint16_t *)HP(s + 14)) v = IMG + R32(s + 4);
            else if (!strcmp(nm, "__stack_chk_guard")) v = SCRA;
            else v = import(nm);
            W32(o, (inf & 255) == 2 ? v + R32(o) : v);
        }
    }
    free(d);
}
enum { T_LOOP, T_LOCALS, T_RUNAUX, T_OPDISP, T_LINE, T_SCREEN, T_CHARP, T_RGLERR, T_PARSE };
static uint32_t orig[16];
static void trap_at(uint32_t off, int n) {
    orig[n] = R32(IMG + off);
    W32(IMG + off, EMU_UDF | (uint32_t)n);
}

/* ---- run state ---- */
static jmp_buf jb;
static int running;
static int pass; /* 0 engine, 1 fastscr */
static uint32_t cur_sp, scra_p, arn_p, arn_top;
static uint64_t fk; /* state of the replaced operations */
static uint32_t fk_false, fk_quiet; /* how often they are false, percent; 1: no error, party change ... */
static uint32_t limit;
static struct {
    uint64_t trace;
    uint32_t ops, lines, screens, errs, fakes, nest;
} st;
static uint64_t eng_insn, fs_insn, fs_engops;
static int armmode, arm_skip;
static uint32_t arm_hook, arm_reset;
#define ARMIMP 500 /* imports of fastscr_arm.c: fixed numbers, the .sh links with them */
static const char *fault_op;
static int fault_code;
static uint32_t cur_code;
static uint8_t seen[OPSSZ >> 3]; /* operations reached */

/* a copy of a script without some of its conditions, to get at what is behind them; its slot follows the scripts */
static uint32_t thin_blk, thin_ops;
static int thin_of[20000];

void fh_trace(uint32_t blk, int k) {
    if (st.ops >= limit)
        longjmp(jb, 2);
    st.ops++;
    st.trace = (st.trace ^ blk ^ (uint64_t)(uint32_t)k << 32) * 0x9e3779b97f4a7c15ull;
    st.trace ^= st.trace >> 29;
    uint32_t op = R32(blk) + (uint32_t)k * (uint32_t)port_op_size_t(HP(blk));
    seen[(op - OPS) >> 3] = 1;
    if (blk == thin_blk && blk)
        seen[(thin_ops + (uint32_t)thin_of[k] * (uint32_t)port_op_size_t(HP(blk)) - OPS) >> 3] = 1;
}
static uint32_t guest_call(uint32_t off, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t s0) {
    cpu_t c;
    memset(&c.r, 0, sizeof(c.r));
    memset(&c.v, 0, sizeof(c.v));
    c.n = c.z = c.c = c.q = c.vf = c.fpscr = 0;
    c.icount = c.fcount = 0;
    uint32_t save = cur_sp;
    c.r[13] = (cur_sp - 64) & ~7u;
    W32(c.r[13], s0);
    W32(c.r[13] + 4, 0);
    c.r[0] = a0, c.r[1] = a1, c.r[2] = a2, c.r[3] = a3;
    c.r[14] = EMU_RET;
    c.r[15] = IMG + off;
    emu_run(&c);
    eng_insn += c.icount;
    fs_insn += c.fcount;
    cur_sp = save;
    if (c.why != CPU_DONE) {
        fault_op = c.why == CPU_FAULT ? "fault" : c.why == CPU_BAD ? "unknown instruction" : "stop";
        fault_code = (int)cur_code;
        static int said;
        if (c.why == CPU_BAD && said++ < 20)
            printf("emulator: unknown instruction %08x at %x (opcode %u)\n", R32(c.bad_pc), c.bad_pc - IMG, cur_code);
        longjmp(jb, 1);
    }
    return c.r[0];
}

/* the operations left to the engine that run for real here */
static int pure_op(uint32_t c) { /* fastscr.c counts on these to change nothing but their first parameter */
    return c == 710 || c == 2290 || c == 2291 || c == 2170 || c == 2172 || c == 1602 || c == 1609 || c == 1665 || c == 1680 || c == 424;
}
static int real_op(uint32_t c) {
    static const uint16_t o[] = { 130, 131, 200, 424, 526, 546, 1508, 1602, 1609, 1665, 1680, 2170, 2172, 2124 };
    uint8_t rec[32];
    int in_c;
    for (unsigned i = 0; i < sizeof(o) / sizeof(o[0]); i++)
        if (o[i] == c)
            return 1;
    memset(rec, 0, 32);
    *(uint32_t *)rec = c;
    fastscr_op_info(rec, &in_c);
    return in_c;
}
static uint32_t fr(void) {
    fk = fk * 6364136223846793005ull + 1442695040888963407ull;
    return (uint32_t)(fk >> 33);
}
#define N_PARTY 20
#define N_TROOP 48
static int vmode;
static uint32_t w_party[N_PARTY], w_troops, w_basic, w_flags, w_smgr;
static int n_scripts;
static uint32_t scripts_a;
static void fake(cpu_t *c, uint32_t code) {
    uint32_t op = R32(c->r[13] + 164), loc = R32(c->r[13] + 160), params = c->r[14] + 384;
    int n = (int)R32(op + 8), truth = 1;
    st.fakes++;
    for (int i = 0; i < n && i < 4; i++) /* what it was given counts too */
        fk ^= (uint64_t)R64(params + 8 * (uint32_t)i) * 0x9e3779b97f4a7c15ull;
    if (vmode && pure_op(code)) { /* the same result each time */
        uint32_t v = scra_p;
        uint64_t h = 1;
        for (int i = 1; i < n && i < 4; i++)
            h = (h ^ (uint64_t)R64(params + 8 * (uint32_t)i)) * 0x9e3779b97f4a7c15ull;
        scra_p += 16;
        W64(v, h >> 59);
        cur_sp = c->r[13] - 256;
        guest_call(0x155208, op, loc, v, 0, 0);
        scra_p = v;
        c->r[15] = IMG + 0x157e8cu;
        return;
    }
    uint32_t k = fr() % 100, hi = R32(op + 20), t = hi >> 24;
    if (n > 0 && (t == 17 || t == 1 || t == 2) && k < 60 && !(code < 2000 && k < 20)) {
        uint32_t v = scra_p;
        scra_p += 16;
        uint32_t m = fr() % 20;
        W64(v, m < 16 ? (int64_t)(fr() % 24) : m < 18 ? -1 : (int64_t)fr() * 5 - 4000000000ll);
        cur_sp = c->r[13] - 256;
        guest_call(0x155208, op, loc, v, 0, 0);
        scra_p = v;
    }
    k = fr() % (fk_quiet ? 20000 : 1000);
    if (k < 15)
        HP(w_flags + 2)[0] = 1;
    else if (k < 30) {
        uint32_t p = w_party[fr() % N_PARTY];
        W32(p + 4, !R32(p + 4));
    } else if (k < 45) {
        uint32_t v = w_troops + (fr() % N_TROOP) * 4040 + 4024, i = fr() % 24;
        if (i < (R32(v + 4) - R32(v)) >> 3)
            W64(R32(v) + 8 * i, fr() % 30);
    } else if (k < 60 && st.nest < 2) {
        uint32_t a = scra_p;
        scra_p += 64;
        W32(a, 2);
        W64(a + 8, fr() % 20);
        W64(a + 16, fr() % 20);
        st.nest++;
        cur_sp = c->r[13] - 256;
        guest_call(0x1ad754, scripts_a + (fr() % (uint32_t)n_scripts) * 308 + 152, 7, 0, a, a + 8);
        st.nest--;
        scra_p = a;
        HP(w_flags + 2)[0] = 0; /* a nested run ends with the chain clear; the operation itself is fine */
    }
    if (fr() % 100 < fk_false)
        truth = 0;
    c->r[15] = IMG + (truth ? 0x157e8cu : 0x1946ccu);
}
static int on_trap(cpu_t *c, int n, uint32_t *insn) {
    *insn = orig[n];
    switch (n) {
    case T_LOOP:
        if (!pass && eng_insn + c->icount > 3000000) { /* growing vectors to 2^20 slots, over and over */
            fault_op = "too long";
            fault_code = -1;
            longjmp(jb, 1);
        }
        fh_trace(c->r[10], (int)c->r[9]);
        return 0;
    case T_LOCALS:
        memset(HP(c->r[13] + 1272), 0, 1024);
        return 0;
    case T_RUNAUX: {
        int res;
        if (!pass)
            return 0;
        if (armmode) {
            if (arm_skip) {
                arm_skip = 0;
                return 0;
            }
            c->r[15] = arm_hook;
            return 1;
        }
        uint32_t save = cur_sp;
        cur_sp = c->r[13] - 64;
        int r = fastscr_run(HP(c->r[0]), (int)c->r[1], (int)c->r[2], (int *)HP(c->r[3]), (int64_t *)HP(R32(c->r[13])), &res);
        cur_sp = save;
        if (!r)
            return 0;
        c->r[0] = (uint32_t)res;
        c->r[15] = c->r[14];
        return 1;
    }
    case T_OPDISP:
        cur_code = c->r[11];
        fs_engops += (uint64_t)pass;
        if (real_op(cur_code))
            return 0;
        fake(c, cur_code);
        return 1;
    case T_LINE:
        st.lines++;
        c->r[15] = c->r[14];
        return 1;
    case T_SCREEN:
        st.screens++;
        c->r[15] = c->r[14];
        return 1;
    case T_CHARP:
        c->r[0] = R32(c->r[0] + 4);
        c->r[15] = c->r[14];
        return 1;
    case T_RGLERR:
        st.errs++;
        c->r[15] = c->r[14];
        return 1;
    case T_PARSE:
        opwidth_parse(HP(c->r[0]));
        W32(c->r[13] + 8, HP(c->r[0])[9]);
        c->r[15] = c->r[14];
        return 1;
    }
    return 2;
}
static uint32_t galloc(uint32_t n) {
    uint32_t a = arn_p;
    arn_p = (arn_p + n + 15) & ~15u;
    if (arn_p > ARN + ARNSZ) {
        if (running) { /* a slot number near 2^20: vectors of megabytes */
            arn_p = a;
            fault_op = "memory";
            fault_code = 0;
            longjmp(jb, 1);
        }
        printf("arena full\n");
        exit(1);
    }
    return a;
}
static float bf(uint32_t x) { float f; memcpy(&f, &x, 4); return f; }
static uint32_t fb(float f) { uint32_t x; memcpy(&x, &f, 4); return x; }
static int on_import(cpu_t *c, int n) {
    const char *s = imp[n];
    uint32_t *r = c->r;
    if (!strcmp(s, "malloc")) r[0] = galloc(r[0]);
    else if (!strcmp(s, "free")) ;
    else if (!strcmp(s, "memcpy") || !strcmp(s, "memmove") || !strcmp(s, "__aeabi_memcpy") || !strcmp(s, "__aeabi_memmove"))
        memmove(HP(r[0]), HP(r[1]), r[2]);
    else if (!strcmp(s, "memset")) memset(HP(r[0]), (int)r[1], r[2]);
    else if (!strcmp(s, "__aeabi_memset")) memset(HP(r[0]), (int)r[2], r[1]);
    else if (!strcmp(s, "sqrtf")) r[0] = fb(sqrtf(bf(r[0])));
    else if (!strcmp(s, "floorf")) r[0] = fb(floorf(bf(r[0])));
    else if (!strcmp(s, "fmodf")) r[0] = fb(fmodf(bf(r[0]), bf(r[1])));
    else if (!strcmp(s, "__aeabi_l2f")) r[0] = fb((float)(int64_t)(r[0] | (uint64_t)r[1] << 32));
    else if (!strcmp(s, "__aeabi_uidiv")) r[0] = r[1] ? r[0] / r[1] : 0;
    else if (!strcmp(s, "__aeabi_idiv")) r[0] = r[1] ? (uint32_t)((int64_t)(int32_t)r[0] / (int32_t)r[1]) : 0;
    else if (!strcmp(s, "__aeabi_uidivmod")) {
        uint32_t a = r[0], b = r[1];
        r[0] = b ? a / b : 0, r[1] = b ? a % b : 0;
    }
    else if (!strcmp(s, "snprintf")) r[0] = 0;
    else if (!strcmp(s, "__aeabi_ldivmod")) {
        int64_t a = (int64_t)(r[0] | (uint64_t)r[1] << 32), b = (int64_t)(r[2] | (uint64_t)r[3] << 32);
        int64_t qu = b == -1 ? (int64_t)(0 - (uint64_t)a) : b ? a / b : 0, re = b == -1 ? 0 : b ? a % b : a;
        r[0] = (uint32_t)qu, r[1] = (uint32_t)((uint64_t)qu >> 32), r[2] = (uint32_t)re, r[3] = (uint32_t)((uint64_t)re >> 32);
    }
    else if (!strcmp(s, "__gnu_ldivmod_helper")) {
        int64_t a = (int64_t)(r[0] | (uint64_t)r[1] << 32), b = (int64_t)(r[2] | (uint64_t)r[3] << 32), qu;
        qu = b == -1 ? (int64_t)(0 - (uint64_t)a) : a / b;
        W64(R32(r[13]), (uint64_t)a - (uint64_t)qu * (uint64_t)b);
        r[0] = (uint32_t)qu, r[1] = (uint32_t)((uint64_t)qu >> 32);
    }
    else if (!strcmp(s, "log")) ;
    else if (n >= ARMIMP) {
        if (!strcmp(s, "fh_trace")) {
            cur_sp = c->r[13] - 64;
            fh_trace(r[0], (int)r[1]);
        } else if (!strcmp(s, "opwidth_parse"))
            opwidth_parse(HP(r[0]));
        else if (!strcmp(s, "fh_at"))
            st.lines++;
        else if (!strcmp(s, "run_aux_orig")) {
            arm_skip = 1;
            r[15] = IMG + 0x1ad754;
            return 2;
        } else if (strcmp(s, "fh_log"))
            return 1;
    }
    else {
        static int said;
        if (said++ < 20)
            printf("import %s called by opcode %u\n", s, cur_code);
        c->why = CPU_FAULT;
        return 1;
    }
    return 0;
}

/* ---- fastscr.c's engine functions ---- */
static int h_run_op(uint8_t *blk, int64_t *L, const int *k, const int *ctx) {
    uint32_t a = scra_p;
    scra_p += 1024 + 16;
    if (scra_p > SCRA + SCRASZ)
        longjmp(jb, 1);
    memcpy(HP(a), L, 1024);
    W32(a + 1024, *k);
    W32(a + 1028, *ctx);
    uint32_t r = guest_call(0x1ae708, (uint32_t)(uintptr_t)blk, a, a + 1024, a + 1028, 0);
    memcpy(L, HP(a), 1024);
    scra_p = a;
    return (int)r;
}
static int h_run_aux(uint8_t *blk, int ctx, int depth, const int *np, const int64_t *p, int u) {
    (void)u;
    uint32_t a = scra_p;
    scra_p += 160;
    if (scra_p > SCRA + SCRASZ)
        longjmp(jb, 1);
    W32(a, *np);
    if (*np > 0)
        memcpy(HP(a + 8), p, 8 * (size_t)*np);
    uint32_t r = guest_call(0x1ad754, (uint32_t)(uintptr_t)blk, (uint32_t)ctx, (uint32_t)depth, a, a + 8);
    scra_p = a;
    return (int)r;
}
static void h_ensure(uint8_t *v, const int *n) {
    uint32_t a = scra_p;
    scra_p += 16;
    W32(a, *n);
    guest_call(0x1bdff4, (uint32_t)(uintptr_t)v, a, 0, 0, 0);
    scra_p = a;
}
static void h_parse(uint8_t *blk) {
    guest_call(0x1ae3a8, (uint32_t)(uintptr_t)blk, 0, 0, 0, 0);
}
static void h_error(const char *m) {
    uint32_t a = scra_p;
    scra_p += 256;
    snprintf((char *)HP(a), 256, "%s", m);
    guest_call(0x1553fc, a, 0, 0, 0, 0);
    scra_p = a;
}
static void h_at(const uint8_t *blk) {
    (void)blk;
    st.lines++;
}

/* ---- the world ---- */
static uint32_t v_items, v_nitems, v_pt, v_npt, v_game, v_mission, v_seed, v_curop;
static void vec(uint32_t a, int maxn) { /* int64 vector of random length and content */
    uint32_t k = rn(10), n = k < 2 ? 0 : k < 4 ? 16 : k < 8 ? 64 : 256;
    if ((int)n > maxn)
        n = (uint32_t)maxn;
    uint32_t p = n ? galloc(8 * n) : 0;
    for (uint32_t i = 0; i < n; i++)
        W64(p + 8 * i, rval());
    W32(a, p);
    W32(a + 4, p + 8 * n);
    W32(a + 8, p + 8 * n);
}
#define N_FAC 11
#define N_SCENE 3
#define N_QUEST 6
#define N_ITEM 14
#define N_PT 7
#define N_AGENT 10
static void put_id(uint32_t g, uint32_t id, uint32_t idx) {
    uint32_t h = id % 10007;
    while (R32(g + 2000 + 8 * h) != 0xffffffffu)
        h = (h + 79) % 10007;
    W32(g + 2000 + 8 * h, id);
    W32(g + 2004 + 8 * h, idx);
}
static void world(void) {
    memset(HP(ARN), 0, arn_p - ARN); /* the caller sets arn_p to the end of what was used */
    arn_p = ARN;
    uint32_t g = galloc(0x19280), a, big = !rn(3);
    W32(v_game, g);
    memset(HP(g + 2000), 0xff, 10007 * 8);
    uint32_t np = 5 + rn(N_PARTY - 4);
    W32(g + 0x1408c, np);
    W32(g + 0x140a8, big ? 20100 : 24);
    W32(g + 0x1409c, a = galloc(16));
    uint32_t c0 = galloc(16 * 23824), c1 = galloc((N_PARTY - 16) * 23824);
    W32(a, c0);
    W32(a + 4, c1);
    for (uint32_t i = 0; i < N_PARTY; i++) {
        uint32_t p = w_party[i] = i < 16 ? c0 + i * 23824 : c1 + (i - 16) * 23824;
        uint32_t id = big && i % 3 == 2 ? 10007 + i : i + (i > 8);
        W32(p + 4, rn(8) != 0);
        W32(p + 8, id);
        if (i < np)
            put_id(g, id, i);
        for (uint32_t k = 0; k < 3; k++) {
            float f = (float)((int)rn(40000) - 20000) / 128.0f;
            W32(p + 304 + 4 * k, fb(f));
        }
        W32(p + 496, rn(N_FAC));
        uint32_t ns = rn(7), s = galloc(32 * 7);
        W32(p + 568, s);
        W32(p + 580, ns);
        for (uint32_t k = 0; k < 7; k++) {
            W32(s + 32 * k, 1 + rn(60));
            W32(s + 32 * k + 4, rn(rn(2) ? 6 : N_TROOP));
            W32(s + 32 * k + 8, (rnd() & 0xfffffffe) | (k > 3 ? 1 : !rn(9)));
            W32(s + 32 * k + 16, rn(5));
        }
        W32(p + 612, !i || rn(4) ? 0xffffffffu : R32(w_party[rn(i)] + 8)); /* never in a circle */
        vec(p + 21376, 256);
    }
    W32(g + 0x140d4, w_troops = galloc(N_TROOP * 4040));
    W32(g + 0x140d8, N_TROOP);
    for (uint32_t i = 0; i < N_TROOP; i++) {
        uint32_t t = w_troops + i * 4040;
        for (uint32_t k = 584; k < 720; k += 4)
            W32(t + k, rn(80));
        W32(t + 584, rnd());
        W32(t + 612, rn(N_FAC));
        vec(t + 4024, 256);
    }
    W32(g + 0x14120, a = galloc(N_FAC * 3228));
    W32(g + 0x14124, N_FAC);
    for (uint32_t i = 0; i < N_FAC; i++) {
        for (uint32_t k = 0; k < 128; k++) {
            float f = (float)((int)rn(2001) - 1000) / (rn(2) ? 1000.0f : 200.0f);
            W32(a + i * 3228 + 300 + 4 * k, fb(f));
        }
        vec(a + i * 3228 + 840, 256);
    }
    W32(g + 0x14128, a = galloc(N_SCENE * 17576));
    W32(g + 0x1412c, N_SCENE);
    for (uint32_t i = 0; i < N_SCENE; i++)
        vec(a + i * 17576 + 17416, 64);
    W32(g + 0x14134, a = galloc(N_QUEST * 3288));
    W32(g + 0x14138, N_QUEST);
    for (uint32_t i = 0; i < N_QUEST; i++)
        vec(a + i * 3288 + 3276, 64);
    W32(g + 0x14380, rn(5000));
    W32(v_items, a = galloc(N_ITEM * 3120));
    W32(v_nitems, N_ITEM);
    for (uint32_t i = 0; i < N_ITEM; i++)
        vec(a + i * 3120 + 500, 256);
    W32(v_pt, a = galloc(N_PT * 432));
    W32(v_npt, N_PT);
    for (uint32_t i = 0; i < N_PT; i++)
        vec(a + i * 432 + 416, 64);
    uint32_t m = galloc(50000), ag = galloc(N_AGENT * 24240);
    W32(v_mission, m);
    W32(m + 4, rn(N_AGENT + 1));
    W32(m + 8, rn(4) ? N_AGENT : 3);
    W32(m + 24, a = galloc(16));
    W32(a, ag);
    for (uint32_t i = 0; i < N_AGENT; i++) {
        W32(ag + i * 24240 + 4, rn(4) ? 1 + rn(3) : 0);
        vec(ag + i * 24240 + 260, 64);
    }
    for (uint32_t i = 0; i < 8; i++)
        vec(m + 45668 + 48 * i, 64);
    /* registers, globals */
    a = galloc(8 * 1024);
    uint32_t ng = rn(3) ? 1024 : 40;
    W32(w_basic + 0x80c, a);
    W32(w_basic + 0x810, a + 8 * ng);
    W32(w_basic + 0x814, a + 8 * ng);
}
static void vary(void) { /* a new state of the same world */
    for (uint32_t i = 0; i < 128; i++)
        W64(w_basic + 0x818 + 8 * i, rval());
    uint32_t a = R32(w_basic + 0x80c), e = R32(w_basic + 0x810);
    for (; a < e; a += 8)
        W64(a, (int64_t)(int32_t)(rn(3) ? 0 : rval())); /* $cheat_mode and the like: mostly 0 */
    W64(w_basic + 0x770, rval());
    W32(v_seed, rnd() * 2 + 1);
    HP(w_flags + 1)[0] = rn(20) == 0;
    HP(w_flags + 2)[0] = rn(20) == 0;
}

/* ---- modules ---- */
static uint32_t ops_p = OPS;
static char (*names)[64];
static int total_ops;
/* module "random": scripts of random operations that run in C, all kinds of operands, nesting and flags */
static const struct { uint16_t c; uint8_t n, dst, id; } rop[] = { /* dst: writes parameter 0; id: 1 + the id parameter, | table << 4 */
    { 30, 2, 0, 0 }, { 31, 2, 0, 0 }, { 32, 2, 0, 0 }, { 33, 3, 0, 0 }, { 132, 1, 0, 0 }, { 500, 3, 0, 1 | 1 << 4 },
    { 501, 3, 0, 1 | 2 << 4 }, { 502, 3, 0, 1 | 3 << 4 }, { 503, 3, 0, 1 | 4 << 4 }, { 504, 3, 0, 1 | 5 << 4 },
    { 505, 3, 0, 1 | 6 << 4 }, { 506, 3, 0, 1 | 7 << 4 }, { 507, 3, 0, 1 | 8 << 4 }, { 509, 3, 0, 1 | 9 << 4 },
    { 520, 3, 1, 2 | 1 << 4 }, { 521, 3, 1, 2 | 2 << 4 }, { 522, 3, 1, 2 | 3 << 4 }, { 523, 3, 1, 2 | 4 << 4 },
    { 524, 3, 1, 2 | 5 << 4 }, { 525, 3, 1, 2 | 6 << 4 }, { 526, 3, 1, 2 | 7 << 4 }, { 527, 3, 1, 2 | 8 << 4 },
    { 529, 3, 1, 2 | 9 << 4 }, { 540, 3, 0, 1 | 1 << 4 }, { 541, 3, 0, 1 | 2 << 4 }, { 542, 3, 0, 1 | 3 << 4 },
    { 543, 3, 0, 1 | 4 << 4 }, { 544, 3, 0, 1 | 5 << 4 }, { 545, 3, 0, 1 | 6 << 4 }, { 546, 3, 0, 1 | 7 << 4 },
    { 547, 3, 0, 1 | 8 << 4 }, { 549, 3, 0, 1 | 9 << 4 }, { 560, 3, 0, 1 | 1 << 4 }, { 561, 3, 0, 1 | 2 << 4 },
    { 562, 3, 0, 1 | 3 << 4 }, { 563, 3, 0, 1 | 4 << 4 }, { 564, 3, 0, 1 | 5 << 4 }, { 565, 3, 0, 1 | 6 << 4 },
    { 566, 3, 0, 1 | 7 << 4 }, { 567, 3, 0, 1 | 8 << 4 }, { 569, 3, 0, 1 | 9 << 4 }, { 1506, 2, 1, 2 | 1 << 4 },
    { 1507, 1, 0, 1 | 1 << 4 }, { 1631, 3, 1, 2 | 5 << 4 }, { 1632, 3, 1, 2 | 5 << 4 }, { 1650, 2, 1, 2 | 5 << 4 },
    { 1651, 2, 1, 2 | 5 << 4 }, { 1652, 3, 1, 2 | 5 << 4 }, { 1653, 3, 1, 2 | 5 << 4 }, { 1654, 3, 1, 2 | 5 << 4 },
    { 1694, 2, 1, 2 | 5 << 4 }, { 2075, 1, 0, 0 }, { 2105, 2, 1, 0 }, { 2106, 2, 1, 0 }, { 2107, 2, 1, 0 },
    { 2108, 2, 1, 0 }, { 2109, 2, 1, 0 }, { 2110, 2, 1, 0 }, { 2111, 2, 1, 0 }, { 2112, 3, 1, 0 }, { 2113, 1, 1, 0 },
    { 2114, 2, 1, 0 }, { 2115, 2, 1, 0 }, { 2116, 2, 1, 0 }, { 2117, 2, 1, 0 }, { 2119, 3, 1, 0 }, { 2120, 3, 1, 0 },
    { 2121, 3, 1, 0 }, { 2122, 3, 1, 0 }, { 2123, 3, 1, 0 }, { 2133, 2, 1, 0 }, { 2135, 2, 1, 0 }, { 2136, 3, 1, 0 },
    { 2171, 2, 1, 2 | 1 << 4 }, { 2173, 2, 1, 2 | 1 << 4 }, { 2190, 3, 1, 2 | 3 << 4 }, { 2204, 2, 1, 2 | 5 << 4 },
    { 2270, 1, 1, 0 }, { 2281, 3, 1, 2 | 5 << 4 }, { 4000, 2, 0, 0 } /* the engine's (no such operation) */,
    { 1500, 3, 1, 0 }, /* replaced */
};
static int64_t rparam(int dst, int num) {
    uint32_t k = rn(100);
    if (k < (dst ? 65u : 45u)) return 17ll << 56 | rn(rn(8) ? 6 : 128);
    if (k < (dst ? 80u : 52u)) return 1ll << 56 | rn(rn(3) ? 4 : 128);
    if (dst || k < 60) return 2ll << 56 | rn(rn(20) ? 8 : 1100);
    if (num && rn(5)) return rn(8);
    static const int64_t e[] = { 0, 1, -1, 2, -2, 3, 7, 10, 100, -100, INT32_MAX, INT32_MIN, 0x80000000ll, 0xffffffffll, 0x100000000ll,
                                 0x100000001ll, -0x100000000ll, INT64_MIN, -0x7fffffffffffffffll, 1 << 20, (1 << 20) - 1,
                                 0x00ffffffffffffffll, 0x0100000000000ll, 5ll << 56 | 3, 6ll << 56 | 2, 3ll << 56 | 1, 22ll << 56 | 4 };
    return rn(3) ? (int64_t)rn(30) : e[rn(sizeof(e) / sizeof(e[0]))];
}
static void random_module(const char *path) {
    FILE *f = fopen(path, "w");
    if (!f) { perror(path); exit(1); }
    rs = 12345;
    fprintf(f, "scriptsfile version 1\n400\n");
    for (int i = 0; i < 400; i++) {
        static char b[200000];
        int l = 0, cnt = 0, st[64], d = 0, orn = 0, want = 5 + (int)rn(rn(4) ? 25 : 120);
#define OUT(...) (l += snprintf(b + l, sizeof(b) - (size_t)l, __VA_ARGS__))
        for (int j = 0; j < 8; j++, cnt++) /* some locals and globals hold values */
            OUT(" 2133 2 %lld %lld", (j < 6 ? 17ll << 56 | j : 2ll << 56 | (j - 6)), (long long)rparam(0, 1));
        while (cnt < want || d || orn) {
            uint32_t k = rn(100);
            if (!orn && cnt < want && k < 12 && d < 8) {
                static const uint8_t o[] = { 4, 4, 4, 6, 7, 11, 12 };
                st[d++] = 0;
                uint32_t c = o[rn(7)];
                if (c == 4) OUT(" 4 0");
                else if (c > 7) OUT(" %u 1 %lld", c, (long long)rparam(1, 0));
                else {
                    int64_t a = (int64_t)rn(6), z = a + (int64_t)rn(7) - 1;
                    OUT(" %u 3 %lld %lld %lld", c, (long long)rparam(1, 0), (long long)(rn(5) ? a : rparam(0, 1)), (long long)(rn(5) ? z : rparam(0, 1)));
                }
            } else if (!orn && d && k < 18) OUT(" 5 0"), st[d - 1]++;
            else if (!orn && d && (k < 30 || cnt >= want)) OUT(" 3 0"), d--;
            else if (!orn && k < 36) {
                static const uint8_t o[] = { 21, 22, 23, 1 };
                uint32_t c = o[rn(4)];
                if (c == 1) OUT(" %u 3 %lld %lld %lld", rn(3) ? 1u : 0x80000001u, (long long)(rn(9) ? (int64_t)rn(400) : rparam(0, 0)), (long long)rparam(0, 1), (long long)rparam(0, 0));
                else if (c == 23) OUT(" 23 2 %lld %lld", (long long)rparam(1, 0), (long long)(rn(4) ? (int64_t)rn(6) : rparam(0, 1)));
                else OUT(" %u 1 %lld", c, (long long)rparam(1, 0));
            } else {
                uint32_t q = rn(sizeof(rop) / sizeof(rop[0])), op = rop[q].c;
                if (rn(3) == 0) q = rn(5), op = rop[q].c;
                if (!rop[q].dst && rn(3) == 0) op |= 0x80000000u;
                orn = !rop[q].dst && rn(4) == 0;
                if (rop[q].dst && !rn(60)) op |= 0x80000000u >> rn(2);
                if (op & 0x40000000u) orn = 1;
                if (orn) op |= 0x40000000u;
                OUT(" %u %d", op, rop[q].n);
                for (int j = 0; j < rop[q].n; j++)
                    OUT(" %lld", (long long)rparam(rop[q].dst && !j, (rop[q].id & 15) == j + 1 || j + 1 == (rop[q].id & 15) + 1));
            }
            cnt++;
        }
        fprintf(f, "r%d -1\n%d%s \n", i, cnt, b);
    }
    fclose(f);
}
static void load_module(const char *dir) {
    char path[600];
    snprintf(path, sizeof(path), "%s/scripts.txt", dir);
    if (strstr(dir, "random"))
        random_module(path);
    FILE *f = fopen(path, "r");
    if (!f) { perror(path); exit(1); }
    char w[256];
    if (fscanf(f, "%255[^\n]", w) != 1 || fscanf(f, "%d", &n_scripts) != 1) exit(1);
    memset(seen, 0, sizeof(seen));
    ops_p = OPS;
    scripts_a = ops_p;
    ops_p += (uint32_t)(n_scripts + 1) * 308;
    memset(HP(scripts_a), 0, (size_t)(n_scripts + 1) * 308);
    names = realloc(names, (size_t)n_scripts * 64);
    total_ops = 0;
    static const struct { int tag, n; } fold[] = { { 4, N_ITEM }, { 5, N_TROOP }, { 6, N_FAC }, { 7, N_QUEST },
                                                   { 8, N_PT }, { 9, 24 }, { 10, N_SCENE } };
    for (int i = 0; i < n_scripts; i++) {
        long long x;
        int n;
        if (fscanf(f, "%255s %lld %d", w, &x, &n) != 3) { printf("bad scripts.txt at %d\n", i); exit(1); }
        snprintf(names[i], 64, "%.63s", w);
        static struct { uint32_t c; int n; int64_t p[16]; } o[20000];
        int wd = 3;
        if (n > 20000) exit(1);
        for (int k = 0; k < n; k++) {
            if (fscanf(f, "%lld %d", &x, &o[k].n) != 2) { printf("bad operation\n"); exit(1); }
            o[k].c = (uint32_t)x;
            if (o[k].n > wd) wd = o[k].n > 16 ? 16 : o[k].n;
            for (int j = 0; j < o[k].n; j++) {
                unsigned long long u;
                char t[64];
                if (fscanf(f, "%63s", t) != 1) exit(1);
                if (j > 15) continue; /* as opwidth.c: read and dropped */
                u = t[0] == '-' ? (unsigned long long)strtoll(t, NULL, 10) : strtoull(t, NULL, 10);
                int tag = (int)(u >> 56);
                for (unsigned q = 0; q < sizeof(fold) / sizeof(fold[0]); q++)
                    if (fold[q].tag == tag)
                        u = (unsigned long long)tag << 56 | (u & 0xffffffffffffffull) % (unsigned)fold[q].n;
                o[k].p[j] = (int64_t)u;
            }
        }
        uint32_t b = scripts_a + (uint32_t)i * 308 + 152, sz = opwidth_on ? 16u + 8u * (uint32_t)wd : 152u;
        ops_p = (ops_p + 15) & ~15u;
        W32(b, ops_p);
        W32(b + 4, n);
        HP(b)[9] = (uint8_t)sz;
        for (int k = 0; k < n; k++) {
            uint32_t p = ops_p + (uint32_t)k * sz;
            memset(HP(p), 0, sz);
            W32(p, o[k].c);
            W32(p + 8, o[k].n);
            W32(p + (opwidth_on ? 12 : 144), -1);
            for (int j = 0; j < o[k].n && j < 16; j++)
                W64(p + 16 + 8 * (uint32_t)j, o[k].p[j]);
        }
        ops_p += (uint32_t)n * sz;
        if (ops_p > OPS + OPSSZ) { printf("ops memory\n"); exit(1); }
        total_ops += n;
    }
    fclose(f);
    W32(w_smgr, scripts_a);
    W32(w_smgr + 4, n_scripts + 1); /* one more slot for thin() */
}

static void constants(uint32_t blk) {
    uint32_t sz = (uint32_t)port_op_size_t(HP(blk)), op = R32(blk);
    npool = 0;
    for (uint32_t k = 0; k < R32(blk + 4); k++, op += sz)
        for (uint32_t i = 0; i < R32(op + 8) && npool < 4096; i++) {
            uint32_t hi = R32(op + 20 + 8 * i), t = hi >> 24;
            if (hi >> 31 || (t != 17 && t != 1 && t != 2 && t != 3 && t != 22))
                pool[npool++] = R64(op + 16 + 8 * i) & (hi >> 31 ? -1ll : 0xffffffffffffffll);
        }
}

static uint8_t drop[20000];
static int fill;
static int unreached(int id) {
    uint32_t b = scripts_a + (uint32_t)id * 308 + 152, sz = (uint32_t)port_op_size_t(HP(b));
    int n = 0;
    for (uint32_t k = 0; fastscr_eligible(HP(b)) && k < R32(b + 4); k++)
        n += !seen[(R32(b) + k * sz - OPS) >> 3];
    return n < 150 ? n : 150;
}
static void drops(uint32_t ops, uint32_t sz, int n) { /* leaves out most of what is not on the way to one unreached operation */
    static int todo[20000], st[256], part[256], end_of[20000];
    int nt = 0, d = 0;
    memset(drop, 0, (size_t)n);
    for (int k = 0; k < n; k++)
        if (!seen[(ops + (uint32_t)k * sz - OPS) >> 3])
            todo[nt++] = k;
    if (!nt || (!fill && !rn(3)))
        return;
    int u = todo[rn((uint32_t)nt)];
#define CD(k) (R32(ops + (uint32_t)(k) * sz) & 0x0fffffff)
#define OPENS(c) ((c) == 4 || (c) == 6 || (c) == 7 || (c) == 11 || (c) == 12)
    for (int k = 0; k < n; k++) {
        if (OPENS(CD(k)))
            st[d++] = k;
        else if (CD(k) == 3 && d)
            end_of[st[--d]] = k;
    }
    int bare = fill ? (int)rn(4) : (int)rn(2); /* nearly nothing in front of u */
    d = 0;
    for (int k = 0; k < u; k++) {
        if (bare && CD(k) != 5 && !OPENS(CD(k)))
            drop[k] = CD(k) < 30 || CD(k) < 2100 || rn(2);
        if (OPENS(CD(k))) {
            if (end_of[k] < u) { /* not around u */
                if (bare || rn(10) < 7)
                    memset(drop + k, 1, (size_t)(end_of[k] - k + 1));
                k = end_of[k];
            } else
                part[d++] = k;
        } else if (CD(k) == 5) { /* u is in this part or a later one */
            memset(drop + part[d - 1] + 1, 1, (size_t)(k - part[d - 1]));
        }
    }
}
static uint32_t thin(int id) {
    uint32_t from = scripts_a + (uint32_t)id * 308 + 152, to = scripts_a + (uint32_t)n_scripts * 308 + 152;
    uint32_t sz = (uint32_t)port_op_size_t(HP(from)), op = R32(from), o = (ops_p + 15) & ~15u, keep = rn(3) * 25;
    int n = 0;
    thin_blk = to;
    thin_ops = op;
    memcpy(HP(to), HP(from), 156);
    W32(to, o);
    HP(to)[8] = HP(to)[10] = HP(to)[11] = 0;
    drops(op, sz, (int)R32(from + 4));
    for (uint32_t k = 0; k < R32(from + 4); k++, op += sz) {
        uint32_t c = R32(op) & 0x0fffffff;
        if (drop[k])
            continue;
        int cond = (c >= 30 && c <= 33) || c == 132 || (c >= 540 && c < 550) || (c >= 560 && c < 570) || c == 1507 ||
                   (R32(op) != c && c >= 30);
        if (cond && rn(100) >= keep)
            continue;
        memcpy(HP(o), HP(op), sz);
        W32(o + 4, 0);
        W32(o + (opwidth_on ? 12 : 144), -1);
        thin_of[n++] = (int)k;
        o += sz;
    }
    W32(to + 4, n);
    if (o > OPS + OPSSZ) { printf("ops memory\n"); exit(1); }
    return n ? to : from;
}

/* ---- compare ---- */
#define BASIC_SZ 31544u
static uint8_t *s_arn, *e_arn;
static uint8_t s_bas[BASIC_SZ], e_bas[BASIC_SZ];
typedef struct {
    int how, res;
    uint8_t fl[2];
    uint32_t idx, cur, seed, arn;
    uint64_t fk;
    __typeof__(st) s;
} outcome;
static outcome run_one(uint32_t blk, int depth, int np, const int64_t *p, uint64_t fseed) {
    outcome o;
    memset(&o, 0, sizeof(o));
    memset(&st, 0, sizeof(st));
    cur_sp = STK + STKSZ - 256;
    scra_p = SCRA + 64;
    fk = fseed;
    int nn = np;
    fastscr_host_reset();
    arm_skip = 0;
    if (armmode && pass)
        guest_call(arm_reset - IMG, 0, 0, 0, 0, 0);
    eng_insn = fs_insn = fs_engops = 0;
    running = 1;
    o.how = setjmp(jb);
    if (!o.how)
        o.res = h_run_aux(HP(blk), 5, depth, &nn, p, 0);
    running = 0;
    o.fl[0] = HP(w_flags + 1)[0];
    o.fl[1] = HP(w_flags + 2)[0];
    o.idx = R32(w_flags + 12);
    o.cur = R32(v_curop);
    o.seed = R32(v_seed);
    o.arn = arn_p;
    o.fk = fk;
    o.s = st;
    return o;
}
static unsigned n_case, n_full, n_cut, n_skip, n_bad;
static unsigned long long n_ops, n_insn;
static struct { int code; unsigned n; } flt[64];
static void compare(const char *mod, int id, int round, const outcome *a, const outcome *b, uint32_t used) {
    char why[200] = "";
    if (a->how != b->how) snprintf(why, sizeof(why), "ends differently: engine %d fastscr %d (%s, opcode %d)", a->how, b->how, fault_op ? fault_op : "", fault_code);
    else if (a->s.ops != b->s.ops || a->s.trace != b->s.trace) snprintf(why, sizeof(why), "order of operations (%u, %u)", a->s.ops, b->s.ops);
    else if (a->res != b->res) snprintf(why, sizeof(why), "result %d %d", a->res, b->res);
    else if (a->seed != b->seed) snprintf(why, sizeof(why), "random seed");
    else if (a->fk != b->fk || a->s.fakes != b->s.fakes) snprintf(why, sizeof(why), "operands of an engine operation");
    else if (a->s.errs != b->s.errs || a->s.screens != b->s.screens) snprintf(why, sizeof(why), "messages %u %u, %u %u", a->s.errs, b->s.errs, a->s.screens, b->s.screens);
    else if (a->arn != b->arn) snprintf(why, sizeof(why), "allocations");
    else if (!a->how && a->s.lines != b->s.lines) snprintf(why, sizeof(why), "'At' lines %u %u", a->s.lines, b->s.lines);
    else if (!a->how && (memcmp(a->fl, b->fl, 2) || a->idx != b->idx || a->cur != b->cur))
        snprintf(why, sizeof(why), "chain %d %d error %d %d index %u %u opcode %u %u", a->fl[0], b->fl[0], a->fl[1], b->fl[1], a->idx, b->idx, a->cur, b->cur);
    else if (memcmp(e_bas, HP(w_basic), BASIC_SZ)) {
        uint32_t i = 0;
        while (e_bas[i] == HP(w_basic)[i]) i++;
        snprintf(why, sizeof(why), "basic_game + 0x%x", i);
    } else if (memcmp(e_arn, HP(ARN), used)) {
        uint32_t i = 0;
        while (e_arn[i] == HP(ARN)[i]) i++;
        snprintf(why, sizeof(why), "world + 0x%x (party 0 at 0x%x, troops 0x%x)", i, w_party[0] - ARN, w_troops - ARN);
    }
    if (why[0] && n_bad++ < 25)
        printf("DIFF %s script %d %s round %d: %s\n", mod, id, names[id], round, why);
}

/* forms: operation + flags + kinds of its parameters */
static struct {
    uint64_t key;
    int hit;
} form[1 << 16];
static int nform, hform;
static void add_form(uint32_t op, int hit) {
    uint64_t key = R32(op) + 1ull;
    for (uint32_t i = 0; i < R32(op + 8); i++) {
        uint32_t hi = R32(op + 20 + 8 * i), t = hi >> 31 ? 127 : hi >> 24;
        key = key * 1000003 + (t == 17 || t == 1 || t == 2 || t == 127 ? t : t ? 5 : 3);
    }
    uint32_t h = (uint32_t)(key * 0x9e3779b97f4a7c15ull >> 48);
    while (form[h].key && form[h].key != key)
        h = (h + 1) & 65535;
    nform += !form[h].key;
    form[h].key = key;
    hform += hit && !form[h].hit;
    form[h].hit |= hit;
}

static float med[2][100000];
static unsigned nmed;
static int cmpf(const void *a, const void *b) {
    float x = *(const float *)a, y = *(const float *)b;
    return (x > y) - (x < y);
}
int main(int argc, char **argv) {
    if (argc < 6) {
        printf("fastscr_test <libMBExpMobile.so> <rounds> <seed> <mode 0-2> <module dir>...\n");
        return 2;
    }
    const int rounds = atoi(argv[2]), mode = atoi(argv[4]);
    const uint64_t seed0 = strtoull(argv[3], NULL, 10);
    setvbuf(stdout, NULL, _IOLBF, 0);
    opwidth_on = mode > 0;
    vmode = mode == 2;
    load_so(argv[1]);
    map(STK, STKSZ);
    map(ARN, ARNSZ);
    map(OPS, OPSSZ);
    map(SCRA, SCRASZ);
    s_arn = malloc(ARNSZ);
    e_arn = malloc(ARNSZ);
    W32(SCRA, 0x1234abcd);
    emu_trap = on_trap;
    uint32_t want, sum = fastscr_code_sum(HP(IMG), &want);
    if (sum != want) {
        printf("fastscr.c expects other engine code: CODE_SUM %08x, here %08x\n", want, sum);
        return 1;
    }
    emu_import = on_import;
    trap_at(0x1ad8c0, T_LOOP);
    trap_at(0x1ad760, T_LOCALS);
    trap_at(0x1ad754, T_RUNAUX);
    trap_at(0x155834, T_OPDISP);
    trap_at(0x21ada0, T_LINE);
    trap_at(0x24f4d4, T_SCREEN);
    trap_at(0x20dff4, T_CHARP);
    trap_at(0x2131cc, T_RGLERR);
    static const uint32_t ret[] = { 0x76c44, 0x20ddf0, 0x20df1c, 0x20e318 };
    for (unsigned i = 0; i < 4; i++)
        W32(IMG + ret[i], 0xE12FFF1E);
    if (opwidth_on) {
        for (unsigned i = 0; i < sizeof(owp) / sizeof(owp[0]); i++) {
            if (R32(IMG + owp[i].off) != owp[i].was) { printf("opwidth word %x\n", owp[i].off); return 1; }
            W32(IMG + owp[i].off, owp[i].now);
        }
        trap_at(0x1ae3a8, T_PARSE);
    }
    /* the log object: its vtable's print function returns at once */
    uint32_t vt = SCRA + 16, lg = symv("rgl_log");
    W32(lg, vt);
    W32(vt + 16, IMG + 0x76c44);
    v_game = symv("cur_game");
    w_basic = symv("basic_game");
    w_smgr = symv("script_manager");
    w_flags = symv("current_block_no") + 4;
    v_seed = symv("vc_rand_seed");
    v_curop = symv("current_opcode");
    v_mission = symv("cur_mission");
    v_items = symv("item_kinds");
    v_nitems = symv("num_item_kinds");
    v_pt = symv("party_templates");
    v_npt = symv("num_party_templates");
    uint8_t *ad[] = { HP(v_game), HP(w_basic), HP(w_smgr), HP(w_flags), HP(v_seed), HP(v_curop), HP(v_mission), HP(v_items),
                      HP(v_nitems), HP(v_pt), HP(v_npt) };
    void *fn[] = { h_run_op, h_run_aux, h_ensure, h_parse, h_error, h_at };
    fastscr_host_setup(ad, fn, mode == 2);
    armmode = mode >= 3;
    if (armmode) {
        static const char *const nm[] = { ARM_IMPORTS };
        for (unsigned i = 0; i < sizeof(nm) / sizeof(nm[0]); i++)
            snprintf(imp[ARMIMP + i], 64, "%s", nm[i]);
        map(0x70000000u, 0x200000);
        FILE *f = fopen(mode == 3 ? ARM_FILE_3 : ARM_FILE_4, "rb");
        if (!f || !fread(HP(0x70000000u), 1, 0x100000, f)) { printf("no ARM build\n"); return 1; }
        fclose(f);
        arm_hook = mode == 3 ? ARM_HOOK_3 : ARM_HOOK_4;
        arm_reset = mode == 3 ? ARM_RESET_3 : ARM_RESET_4;
        uint32_t t = SCRA + 0x1000;
        static const uint32_t fo[] = { 0x1ae708, 0x1ad754, 0x1bdff4, 0x1ae3a8, 0x1553fc };
        for (unsigned i = 0; i < sizeof(ad) / sizeof(ad[0]); i++)
            W32(t + 4 * i, (uintptr_t)ad[i]);
        for (unsigned i = 0; i < 5; i++)
            W32(t + 64 + 4 * i, IMG + fo[i]);
        W32(t + 64 + 20, 0xffff1000u + 4 * (ARMIMP + ARM_IMP_AT));
        cur_sp = STK + STKSZ - 256;
        guest_call((mode == 3 ? ARM_SETUP_3 : ARM_SETUP_4) - IMG, t, t + 64, 0, 0, 0);
    }
    int bad_total = 0;
    unsigned long long c0 = 0, c1 = 0, cf = 0, co = 0, ce = 0;
    unsigned long long ti0 = 0, ti1 = 0, tf = 0, te = 0, to = 0;
    for (int m = 5; m < argc; m++) {
        const char *mod = strrchr(argv[m], '/') ? strrchr(argv[m], '/') + 1 : argv[m];
        load_module(argv[m]);
        rs = seed0 * 1000003 + (uint64_t)m;
        npool = 0;
        arn_top = arn_p = ARN + ARNSZ;
        n_case = n_full = n_cut = n_skip = n_bad = 0;
        n_ops = n_insn = 0;
        memset(flt, 0, sizeof(flt));
        world();
        arn_top = arn_p;
        cur_sp = STK + STKSZ - 256;
        for (int i = 0; !opwidth_on && i < n_scripts; i++)
            h_parse(HP(scripts_a + (uint32_t)i * 308 + 152));
        clock_t t0 = clock();
        int elig = 0, eops = 0, inc = 0;
        quiet = 0;
        /* the last round goes for the operations not reached so far, one or more runs for each */
        for (int r = 0; r < rounds + (mode != 4); r++) {
            for (int id = 0; id < n_scripts; id++) for (int rep = r < rounds ? 1 : 2 * unreached(id); rep > 0; rep--) {
                if (r == rounds && !(rep & 7) && !unreached(id))
                    break;
                uint32_t blk = scripts_a + (uint32_t)id * 308 + 152;
                constants(blk);
                thin_blk = 0;
                fill = r == rounds;
                if (((r & 1) || r == rounds) && mode != 4)
                    blk = thin(id);
                fk_false = rn(3) ? rn(2) * 3 : 30;
                fk_quiet = rn(2);
                if (!rn(4)) {
                    arn_p = arn_top;
                    world();
                    arn_top = arn_p;
                }
                if (!opwidth_on && !HP(blk)[8]) { /* its messages come once: not in the first of the two runs */
                    cur_sp = STK + STKSZ - 256;
                    h_parse(HP(blk));
                }
                vary();
                int64_t par[16];
                int np = (int)rn(8);
                if (np > 0 && !rn(12)) np = 0;
                for (int i = 0; i < 16; i++)
                    par[i] = rn(4) ? (int64_t)rn(20) : rval();
                uint64_t fseed = (uint64_t)rnd() << 31 ^ rnd();
                uint32_t used = arn_p - ARN, arn0 = arn_p;
                int depth = rn(30) ? 0 : 250 + (int)rn(6);
                memcpy(s_arn, HP(ARN), used);
                memcpy(s_bas, HP(w_basic), BASIC_SZ);
                uint32_t seed = R32(v_seed), fl = R32(w_flags);
                limit = fill ? 500 : r % 16 >= 14 ? 20000 : 1500;
                pass = 0;
                fault_op = NULL;
                outcome a = run_one(blk, depth, np, par, fseed);
                n_case++;
                if (a.how == 1) {
                    n_skip++;
                    for (int i = 0; i < 64; i++)
                        if (!flt[i].n || flt[i].code == fault_code) {
                            flt[i].code = fault_code;
                            flt[i].n++;
                            break;
                        }
                } else {
                    n_ops += a.s.ops;
                    n_insn += eng_insn;
                    n_full += !a.how;
                    n_cut += a.how == 2;
                }
                uint32_t used2 = arn_p - ARN;
                if (arn_p > arn_top)
                    arn_top = arn_p;
                memcpy(e_arn, HP(ARN), used2);
                memcpy(e_bas, HP(w_basic), BASIC_SZ);
                memcpy(HP(ARN), s_arn, used);
                memset(HP(ARN) + used, 0, used2 - used);
                memcpy(HP(w_basic), s_bas, BASIC_SZ);
                W32(v_seed, seed);
                W32(w_flags, fl);
                arn_p = arn0;
                if (a.how == 1)
                    continue;
                if (mode == 2) { /* undone and run again: allocations and the count of operations differ */
                    limit = 1u << 30;
                    if (a.how)
                        limit = 0;
                }
                if (limit) {
                    pass = 1;
                    uint64_t i0 = eng_insn;
                    if (mode == 4)
                        limit = a.how ? 0 : 1u << 30;
                    if (!limit)
                        goto next;
                    outcome b = run_one(blk, depth, np, par, fseed);
                    if (mode == 4 && r) { /* the first round decides and parses */
                        if (a.s.ops > 4 && nmed < 100000 && a.s.ops > fs_engops)
                            med[0][nmed] = (float)(i0 - (eng_insn - fs_insn)) / (float)(a.s.ops - fs_engops),
                            med[1][nmed++] = (float)fs_insn / (float)(a.s.ops - fs_engops);
                        const char *show = getenv("FS_SHOW"); /* names of scripts to list, with a comma behind each */
                        char key[80];
                        snprintf(key, sizeof(key), "%s,", names[id]);
                        if (show && strstr(show, key))
                            printf("%s: %u operations (%llu by the engine): engine %llu instructions, fastscr %llu of %llu\n",
                                   names[id], a.s.ops, (unsigned long long)fs_engops, (unsigned long long)i0,
                                   (unsigned long long)fs_insn, (unsigned long long)eng_insn);
                        if ((double)i0 / a.s.ops < 600 && (double)fs_insn / a.s.ops < 150)
                            c0 += i0, c1 += eng_insn, cf += fs_insn, co += a.s.ops, ce += fs_engops;
                        ti0 += i0, ti1 += eng_insn, tf += fs_insn, te += fs_engops, to += a.s.ops;
                    }
                    if (mode == 4)
                        b.s.ops = a.s.ops, b.s.trace = a.s.trace;
                    pass = 0;
                    if (arn_p > arn_top)
                        arn_top = arn_p;
                    if (mode == 2) {
                        b.s = a.s;
                        b.arn = a.arn;
                        b.fk = a.fk;
                        b.idx = a.idx, b.cur = a.cur;
                        used2 = 0;
                    }
                    compare(mod, id, r, &a, &b, used2);
                    if (arn_p > ARN + ARNSZ / 2) {
                        npool = 0;
                        arn_p = arn_top;
                        world();
                        arn_top = arn_p;
                    }
                }
            next:
                quiet = 1;
            }
        }
        int touched = 0, tc = 0, nc = 0;
        for (int id = 0; id < n_scripts; id++) {
            uint32_t b = scripts_a + (uint32_t)id * 308 + 152;
            int e = fastscr_eligible(HP(b));
            elig += e;
            for (uint32_t k = 0; k < R32(b + 4); k++) {
                uint32_t op = R32(b) + k * (uint32_t)port_op_size_t(HP(b));
                int c, t = seen[(op - OPS) >> 3];
                fastscr_op_info(HP(op), &c);
                eops += e;
                inc += e && c;
                if (e) {
                    nc += c;
                    if (c)
                        add_form(op, t);
                    tc += c && t;
                    touched += t;
                }
            }
        }
        printf("%-10s mode %d: %d/%d scripts eligible, %d of %d operations in them, %d in C; %u runs: %u to the end, %u cut at the "
               "limit, %u not possible here; %llu operations; operations of eligible scripts reached %d, in C %d of %d; engine %.0f "
               "instructions per operation; DIFFERENCES %u; %.0f s\n",
               mod, mode, elig, n_scripts, eops, total_ops, inc, n_case, n_full, n_cut, n_skip, n_ops, touched, tc, nc,
               (double)n_insn / (double)(n_ops ? n_ops : 1), n_bad, (double)(clock() - t0) / CLOCKS_PER_SEC);
        for (int i = 0; i < 64 && flt[i].n; i++)
            printf("   not possible: opcode %d x%u\n", flt[i].code, flt[i].n);
        bad_total += (int)n_bad;
    }
    printf("forms of operations run in C (operation, flags, kinds of parameters): %d of %d reached\n", hform, nform);
    if (mode == 4) { /* the median run: one with unknown party ids is all hash probing, on both sides */
        qsort(med[0], nmed, 4, cmpf);
        qsort(med[1], nmed, 4, cmpf);
        printf("instructions per operation that runs in C, median run: engine %.1f, fastscr.c %.1f\n", med[0][nmed / 2],
               med[1][nmed / 2]);
        printf("the same over all runs without much of that (%llu operations): engine %.1f, fastscr.c %.1f\n", co,
               (double)(c0 - (c1 - cf)) / (double)(co - ce), (double)cf / (double)(co - ce));
    }
    if (mode == 4)
        printf("instructions: %llu operations, engine alone %.1f each; with fastscr.c %.1f each (%.1f in fastscr.c for each of the "
               "%.1f%% it runs itself, where the engine takes %.1f)\n",
               to, (double)ti0 / (double)to, (double)ti1 / (double)to, (double)tf / (double)(to - te),
               100.0 * (double)(to - te) / (double)to, (double)(ti0 - (ti1 - tf)) / (double)(to - te));
    if (mode == 2) {
        unsigned n, b, s;
        fastscr_verify_counts(&n, &b, &s);
        printf("verify mode: %u runs compared by fastscr.c itself, %u mismatches, %u not comparable\n", n, b, s);
        bad_total += (int)b;
    }
#ifdef EMU_PROF
    extern uint32_t emu_prof[16384];
    for (int i = 0; i < 16384; i++)
        if (emu_prof[i])
            printf("prof %x %u\n", i * 4, emu_prof[i]);
#endif
    printf(bad_total ? "FAILED: %d\n" : "OK %d differences\n", bad_total);
    return bad_total != 0;
}
