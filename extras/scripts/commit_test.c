/* Host test of source/commitfast.h against the engine's rglOpenGL_effect::CommitChanges (commit_test.sh): the same random
 * changes to the values, tables and programs go through both; after every commit the uniforms of a GL model fed by each
 * must be the same, and so must the engine's tables. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "fastscr_host/armemu.h"
#define IMG 0x98000000u
#define STACK 0x20000000u
#define W 0x30000000u
#define HP(a) ((uint8_t *)(uintptr_t)(uint32_t)(a))
#define R32(a) (*(const uint32_t *)(uintptr_t)(uint32_t)(a))
#define W32(a, v) (*(uint32_t *)(uintptr_t)(uint32_t)(a) = (uint32_t)(v))
#define PA(a) ((const void *)(uintptr_t)(uint32_t)(a))
#define COMMIT 0x1e35a8u
#define GC (IMG + 0x4509b8u)

static char imp[900][96];
static int nimp;
static uint32_t import(const char *n) {
    for (int i = 0; i < nimp; i++)
        if (!strcmp(imp[i], n))
            return 0xffff1000u + 4 * (uint32_t)i;
    snprintf(imp[nimp], 96, "%s", n);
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
        if (p[0] == 1) memcpy(HP(IMG + p[2]), d + p[1], p[4]);
        if (p[0] == 2) dyn = p[2];
    }
    uint32_t D[64] = { 0 };
    for (uint32_t *q = (uint32_t *)HP(IMG + dyn); q[0]; q += 2)
        if (q[0] < 64) D[q[0]] = q[1];
    for (int t = 0; t < 2; t++) {
        uint32_t a = t ? D[23] : D[17], sz = t ? D[2] : D[18];
        for (uint32_t i = 0; i < sz; i += 8) {
            uint32_t o = IMG + R32(IMG + a + i), inf = R32(IMG + a + i + 4), s = IMG + D[6] + 16 * (inf >> 8);
            if ((inf & 255) == 23) { W32(o, R32(o) + IMG); continue; }
            uint32_t v = *(uint16_t *)HP(s + 14) ? IMG + R32(s + 4) : import((char *)HP(IMG + D[5] + R32(s)));
            W32(o, (inf & 255) == 2 ? v + R32(o) : v);
        }
    }
    free(d);
}

/* ---- the GL model: what each location of each program holds ---- */
enum { PROGS = 40, LOCS = 64, WORDS = 32 * 16 };
typedef struct { uint8_t kind; int count; uint32_t w[WORDS]; } uni;
static uni gl[2][PROGS][LOCS];
static int side; /* 0: the engine alone, 1: the list */
static unsigned sends[2], lookups[2];
static uint32_t cur_prog;
static uint32_t rnd_state = 1;
static uint32_t rnd(void) { rnd_state ^= rnd_state << 13; rnd_state ^= rnd_state >> 17; rnd_state ^= rnd_state << 5; return rnd_state; }
static uint8_t has[PROGS][48]; /* is the value in the program? */
static void gl_set(unsigned kind, int32_t loc, int32_t count, const uint32_t *v) {
    if (loc < 0x1000 || loc >= 0x1000 + LOCS) { printf("bad location %d kind %u\n", loc, kind); exit(1); }
    static const int unit[5] = { 1, 1, 1, 4, 16 };
    if (count < 0 || count * unit[kind] > WORDS) { printf("bad count %d kind %u side %d\n", count, kind, side); exit(1); }
    uni *u = &gl[side][cur_prog][loc - 0x1000];
    u->kind = (uint8_t)(kind + 1), u->count = count;
    memcpy(u->w, v, (size_t)count * unit[kind] * 4);
    sends[side]++;
}
static int on_import(cpu_t *c, int n) {
    const char *f = imp[n];
    if (!strcmp(f, "glGetUniformLocation")) {
        lookups[side]++;
        uint32_t i = c->r[1] - 0x5000; /* the name field is the number of the value */
        if (i >= 48 || c->r[0] != cur_prog) { printf("lookup of %x in %u\n", c->r[1], c->r[0]); exit(1); }
        c->r[0] = has[cur_prog][i] ? 0x1000 + i : 0xffffffffu;
    } else if (!strcmp(f, "glUniform1i") || !strcmp(f, "glUniform1f"))
        gl_set(f[9] == '1' && f[10] == 'f', (int32_t)c->r[0], 1, &c->r[1]);
    else if (!strcmp(f, "glUniform1iv")) gl_set(2, (int32_t)c->r[0], (int32_t)c->r[1], PA(c->r[2]));
    else if (!strcmp(f, "glUniform4fv")) gl_set(3, (int32_t)c->r[0], (int32_t)c->r[1], PA(c->r[2]));
    else if (!strcmp(f, "glUniformMatrix4fv")) gl_set(4, (int32_t)c->r[0], (int32_t)c->r[1], PA(c->r[3]));
    else { printf("import %s\n", f); exit(1); }
    return 0;
}
static void engine(uint32_t eff) {
    cpu_t c;
    memset(&c, 0, sizeof(c));
    c.r[0] = eff, c.r[13] = STACK + 0xff000, c.r[14] = EMU_RET, c.r[15] = IMG + COMMIT;
    emu_run(&c);
    if (c.why != CPU_DONE) { printf("emulator stopped: why %d at %x\n", c.why, c.bad_pc - IMG); exit(1); }
}
static int fast = 1;
#define CU_FAST() fast
#define CU_ENGINE(eff) engine(eff)
#define CU_SEND(kind, loc, count, words) gl_set(kind, loc, count, words)
#ifdef SMALL
#define CU_MEM 700
#endif
#include "commitfast.h"

/* two worlds for the tables (the engine writes them), one for the values */
#define EFFS 10
#define EFF(s, i) (W + 0x100000u * (uint32_t)(s) + 0x100u * (uint32_t)(i))
#define TAB(s, i) (W + 0x100000u * (uint32_t)(s) + 0x10000u + 0x2000u * (uint32_t)(i))
#define VAL (W + 0x400000u)
static void reset_table(int e, int v) {
    for (int s = 0; s < 2; s++)
        for (uint32_t i = 0; i < 48; i++)
            W32(TAB(s, e) + 0x198 + 192 * (uint32_t)v + 4 * i, -2);
}
int main(int c, char **a) {
    int rounds = c > 2 ? atoi(a[2]) : 200000;
    rnd_state = c > 3 ? (uint32_t)atoi(a[3]) * 7919u + 1 : 1;
    load_so(a[1]);
    map(STACK, 0x100000);
    map(W, 0x800000);
    emu_import = on_import;
    cu_gc = GC;
    for (int p = 0; p < PROGS; p++)
        for (int i = 0; i < 48; i++)
            has[p][i] = rnd() % 3 == 0;
    for (uint32_t i = 0; i < 0x40000; i += 4)
        W32(VAL + i, rnd());
    for (uint32_t i = 0; i < 48; i++) {
        uint32_t r = GC + cu_def[i].rec;
        memset(HP(r), 0, 28);
        W32(r, 0x5000 + i);
    }
    for (int e = 0; e < EFFS; e++)
        for (int v = 0; v < 4; v++)
            reset_table(e, v);
    unsigned bad = 0, list = 0;
    for (int n = 0; n < rounds && bad < 5; n++) {
        for (uint32_t m = rnd() % 6; m; m--) {
            uint32_t i = rnd() % 48, r = GC + cu_def[i].rec, k = cu_def[i].kind, ptr = r + (k == CU_1IV ? 8 : 16);
            if (k == CU_1I) W32(r + 4, rnd() % 5);
            else if (k == CU_1F) W32(r + 12, rnd() % 5 * 0x3f000000u);
            else switch (rnd() % 8) {
            case 0: W32(ptr, rnd() % 6 ? VAL + (rnd() % 0x3000) * 4 : 0); break;
            case 1: W32(r + 20, rnd() % 5 ? 1 + rnd() % 4 : rnd() % 32); break;
            default: if (R32(ptr)) W32(R32(ptr) + 4 * (rnd() % 16), rnd() % 9); /* the content, in place */
            }
        }
        int e = rnd() % 3 ? (int)(rnd() % 3) : (int)(rnd() % EFFS), v = rnd() % 4;
        if (rnd() % 4000 == 0) { /* the techniques are made again: a new link has no values */
            reset_table(e, v);
            for (int s = 0; s < 2; s++)
                memset(gl[s][e * 4 + v], 0, sizeof(gl[s][0]));
            cu_forget();
        }
        fast = rnd() % 500 != 0;
        cur_prog = (uint32_t)(e * 4 + v);
        for (int s = 0; s < 2; s++) {
            W32(EFF(s, e) + 0x48, TAB(s, e));
            W32(EFF(s, e) + 0x4c, v);
            W32(EFF(s, e) + 0x50, cur_prog);
        }
        side = 0;
        if (cur_prog) engine(EFF(0, e));
        side = 1;
        if (cur_prog) list += (unsigned)cu_commit(EFF(1, e));
        for (int i = 0; i < 48; i++) {
            const uni *x = &gl[0][cur_prog][i], *y = &gl[1][cur_prog][i];
            uint32_t at = 0x198 + 192 * (uint32_t)v + 4 * (uint32_t)i;
            if (memcmp(x, y, sizeof(*x)) || R32(TAB(0, e) + at) != R32(TAB(1, e) + at)) {
                printf("round %d program %u value %d: kind %u/%u count %d/%d word %x/%x table %d/%d\n", n, cur_prog, i, x->kind, y->kind, x->count,
                       y->count, x->w[0], y->w[0], (int)R32(TAB(0, e) + at), (int)R32(TAB(1, e) + at));
                bad++;
                break;
            }
        }
    }
    printf("%d commits, %u from the list, sent %u by the engine and %u here, wrong %u\n", rounds, list, sends[0], sends[1], bad);
    return bad != 0;
}
