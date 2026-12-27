/* source/mapents.c against the engine's own rglScene::tick 0x201654 (run by the emulator of fastscr_host).
 *   mapents_test <libMBExpMobile.so> [ticks] [seed] [entities]
 * Two copies of one random scene: the engine ticks the first, mapents.c the second, both get the same changes between
 * the ticks. After each tick the memory of the two must be equal (the cell lists as sets: their order may differ), the
 * calls to everything outside (particle systems, skeletons, made-up body and entity classes) must be the same ones in
 * the same order with the same arguments, and the cell lists must be whole.
 * In every second world entities with nothing to do may rest (mapents_rest): then what is changed on an entity without
 * its "frame changed" mark gets the port's own mark, and calls that only move a body to where it is are not compared.
 * In every third world the scene is a mission's (mission_ents_tick against the engine with replot_h of perfgame2.c): there
 * the order inside the cells' lists must be the engine's too, and the last entity is deleted and made again at once. */
#include <math.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "armemu.h"
#include "mapents.h"
#include "mapents_host.h"
#define IMG 0x10000000u
#define HP(a) ((uint8_t *)(uintptr_t)(uint32_t)(a))
#define R32(a) (*(uint32_t *)HP(a))
#define W32(a, v) (*(uint32_t *)HP(a) = (uint32_t)(v))
#define RF(a) (*(float *)HP(a))
#define STACK 0x20000000u
#define SCRA 0x20100000u /* mapents.c's buffer, stack guard */
#define W 0x30000000u    /* the world */
#define WSZ 0x400000u
#define NMAX 700

static uint64_t rs;
static uint32_t rnd(void) {
    rs = rs * 6364136223846793005ull + 1442695040888963407ull;
    return (uint32_t)(rs >> 33);
}
static uint32_t rn(uint32_t n) { return rnd() % n; }
static float rf(float a, float b) { return a + (b - a) * (float)(rnd() & 0xffffff) / 16777216.0f; }

static struct { char name[96]; uint32_t v; } *sym;
static int nsym;
static char imp[900][96];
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
            const char *nm = (char *)HP(IMG + D[5] + R32(s));
            uint32_t v = *(uint16_t *)HP(s + 14) ? IMG + R32(s + 4) : !strcmp(nm, "__stack_chk_guard") ? SCRA : import(nm);
            W32(o, (inf & 255) == 2 ? v + R32(o) : v);
        }
    }
    free(d);
}

/* ---- running engine code ---- */
static jmp_buf jb;
static uint32_t cur_sp = STACK + 0xff000;
static uint64_t insn;
static uint32_t orig[16];
static uint64_t logh; /* what was called, in order */
static uint32_t logn;
static uint32_t heap;  /* bump allocator in the world: kept with it */
#define HEAP_AT (W + 0x10) /* where it is kept */
static uint32_t fake0; /* first of the made-up functions */
enum { K_TYPE, K_FRAME, K_MIN, K_MAX, K_PRE, K_TICK, K_REPLOT, K_CHILD, K_BMIN, K_BMAX, K_START, K_N };
static int restful; /* this world's entities may rest */
static int mission;
static uint32_t replot_model(uint32_t e);
#define MARK(e) (HP((e) + 0x123)[0] = 1)
static void lg(uint32_t a, uint32_t b, uint32_t c) {
    logh = (logh ^ a ^ (uint64_t)b << 20 ^ (uint64_t)c << 41) * 0x9e3779b97f4a7c15ull;
    logh ^= logh >> 31;
    logn++;
}
static void lgframe(uint32_t a, int all) { /* all 0: the engine leaves the fourth number of each row unset */
    for (uint32_t i = 0; i < 64; i += 4)
        if (all || (i & 12) != 12)
            lg(i, R32(a + i), 7);
}
uint32_t me_call(uint32_t fn, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    cpu_t c;
    memset(&c, 0, sizeof(c));
    uint32_t save = cur_sp;
    c.r[13] = (cur_sp - 64) & ~7u;
    c.r[0] = a0, c.r[1] = a1, c.r[2] = a2, c.r[3] = a3;
    c.r[14] = EMU_RET;
    c.r[15] = fn;
    cur_sp = c.r[13] - 4096;
    emu_run(&c);
    insn += c.icount;
    cur_sp = save;
    if (c.why != CPU_DONE) {
        printf("emulator stopped: why %d at %x insn %08x addr %x\n", c.why, c.bad_pc - IMG, emu_page[c.bad_pc >> 12] ? R32(c.bad_pc) : 0, c.bad_addr);
        longjmp(jb, 1);
    }
    return c.r[0];
}
void me_pld(uint32_t a) { (void)a; } /* a hint: any address is allowed */
static void trap_at(uint32_t off, int n) {
    orig[n] = R32(IMG + off);
    W32(IMG + off, EMU_UDF | (uint32_t)n);
}
static int on_trap(cpu_t *c, int n, uint32_t *in) { /* 0: rglParticle_system::tick, 1: rglSkeleton::tick, 2: return_render_target_material,
                                                   * 3: rglScene_map::relocate_body */
    *in = orig[n];
    if (n == 4) { /* rglStrategic_entity::re_plot_body */
        c->r[0] = mission ? replot_model(c->r[0]) : 1;
        c->r[15] = c->r[14];
        return 1;
    }
    lg(100 + (uint32_t)n, c->r[0], n == 0 ? R32(c->r[1]) : c->r[1]);
    if (n == 0) {
        lgframe(c->r[2], 0);
        /* its radius grows: the engine then sets the entity's */
        RF(c->r[0] + 424) += 0.25f * (float)(R32(c->r[0] + 0x400) & 7);
    } else if (n == 1) {
        lg(1, c->r[2], 0);
        lgframe(c->r[3], 1);
    }
    c->r[15] = c->r[14];
    return 1;
}
static int on_import(cpu_t *c, int n) {
    uint32_t a = c->r[0], k = (uint32_t)n - fake0;
    if (k < K_N) { /* functions of made-up classes; the object says what they answer */
        int body = k == K_TYPE || k == K_FRAME || k == K_MIN || k == K_MAX;
        if (k != K_BMIN && k != K_BMAX && !(body && restful)) /* the entity's box is asked for as often as it is put in the grid */
            lg(200 + k, a, k == K_PRE ? R32(c->r[1]) : k == K_TICK ? c->r[1] : 0);
        if (k == K_FRAME || k == K_CHILD) {
            if (!(body && restful))
                lgframe(c->r[1], 1);
            for (uint32_t i = 0; i < 3 && k == K_FRAME; i++) { /* box around the frame's origin */
                RF(a + 0x80 + 4 * i) = RF(c->r[1] + 48 + 4 * i) - 0.4f;
                RF(a + 0x90 + 4 * i) = RF(c->r[1] + 48 + 4 * i) + 0.4f;
            }
        }
        if (k == K_TICK) { /* moves its box */
            uint32_t h = R32(a + 0x2f0) = R32(a + 0x2f0) * 1103515245u + 12345u;
            RF(a + 0x9c) += (float)((int)(h >> 16 & 15) - 7) * 0.2f;
            RF(a + 0xac) = RF(a + 0x9c) + 1.5f;
        }
        c->r[0] = k == K_TYPE ? R32(a + 0xa0) : k == K_MIN ? a + 0x80 : k == K_MAX ? a + 0x90 : k == K_REPLOT ? R32(a + 0x2f4) : k == K_BMIN ? a + 0x9c :
                  k == K_BMAX ? a + 0xac : 0;
        return 0;
    }
    const char *f = imp[n];
    if (!strcmp(f, "malloc")) {
        c->r[0] = R32(HEAP_AT);
        W32(HEAP_AT, R32(HEAP_AT) + ((a + 15) & ~15u));
        if (R32(HEAP_AT) > W + WSZ) { printf("world full\n"); exit(1); }
    } else if (!strcmp(f, "memmove") || !strcmp(f, "memcpy") || !strcmp(f, "__aeabi_memmove") || !strcmp(f, "__aeabi_memcpy"))
        memmove(HP(a), HP(c->r[1]), c->r[2]);
    else if (!strcmp(f, "free"))
        ;
    else if (!strcmp(f, "sqrtf")) {
        float x;
        memcpy(&x, &a, 4);
        x = sqrtf(x);
        memcpy(&c->r[0], &x, 4);
    }
    else {
        printf("import %s\n", f);
        return 1;
    }
    return 0;
}

/* ---- the world ---- */
static uint32_t scene, cls_strat, cls_body[4], cls_fbody, cls_fent;
static uint32_t ent_pool[NMAX];
static int n_ent;
static int GX, GY;
static uint32_t alloc(uint32_t n) {
    uint32_t a = heap;
    heap += (n + 8 * rn(3) + 7) & ~7u;
    if (heap > W + WSZ - 0x80000) { printf("world full\n"); exit(1); }
    return a;
}
static void rnd_frame(uint32_t f, float sx, float sy, float sz) {
    float a = rf(-3.2f, 3.2f), c = cosf(a), s = sinf(a), m[16] = { c * sx, s * sx, 0, 0, -s * sy, c * sy, 0, 0, 0, 0, sz, 0, rf(-20, 60), rf(-20, 60), rf(0, 9), 1 };
    memcpy(HP(f), m, 64);
}
static uint32_t bodies[40000];
static int n_bodies;
static uint32_t make_body(int deep) {
    uint32_t k = rn(deep ? 4 : 6), b;
    if (k == 5) { /* composite */
        b = alloc(0x60);
        W32(b, cls_body[2]);
        uint32_t n = 1 + rn(3), l = alloc(16);
        for (uint32_t i = 0; i < n; i++)
            W32(l + 4 * i, make_body(1));
        W32(b + 0x44, l), W32(b + 0x48, n);
    } else if (k == 4) { /* made up: every call is logged */
        b = alloc(0xb0);
        W32(b, cls_fbody);
        W32(b + 0xa0, rn(5));
        for (int i = 0; i < 3; i++) RF(b + 0x80 + 4 * (uint32_t)i) = rf(-20, 60), RF(b + 0x90 + 4 * (uint32_t)i) = RF(b + 0x80 + 4 * (uint32_t)i) + 1;
    } else if (k < 2) { /* sphere */
        b = alloc(0x68);
        W32(b, cls_body[0]);
        for (uint32_t i = 0; i < 4; i++) RF(b + 0x44 + 4 * i) = rf(-1, 1), RF(b + 0x54 + 4 * i) = rf(-20, 60);
        RF(b + 0x64) = rf(0.1f, 3);
    } else { /* capsule */
        b = alloc(0x90);
        W32(b, cls_body[1]);
        for (uint32_t i = 0x44; i < 0x90; i += 4) RF(b + i) = rf(-1, 1);
        RF(b + 0x84) = rf(0.1f, 2);
    }
    if (R32(b) != cls_fbody && n_bodies < 40000) bodies[n_bodies++] = b;
    W32(b + 8, rn(3) ? 0 : (rn(2) ? 0x800000u : 0) | (rn(2) ? 0x40000u : 0) | rn(256)); /* flags */
    return b;
}
static uint32_t make_psys(void) {
    uint32_t p = alloc(0x410);
    for (uint32_t i = 0; i < 0x410; i += 4) W32(p + i, rnd());
    RF(p + 424) = rf(0, 3);
    W32(p + 0x198, rn(2) ? 0 : 1);          /* read by the scene's own clean-up */
    W32(p + 12, rnd()), W32(p + 16, rn(3) ? R32(p + 12) : rnd());
    return p;
}
static void vec(uint32_t at, uint32_t n, uint32_t (*mk)(void)) {
    uint32_t l = n ? alloc(4 * n) : rn(2) ? alloc(8) : 0;
    for (uint32_t i = 0; i < n; i++) W32(l + 4 * i, mk());
    W32(at, l), W32(at + 4, l + 4 * n), W32(at + 8, l + 4 * n);
}
static uint32_t make_mesh(void) {
    uint32_t m = alloc(0x200);
    for (uint32_t i = 0; i < 0x200; i += 4) W32(m + i, rnd());
    rnd_frame(m + 0x1bc, 1, 1, 1);
    vec(m + 0x198, rn(12) ? 0 : 1 + rn(2), make_psys);
    return m;
}
static uint32_t make_meta(void) {
    uint32_t m = alloc(0x78);
    W32(m + 0x74, rn(4));
    for (uint32_t k = 0; k < 4; k++) vec(m + 0x34 + 12 * k, rn(3), make_mesh);
    return m;
}
static uint32_t body0(void) { return make_body(1); }
static uint32_t make_ent(int i) {
    uint32_t e = alloc(0x300);
    for (uint32_t k = 0; k < 0x300; k += 4) W32(e + k, rnd()); /* what is not looked at must not matter */
    int fake = !rn(12);
    W32(e, fake ? cls_fent : cls_strat);
    W32(e + 4, scene), W32(e + 8, 1000 + i), W32(e + 0x14, 0);
    float s = rn(3) ? rf(0.1f, 3) : 1, t = rn(4) ? s : rf(0.2f, 2), u = rn(4) ? s : rf(0.2f, 2);
    RF(e + 0x12c) = s, RF(e + 0x130) = t, RF(e + 0x134) = u;
    rnd_frame(e + 0x58, s, t, u);
    memcpy(HP(e + 0x18), HP(e + 0x58), 64);
    W32(e + 0x98, rn(10) ? make_body(0) : 0);
    for (uint32_t k = 0; k < 4; k++) RF(e + 0x9c + 4 * k) = rf(-20, 60), RF(e + 0xac + 4 * k) = RF(e + 0x9c + 4 * k) + rf(0, 6);
    vec(e + 0xf4, rn(4) ? 0 : 1 + rn(2), make_meta);
    vec(e + 0x100, rn(5), make_mesh);
    vec(e + 0x10c, rn(15) ? 0 : 1 + rn(2), body0);
    RF(e + 0xf0) = rf(0, 2);
    HP(e + 0x121)[0] = !rn(3), HP(e + 0x122)[0] = !rn(3);
    W32(e + 0x13c, 0), W32(e + 0x14c, 0);
    W32(e + 0x178, rn(2)), W32(e + 0x290, rn(20) ? 0 : 0x1234), W32(e + 0x2a4, 0), W32(e + 0x2b4, rn(3)), W32(e + 0x2b8, rn(20) ? 0 : 0x77777770);
    if (!rn(10)) W32(e + 0x2a4, alloc(0x40));
    if (!rn(12)) { uint32_t c = alloc(0x20); W32(c, cls_fent); W32(e + 0x13c, c); }
    vec(e + 0x2a8, rn(12) ? 0 : 1 + rn(2), make_psys);
    W32(e + 0x2f4, rn(3));
    return e;
}
static void make_world(int n) {
    memset(HP(W), 0, WSZ);
    n_bodies = 0;
    heap = W + 0x100;
    scene = alloc(0x400);
    GX = 5 + (int)rn(30), GY = 5 + (int)rn(30);
    W32(scene + 8, GX), W32(scene + 12, GY);
    RF(scene + 0x10) = -10, RF(scene + 0x14) = -8, RF(scene + 0x20) = 50.0f / (float)GX, RF(scene + 0x24) = 48.0f / (float)GY;
    uint32_t col = alloc(4 * (uint32_t)GX);
    W32(scene + 0x28, col);
    for (int x = 0; x < GX; x++) W32(col + 4 * (uint32_t)x, alloc(36 * (uint32_t)GY));
    for (uint32_t k = 0x2c; k <= 0x3c; k += 16) /* rglPool: list of its pieces, +8 items in a piece, +0xc free ones */
        W32(scene + k, scene + k), W32(scene + k + 4, scene + k), W32(scene + k + 8, 64);
    n_ent = n;
    for (int i = 0; i < n; i++) ent_pool[i] = make_ent(i);
    for (int i = 0; i < n; i++)
        if (!rn(10)) W32(ent_pool[i] + 0x14c, ent_pool[rn((uint32_t)n)]); /* on another one */
    uint32_t v = alloc(4 * NMAX), p = alloc(4 * NMAX);
    int k = n * 3 / 4;
    for (int i = 0; i < k; i++) W32(p + 4 * (uint32_t)i, ent_pool[i]); /* new ones first */
    W32(scene + 0x90, v), W32(scene + 0x94, v), W32(scene + 0x98, v + 4 * NMAX);
    W32(scene + 0x9c, p), W32(scene + 0xa0, p + 4 * (uint32_t)k), W32(scene + 0xa4, p + 4 * NMAX);
    vec(scene + 0x334, rn(4), make_psys);
    W32(HEAP_AT, W + WSZ - 0x80000); /* malloc: the last 512 KB */
}
/* perfgame2.c replot_h: 0 when the entity's list already has just the cells of its box */
static int cell1(float v, float org, float size, int dim) {
    float s = (v - org) / size;
    return s != s ? -1 : s <= 0.0f ? 0 : s < (float)(dim - 1) ? (int)s + 1 : dim - 1;
}
static uint32_t replot_model(uint32_t e) {
    uint32_t node = R32(e + 0x14);
    if (R32(e + 0x2b8) || !node) return 1;
    int c[4], want, have = 0;
    for (uint32_t k = 0; k < 4; k++) c[k] = cell1(RF(e + (k < 2 ? 0x9c : 0xac) + 4 * (k & 1)), RF(scene + 0x10 + 4 * (k & 1)), RF(scene + 0x20 + 4 * (k & 1)), k & 1 ? GY : GX);
    if (c[0] < 0 || c[1] < 0 || c[2] < 0 || c[3] < 0 || c[0] > c[2] || c[1] > c[3]) return 1;
    want = (c[2] - c[0] + 1) * (c[3] - c[1] + 1);
    for (; node; node = R32(node)) {
        int x = (int)R32(node + 8), y = (int)R32(node + 12);
        if (x < c[0] || x > c[2] || y < c[1] || y > c[3] || R32(R32(node + 4) + 8) != e || ++have > want) return 1;
    }
    return have != want;
}
/* the last entity is deleted and a new one comes to its address: both copies the same way */
static void made_again(void) {
    uint32_t end = R32(scene + 0x94), e, l;
    if (end - R32(scene + 0x90) < 40 || R32(scene + 0x9c) != R32(scene + 0xa0)) return;
    e = R32(end - 4);
    if (R32(e) != cls_strat) return;
    for (l = R32(e + 0x14); l; l = R32(l)) { /* out of the grid; its nodes are not used again here */
        uint32_t g = R32(l + 4), nx = R32(g), pv = R32(g + 4);
        if (pv) W32(pv, nx);
        else W32(R32(R32(scene + 0x28) + 4 * R32(l + 8)) + 36 * R32(l + 12) + 0x20, nx);
        if (nx) W32(nx + 4, pv);
    }
    W32(e + 0x14, 0);
    for (uint32_t k = 0; k < 4; k++) RF(e + 0x9c + 4 * k) = rf(-20, 60), RF(e + 0xac + 4 * k) = RF(e + 0x9c + 4 * k) + rf(0, 6);
    memcpy(HP(e + 0x18), HP(R32(R32(scene + 0x90)) + 0x58), 64); /* the last frame is another one */
    HP(e + 0x121)[0] = HP(e + 0x122)[0] = HP(e + 0x123)[0] = 0;
    W32(scene + 0x94, end - 4);
    W32(R32(scene + 0xa0), e), W32(scene + 0xa0, R32(scene + 0xa0) + 4);
}
static int in_scene(uint32_t e) {
    for (int v = 0; v < 2; v++)
        for (uint32_t i = R32(scene + (v ? 0x9c : 0x90)); i < R32(scene + (v ? 0xa0 : 0x94)); i += 4)
            if (R32(i) == e) return 1;
    return 0;
}
/* the last entity of the list goes to the front for one tick, elsewhere on the map, then back to where it was: what the
 * port remembers of the list's end must not be used then */
static uint32_t mv_a, mv_b, mv_e[2];
static uint8_t mv_f[64];
static void there_and_back(int t) {
    uint32_t b = R32(scene + 0x90), end = R32(scene + 0x94);
    int st = t % 25;
    if (st == 10) {
        mv_a = 0;
        if (end - b < 40 || R32(R32(end - 4)) != cls_strat || R32(scene + 0x9c) != R32(scene + 0xa0)) return;
        mv_a = R32(end - 4), mv_b = R32(b), mv_e[0] = R32(mv_a + 0x9c), mv_e[1] = R32(mv_a + 0xac);
        memcpy(mv_f, HP(mv_a + 0x58), 64);
        W32(b, mv_a), W32(scene + 0x94, end - 4);
        RF(mv_a + 0x58 + 48) = rf(-20, 60), RF(mv_a + 0x9c) = rf(-20, 20), RF(mv_a + 0xac) = rf(20, 60);
        HP(mv_a + 0x121)[0] = 1;
    } else if (st == 11 && mv_a) {
        memcpy(HP(mv_a + 0x58), mv_f, 64);
        W32(mv_a + 0x9c, mv_e[0]), W32(mv_a + 0xac, mv_e[1]);
        HP(mv_a + 0x121)[0] = 1;
        W32(b, mv_b), W32(end, mv_a), W32(scene + 0x94, end + 4);
    }
}
/* what happens between two ticks; uses nothing that may differ between the two copies */
static void change(int t) {
    if (t % 25 == 10 || t % 25 == 11) {
        there_and_back(t);
        return;
    }
    if (mission && t % 25 >= 12 && t % 3 == 0) { /* quiet ticks between them: some must be at rest */
        made_again();
        return;
    }
    if (mission && t % 25 >= 12) return;
    uint32_t b = R32(scene + 0x90), n = (R32(scene + 0x94) - b) / 4;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t e = R32(b + 4 * i), k = rn(100), f = e + 0x58;
        if (k < 25) { /* moves on a little */
            RF(f + 48) += rf(-0.4f, 0.4f), RF(f + 52) += rf(-0.4f, 0.4f);
            HP(e + 0x121)[0] = 1;
        } else if (k < 28) {
            rnd_frame(f, RF(e + 0x12c), RF(e + 0x130), RF(e + 0x134));
            HP(e + 0x121)[0] = (uint8_t)rn(2);
            if (!rn(3)) RF(f + 12 + 16 * rn(4)) = rf(0, 1); /* the numbers nobody uses are copied too */
            MARK(e);
        } else if (k < 30) { /* the body changes, not the frame */
            uint32_t bd = R32(e + 0x98);
            if (bd && R32(bd) == cls_body[0]) RF(bd + 0x64) = rf(0.1f, 3), RF(bd + 0x24) -= rf(0, 2);
            MARK(e);
        } else if (k < 31)
            W32(e + 0x14c, rn(3) ? 0 : ent_pool[rn((uint32_t)n_ent)]), MARK(e);
        else if (k < 32)
            W32(e + 0x9c + 4 * rn(8), rn(4) ? 0x7fc00000 : 0x7f800000 | (rnd() & 0x80000000u)), W32(e + 0x98, rn(3) ? R32(e + 0x98) : 0), MARK(e);
        else if (k < 36)
            W32(e + 0x2b4, rn(3)), W32(e + 0x178, rn(2)), MARK(e); /* resting: "in use" is cleared some ticks later */
        else if (k < 37)
            W32(e + 0x290, rn(4) ? 0 : 0x5555), MARK(e);
        else if (k < 38) {
            float s = rn(2) ? 1 : rf(0.2f, 2);
            RF(e + 0x12c) = s, RF(e + 0x130) = s, RF(e + 0x134) = s;
            MARK(e);
        }
    }
    uint32_t g0 = R32(R32(IMG + 0x3d7dc4)), g1 = R32(R32(IMG + 0x3d7748) + 0xb8);
    if (!rn(40)) W32(R32(IMG + 0x3d7dc4), rn(2));
    if (!rn(40)) W32(R32(IMG + 0x3d7748) + 0xb8, rn(2));
    if (g0 != R32(R32(IMG + 0x3d7dc4)) || g1 != R32(R32(IMG + 0x3d7748) + 0xb8))
        for (int i = 0; i < n_ent; i++) MARK(ent_pool[i]);
    for (uint32_t t = rn(4) ? 0 : 1 + rn(4); t; t--) {
        n = (R32(scene + 0x94) - b) / 4;
        uint32_t k = rn(3), i = rn(n + 1);
        if (k == 0 && n > 5 && i < n) { /* taken out without being deleted: the ones behind move up */
            memmove(HP(b + 4 * i), HP(b + 4 * i + 4), 4 * (n - i - 1));
            W32(scene + 0x94, R32(scene + 0x94) - 4);
        } else { /* a new one, or one that was taken out: goes to the list of new ones, or straight in */
            uint32_t e = ent_pool[rn((uint32_t)n_ent)], at = k == 1 ? 0xa0 : 0x94;
            if (!in_scene(e) && n < NMAX - 8) W32(R32(scene + at), e), W32(scene + at, R32(scene + at) + 4);
        }
    }
    for (uint32_t i = R32(scene + 0x334); i < R32(scene + 0x338); i += 4)
        if (!rn(6)) W32(R32(i) + 0x198, rn(2));
}

/* ---- comparing ---- */
static uint8_t *wa, *wb; /* the two copies; the engine's globals with them */
static uint32_t ga[2], gb[2];
static void swap_in(uint8_t *w, uint32_t *g) {
    memcpy(HP(W), w, WSZ);
    W32(R32(IMG + 0x3d7dc4), g[0]), W32(R32(IMG + 0x3d7748) + 0xb8, g[1]);
}
static void swap_out(uint8_t *w, uint32_t *g) {
    memcpy(w, HP(W), WSZ);
    g[0] = R32(R32(IMG + 0x3d7dc4)), g[1] = R32(R32(IMG + 0x3d7748) + 0xb8);
}
#define CX 48
typedef struct { uint8_t c[NMAX][CX * CX / 8]; uint64_t order; } cover;
static cover ca, cb;
static const char *lists(cover *o) { /* cells per entity, from its own list; checks the cells' lists too */
    static uint32_t seen[NMAX];
    uint32_t total = 0, total2 = 0;
    memset(o, 0, sizeof(*o));
    for (int i = 0; i < n_ent; i++) {
        seen[i] = 0;
        for (uint32_t l = R32(ent_pool[i] + 0x14); l; l = R32(l)) {
            uint32_t g = R32(l + 4), x = R32(l + 8), y = R32(l + 12);
            if (x >= (uint32_t)GX || y >= (uint32_t)GY) return "cell outside";
            if (R32(g + 8) != ent_pool[i]) return "node of another entity";
            uint32_t head = R32(R32(scene + 0x28) + 4 * x) + 36 * y + 0x20;
            if (R32(g + 4) ? R32(R32(g + 4)) != g : R32(head) != g) return "broken link (previous)";
            if (R32(g) && R32(R32(g) + 4) != g) return "broken link (next)";
            if (o->c[i][(x * CX + y) >> 3] >> ((x * CX + y) & 7) & 1) return "cell twice";
            o->c[i][(x * CX + y) >> 3] |= (uint8_t)(1 << ((x * CX + y) & 7));
            total++;
            if (++seen[i] > CX * CX) return "endless list";
        }
    }
    for (int x = 0; x < GX; x++)
        for (int y = 0; y < GY; y++)
            for (uint32_t g = R32(R32(R32(scene + 0x28) + 4 * (uint32_t)x) + 36 * (uint32_t)y + 0x20); g; g = R32(g))
                if (o->order = (o->order ^ R32(g + 8) ^ (uint64_t)x << 40 ^ (uint64_t)y << 50) * 0x9e3779b97f4a7c15ull, ++total2 > 1000000) return "endless cell";
    return total == total2 ? 0 : "nodes missing";
}
static int hide(uint8_t *w) { /* what may differ: where the list nodes are, and the boxes' fourth numbers (never set: stack contents) */
    for (int i = 0; i < n_ent; i++) {
        uint8_t *e = w + (ent_pool[i] - W);
        memset(e + 0x14, 0, 4), memset(e + 0xa8, 0, 4), memset(e + 0xb8, 0, 4);
        if (restful) memset(e + 0x123, 0, 1), memset(e + 0x178, 0, 4), memset(e + 0x2b4, 0, 4);
    }
    for (int i = 0; i < n_bodies; i++) memset(w + (bodies[i] - W) + 0x30, 0, 4), memset(w + (bodies[i] - W) + 0x40, 0, 4);
    memset(w + (scene - W) + 0x2c, 0, 0x20 - 0);
    memset(w + 0x10, 0, 4);
    for (int x = 0; x < GX; x++) memset(w + (*(uint32_t *)(w + (R32(scene + 0x28) - W) + 4 * x) - W), 0, 36 * (size_t)GY);
    memset(w + WSZ - 0x80000, 0, 0x80000);
    return 0;
}
static uint64_t orig_tick(uint32_t s, uint32_t dt) {
    me_call(IMG + 0x201654, s, dt, 0, 0);
    return 0;
}

int main(int argc, char **argv) {
    static int ticks, n, bad; /* static: they live through longjmp */
    static uint64_t seed, i_eng, i_c, r0;
    ticks = argc > 2 ? atoi(argv[2]) : 400, n = argc > 4 ? atoi(argv[4]) : 0;
    seed = argc > 3 ? (uint64_t)atoll(argv[3]) : 1;
    if (argc < 2) { printf("mapents_test <libMBExpMobile.so> [ticks] [seed] [entities]\n"); return 2; }
    load_so(argv[1]);
    static const char *const kn[K_N] = { "@type", "@frame", "@min", "@max", "@pre", "@tick", "@replot", "@child", "@bmin", "@bmax", "@start" };
    fake0 = (import(kn[0]) - 0xffff1000u) / 4;
    for (int i = 1; i < K_N; i++) import(kn[i]);
    map(STACK, 0x100000);
    map(SCRA, 0x10000);
    map(W, WSZ);
    emu_trap = on_trap;
    emu_import = on_import;
    trap_at(0x1e6fa8, 0);
    trap_at(0x2096cc, 1);
    trap_at(0x1f6d60, 2);
    trap_at(0x122710, 3);
    trap_at(0x203f78, 4);
    cls_strat = symv("_ZTV19rglStrategic_entity") + 8;
    cls_body[0] = symv("_ZTV9rglSphere") + 8;
    cls_body[1] = symv("_ZTV10rglCapsule") + 8;
    cls_body[2] = symv("_ZTV17rglComposite_body") + 8;
#define FK(k) (0xffff1000u + 4 * (fake0 + (k)))
    cls_fbody = SCRA + 0x1000, cls_fent = SCRA + 0x1100;
    W32(cls_fbody + 8, FK(K_TYPE)), W32(cls_fbody + 36, FK(K_FRAME)), W32(cls_fbody + 44, FK(K_MIN)), W32(cls_fbody + 48, FK(K_MAX));
    W32(cls_fent + 16, FK(K_START)), W32(cls_fent + 32, FK(K_TICK)), W32(cls_fent + 36, FK(K_PRE)), W32(cls_fent + 52, FK(K_REPLOT)), W32(cls_fent + 72, FK(K_REPLOT));
    W32(cls_fent + 64, FK(K_BMAX)), W32(cls_fent + 68, FK(K_BMIN)), W32(cls_fent + 96, FK(K_CHILD));
    wa = malloc(WSZ), wb = malloc(WSZ);
    uint32_t tot[10] = { 0 };
    for (int t = 0, w = 0; t < ticks && bad < 5; t++) {
        if (t % 100 == 0) { /* a new world */
            rs = (seed * 1000003 + (uint64_t)w++) * 0x9e3779b97f4a7c15ull | 1;
            make_world(n ? n : 20 + (int)rn(w % 5 ? 120 : NMAX - 20));
            mapents_setup(symv("_ZTV19rglStrategic_entity"), SCRA + 0x100, 1 + (int)rn(8), 1 + (int)rn(5), 1 + (int)rn(4));
            ga[0] = ga[1] = gb[0] = gb[1] = 0;
            mission = w % 3 == 0;
            restful = mapents_rest = w & 1;
            if (mission) restful = 1;
            mapents_forget();
            memcpy(wa, HP(W), WSZ), memcpy(wb, HP(W), WSZ);
        }
        uint64_t la, lb;
        uint32_t na, nb;
        float dtf = rn(8) ? rf(0.001f, 0.1f) : 0;
        uint32_t dt, st[10];
        memcpy(&dt, &dtf, 4);
        r0 = rs;
        if (setjmp(jb)) { bad++; break; }
        swap_in(wa, ga);
        if (t % 100) change(t);
        logh = 1, logn = 0, insn = 0;
        me_call(IMG + 0x201654, scene, dt, 0, 0);
        la = logh, na = logn, i_eng += insn;
        const char *ea = lists(&ca);
        swap_out(wa, ga);
        rs = r0;
        swap_in(wb, gb);
        if (t % 100) change(t);
        logh = 1, logn = 0, insn = 0;
        (mission ? mission_ents_tick : mapents_tick)(scene, dt, orig_tick);
        lb = logh, nb = logn, i_c += insn;
        const char *eb = lists(&cb);
        swap_out(wb, gb);
        mapents_stats(st);
        for (int i = 0; i < 10; i++) tot[i] += st[i];
        if (ea) printf("tick %d: the engine's lists: %s\n", t, ea), bad++;
        if (eb) printf("tick %d: lists: %s\n", t, eb), bad++;
        if (la != lb) printf("tick %d: other calls (%u, engine %u)\n", t, nb, na), bad++;
        if (mission && ca.order != cb.order) printf("tick %d: another order inside the cells\n", t), bad++;
        for (int i = 0; i < n_ent && bad < 5; i++)
            if (memcmp(ca.c[i], cb.c[i], sizeof(ca.c[i]))) printf("tick %d: entity %d is in other cells\n", t, i), bad++;
        static uint8_t *xa, *xb;
        if (!xa) xa = malloc(WSZ), xb = malloc(WSZ);
        memcpy(xa, wa, WSZ), memcpy(xb, wb, WSZ);
        hide(xa), hide(xb);
        if (memcmp(xa, xb, WSZ))
            for (uint32_t i = 0, said = 0; i < WSZ && said < 4; i += 4)
                if (memcmp(xa + i, xb + i, 4)) {
                    const char *in = "?";
                    uint32_t off = 0;
                    for (int k = 0; k < n_ent; k++)
                        if (W + i >= ent_pool[k] && W + i < ent_pool[k] + 0x300) in = "entity", off = W + i - ent_pool[k];
                    printf("tick %d: memory %x (%s +%x): %08x, engine %08x\n", t, W + i, in, off, *(uint32_t *)(xb + i), *(uint32_t *)(xa + i));
                    said++, bad++;
                }
    }
    printf("mapents_test: %d ticks, %u entity ticks (%u by the engine's function, %u rested), %u boxes looked at, %u put in the grid again, engine's own ticks %u; %.1f / %.1f million "
           "instructions; %d failures\n", ticks, tot[0], tot[1], tot[9], tot[2], tot[3], tot[8], (double)i_eng / 1e6, (double)i_c / 1e6, bad);
    return bad != 0;
}
