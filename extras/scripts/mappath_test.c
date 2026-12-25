/* source/mappath.c against the engine's own rglManifold::get_path_bwn_faces 0x1c2860 (run by the emulator of
 * fastscr_host), on the map of a module.
 *   mappath_test <libMBExpMobile.so> <map.txt> [searches] [seed]
 * The faces are made as the engine makes them (rglManifold::recompute 0xe34fc, compute_weight 0x31239c). Every search:
 * the same answer, length, faces, points and number of steps, except the steps of a search that cannot succeed. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include "armemu.h"
#include "mappath.h"
#include "mappath_host.h"
#define IMG 0x10000000u
#define HP(a) ((uint8_t *)(uintptr_t)(uint32_t)(a))
#define R32(a) (*(uint32_t *)HP(a))
#define W32(a, v) (*(uint32_t *)HP(a) = (uint32_t)(v))
#define RF(a) (*(float *)HP(a))
#define STACK 0x20000000u
#define W 0x30000000u
#define WSZ 0x4000000u
static uint64_t rs;
static uint32_t rn(uint32_t n) {
    rs = rs * 6364136223846793005ull + 1442695040888963407ull;
    return (uint32_t)(rs >> 33) % n;
}
static char imp[900][96];
static int nimp;
static uint32_t import(const char *n) {
    for (int i = 0; i < nimp; i++)
        if (!strcmp(imp[i], n)) return 0xffff1000u + 4 * (uint32_t)i;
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
static uint8_t *slurp(const char *p, long *n) {
    FILE *f = fopen(p, "rb");
    if (!f) { perror(p); exit(1); }
    fseek(f, 0, SEEK_END);
    *n = ftell(f);
    rewind(f);
    uint8_t *d = calloc(1, (size_t)*n + 1);
    if (fread(d, 1, (size_t)*n, f) != (size_t)*n) exit(1);
    fclose(f);
    return d;
}
static uint32_t fn_path;
static void load_so(const char *path) {
    long n;
    uint8_t *d = slurp(path, &n);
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
    uint32_t cnt = R32(IMG + D[4] + 4);
    for (uint32_t i = 0; i < cnt; i++) {
        uint32_t s = IMG + D[6] + 16 * i;
        if (!strcmp((char *)HP(IMG + D[5] + R32(s)), "_ZN11rglManifold18get_path_bwn_facesEiiPiP7rglVec3RiS3_RKfRKiS7_RKb")) fn_path = IMG + R32(s + 4);
    }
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
static uint32_t bump = W;
static uint32_t alloc(uint32_t n) {
    uint32_t a = bump;
    bump += (n + 15) & ~15u;
    if (bump > W + WSZ) { printf("world full\n"); exit(1); }
    return a;
}
static int on_trap(cpu_t *c, int n, uint32_t *in) { (void)c, (void)n, (void)in; return 2; }
static int on_import(cpu_t *c, int n) {
    const char *f = imp[n];
    uint32_t a = c->r[0];
    if (!strcmp(f, "malloc")) c->r[0] = alloc(a);
    else if (!strcmp(f, "free")) ;
    else if (!strcmp(f, "memmove") || !strcmp(f, "memcpy") || !strcmp(f, "__aeabi_memmove") || !strcmp(f, "__aeabi_memcpy")) memmove(HP(a), HP(c->r[1]), c->r[2]);
    else if (!strcmp(f, "sqrtf")) {
        float x;
        memcpy(&x, &a, 4);
        x = sqrtf(x);
        memcpy(&c->r[0], &x, 4);
    } else { printf("import %s\n", f); return 1; }
    return 0;
}

/* ---- the map ---- */
#define SF 136u
static uint32_t mf, faces, edges, nf, nv;
static float *vx;
static uint32_t F(uint32_t i) { return faces + i * SF; }
static void make_map(const char *path) {
    long n;
    char *s = (char *)slurp(path, &n), *p = s;
    nv = (uint32_t)strtol(p, &p, 10);
    vx = malloc(nv * 12);
    for (uint32_t i = 0; i < 3 * nv; i++) vx[i] = strtof(p, &p);
    nf = (uint32_t)strtol(p, &p, 10);
    faces = alloc(nf * SF);
    edges = alloc(nf * 3 * 36);
    uint32_t ne = 0;
    int (*at)[32] = malloc(nv * sizeof(*at)), *cnt = calloc(nv, sizeof(int));
    for (uint32_t i = 0; i < nf; i++) {
        uint32_t f = F(i);
        W32(f + 36, strtol(p, &p, 10)), W32(f + 104, strtol(p, &p, 10)), W32(f, strtol(p, &p, 10));
        if (R32(f) != 3) { printf("face %u has %u corners\n", i, R32(f)); exit(1); }
        for (uint32_t k = 0; k < 3; k++) W32(f + 4 + 4 * k, strtol(p, &p, 10));
    }
    for (uint32_t i = 0; i < nf; i++)
        for (uint32_t k = 0; k < 3; k++) { /* recompute's edges: shared when the other face runs along it the other way */
            uint32_t a = R32(F(i) + 4 + 4 * k), b = R32(F(i) + 4 + 4 * ((k + 1) % 3));
            int hit = 0;
            for (int j = 0; j < cnt[a]; j++) {
                uint32_t e = edges + 36 * (uint32_t)at[a][j];
                if (R32(e + 16) == b || R32(e + 12) != b) continue;
                W32(F(i) + 20 + 4 * k, at[a][j]);
                W32(e + 8, i);
                W32(e, R32(e) + 1 >= 3 ? 2 : R32(e) + 1);
                hit = 1;
            }
            if (hit) continue;
            uint32_t e = edges + 36 * ne;
            W32(e + 12, a), W32(e + 16, b), W32(e + 4, i), W32(e + 8, -1), W32(e, 1);
            if (cnt[b] <= 31) at[b][cnt[b]++] = (int)ne;
            W32(F(i) + 20 + 4 * k, ne);
            ne++;
        }
    for (uint32_t i = 0; i < nf; i++) {
        uint32_t f = F(i);
        for (uint32_t k = 0; k < 3; k++) {
            uint32_t e = edges + 36 * R32(f + 20 + 4 * k);
            W32(f + 40 + 4 * k, R32(e + 4) == i ? R32(e + 8) : R32(e + 4));
        }
        for (uint32_t c = 0; c < 3; c++) {
            float t = 0;
            for (uint32_t k = 0; k < 3; k++) t = vx[3 * R32(f + 4 + 4 * k) + c] + t;
            RF(f + 116 + 4 * c) = 1.0f / 3.0f * t;
        }
        RF(f + 128) = 1;
    }
    for (uint32_t e = 0; e < ne; e++)
        for (uint32_t c = 0; c < 3; c++) {
            const float *a = vx + 3 * R32(edges + 36 * e + 12), *b = vx + 3 * R32(edges + 36 * e + 16);
            RF(edges + 36 * e + 20 + 4 * c) = (a[c] + b[c]) * 0.5f;
        }
    for (uint32_t i = 0; i < nf; i++)
        for (uint32_t k = 0; k < 3; k++) { /* compute_weight(face, k, 7, 0, 1) */
            int m = (int)R32(F(i) + 40 + 4 * k);
            if (m == -1) continue;
            uint32_t a = R32(F(i) + 36) & 7, b = R32(F((uint32_t)m) + 36) & 7;
            float w = 1e9f;
            if (a != 1 && b != 1 && (a == 0) == (b == 0)) {
                float x = RF(F(i) + 116) - RF(F((uint32_t)m) + 116), y = RF(F(i) + 120) - RF(F((uint32_t)m) + 120), z = RF(F(i) + 124) - RF(F((uint32_t)m) + 124);
                w = sqrtf(x * x + y * y + z * z);
            }
            RF(F(i) + 56 + 4 * k) = w;
        }
    mf = alloc(88);
    W32(mf + 12, faces), W32(mf + 16, faces + nf * SF), W32(mf + 20, faces + nf * SF), W32(mf + 24, edges), W32(mf + 28, edges + 36 * ne);
    free(at), free(cnt), free(s);
}

/* ---- one search by the engine ---- */
static uint32_t o_face, o_pt, o_len, o_steps, o_zero, o_pl;
static uint64_t insn;
static uint32_t engine(uint32_t a, uint32_t b, int player) {
    cpu_t c;
    memset(&c, 0, sizeof(c));
    uint32_t sp = STACK + 0xff000;
    W32(sp, o_pt), W32(sp + 4, o_len), W32(sp + 8, o_steps), W32(sp + 12, 0), W32(sp + 16, o_zero), W32(sp + 20, o_zero), W32(sp + 24, o_pl);
    *HP(o_pl) = (uint8_t)player;
    c.r[0] = mf, c.r[1] = a, c.r[2] = b, c.r[3] = o_face, c.r[13] = sp, c.r[14] = EMU_RET, c.r[15] = fn_path;
    emu_run(&c);
    insn += c.icount;
    if (c.why != CPU_DONE) {
        printf("emulator stopped: why %d at %x addr %x\n", c.why, c.bad_pc - IMG, c.bad_addr);
        exit(1);
    }
    return c.r[0];
}
static int land_near(uint32_t i, int r) { /* some steps away over anything */
    for (; r > 0; r--) {
        int m = (int)R32(F(i) + 40 + 4 * rn(3));
        if (m >= 0) i = (uint32_t)m;
    }
    return (int)i;
}
int main(int ac, char **av) {
    int n = ac > 3 ? atoi(av[3]) : 300, bad = 0, no = 0, left = 0, far = 0;
    rs = ac > 4 ? (uint64_t)atoll(av[4]) : 1;
    emu_trap = on_trap, emu_import = on_import;
    map(W, WSZ), map(STACK, 0x100000);
    load_so(av[1]);
    make_map(av[2]);
    o_face = alloc(4096), o_pt = alloc(16384), o_len = alloc(16), o_steps = alloc(16), o_zero = alloc(16), o_pl = alloc(16);
    if (!mappath_ready(mf)) { printf("%s: left to the engine\n", av[2]); return 1; }
    static int face[1024];
    static float pt[4096];
    uint64_t steps = 0, steps_no = 0;
    unsigned most = 0;
    double t_mine = 0;
    for (int i = 0; i < n; i++) {
        uint32_t a, b;
        do a = rn(nf); while (rn(20) && ((R32(F(a) + 36) & 7) < 2)); /* parties stand on land */
        b = rn(4) ? rn(nf) : (uint32_t)land_near(a, (int)rn(300));
        if (rn(8)) while ((R32(F(b) + 36) & 7) < 2) b = rn(nf);
        int pl = !rn(6);
        uint32_t r = engine(a, b, pl), len = R32(o_len), st = R32(o_steps);
        int l2 = -7, s2 = -7;
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        int q = mappath_find(mf, (int)a, (int)b, pl, face, pt, &l2, &s2);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        t_mine += (double)(t1.tv_sec - t0.tv_sec) * 1e3 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
        if (q < 0) { left++; if (a != b) printf("search %d: %u -> %u left to the engine\n", i, a, b); continue; }
        int reach = mappath_reaches((int)a, (int)b);
        if ((uint32_t)q != r || (uint32_t)l2 != len || (reach && (uint32_t)s2 != st) || memcmp(face, HP(o_face), len * 4) ||
            memcmp(pt, HP(o_pt), len * 16)) {
            if (bad++ < 5) printf("DIFFERENT %d: %u -> %u player %d: engine %u length %u steps %u, here %d %d %d\n", i, a, b, pl, r, len, st, q, l2, s2);
            continue;
        }
        if (!reach) no++, steps_no += st;
        else steps += st, far += st > 5000;
        if (st > most) most = st;
    }
    printf("%s: %u faces, %d searches, %d different; %d cannot succeed (%llu faces looked at by the engine each), %d left to the engine; the others %llu, "
           "%d over 5000, most %u; %.2f ms each here\n", av[2], nf, n, bad, no, (unsigned long long)(no ? steps_no / (unsigned)no : 0), left,
           (unsigned long long)(n - no - left > 0 ? steps / (unsigned)(n - no - left) : 0), far, most, t_mine / n);
    return bad != 0;
}
