/*
 * Host test: source/lazymesh.c compiled on Linux against c48_host/ (POSIX I/O, pthreads).
 * c48_test.sh runs it. What it checks:
 *  1. XXH3_128 of the three vectors streamed (the cache key written at evict) = XXH3_128 of their
 *     concatenation (what the one-pread reload checks), random sizes and splits, 0..64 KB.
 *  2. evict/reload round trip with one pread per mesh: 1 pread per mesh, every vector byte-identical,
 *     sizes and capacities as before; again with three preads (nolzone path).
 *  3. lazymesh_reevict with LZ_REEVICT_KEEP_LOD leaves the far LOD meshes resident.
 *  4. Hot list learned in one setup, saved by the commit call, read back in the next setup;
 *     prefetch worker + reloads in the same order (hits), reversed order (skips/waits), a budget
 *     smaller than one mesh, a site without a slot (last mission list), 30 random setups with card
 *     latency; data identical every time and no block left over (allocation counter).
 *  5. hash mismatch on the card: the mesh stays empty, the index is dropped.
 *  6. The qcache chunk size formula against newlib's request2size (libc.a _malloc_r:
 *     n + 11 < 23 ? 16 : (n + 11) & ~7).
 *  7. Meshes whose deferred gamma pass ran at their reload are re-evicted (lazy_rec gamma = 1)
 *     and come back with the pass applied exactly once; a mesh written after its reload stays; with
 *     nolzgamma they stay; also: far LOD meshes go when the keep flag is not given.
 *  8. Boot write-behind, two buffers and the writer thread (lz_wb): with the writer held, reloads come
 *     from both buffers without a pread, the periodic commit does not wait and covers nothing past
 *     the card, the next full buffer waits for the writer; an entry bigger than a buffer; the index
 *     covers everything after a few commit calls; a failed write on the writer with entries in both
 *     buffers: eviction stops, the index stays, both readable, the retry at boot done writes them in
 *     order, buffers freed, the writer ends; the exit path waits for the writer; a stress run (slow
 *     writer, a reader thread on random entries, the commit thread); no RAM for the second buffer
 *     (writes on the evicting thread). Buffer invariants checked at each step, no block left.
 *  9. Skin weights, morph keys, vertex groups. "c48_test.bin ext" runs 2-8 with meshes that have them
 *     (switch on; without the argument noskinout), and then: generate_skin_data gets the groups from
 *     the card (own entry, copy, copy of a copy, source evicted), is skipped for evicted and complete
 *     meshes, gets no pairs from a damaged cold part; same vectors with other groups: another entry; a
 *     damaged ext part and a wrong key count leave the mesh empty; weights or keys written after the
 *     reload keep it resident; skinout_chk's test; dropped LOD meshes.
 * 10. Shaded scene copies (both runs): copies with every mix of changed colour words are compacted; the
 *     vertex buffer sent from fill_buffers_hook equals the one made from the full copy (base resident or
 *     on the card), only once per dirty mark; the full copy comes back identical; not compacted: other
 *     data changed, skinned, merged materials, unknown base; no memory for the colours, the buffer or
 *     the full copy; ~rglMesh; re-eviction of the bases; no block left.
 */
#define _GNU_SOURCE /* pthread_timedjoin_np */
#include "c48_host/vita_stub.h"
#include <stdlib.h>

volatile uint32_t host_pread_calls;
static volatile int host_pread_delay_us;
static volatile long live_blocks; /* every block from the mock allocator still allocated */
static volatile long soft_blocks;

/* allocator mocks: a 16 B header holds the size */
static int host_malloc_fail; /* the nth next block fails; -1: all */
void *malloc_warband(size_t n) {
    if (host_malloc_fail < 0 || (host_malloc_fail && --host_malloc_fail == 0))
        return NULL;
    uint8_t *p = malloc(n + 16);
    if (!p)
        return NULL;
    *(size_t *)p = n;
    __sync_fetch_and_add(&live_blocks, 1);
    return p + 16;
}
void free_warband(void *q) {
    if (!q)
        return;
    __sync_fetch_and_sub(&live_blocks, 1);
    free((uint8_t *)q - 16);
}
void *realloc_warband(void *q, size_t n) {
    if (!q)
        return malloc_warband(n);
    uint8_t *p = realloc((uint8_t *)q - 16, n + 16);
    if (!p)
        return NULL;
    *(size_t *)p = n;
    return p + 16;
}
static volatile int host_soft_fail_wb; /* 8g: the next WB_SIZE block fails */
void *warband_alloc_soft(size_t n) {
    if (host_soft_fail_wb && n == (4u << 20)) {
        host_soft_fail_wb = 0;
        return NULL;
    }
    __sync_fetch_and_add(&soft_blocks, 1);
    return malloc_warband(n);
}
void *warband_shrink_soft(void *q, size_t n) {
    void *r = realloc_warband(q, n);
    return r ? r : q;
}
static size_t blk_size(void *q) {
    return *(size_t *)((uint8_t *)q - 16);
}

/* Vita threads */
static pthread_key_t tid_key;
static volatile int tid_next = 0x100;
SceUID sceKernelGetThreadId(void) {
    intptr_t v = (intptr_t)pthread_getspecific(tid_key);
    if (!v) {
        v = __sync_add_and_fetch(&tid_next, 1);
        pthread_setspecific(tid_key, (void *)v);
    }
    return (SceUID)v;
}
static struct {
    SceKernelThreadEntry e;
    const char *name;
    pthread_t t;
} thr[16];
static int nthr;
static __thread const char *thr_name; /* Vita thread name of this pthread (NULL: the test's own) */
SceUID sceKernelCreateThread(const char *name, SceKernelThreadEntry e, int prio, SceSize st, unsigned attr, int aff,
                             void *opt) {
    (void)prio; (void)st; (void)attr; (void)aff; (void)opt;
    if (nthr >= 16)
        return -1;
    thr[nthr].e = e;
    thr[nthr].name = name;
    return nthr++;
}
static void *thr_main(void *a) {
    int i = (int)(intptr_t)a;
    thr_name = thr[i].name;
    thr[i].e(0, NULL);
    return NULL;
}
int sceKernelStartThread(SceUID th, SceSize args, void *argp) {
    (void)args; (void)argp;
    return pthread_create(&thr[th].t, NULL, thr_main, (void *)(intptr_t)th) ? -1 : 0;
}
int sceKernelDeleteThread(SceUID th) {
    (void)th;
    return 0;
}
int sceKernelExitDeleteThread(int status) {
    (void)status;
    pthread_exit(NULL);
}
static sem_t sems[16];
static int nsem;
SceUID sceKernelCreateSema(const char *name, unsigned attr, int init, int max, void *opt) {
    (void)name; (void)attr; (void)max; (void)opt;
    if (nsem >= 16)
        return -1;
    sem_init(&sems[nsem], 0, init);
    return nsem++;
}
int sceKernelWaitSema(SceUID s, int n, unsigned *timeout) {
    (void)n; (void)timeout;
    return sem_wait(&sems[s]);
}
int sceKernelSignalSema(SceUID s, int n) {
    (void)n;
    return sem_post(&sems[s]);
}
int sceKernelDeleteSema(SceUID s) {
    return sem_destroy(&sems[s]);
}
/* the last thread created with this name */
static int thr_find(const char *name) {
    for (int i = nthr - 1; i >= 0; i--)
        if (thr[i].name && !strcmp(thr[i].name, name))
            return i;
    return -1;
}

/* the rest of the port that lazymesh.c links against */
#include <so_util/so_util.h>
#include "portlock.h"
#include "hitch.h"
so_module so_mod;
plk_t plk[PLK_N];
volatile uint32_t wd_tick;
volatile uint32_t hz_us[HZ_N], hz_n[HZ_N];
volatile int lp_win;
volatile int port_boot_done = 1; /* sections 2-7 run after boot (no write buffer); 8 sets it to 0 */
volatile int memgov_in_mission;
volatile uint32_t c87_bd_regs[3];
volatile uint32_t pg_mesh_render_n, pg_mesh_render_sk_n;
volatile int pg_in_sk;
static int flag_nolzone, flag_nolzpf, flag_nolodkeep;
int port_flag(const char *n) {
    if (!strcmp(n, "nolzone"))
        return flag_nolzone;
    if (!strcmp(n, "nolzpf"))
        return flag_nolzpf;
    if (!strcmp(n, "nolodkeep"))
        return flag_nolodkeep;
    return 0;
}
void wd_register(const char *t) { (void)t; }
const char *port_module(void) { return "Native"; }
void pg3_m2m_barrier(void) {}
uint32_t vgl_framecount; /* lazymesh.c reads vitaGL's frame counter */
void log_flush(unsigned ms) { (void)ms; }
size_t warband_read_mb(const char *p, size_t d) {
    (void)p;
    return d;
}
void lp_lazy_note(uint32_t b, int l, uint32_t us, uint32_t m, uint32_t p, uint32_t np, uint32_t h) {
    (void)b; (void)l; (void)us; (void)m; (void)p; (void)np; (void)h;
}
void lp_dtor_note(int t, uint32_t a, uint32_t b, uint32_t c) { (void)t; (void)a; (void)b; (void)c; }

/* card latency for the concurrency runs */
static int pread_slow(SceUID fd, void *b, SceSize n, SceOff off) {
    if (host_pread_delay_us)
        usleep(host_pread_delay_us);
    return sceIoPread(fd, b, n, off);
}
#define sceIoPread pread_slow
/* 8: pwrite count, an injected write failure; the writer thread (lz_wb) can be held before its write
 * and slowed down, and its writes are counted apart */
static volatile uint32_t host_pwrite_calls, host_wr_calls;
static volatile int host_pwrite_fail, host_wr_hold, host_wr_delay_us;
static int pwrite_count(SceUID fd, const void *b, SceSize n, SceOff off) {
    if (thr_name && !strcmp(thr_name, "lz_wb")) {
        while (host_wr_hold)
            usleep(200);
        if (host_wr_delay_us)
            usleep(host_wr_delay_us);
        __sync_fetch_and_add(&host_wr_calls, 1);
    }
    __sync_fetch_and_add(&host_pwrite_calls, 1);
    if (host_pwrite_fail)
        return -1;
    return sceIoPwrite(fd, b, n, off);
}
#define sceIoPwrite pwrite_count
/* rglMesh layout with 8 B pointers (the device's is 32-bit: base 0xA0, vectors 0x154/0x16C/0x184,
 * owner flags 0x190/0x191) */
#define LZ_HOST_LAYOUT
#define OFF_BASE  0xA0
#define OFF_VEC0  0x160
#define OFF_VEC1  0x178
#define OFF_VEC2  0x190
#define OFF_OWN_F 0x1B0
#define OFF_OWN_C 0x1B1
#define OFF_SKIN  0x240
#define OFF_GRP   0x258
#define OFF_IPO   0x280
#define OFF_IPON  0x290
#define OFF_MAT   0x138
#define OFF_STAGE 0x28
#define OFF_QUEUE 0x840
#define OFF_RECMESH 0x838
static inline const uint8_t *mat_shader(const uint8_t *mat) { return *(const uint8_t *const *)(mat + 0x150); }
#include "lazymesh.c"
#undef sceIoPread
#undef sceIoPwrite

/* a stand-in for rglMesh::remove_gamma_from_vertex_colors (corners, stride 72, colour at +60,
 * copied to +64; integer curve instead of powf, same shape: a pure function of the colour bytes) */
static uint32_t host_gamma_calls;
static void host_gamma(uint8_t *mesh) {
    host_gamma_calls++;
    if (!mesh[OFF_OWN_C])
        return;
    void **v = (void **)(mesh + vec_off[0]);
    uint8_t *b = v[0], *e = v[1];
    for (; b && b + 72 <= e; b += 72) {
        for (int k = 0; k < 4; k++)
            b[60 + k] = (uint8_t)((unsigned)b[60 + k] * b[60 + k] / 255u);
        memcpy(b + 64, b + 60, 4);
    }
}

/* ---------------------------------------------------------------------------------------------- */
static int fails;
#define CHECK(c, ...)                                                                                  \
    do {                                                                                               \
        if (!(c)) {                                                                                    \
            fails++;                                                                                   \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                                                \
            printf(__VA_ARGS__);                                                                       \
            printf("\n");                                                                              \
        }                                                                                              \
    } while (0)

static uint32_t rng = 12345;
static uint32_t rnd(void) {
    rng = rng * 1103515245u + 12345u;
    return rng >> 8;
}

#define NM 400
typedef struct {
    uint8_t m[0x2C0];
    uint8_t *orig[3];
    uint32_t sz[3];
    int lod;
    /* ext run: what the mesh was made with */
    uint8_t *skin;
    uint32_t skin_n, ng, nk;
    egroup *grp;
    ekey *key;
} tmesh;
static tmesh M[NM];
static int ext_run;

static uint8_t *rnd_block(uint32_t n) {
    uint8_t *d = malloc(n);
    for (uint32_t b = 0; b < n; b++)
        d[b] = (uint8_t)rnd();
    return d;
}
static void vec_of(evec *v, const uint8_t *d, uint32_t n) { /* a block of its own, like the engine's */
    v->b = n ? malloc_warband(n) : NULL;
    if (n)
        memcpy(v->b, d, n);
    v->e = v->c = n ? v->b + n : NULL;
}
static void vec_ref(evec *v, uint32_t n) { /* expected data */
    v->b = n ? rnd_block(n) : NULL;
    v->e = v->c = n ? v->b + n : NULL;
}
static void make_ext(tmesh *t, int i) {
    uint32_t nc = t->sz[0] / 72, nv = t->sz[1] / 24;
    if ((i % 3 == 0 && nc) || i % 29 == 1) { /* skinned; some with groups only */
        if (i % 29 != 1) {
            t->skin_n = nc * 20;
            t->skin = rnd_block(t->skin_n);
            vec_of((evec *)(t->m + OFF_SKIN), t->skin, t->skin_n);
        }
        t->ng = 1 + rnd() % 20;
        t->grp = calloc(t->ng, sizeof(egroup));
        egroup *g = calloc(t->ng, sizeof(egroup)); /* the outer array stays with the mesh: not counted */
        for (uint32_t k = 0; k < t->ng; k++) {
            t->grp[k].bone = g[k].bone = (int32_t)rnd();
            vec_ref(&t->grp[k].w, (k == 0 ? 1 : rnd() % 60) * 8);
            vec_of(&g[k].w, t->grp[k].w.b, evec_len(&t->grp[k].w));
        }
        evec *v = (evec *)(t->m + OFF_GRP);
        v->b = (uint8_t *)g;
        v->e = v->c = (uint8_t *)(g + t->ng);
    }
    if (i % 5 == 1) {
        t->nk = 1 + rnd() % 12;
        t->key = calloc(t->nk, sizeof(ekey));
        ekey *e = calloc(t->nk, sizeof(ekey));
        for (uint32_t k = 0; k < t->nk; k++) {
            vec_ref(&t->key[k].v[0], nv * 12);
            vec_ref(&t->key[k].v[1], i % 4 ? nc * 12 : 0);
            for (int j = 0; j < 2; j++)
                vec_of(&e[k].v[j], t->key[k].v[j].b, evec_len(&t->key[k].v[j]));
        }
        *(ekey **)(t->m + OFF_IPO) = e;
        *(uint32_t *)(t->m + OFF_IPON) = t->nk;
    }
}
static uint32_t keys_bytes(const tmesh *t) {
    uint32_t b = 0;
    for (uint32_t k = 0; k < t->nk; k++)
        b += evec_len(&t->key[k].v[0]) + evec_len(&t->key[k].v[1]);
    return b;
}
static uint32_t cold_bytes(const tmesh *t) {
    uint32_t b = t->ng ? 16 + 4 * t->ng : 0;
    for (uint32_t k = 0; k < t->ng; k++)
        b += evec_len(&t->grp[k].w);
    return b;
}
static uint32_t ext_bytes(const tmesh *t) {
    uint32_t kb = keys_bytes(t);
    return t->skin_n || kb || t->ng ? t->skin_n + kb + (kb ? t->nk * 8 : 0) + 16 : 0;
}
/* blocks of the weights and keys, and of pairs still in RAM (mesh not evicted) */
static long ext_blocks(const tmesh *t) {
    long b = t->skin_n != 0;
    for (uint32_t k = 0; k < t->nk; k++)
        b += (evec_len(&t->key[k].v[0]) != 0) + (evec_len(&t->key[k].v[1]) != 0);
    const egroup *g = (const egroup *)((const evec *)(t->m + OFF_GRP))->b;
    for (uint32_t k = 0; k < t->ng; k++)
        b += g[k].w.b != NULL;
    return b;
}
static int vec_same(const evec *v, const uint8_t *d, uint32_t n) {
    if (!n)
        return !v->b && !v->e && !v->c;
    return v->b && evec_len(v) == n && v->c == v->e && *(size_t *)(v->b - 16) == n && !memcmp(v->b, d, n);
}
static int ext_same(const tmesh *t) {
    int ok = vec_same((const evec *)(t->m + OFF_SKIN), t->skin, t->skin_n);
    const ekey *e = *(ekey *const *)(t->m + OFF_IPO);
    ok &= *(const uint32_t *)(t->m + OFF_IPON) == t->nk;
    for (uint32_t k = 0; ok && k < t->nk; k++)
        for (int j = 0; j < 2; j++)
            ok &= vec_same(&e[k].v[j], t->key[k].v[j].b, evec_len(&t->key[k].v[j]));
    const evec *gv = (const evec *)(t->m + OFF_GRP);
    ok &= evec_len(gv) == t->ng * sizeof(egroup);
    for (uint32_t k = 0; ok && k < t->ng; k++)
        ok &= ((const egroup *)gv->b)[k].bone == t->grp[k].bone;
    return ok;
}
/* nothing of the weights, keys and pairs in RAM */
static int ext_gone(const tmesh *t) {
    int ok = !((const evec *)(t->m + OFF_SKIN))->b;
    const ekey *e = *(ekey *const *)(t->m + OFF_IPO);
    for (uint32_t k = 0; k < t->nk; k++)
        ok &= !e[k].v[0].b && !e[k].v[1].b;
    const egroup *g = (const egroup *)((const evec *)(t->m + OFF_GRP))->b;
    for (uint32_t k = 0; k < t->ng; k++)
        ok &= !g[k].w.b && !g[k].w.e;
    return ok;
}

static void make_mesh(tmesh *t, int i) {
    memset(t, 0, sizeof(*t));
    t->m[OFF_OWN_F] = t->m[OFF_OWN_C] = 1;
    t->lod = (i % 7) == 3;
    uint32_t nc = rnd() % (i % 11 == 0 ? 3000 : 300);
    t->sz[0] = nc * 72;
    t->sz[1] = (rnd() % 400) * 24;
    t->sz[2] = (i % 13 == 5) ? 0 : (rnd() % 900) * 6;
    if (i % 17 == 2)
        t->sz[0] = 0; /* no corners: the vertex vector starts the buffer */
    if (i % 19 == 4)
        t->sz[0] = t->sz[1] = 0; /* faces only */
    if (!t->sz[0] && !t->sz[1] && !t->sz[2])
        t->sz[2] = 6;
    for (int k = 0; k < 3; k++) {
        void **v = (void **)(t->m + vec_off[k]);
        t->orig[k] = t->sz[k] ? malloc(t->sz[k]) : NULL;
        for (uint32_t b = 0; b < t->sz[k]; b++)
            t->orig[k][b] = (uint8_t)rnd();
        if (t->sz[k]) {
            uint8_t *d = malloc_warband(t->sz[k]);
            memcpy(d, t->orig[k], t->sz[k]);
            v[0] = d;
            v[1] = v[2] = d + t->sz[k];
        } else {
            v[0] = v[1] = v[2] = NULL;
        }
    }
    if (ext_run)
        make_ext(t, i);
}
static int resident(tmesh *t) {
    for (int k = 0; k < 3; k++)
        if (t->sz[k] && !*(void **)(t->m + vec_off[k]))
            return 0;
    return 1;
}
static int same(tmesh *t, const char *what, int i) {
    for (int k = 0; k < 3; k++) {
        void **v = (void **)(t->m + vec_off[k]);
        if (!t->sz[k]) {
            if (v[0] || v[1] || v[2]) {
                CHECK(0, "%s mesh %d vec %d not empty", what, i, k);
                return 0;
            }
            continue;
        }
        if (!v[0] || (uint8_t *)v[1] - (uint8_t *)v[0] != (long)t->sz[k] || v[2] != v[1] ||
            blk_size(v[0]) != t->sz[k] || memcmp(v[0], t->orig[k], t->sz[k])) {
            CHECK(0, "%s mesh %d vec %d differs (size %u)", what, i, k, t->sz[k]);
            return 0;
        }
    }
    if (!ext_same(t)) {
        CHECK(0, "%s mesh %d weights/keys/bones differ", what, i);
        return 0;
    }
    return 1;
}
static void need_all(int n, int reverse) {
    for (int j = 0; j < n; j++)
        lazymesh_need(M[reverse ? n - 1 - j : j].m);
}
static void wait_worker(void) {
    for (int i = 0; i < 5000 && pf_busy; i++)
        usleep(1000);
    CHECK(!pf_busy, "worker still busy");
}
static void reevict_all(void) {
    lazy_reevict_t o;
    lazymesh_reevict(&o, 0);
}
static int all_same(const char *what) {
    int ok = 1;
    for (int i = 0; i < NM; i++)
        ok &= same(&M[i], what, i);
    return ok;
}

/* ---- 8: boot write-behind helpers ---- */
static int idx_read(idx_hdr *ih) {
    memset(ih, 0, sizeof(*ih));
    int fd = open(INDEX_PATH, O_RDONLY);
    if (fd < 0)
        return 0;
    int ok = read(fd, ih, sizeof(*ih)) == (int)sizeof(*ih);
    close(fd);
    return ok;
}
static long file_size(void) {
    struct stat st;
    fstat(cache_fd, &st);
    return (long)st.st_size;
}
/* a made mesh becomes one with a corner vector of exactly c bytes (c % 72 == 0), no vertices or faces */
static void make_big(tmesh *t, uint32_t c) {
    if (ext_run) { /* its weights, keys and groups go (the arrays of the engine's side are left) */
        mesh_img im;
        img_get(t->m, &im, NULL);
        im.base = 0;
        if (im.ext) {
            evec three[3];
            for (int k = 0; k < 3; k++) {
                three[k] = *(evec *)(t->m + vec_off[k]);
                memset(t->m + vec_off[k], 0, sizeof(evec));
            }
            mesh_strip(t->m, &im);
            for (int k = 0; k < 3; k++)
                *(evec *)(t->m + vec_off[k]) = three[k];
        }
        memset(t->m + OFF_GRP, 0, sizeof(evec));
        memset(t->m + OFF_IPO, 0, 24);
        t->skin_n = t->ng = t->nk = 0;
    }
    for (int k = 0; k < 3; k++) {
        void **v = (void **)(t->m + vec_off[k]);
        if (v[0])
            free_warband(v[0]);
        free(t->orig[k]);
        t->orig[k] = NULL;
        t->sz[k] = 0;
        v[0] = v[1] = v[2] = NULL;
    }
    t->sz[0] = c;
    t->orig[0] = malloc(c);
    for (uint32_t b = 0; b < c; b++)
        t->orig[0][b] = (uint8_t)rnd();
    uint8_t *d = malloc_warband(c);
    memcpy(d, t->orig[0], c);
    void **v = (void **)(t->m + vec_off[0]);
    v[0] = d;
    v[1] = v[2] = d + c;
}
static uint32_t mesh_bytes(const tmesh *t) {
    return t->sz[0] + t->sz[1] + t->sz[2] + ext_bytes(t) + cold_bytes(t);
}
static long mesh_vecs(const tmesh *t, int n) {
    long b = 0;
    for (int i = 0; i < n; i++)
        for (int k = 0; k < 3; k++)
            b += t[i].sz[k] != 0;
    for (int i = 0; i < n; i++)
        b += ext_blocks(&t[i]);
    return b;
}
/* where the entry of a lazy mesh is now: 0 card, 1 the writer's buffer, 2 the filling buffer */
static int where(tmesh *t) {
    lazy_rec *r = find(t->m, 0);
    if (!r)
        return -1;
    uint32_t off = ents[r->ent].off;
    if (!wb_buf || off < wb_base)
        return 0;
    if (wb_fly && off >= wb_fly_base && off < wb_fly_base + wb_fly_len)
        return 1;
    return off >= wb_abase && off < wb_abase + wb_len ? 2 : -2;
}
/* the buffer invariants of the lazymesh.c header comment (test thread, nothing runs meanwhile) */
static int wb_inv(const char *what) {
    int ok = 1;
    if (!wb_buf)
        return 1;
    uint32_t abase = wb_base + (wb_fly ? wb_fly_len : 0);
    ok &= wb_abase == abase && cache_end == wb_abase + wb_len && wb_len <= WB_SIZE;
    ok &= !wb_fly || (wb_fly_base == wb_base && wb_fly_ent >= wb_ent0 && wb_fly_ent <= ent_n);
    ok &= !wb_fly || !wb_spare;
    ok &= file_size() <= (long)(wb_fly && wb_fly_st == WB_BUSY ? wb_abase : cache_end);
    for (int e = 0; e < ent_n; e++) {
        const cache_ent *c = &ents[e];
        uint32_t end = c->off + ent_hot(c) + ent_cold(c);
        if (e < wb_ent0)
            ok &= end <= wb_base;
        else if (wb_fly && e < wb_fly_ent)
            ok &= c->off >= wb_fly_base && end <= wb_fly_base + wb_fly_len;
        else
            ok &= c->off >= wb_abase && end <= wb_abase + wb_len;
    }
    CHECK(ok, "%s: buffer invariants (base %u abase %u len %u fly %p %u+%u ent0 %d fly_ent %d n %d end %u file %ld)",
          what, wb_base, wb_abase, wb_len, (void *)wb_fly, wb_fly_base, wb_fly_len, wb_ent0, wb_fly_ent, ent_n,
          cache_end, file_size());
    return ok;
}
/* a new boot phase (the write buffers are set up once per run) */
static void wb_phase(void) {
    wb_tried = wb_end_tried = wb_async_tried = 0;
    wb_quit = 0;
    lz_ready = 1;
    port_boot_done = 0;
}
/* commit calls (2 ms apart) until the index covers cache_end, at most n */
static int commit_all(int n) {
    idx_hdr ih;
    for (int i = 0; i < n; i++) {
        lazymesh_commit();
        if (idx_read(&ih) && ih.committed == cache_end && ih.n == (uint32_t)ent_n && !lz_dirty)
            return i + 1;
        usleep(2000);
    }
    return -1;
}
static int writer_gone(void) {
    int i = thr_find("lz_wb");
    if (i < 0)
        return 0;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 3;
    if (pthread_timedjoin_np(thr[i].t, NULL, &ts))
        return 0;
    thr[i].name = NULL;
    return 1;
}
/* a test thread that evicts t[0, n) or runs the exit path's commit */
static struct {
    tmesh *t;
    int n, final;
    volatile int done;
} ev_job;
static void *ev_thread(void *a) {
    (void)a;
    if (ev_job.final)
        lazymesh_commit_final(5000);
    else
        for (int i = 0; i < ev_job.n; i++)
            lazymesh_evict_ex(ev_job.t[i].m, 1, 0);
    __sync_synchronize();
    ev_job.done = 1;
    return NULL;
}
/* ---- 9: weights, keys, groups ---- */
static uint32_t gen_calls, gen_pairs_ok, gen_empty;
static const tmesh *gen_want;
static void host_gen(uint8_t *mesh) { /* stand-in for rglMesh::generate_skin_data: looks at the groups */
    const evec *v = (const evec *)(mesh + OFF_GRP);
    const egroup *g = (const egroup *)v->b;
    uint32_t n = evec_len(v) / sizeof(egroup), full = 0, ok = n == gen_want->ng;
    for (uint32_t k = 0; ok && k < n; k++) {
        const evec *w = &gen_want->grp[k].w;
        full += g[k].w.b != g[k].w.e;
        ok &= g[k].bone == gen_want->grp[k].bone && evec_len(&g[k].w) == evec_len(w) &&
              (!evec_len(w) || !memcmp(g[k].w.b, w->b, evec_len(w)));
    }
    gen_calls++;
    gen_pairs_ok += ok;
    gen_empty += !full;
}
/* a mesh that owns copies of src's vectors as the engine makes them, with one corner more than weights */
static void make_copy(tmesh *d, tmesh *src, uint8_t *base) {
    memset(d, 0, sizeof(*d));
    d->m[OFF_OWN_F] = d->m[OFF_OWN_C] = 1;
    *(uint8_t **)(d->m + OFF_BASE) = base;
    uint8_t *z = calloc(1, src->sz[0] + 72);
    vec_of((evec *)(d->m + OFF_VEC0), z, src->sz[0] + 72);
    vec_of((evec *)(d->m + OFF_SKIN), z, src->skin_n);
    free(z);
    egroup *g = calloc(src->ng, sizeof(egroup));
    for (uint32_t k = 0; k < src->ng; k++)
        g[k].bone = src->grp[k].bone;
    evec *v = (evec *)(d->m + OFF_GRP);
    v->b = (uint8_t *)g;
    v->e = v->c = (uint8_t *)(g + src->ng);
}
static int gen_run(uint8_t *mesh, const tmesh *want, uint32_t calls, uint32_t good, uint32_t empty) {
    evec before = *(evec *)(mesh + OFF_GRP);
    long lb = live_blocks;
    gen_calls = gen_pairs_ok = gen_empty = 0;
    gen_want = want;
    gen_skin_hook(mesh);
    int ok = gen_calls == calls && gen_pairs_ok == good && gen_empty == empty && live_blocks == lb &&
             !memcmp(&before, mesh + OFF_GRP, sizeof(before));
    for (uint32_t k = 0; k < want->ng; k++)
        ok &= !((egroup *)before.b)[k].w.b;
    return ok;
}
static int flip(uint32_t off) { /* one byte on the card */
    uint8_t x = 0;
    int ok = pread(cache_fd, &x, 1, off) == 1;
    x ^= 0x55;
    return ok && pwrite(cache_fd, &x, 1, off) == 1;
}
static void test_ext(void) {
    static tmesh X[12], C, D;
    long live0 = live_blocks;
    lazy_reevict_t o;
    memgov_in_mission = 1;
    gen_skin_orig = host_gen;
    make_mesh(&X[0], 6); /* 6: skinned, keyed; 3, 9...: skinned; 11: keyed */
    static const int kind[12] = { 6, 3, 9, 6, 11, 6, 6, 3, 6, 66, 11, 3 };
    for (int i = 0; i < 12; i++) {
        if (i)
            make_mesh(&X[i], kind[i]);
        while (kind[i] != 11 && (!X[i].skin_n || !X[i].ng))
            make_mesh(&X[i], kind[i]);
    }
    /* same vectors, weights and keys, other groups: X[1] and T */
    tmesh T = X[1];
    memset(T.m, 0, sizeof(T.m));
    T.m[OFF_OWN_F] = T.m[OFF_OWN_C] = 1;
    for (int k = 0; k < 3; k++)
        vec_of((evec *)(T.m + vec_off[k]), T.orig[k], T.sz[k]);
    vec_of((evec *)(T.m + OFF_SKIN), T.skin, T.skin_n);
    T.grp = calloc(T.ng, sizeof(egroup));
    egroup *tg = calloc(T.ng, sizeof(egroup));
    for (uint32_t k = 0; k < T.ng; k++) {
        T.grp[k].bone = tg[k].bone = X[1].grp[k].bone;
        vec_ref(&T.grp[k].w, evec_len(&X[1].grp[k].w));
        vec_of(&tg[k].w, T.grp[k].w.b, evec_len(&T.grp[k].w));
    }
    ((evec *)(T.m + OFF_GRP))->b = (uint8_t *)tg;
    ((evec *)(T.m + OFF_GRP))->e = ((evec *)(T.m + OFF_GRP))->c = (uint8_t *)(tg + T.ng);

    /* before the eviction (rglMesh::read): pairs in place, the engine's code runs as it is */
    gen_calls = gen_pairs_ok = 0;
    gen_want = &X[0];
    gen_skin_hook(X[0].m);
    CHECK(gen_calls == 1 && gen_pairs_ok == 1 && !xt_gen_n, "9a: at load: %u calls, %u ok", gen_calls, gen_pairs_ok);
    for (int i = 0; i < 12; i++)
        lazymesh_evict_ex(X[i].m, 1, 0);
    lazymesh_evict_ex(T.m, 1, 0);
    CHECK(live_blocks == live0, "9: %ld blocks after the eviction", live_blocks - live0);
    int e1 = find(X[1].m, 0)->ent, e2 = find(T.m, 0)->ent;
    CHECK(e1 != e2, "9b: two meshes with other groups share an entry");
    printf("9b. same vectors, other groups: %s\n", e1 != e2 ? "two entries" : "FAIL");

    uint32_t s0 = xt_gen_skip;
    int ok = gen_run(X[0].m, &X[0], 0, 0, 0); /* evicted: nothing to do */
    lazymesh_need(X[0].m);
    ok &= same(&X[0], "9c", 0) && gen_run(X[0].m, &X[0], 0, 0, 0); /* complete */
    ok &= xt_gen_skip == s0 + 2;
    CHECK(ok, "9c: evicted/complete mesh: %u calls, skipped %u", gen_calls, xt_gen_skip - s0);
    printf("9c. evicted or complete mesh: not generated: %s\n", ok ? "ok" : "FAIL");

    make_copy(&C, &X[0], X[0].m);
    int a = gen_run(C.m, &X[0], 1, 1, 0);
    make_copy(&D, &X[0], C.m);
    int b = gen_run(D.m, &X[0], 1, 1, 0);
    lazymesh_reevict(&o, 0);
    int c = find(X[0].m, 0) && gen_run(C.m, &X[0], 1, 1, 0) && gen_run(D.m, &X[0], 1, 1, 0);
    tmesh N; /* its base has other groups */
    make_copy(&N, &X[0], X[2].m);
    uint32_t f0 = xt_gen_fail;
    int d = gen_run(N.m, &X[0], 1, 0, 1) && xt_gen_fail == f0 + 1;
    CHECK(a && b && c && d, "9d: groups from the card: copy %d, copy of a copy %d, source evicted %d, no entry %d", a, b, c,
          d);
    printf("9d. groups from the card: copy, copy of a copy, source evicted, wrong base refused: %s\n",
           a && b && c && d ? "ok" : "FAIL");

    /* damaged cold part: reload is fine, generate gets bones without pairs */
    const cache_ent *ce = &ents[find(X[0].m, 0)->ent];
    CHECK(flip(ce->off + ent_hot(ce) + ent_cold(ce) - 5), "flip");
    f0 = xt_gen_fail;
    a = gen_run(C.m, &X[0], 1, 0, 1) && xt_gen_fail == f0 + 1;
    lazymesh_need(X[0].m);
    a &= same(&X[0], "9e", 0);
    CHECK(a, "9e: damaged cold part");
    printf("9e. damaged cold part: refused, the mesh itself reloads: %s\n", a ? "ok" : "FAIL");

    /* written after the reload */
    lazymesh_reevict(&o, 0);
    unsigned ch0 = o.changed; /* section 7's meshes */
    for (int i = 3; i < 6; i++) {
        lazymesh_need(X[i].m);
        same(&X[i], "9f", i);
    }
    (*(evec *)(X[3].m + OFF_SKIN)).b[7] ^= 1;
    ekey *ky = *(ekey **)(X[4].m + OFF_IPO);
    uint8_t *kb = NULL;
    for (uint32_t k = 0; k < X[4].nk && !kb; k++)
        kb = ky[k].v[0].b ? ky[k].v[0].b : ky[k].v[1].b;
    CHECK(kb != NULL, "9f: test data");
    if (kb)
        kb[3] ^= 1;
    lazymesh_reevict(&o, 0);
    a = o.changed == ch0 + 2 && !find(X[3].m, 0) && !find(X[4].m, 0) && find(X[5].m, 0) && ext_gone(&X[5]);
    CHECK(a, "9f: written: changed %u, before %u", o.changed, ch0);
    printf("9f. weights or keys written after the reload: %u meshes stay, others go again: %s\n", o.changed - ch0,
           a ? "ok" : "FAIL");

    /* skinout_chk */
    lz_open = 1;
    uint32_t h0 = xt_chk_hit;
    lazymesh_chk(X[3].m, 0, 0);
    lazymesh_chk(C.m, 2, 0); /* no entry of its own */
    a = xt_chk_hit == h0;
    lazymesh_chk(X[5].m, 0, 0);
    lazymesh_chk(X[5].m, 4, 0);
    a &= xt_chk_hit == h0 + 2;
    evec *sv = (evec *)(X[3].m + OFF_SKIN), sk = *sv;
    sv->b = sv->e = sv->c = NULL;
    lazymesh_chk(X[3].m, 0, 0);
    *sv = sk;
    a &= xt_chk_hit == h0 + 3;
    CHECK(a, "9g: check mode: %u hits", xt_chk_hit - h0);
    printf("9g. check mode: resident mesh quiet, evicted and incomplete ones counted: %s\n", a ? "ok" : "FAIL");

    /* the key count changed while evicted: refused, nothing left over */
    long lb = live_blocks;
    *(uint32_t *)(X[10].m + OFF_IPON) += 1;
    lazymesh_need(X[10].m);
    a = !resident(&X[10]) && live_blocks == lb;
    *(uint32_t *)(X[10].m + OFF_IPON) -= 1;
    lazymesh_need(X[10].m);
    a &= same(&X[10], "9h", 10);
    CHECK(a, "9h: wrong key count");
    /* damaged ext part (index dropped: last) */
    ce = &ents[find(X[7].m, 0)->ent];
    CHECK(flip(ce->off + ent_hot(ce) - ((uint32_t)ce->ext4 << 2) + 5), "flip");
    lb = live_blocks;
    lazymesh_need(X[7].m);
    b = !resident(&X[7]) && ext_gone(&X[7]) && live_blocks == lb && lz_bad;
    CHECK(b, "9h: damaged ext part");
    printf("9h. key count changed, damaged ext part: mesh stays empty, no block left: %s\n", a && b ? "ok" : "FAIL");

    /* dropped LOD mesh (patch.c frees the three vectors first) */
    lb = live_blocks;
    tmesh L;
    make_mesh(&L, 6);
    for (int k = 0; k < 3; k++) {
        evec *v = (evec *)(L.m + vec_off[k]);
        free_warband(v->b);
        v->b = v->e = v->c = NULL;
    }
    lazymesh_drop_ext(L.m);
    a = ext_gone(&L) && live_blocks == lb && *(uint32_t *)(L.m + OFF_IPON) == L.nk;
    CHECK(a, "9i: dropped LOD: %ld blocks left", live_blocks - lb);
    printf("9i. dropped LOD mesh: nothing left, key count stays: %s\n", a ? "ok" : "FAIL");
}

/* ---- 10: shaded scene copies ---- */
static uint32_t gl_next = 0x100, gl_sent, gl_dels, gl_bound, gl_bytes;
static uint8_t gl_data[1 << 20];
void glGenBuffers_mt(int n, uint32_t *ids) { (void)n; *ids = gl_next += 4; }
void glDeleteBuffers_mt(int n, const uint32_t *ids) { (void)n; (void)ids; gl_dels++; }
void glBindBuffer_mt(uint32_t t, uint32_t id) { (void)t; gl_bound = id; }
void glBufferData_mt(uint32_t t, int size, const void *d, uint32_t u) {
    (void)t; (void)u;
    gl_sent++;
    gl_bytes = (uint32_t)size;
    memcpy(gl_data, d, (size_t)size);
}
uint32_t c87_fb_before(uint8_t *r, const unsigned *c) { (void)r; (void)c; return 0; }
void c87_fb_after(uint8_t *r, const unsigned *c, uint32_t t) { (void)r; (void)c; (void)t; }
static uint8_t host_mat[0x200] __attribute__((aligned(8))), host_sh[0x300] __attribute__((aligned(8)));
/* rglMesh::set_vb_callback for the layouts 0x02000053 and 0x02000153 */
static uint8_t *host_vb_need; /* the other thread asks for this mesh's full copy meanwhile */
static void host_vb(uint8_t *m, uint8_t *out, const uint32_t *fl) {
    if (host_vb_need) {
        lazymesh_need(host_vb_need);
        host_vb_need = NULL;
    }
    const evec *cv = (const evec *)(m + OFF_VEC0), *vv = (const evec *)(m + OFF_VEC1);
    const uint8_t *sh = mat_shader(*(const uint8_t **)(m + OFF_MAT));
    int col = (*(const uint32_t *)(sh + 0x2f4) & 31) == 24 ? 16 : 15;
    uint32_t *o = (uint32_t *)out;
    for (const uint8_t *c = cv->b; c < cv->e; c += 72) {
        const uint32_t *w = (const uint32_t *)c;
        uint16_t ix;
        memcpy(&ix, c + 56, 2);
        memcpy(o, vv->b + ix * 24 + 12, 12);
        memcpy(o + 3, w + 9, 12);
        o[6] = w[col];
        o[7] = w[17];
        memcpy(o + 8, w + 12, 8);
        o += 10;
        if (*fl & 0x100) {
            memcpy(o, w + 3, 24);
            o += 6;
        }
    }
}
static uint32_t eng_empty; /* the engine's pass met a dirty compact copy (no buffer made before it) */
static uint8_t rend_mem[0x840 + 676 * 2 + 64] __attribute__((aligned(16)));
static int host_fill(uint8_t *rend, const unsigned *count, uint8_t *flag) {
    (void)flag; (void)count;
    uint8_t **b = *(uint8_t ***)(rend + OFF_QUEUE), **e = *(uint8_t ***)(rend + OFF_QUEUE + 8);
    for (; b < e; b++) {
        uint8_t *m = *(uint8_t **)(*b + OFF_RECMESH);
        eng_empty += vb_dirty(m) && !*(void **)(m + OFF_VEC0);
    }
    return 1;
}
static void draw(uint8_t *m) { /* one frame with this mesh in the queue twice */
    static uint8_t rec[0x850] __attribute__((aligned(16)));
    static uint8_t *q[2] = { rec, rec };
    unsigned count = 1;
    *(uint8_t **)(rec + OFF_RECMESH) = m;
    *(uint8_t ***)(rend_mem + OFF_QUEUE) = q;
    *(uint8_t ***)(rend_mem + OFF_QUEUE + 8) = q + 2;
    fill_buffers_hook(rend_mem, &count, NULL);
}
#define NS 60
static void shade_copy(tmesh *d, tmesh *src, int i) { /* what shade_mesh leaves; expected data in orig */
    memset(d, 0, sizeof(*d));
    d->m[OFF_OWN_C] = 1;
    d->m[0x210] = 1;
    *(uint8_t **)(d->m + OFF_BASE) = src->m;
    *(uint8_t **)(d->m + OFF_MAT) = host_mat;
    for (int k = 0; k < 2; k++) {
        evec *s = (evec *)(src->m + vec_off[k]);
        d->sz[k] = evec_len(s);
        vec_of((evec *)(d->m + vec_off[k]), s->b, d->sz[k]);
    }
    uint32_t *c = *(uint32_t **)(d->m + OFF_VEC0), n = d->sz[0] / 72;
    for (int k = 0; k < 3; k++) { /* every mix of: as the base, one value, one per corner */
        int mode = (i / (k == 0 ? 1 : k == 1 ? 3 : 9)) % 3;
        uint32_t one = rnd();
        for (uint32_t j = 0; mode && j < n; j++)
            c[j * 18 + 15 + k] = mode == 1 ? one : rnd();
    }
    for (int k = 0; k < 2; k++) {
        d->orig[k] = malloc(d->sz[k] + 1);
        if (d->sz[k])
            memcpy(d->orig[k], *(void **)(d->m + vec_off[k]), d->sz[k]);
    }
}
static int copy_same(tmesh *d) {
    int ok = 1;
    for (int k = 0; k < 2; k++)
        ok &= vec_same((evec *)(d->m + vec_off[k]), d->orig[k], d->sz[k]);
    return ok;
}
static int sent_right(tmesh *d) { /* the buffer sent last = the one of the full copy */
    static uint8_t want[1 << 20];
    uint64_t f8[0x310 / 8] = { 0 };
    uint8_t *f = (uint8_t *)f8;
    uint32_t sf = *(uint32_t *)(host_sh + 0xa0), fl = sf & 0x40000000 ? 0x02000153 : 0x02000053;
    *(uint8_t **)(f + OFF_MAT) = host_mat;
    for (int k = 0; k < 2; k++) {
        evec *v = (evec *)(f + vec_off[k]);
        v->b = d->orig[k];
        v->e = v->c = d->orig[k] + d->sz[k];
    }
    host_vb(f, want, &fl);
    uint32_t by = d->sz[0] / 72 * (fl & 0x100 ? 64 : 40);
    return gl_bytes == by && !memcmp(gl_data, want, by) && gl_bound == *(uint32_t *)(d->m + 0x214) &&
           *(uint32_t *)(d->m + 0x21c) == d->sz[0] / 72;
}
static void free_copy(tmesh *d) { /* ~rglMesh */
    lazymesh_forget(d->m);
    for (int k = 0; k < 2; k++) {
        free_warband(*(void **)(d->m + vec_off[k]));
        free(d->orig[k]);
    }
}
static void test_shade(void) {
    static tmesh B[8], S[NS], O;
    lazy_reevict_t o;
    long base0 = 0;
    int a, ok = 1;
    memgov_in_mission = 1;
    lz_ready = 1;
    sh_on = 1;
    sh_vb_cb = host_vb;
    fill_buffers_orig = host_fill;
    *(uint8_t **)(host_mat + 0x150) = host_sh;
    *(uint32_t *)(host_sh + 0xa0) = 0x80;
    int xs = xt_on, es = ext_run;
    ext_run = 0; /* scene pieces: no weights or keys */
    for (int i = 0; i < 8; i++) {
        do
            make_mesh(&B[i], 9000 + i);
        while (!B[i].sz[0] || !B[i].sz[1]);
        uint32_t *c = *(uint32_t **)(B[i].m + OFF_VEC0), nv = B[i].sz[1] / 24;
        for (uint32_t j = 0; j < B[i].sz[0] / 72; j++) { /* valid vertex numbers */
            c[j * 18 + 14] = rnd() % nv;
            memcpy(B[i].orig[0] + j * 72 + 56, &c[j * 18 + 14], 4);
        }
        lazymesh_evict_ex(B[i].m, 1, 0);
    }
    ext_run = es;
    base0 = live_blocks;
    for (int i = 0; i < 8; i++)
        lazymesh_need(B[i].m);
    long bres = live_blocks - base0;
    { /* nothing differs: a reference again, unless the two materials want different buffers */
        static uint8_t mat2[sizeof(host_mat)] __attribute__((aligned(16))), sh2[sizeof(host_sh)] __attribute__((aligned(16)));
        memcpy(mat2, host_mat, sizeof(mat2));
        memcpy(sh2, host_sh, sizeof(sh2));
        *(uint8_t **)(mat2 + 0x150) = sh2;
        int r = 1;
        for (int t = 0; t < 5; t++) { /* same material, other one with the same layout, tangents, colour word, colours */
            uint32_t n0 = sh_n, r0 = sh_ref_n;
            *(uint32_t *)(sh2 + 0xa0) = t == 2 ? 0x60000080 : 0x80;
            *(uint32_t *)(sh2 + 0x2f4) = t == 3 ? 24 : 0;
            *(uint8_t **)(B[0].m + OFF_MAT) = t ? mat2 : host_mat;
            shade_copy(&O, &B[0], t == 4 ? 1 : 0);
            sh_compact(O.m);
            int ref = t < 2;
            r &= sh_ref_n - r0 == (uint32_t)ref && sh_n - n0 == (uint32_t)!ref && O.m[OFF_OWN_C] == !ref &&
                 !*(void **)(O.m + OFF_VEC0) && !*(void **)(O.m + OFF_VEC1) && live_blocks == base0 + bres + !ref;
            if (!ref)
                r &= sh_full(O.m) && copy_same(&O);
            free_copy(&O);
            r &= sh_n == n0 && live_blocks == base0 + bres;
        }
        *(uint8_t **)(B[0].m + OFF_MAT) = NULL;
        memset(&O, 0, sizeof(O));
        sh_made_n = sh_made_kb = sh_full_n = sh_full_kb = 0; /* counted from here below */
        CHECK(r, "10-: references: %u given back", sh_ref_n);
        printf("10-. unchanged copies are references again: %s\n", r ? "ok" : "FAIL");
    }
    for (int i = 0; i < NS; i++) {
        shade_copy(&S[i], &B[i % 8], i);
        sh_compact(S[i].m);
        ok &= sh_empty(S[i].m) && !*(void **)(S[i].m + OFF_VEC1);
    }
    ok &= sh_n == NS && live_blocks == base0 + bres + NS;
    CHECK(ok, "10a: %u compact of %d, %ld blocks", sh_n, NS, live_blocks - base0 - bres);
    printf("10a. %d copies compacted, %u KB to %u KB of colours: %s\n", NS, sh_live_kb, sh_col_b >> 10, ok ? "ok" : "FAIL");

    /* buffers: bases resident, then on the card; both colour words; both layouts */
    ok = 1;
    for (int i = 0; i < NS; i++) {
        *(uint32_t *)(host_sh + 0x2f4) = i & 1 ? 24 : 0;
        *(uint32_t *)(host_sh + 0xa0) = i & 2 ? 0x60000080 : 0x80;
        if (i == NS / 2) {
            lazymesh_reevict(&o, LZ_REEVICT_SHADE);
            CHECK(o.n == 8 && o.changed == 0, "10b: bases re-evicted %u, changed %u", o.n, o.changed);
        }
        uint32_t s0 = gl_sent, own = i != 30 && i != 54; /* these differ from 6 only in the colour word their layout leaves out */
        draw(S[i].m);
        ok &= gl_sent == s0 + own && sh_empty(S[i].m) && !vb_dirty(S[i].m);
        ok &= own ? sent_right(&S[i]) : *(uint32_t *)(S[i].m + 0x214) == *(uint32_t *)(S[6].m + 0x214);
        draw(S[i].m); /* clean: nothing sent */
        ok &= gl_sent == s0 + own;
        S[i].m[0x210] = 1; /* c87.c asks again */
        draw(S[i].m);
        ok &= gl_sent == s0 + own + 1 && sent_right(&S[i]); /* the shared one: right for this copy too */
    }
    ok &= !eng_empty && !sh_full_n && live_blocks == base0 + bres + NS;
    CHECK(ok, "10b: buffers (engine met %u empty, full %u)", eng_empty, sh_full_n);
    printf("10b. buffers from base and colours, base resident or on the card: %u sent, equal to the full copy's: %s\n",
           gl_sent, ok ? "ok" : "FAIL");

    { /* equal copies share one buffer */
        static tmesh T[5];
        int r = 1;
        *(uint32_t *)(host_sh + 0x2f4) = 24;
        *(uint32_t *)(host_sh + 0xa0) = 0x80;
        long lb0 = live_blocks;
        uint32_t s0 = gl_sent, d0 = gl_dels, j0 = sh_join_n, n0 = sh_n, live0 = sh_live_kb;
        for (int t = 0; t < 5; t++) {
            shade_copy(&T[t], &B[1], 0);
            uint32_t *w = *(uint32_t **)(T[t].m + OFF_VEC0);
            for (uint32_t j = 0; j < T[t].sz[0] / 72; j++)
                w[j * 18 + 17] = ((uint32_t *)T[t].orig[0])[j * 18 + 17] = t == 4 ? 0x10203040 : 0x00808080;
            sh_compact(T[t].m);
            r &= sh_empty(T[t].m);
        }
#define ID(t) (*(uint32_t *)(T[t].m + 0x214))
        draw(T[0].m);
        r &= gl_sent == s0 + 1 && sent_right(&T[0]);
        for (int t = 1; t < 4; t++) {
            draw(T[t].m);
            r &= gl_sent == s0 + 1 && ID(t) == ID(0) && !vb_dirty(T[t].m) && sent_right(&T[t]) == (gl_bound == ID(0));
        }
        draw(T[4].m); /* another colour */
        r &= gl_sent == s0 + 2 && ID(4) != ID(0) && sent_right(&T[4]) && sh_join_n == j0 + 3;
        CHECK(r, "10s1");
        T[2].m[0x210] = 1; /* stand-in retry: the same id is filled again */
        draw(T[2].m);
        r &= gl_sent == s0 + 3 && ID(2) == ID(0) && sent_right(&T[2]) && gl_dels == d0;
        CHECK(r, "10s2");
        r &= sh_full(T[1].m) && copy_same(&T[1]) && ID(1) == ID(0) && sh_fullg == 1; /* read only: still shared */
        draw(T[1].m);
        r &= ID(1) == ID(0) && gl_sent == s0 + 3;
        T[1].m[0x210] = 1; /* changed: the engine makes its buffer, and must not meet the shared id */
        draw(T[1].m);
        r &= ID(1) == 0 && !sh_fullg && gl_sent == s0 + 3 && gl_dels == d0 && ID(0) && ID(2) == ID(0);
        CHECK(r, "10s3");
        *(uint32_t *)(host_sh + 0xa0) = 0x60000080; /* another layout: leaves, own buffer */
        T[3].m[0x210] = 1;
        draw(T[3].m);
        r &= gl_sent == s0 + 4 && ID(3) && ID(3) != ID(0) && sent_right(&T[3]) && gl_dels == d0;
        *(uint32_t *)(host_sh + 0xa0) = 0x80;
        CHECK(r, "10s4");
        uint32_t id0 = ID(0);
        lazymesh_forget(T[0].m); /* ~rglMesh: not the last one, nothing to delete */
        r &= ID(0) == 0 && ID(2) == id0;
        lazymesh_forget(T[2].m); /* the last one deletes */
        r &= ID(2) == id0;
        for (int t = 0; t < 5; t++)
            free_copy(&T[t]);
        int used = 0;
        for (unsigned g = 0; g < 255; g++)
            used += sh_g[g].refs && sh_g[g].base == B[1].m && sh_g[g].col[1] == 0x00808080;
        r &= !used && sh_n == n0 && sh_live_kb == live0 && live_blocks == lb0;
        CHECK(r, "10s5: groups left %d, blocks %ld", used, live_blocks - lb0);
        printf("10s. equal copies share a buffer: shared, sent again, changed, other layout, destroyed: %s\n", r ? "ok" : "FAIL");
        sh_made_n -= 5, sh_full_n = 0, sh_full_kb = 0;
#undef ID
    }

    /* the full copy back: a reader, a writer, base on the card */
    lazymesh_reevict(&o, LZ_REEVICT_SHADE);
    ok = o.n == 8;
    for (int i = 0; i < NS / 2; i++) {
        lazymesh_need(S[i].m);
        ok &= !sh_empty(S[i].m) && copy_same(&S[i]);
    }
    ok &= sh_n == NS - NS / 2 + sh_fullg && sh_fullg == 1 && sh_full_n == NS / 2; /* 6: still shared with 30, 54 */
    CHECK(ok, "10c: full copies back");
    printf("10c. full copies back (base from the card): %u identical: %s\n", sh_full_n, ok ? "ok" : "FAIL");

    /* no memory */
    uint32_t f0 = sh_fail_n;
    long lb = live_blocks;
    host_malloc_fail = 1;
    a = !sh_full(S[NS - 1].m) && sh_empty(S[NS - 1].m);
    host_malloc_fail = 2;
    a &= !sh_full(S[NS - 1].m) && sh_empty(S[NS - 1].m) && live_blocks == lb && sh_fail_n == f0 + 2;
    S[NS - 1].m[0x210] = 1;
    host_malloc_fail = -1; /* the staging block */
    draw(S[NS - 1].m);
    a &= vb_dirty(S[NS - 1].m) && live_blocks == lb && sh_fail_n >= f0 + 3;
    host_malloc_fail = 0;
    draw(S[NS - 1].m);
    a &= sent_right(&S[NS - 1]) && sh_full(S[NS - 1].m) && copy_same(&S[NS - 1]);
    shade_copy(&O, &B[0], 26);
    host_malloc_fail = 1;
    sh_compact(O.m);
    host_malloc_fail = 0;
    a &= !sh_empty(O.m) && copy_same(&O) && sh_skip_n[SK_MEM] == 1;
    lb = live_blocks;
    S[NS - 2].m[0x210] = 1;
    host_vb_need = S[NS - 2].m;
    draw(S[NS - 2].m);
    a &= sent_right(&S[NS - 2]) && copy_same(&S[NS - 2]) && live_blocks == lb + 1; /* + 2 vectors - colours */
    CHECK(a, "10d: no memory, or the full copy taken during the upload");
    printf("10d. no memory for the colours, the buffer, the full copy: nothing lost; full copy taken during an upload: %s\n", a ? "ok" : "FAIL");

    /* not compacted */
    uint32_t *c = *(uint32_t **)(O.m + OFF_VEC0);
    c[18 * (O.sz[0] / 72 - 1) + 3] ^= 1; /* a tangent of the last corner */
    sh_compact(O.m);
    a = sh_skip_n[SK_DIFF] == 1;
    c[18 * (O.sz[0] / 72 - 1) + 3] ^= 1;
    (*(uint32_t **)(O.m + OFF_VEC1))[2] ^= 1;
    sh_compact(O.m);
    a &= sh_skip_n[SK_DIFF] == 2;
    (*(uint32_t **)(O.m + OFF_VEC1))[2] ^= 1;
    *(uint32_t *)(host_mat + 0xa4) = 0x40000;
    sh_compact(O.m);
    *(uint32_t *)(host_mat + 0xa4) = 0;
    a &= sh_skip_n[SK_MERGE] == 1;
    *(uint32_t *)(O.m + OFF_IPON) = 1;
    sh_compact(O.m);
    *(uint32_t *)(O.m + OFF_IPON) = 0;
    a &= sh_skip_n[SK_SKIN] == 1;
    *(uint8_t **)(O.m + OFF_BASE) = S[0].m; /* not a resource mesh */
    S[0].m[OFF_OWN_F] = 1;
    sh_compact(O.m);
    S[0].m[OFF_OWN_F] = 0;
    a &= sh_skip_n[SK_BASE] == 1 && copy_same(&O);
    *(uint8_t **)(O.m + OFF_BASE) = B[0].m;
    sh_compact(O.m);
    a &= sh_empty(O.m);
    CHECK(a, "10e: kept as full copies: base %u merge %u skin %u diff %u", sh_skip_n[SK_BASE], sh_skip_n[SK_MERGE],
          sh_skip_n[SK_SKIN], sh_skip_n[SK_DIFF]);
    printf("10e. other data changed, merged material, keyed, unknown base: full copies kept: %s\n", a ? "ok" : "FAIL");

    /* the base gone: never filled from other data */
    lazymesh_forget(B[0].m);
    a = !sh_full(O.m) && sh_empty(O.m);
    free_copy(&O);
    for (int i = 0; i < NS; i++)
        free_copy(&S[i]);
    a &= sh_n == 0 && !sh_live_kb && !sh_col_b && live_blocks == base0 + bres;
    CHECK(a, "10f: end of the mission: %u records, %ld blocks", sh_n, live_blocks - base0 - bres);
    printf("10f. base gone: refused; meshes destroyed: no record, no block left: %s\n", a ? "ok" : "FAIL");
    lazymesh_shade_stats("test");
    xt_on = xs;
}

/* 8f: reads random entries (entry_read: one pread or a copy from a buffer, XXH3 check) */
static volatile int rd_stop;
static volatile uint32_t rd_n, rd_bad, rd_ram;
static int rd_e0;
static void *rd_thread(void *a) {
    (void)a;
    uint32_t r = 777;
    while (!rd_stop) {
        plk_lock(&lz_mutex, PLK_LZ);
        int n = ent_n;
        plk_unlock(&lz_mutex, PLK_LZ);
        if (n <= rd_e0) {
            usleep(100);
            continue;
        }
        r = r * 1103515245u + 12345u;
        int e = rd_e0 + (int)((r >> 8) % (uint32_t)(n - rd_e0));
        plk_lock(&lz_mutex, PLK_LZ);
        int in_ram = wb_buf && ents[e].off >= wb_base;
        plk_unlock(&lz_mutex, PLK_LZ);
        void *buf[4];
        int got = entry_read(&ents[e], buf, 0, 0, NULL);
        if (got == 1) {
            uint32_t k = 0;
            for (int j = 0; j < 4; j++)
                if (buf[j])
                    free_warband(buf[j]), k++;
            (void)k;
        } else {
            rd_bad++;
        }
        rd_ram += in_ram; /* in a buffer just before the read */
        rd_n++;
    }
    return NULL;
}
static volatile int cm_stop;
static void *cm_thread(void *a) {
    (void)a;
    while (!cm_stop) {
        lazymesh_commit();
        usleep(300);
    }
    return NULL;
}

int main(int argc, char **argv) {
    pthread_key_create(&tid_key, NULL);
    ext_run = xt_on = argc > 1 && !strcmp(argv[1], "ext");
    printf("--- %s\n", ext_run ? "weights, keys and groups on the card" : "corners, vertices, faces only (noskinout)");
    /* 1. hash of the concatenation = streamed key */
    {
        static uint8_t buf[70000];
        for (int it = 0; it < 4000; it++) {
            uint32_t total = it < 1000 ? rnd() % 300 : rnd() % 65536;
            for (uint32_t b = 0; b < total; b++)
                buf[b] = (uint8_t)rnd();
            uint32_t a = rnd() % (total + 1), b2 = rnd() % (total - a + 1);
            uint32_t sz[3] = { a, b2, total - a - b2 };
            void *p[3] = { buf, buf + a, buf + a + b2 };
            XXH128_hash_t h1, h2;
            hash_vecs(p, sz, 3, &h1);
            h2 = XXH3_128bits(buf, total);
            CHECK(h1.low64 == h2.low64 && h1.high64 == h2.high64, "hash differs total %u split %u/%u/%u", total,
                  sz[0], sz[1], sz[2]);
        }
        printf("1. hash streamed = one shot (4000 random sizes/splits): %s\n", fails ? "FAIL" : "ok");
    }
    lazymesh_init();
    CHECK(lz_open && pf_ok, "init (open %d, worker %d)", lz_open, pf_ok);
    long base_live = live_blocks;
    for (int i = 0; i < NM; i++)
        make_mesh(&M[i], i);
    for (int i = 0; i < NM; i++)
        lazymesh_evict_ex(M[i].m, 1, M[i].lod);
    long mesh_blocks = mesh_vecs(M, NM); /* what a reload brings back */
    for (int i = 0; i < NM; i++)
        CHECK(ext_gone(&M[i]), "mesh %d: weights, keys or pairs left in RAM", i);
    CHECK(lazy_count == NM, "evicted %d of %d", lazy_count, NM);
    CHECK(live_blocks == base_live, "blocks after evict %ld (base %ld)", live_blocks, base_live);

    /* 2. one pread per mesh */
    memgov_in_mission = 1;
    uint32_t p0 = host_pread_calls;
    need_all(NM, 0);
    CHECK(host_pread_calls - p0 == NM, "one pread: %u preads for %d meshes", host_pread_calls - p0, NM);
    int ok = all_same("one-pread");
    printf("2a. one pread per mesh: %u preads for %d meshes, data %s\n", host_pread_calls - p0, NM, ok ? "ok" : "FAIL");
    reevict_all();
    CHECK(lazy_count == NM, "re-evicted %d", lazy_count);
    lz_one_on = 0;
    p0 = host_pread_calls;
    need_all(NM, 0);
    uint32_t want = 0;
    for (int i = 0; i < NM; i++)
        for (int k = 0; k < 3; k++)
            want += M[i].sz[k] != 0;
    for (int i = 0; i < NM; i++)
        want += ext_bytes(&M[i]) != 0;
    CHECK(host_pread_calls - p0 == want, "three preads: %u preads, want %u", host_pread_calls - p0, want);
    ok = all_same("three-pread");
    printf("2b. one pread per vector (nolzone): %u preads, data %s\n", host_pread_calls - p0, ok ? "ok" : "FAIL");
    lz_one_on = 1;

    /* 3. keep far LOD */
    {
        lazy_reevict_t o;
        lazymesh_reevict(&o, LZ_REEVICT_KEEP_LOD);
        int nl = 0, lres = 0, nres = 0;
        for (int i = 0; i < NM; i++) {
            nl += M[i].lod;
            if (M[i].lod)
                lres += resident(&M[i]);
            else
                nres += resident(&M[i]);
        }
        CHECK(o.lod_kept == (unsigned)nl && lres == nl && nres == 0,
              "keep LOD: kept %u of %d, resident lod %d other %d", o.lod_kept, nl, lres, nres);
        need_all(NM, 0);
        ok = all_same("after keep-LOD");
        printf("3. far LOD kept at re-evict: %u of %d, other meshes evicted %s, data %s\n", o.lod_kept, nl,
               nres ? "FAIL" : "ok", ok ? "ok" : "FAIL");
        reevict_all();
    }

    /* 4. prefetch: learn, save, read back */
    lazymesh_pf_start(7, 64u << 20); /* no list yet */
    need_all(NM, 0);
    lazymesh_pf_end();
    wait_worker();
    CHECK(hot_save_pending && hot_save_n == NM, "hot list: pending %d n %d", hot_save_pending, hot_save_n);
    lazymesh_commit(); /* hot_flush */
    CHECK(!hot_save_pending, "hot list not written");
    hot_loaded = 0; /* the directory is read from the file again */
    reevict_all();
    host_pread_delay_us = 300;
    lazymesh_pf_start(7, 64u << 20);
    usleep(20000);
    need_all(NM, 0);
    lazymesh_pf_end();
    wait_worker();
    ok = all_same("prefetch in order");
    printf("4a. prefetch, same order: list %s %u keys, queued %u, read %u, taken %u, waited %u, skipped %u, unused %u: "
           "data %s\n",
           pfs_src, pfs_listed, pfs_queued, pfs_read, pfs_hit, pfs_wait, pfs_skip, pfs_unused, ok ? "ok" : "FAIL");
    CHECK(!strcmp(pfs_src, "site") && pfs_queued == NM && pfs_hit > NM / 2, "prefetch in order: too few hits");
    CHECK(pfs_hit == NM, "same order: %u taken of %d", pfs_hit, NM);
    CHECK(pfs_hit + pfs_unused <= pfs_read, "accounting");
    lazymesh_commit();
    reevict_all();
    lazymesh_pf_start(7, 64u << 20);
    usleep(20000); /* G1 comes before the terrain on the device: the worker maps first */
    need_all(NM, 1);
    lazymesh_pf_end();
    wait_worker();
    ok = all_same("prefetch reversed");
    printf("4b. prefetch, reversed order: read %u, taken %u, waited %u, skipped %u, unused %u: data %s\n", pfs_read,
           pfs_hit, pfs_wait, pfs_skip, pfs_unused, ok ? "ok" : "FAIL");
    lazymesh_commit();
    reevict_all();
    lazymesh_pf_start(7, 1000); /* smaller than most meshes: one at a time */
    usleep(20000); /* G1 comes before the terrain on the device: the worker maps first */
    need_all(NM, 0);
    lazymesh_pf_end();
    wait_worker();
    ok = all_same("prefetch tiny budget");
    printf("4c. prefetch, 1000 B budget: read %u, taken %u, budget waits %u: data %s\n", pfs_read, pfs_hit, pfs_bwait,
           ok ? "ok" : "FAIL");
    lazymesh_commit();
    reevict_all();
    lazymesh_pf_start(7, 0); /* budget 0 (a siege before set_key), raised later */
    usleep(30000);
    CHECK(pfs_read == 0, "read with budget 0");
    lazymesh_pf_budget(8u << 20);
    usleep(20000);
    need_all(NM, 0);
    lazymesh_pf_end();
    wait_worker();
    ok = all_same("prefetch budget later");
    printf("4d. budget 0, then 8 MB: read %u, taken %u: data %s\n", pfs_read, pfs_hit, ok ? "ok" : "FAIL");
    lazymesh_commit();
    reevict_all();
    lazymesh_pf_start(99, 64u << 20); /* no slot: last mission's list, half budget */
    usleep(20000); /* G1 comes before the terrain on the device: the worker maps first */
    need_all(NM, 0);
    lazymesh_pf_end();
    wait_worker();
    ok = all_same("prefetch last list");
    CHECK(!strcmp(pfs_src, "last mission"), "site 99 used %s", pfs_src);
    printf("4e. site without a slot: list %s, read %u, taken %u: data %s\n", pfs_src, pfs_read, pfs_hit,
           ok ? "ok" : "FAIL");
    lazymesh_commit();
    /* random setups: random subsets and orders, card latency 0-400 us, budgets, budget changes */
    /* (G1 comes 0.1-1 s before the first lazy reload on the device; here 5 ms in 2 of 3 setups, none in
     * the third, where the reloads hold lz_mutex back to back and the worker may map nothing) */
    int bad = 0;
    uint32_t sum_q = 0, sum_hit = 0, sum_read = 0, n_slept = 0, n_slept_q = 0;
    for (int it = 0; it < 30; it++) {
        reevict_all();
        host_pread_delay_us = rnd() % 400;
        int site = 1 + (int)(rnd() % 5);
        lazymesh_pf_start(site, (uint32_t)(100000 + rnd() % (8u << 20)));
        int slept = it % 3 != 2;
        if (slept)
            usleep(5000);
        if (rnd() & 1)
            lazymesh_pf_budget(rnd() % (4u << 20));
        int stride = 1 + (int)(rnd() % 3), start = (int)(rnd() % 7);
        for (int i = start; i < NM; i += stride)
            lazymesh_need(M[(i * 37) % NM].m);
        lazymesh_pf_end();
        wait_worker();
        sum_q += pfs_queued;
        sum_hit += pfs_hit;
        sum_read += pfs_read;
        if (slept && it >= 5) { /* every site has its list by then */
            n_slept++;
            n_slept_q += pfs_queued > 0;
        }
        lazymesh_commit();
        need_all(NM, 0);
        for (int i = 0; i < NM; i++)
            bad += !same(&M[i], "random", i);
    }
    CHECK(n_slept_q == n_slept, "random setups with a head start: %u of %u queued something", n_slept_q, n_slept);
    printf("4f. 30 random setups: data %s; queued %u, read %u, taken %u in all; %u of %u setups with a head start "
           "queued entries\n",
           bad ? "FAIL" : "ok", sum_q, sum_read, sum_hit, n_slept_q, n_slept);
    host_pread_delay_us = 0;
    CHECK(live_blocks - base_live == mesh_blocks, "blocks: %ld live, meshes hold %ld", live_blocks - base_live,
          mesh_blocks);
    printf("4g. blocks after all runs: %ld live = %ld mesh vectors (prefetch made %ld blocks): %s\n",
           live_blocks - base_live, mesh_blocks, soft_blocks, live_blocks - base_live == mesh_blocks ? "ok" : "FAIL");

    /* 7. gamma meshes */
    {
        reevict_all();
        CHECK(lazy_count == NM, "7: all lazy before (%d)", lazy_count);
        remove_gamma_orig = host_gamma;
        int ng = 0;
        for (int i = 0; i < NM; i += 3) {
            if (M[i].sz[0] < 72)
                continue;
            host_gamma_calls = 0;
            remove_gamma_hook(M[i].m); /* lazy: deferred */
            CHECK(host_gamma_calls == 0, "7: gamma ran on a lazy mesh");
            /* the expected data: the pass once over the original corners */
            uint8_t *b = M[i].orig[0];
            for (uint32_t o = 0; o + 72 <= M[i].sz[0]; o += 72) {
                for (int k = 0; k < 4; k++)
                    b[o + 60 + k] = (uint8_t)((unsigned)b[o + 60 + k] * b[o + 60 + k] / 255u);
                memcpy(b + o + 64, b + o + 60, 4);
            }
            ng++;
        }
        host_gamma_calls = 0;
        need_all(NM, 0);
        CHECK(host_gamma_calls == (uint32_t)ng, "7: %u passes at reload, want %d", host_gamma_calls, ng);
        ok = all_same("gamma first reload");
        lazy_reevict_t o;
        lazymesh_reevict(&o, 0);
        CHECK(o.gamma_n == (unsigned)ng && o.changed == 0 && lazy_count == NM,
              "7: re-evict gamma %u of %d, changed %u, lazy %d", o.gamma_n, ng, o.changed, lazy_count);
        printf("7a. %d gamma meshes: pass ran once at reload, data %s; re-evicted %u (%u KB), changed %u\n", ng,
               ok ? "ok" : "FAIL", o.gamma_n, o.gamma_kb, o.changed);
        host_gamma_calls = 0;
        lazymesh_pf_start(7, 64u << 20); /* the second reload through the prefetch worker */
        usleep(20000);
        need_all(NM, 0);
        lazymesh_pf_end();
        wait_worker();
        lazymesh_commit();
        CHECK(host_gamma_calls == (uint32_t)ng, "7: %u passes at the second reload, want %d", host_gamma_calls, ng);
        ok = all_same("gamma second reload");
        printf("7b. second reload (prefetch: taken %u of %u): %u passes, data %s\n", pfs_hit, pfs_queued,
               host_gamma_calls, ok ? "ok" : "FAIL");
        /* written after the reload: a gamma mesh and a plain one stay */
        int gi = 0, pi = 1;
        while (M[gi].sz[0] < 72 || gi % 3)
            gi++;
        while (M[pi].sz[0] < 72 || pi % 3 == 0)
            pi++;
        uint8_t *g0 = *(uint8_t **)(M[gi].m + vec_off[0]), *p0b = *(uint8_t **)(M[pi].m + vec_off[0]);
        g0[61] ^= 1;
        p0b[61] ^= 1;
        lazymesh_reevict(&o, 0);
        CHECK(o.changed == 2 && resident(&M[gi]) && resident(&M[pi]) && lazy_count == NM - 2,
              "7: written meshes: changed %u, resident %d/%d, lazy %d", o.changed, resident(&M[gi]),
              resident(&M[pi]), lazy_count);
        printf("7c. data written after the reload: %u changed, both stay resident: %s\n", o.changed,
               resident(&M[gi]) && resident(&M[pi]) ? "ok" : "FAIL");
        g0[61] ^= 1; /* as the engine had it: re-evicted next time */
        p0b[61] ^= 1;
        lazymesh_reevict(&o, 0);
        CHECK(lazy_count == NM && o.n == 2 && o.gamma_n == 1, "7: restored: n %u gamma %u lazy %d", o.n, o.gamma_n,
              lazy_count);
        /* nolzgamma: the older behaviour */
        lz_gamma_on = 0;
        need_all(NM, 0);
        ok = all_same("nolzgamma");
        lazymesh_reevict(&o, 0);
        CHECK(o.changed == (unsigned)ng && o.gamma_n == 0 && lazy_count == NM - ng,
              "7: nolzgamma: changed %u of %d, gamma %u", o.changed, ng, o.gamma_n);
        printf("7d. nolzgamma: %u gamma meshes stay (changed), %u re-evicted: %s\n", o.changed, o.n,
               o.changed == (unsigned)ng ? "ok" : "FAIL");
        lz_gamma_on = 1; /* their key was not taken: they stay for the rest of the run, as before */
        lazymesh_reevict(&o, 0);
        CHECK(o.changed == (unsigned)ng && o.n == 0, "7: back on: changed %u, n %u", o.changed, o.n);
        printf("7e. switch back on: the same %u stay (no key from their reload), data %s\n", o.changed,
               ok ? "ok" : "FAIL");
        need_all(NM, 0);
        ok = all_same("after 7");
        CHECK(live_blocks - base_live == mesh_blocks, "7: blocks %ld, meshes %ld", live_blocks - base_live,
              mesh_blocks);
        printf("7f. all data %s, blocks %ld = mesh vectors %ld\n", ok ? "ok" : "FAIL", live_blocks - base_live,
               mesh_blocks);
    }

    /* 8. boot write-behind: two buffers and the writer thread (lz_wb) */
    {
#define NW 420
        static tmesh W[NW];
        long live0 = live_blocks;
        idx_hdr ih;
        wb_phase();
        for (int i = 0; i < NW; i++)
            make_mesh(&W[i], i * 5 + 1);
        /* one entry bigger than a buffer, written directly between buffered ones */
        const int BIG = NW - 20;
        make_big(&W[BIG], (WB_SIZE / 72 + 100) * 72);
        uint32_t total = 0;
        for (int i = 0; i < NW; i++)
            total += mesh_bytes(&W[i]);
        int lc0 = lazy_count;
        uint32_t w0 = host_pwrite_calls, wr0 = host_wr_calls, ce0 = cache_end;
        long fs0 = file_size();

        /* 8a. the writer held before its first write: the first full buffer is with it, the second fills */
        host_wr_hold = 1;
        int k = 0;
        while (k < BIG && !(wb_fly && wb_len > (512u << 10)))
            lazymesh_evict_ex(W[k++].m, 1, 0);
        CHECK(wb_async && wb_fly && wb_fly_st == WB_BUSY && wb_len > 0, "8a: async %d fly %p st %d len %u", wb_async,
              (void *)wb_fly, wb_fly_st, wb_len);
        CHECK(file_size() == fs0 && wb_base == ce0, "8a: card written while the writer is held (file %ld, was %ld)",
              file_size(), fs0);
        wb_inv("8a");
        /* reloads from both buffers: no pread */
        uint32_t p0 = host_pread_calls;
        int nfly = 0, nact = 0, okr = 1;
        for (int i = 0; i < k; i += 3) {
            int w = where(&W[i]);
            nfly += w == 1;
            nact += w == 2;
            CHECK(w == 1 || w == 2, "8a: mesh %d entry at %d", i, w);
            lazymesh_need(W[i].m);
            okr &= same(&W[i], "8a buffer reload", i);
        }
        CHECK(nfly > 0 && nact > 0 && host_pread_calls == p0,
              "8a: %d from the writer's buffer, %d from the filling one, %u preads", nfly, nact, host_pread_calls - p0);
        /* the periodic commit does not wait for the held writer, and commits nothing past wb_base */
        lz_settled = 1;
        settled_committed = 0;
        pthread_t th;
        uint32_t t0 = sceKernelGetProcessTimeLow();
        lazymesh_commit();
        uint32_t cm_ms = (sceKernelGetProcessTimeLow() - t0) / 1000;
        int have = idx_read(&ih);
        CHECK(cm_ms < 200 && (!have || ih.committed <= wb_base) && wb_fly_st == WB_BUSY,
              "8a: commit took %u ms, index %u, wb_base %u", cm_ms, ih.committed, wb_base);
        /* the next full buffer: the evicting thread waits for the writer (holding lz_mutex) */
        uint32_t rest = 0;
        for (int i = k; i < BIG; i++)
            rest += mesh_bytes(&W[i]);
        CHECK(rest > WB_SIZE - wb_len, "8a: test data: %u KB left, not enough to fill the buffer", rest >> 10);
        ev_job.final = 0;
        ev_job.t = &W[k];
        ev_job.n = BIG - k;
        ev_job.done = 0;
        pthread_create(&th, NULL, ev_thread, NULL);
        usleep(100000);
        int waited = !ev_job.done && plk[PLK_LZ].owner != 0 && wb_fly_st == WB_BUSY;
        CHECK(waited, "8a: evicting thread did not wait for the writer (done %d owner %d st %d len %u)", ev_job.done,
              plk[PLK_LZ].owner, wb_fly_st, wb_len);
        host_wr_hold = 0;
        pthread_join(th, NULL);
        printf("8a. writer held: %d reloads from its buffer, %d from the filling one (no pread), data %s; commit "
               "%u ms (no wait); next full buffer waited for the writer: %s\n",
               nfly, nact, okr ? "ok" : "FAIL", cm_ms, waited ? "ok" : "FAIL");

        /* 8b. the rest, with the big entry (waits for the writer, writes the filling buffer, then itself) */
        for (int i = BIG; i < NW; i++) {
            lazymesh_evict_ex(W[i].m, 1, 0);
            if (i == BIG) {
                CHECK(!wb_fly && wb_len == 0 && wb_base == cache_end && wb_ent0 == ent_n,
                      "8b: big entry: fly %p len %u base %u end %u", (void *)wb_fly, wb_len, wb_base, cache_end);
                CHECK(file_size() == (long)cache_end, "8b: big entry: file %ld end %u", file_size(), cache_end);
            }
        }
        int lazy_now = lazy_count - lc0;
        CHECK(lazy_now == NW - (nfly + nact), "8b: %d lazy, want %d", lazy_now, NW - (nfly + nact));
        uint32_t nw = host_pwrite_calls - w0;
        CHECK(cache_end == ce0 + total, "8b: cache_end %u, want %u", cache_end, ce0 + total);
        uint32_t nwr = host_wr_calls - wr0;
        CHECK(nw <= total / WB_SIZE + 6 && nwr >= 2, "8b: %u pwrites (%u by the writer) for %u KB", nw, nwr,
              total >> 10);
        wb_inv("8b");
        /* every mesh not reloaded in 8a is lazy; reload a third more (some still in the buffer) */
        okr = 1;
        for (int i = 1; i < NW; i += 3) {
            lazymesh_need(W[i].m);
            okr &= same(&W[i], "8b reload", i);
        }
        int ncommit = commit_all(200);
        CHECK(ncommit > 0 && !wb_fly && wb_len == 0, "8b: commit loop %d, fly %p len %u", ncommit, (void *)wb_fly,
              wb_len);
        idx_read(&ih);
        wb_inv("8b commit");
        printf("8b. %d meshes (%u KB, one > buffer) in %u pwrites (%u buffers to the writer); reloads %s; index "
               "covers all after %d commit calls (%u entries, %u KB): %s\n",
               NW, total >> 10, nw, nwr, okr ? "ok" : "FAIL", ncommit, ih.n, ih.committed >> 10,
               ih.committed == cache_end ? "ok" : "FAIL");

        /* 8c. failed write on the writer thread, with entries in both buffers */
        static tmesh F[6];
        for (int i = 0; i < 6; i++)
            make_mesh(&F[i], 1000 + i);
        uint32_t good_end = wb_base;
        int good_n = wb_ent0;
        lazymesh_evict_ex(F[0].m, 1, 0);
        lazymesh_evict_ex(F[1].m, 1, 0);
        host_wr_hold = 1;
        for (int i = 0; i < 10 && !wb_fly; i++) /* quiet calls: the filling buffer goes to the writer */
            lazymesh_commit();
        CHECK(wb_fly && wb_fly_st == WB_BUSY && wb_fly_ent == ent_n, "8c: commit handed over (fly %p)",
              (void *)wb_fly);
        lazymesh_evict_ex(F[2].m, 1, 0);
        lazymesh_evict_ex(F[3].m, 1, 0);
        host_pwrite_fail = 1;
        host_wr_hold = 0;
        for (int i = 0; i < 1000 && wb_fly_st == WB_BUSY; i++)
            usleep(1000);
        lazymesh_evict_ex(F[4].m, 1, 0); /* sees the failure: stays in RAM */
        CHECK(wb_failed && !lz_ready && resident(&F[4]) && wb_fly && wb_fly_st == WB_ERR_SEEN && wb_len > 0,
              "8c: failed %d ready %d F4 resident %d fly %p st %d len %u", wb_failed, lz_ready, resident(&F[4]),
              (void *)wb_fly, wb_fly_st, wb_len);
        for (int i = 0; i < 6 && lz_dirty; i++)
            lazymesh_commit();
        idx_read(&ih);
        CHECK(!lz_dirty && ih.committed == good_end && ih.n == (uint32_t)good_n && wb_base == good_end,
              "8c: index %u/%u n %u/%d dirty %d", ih.committed, good_end, ih.n, good_n, lz_dirty);
        wb_inv("8c");
        p0 = host_pread_calls;
        lazymesh_need(F[0].m);
        lazymesh_need(F[2].m);
        okr = same(&F[0], "8c failed writer buffer", 0) & same(&F[2], "8c filling buffer", 2);
        CHECK(okr && host_pread_calls == p0, "8c: buffered data after the failure");
        printf("8c. writer's write failed: eviction stopped, index stays at %u KB, both buffers kept and readable: %s\n",
               good_end >> 10, okr && wb_failed && ih.committed == good_end ? "ok" : "FAIL");

        /* 8d. boot done: the retry writes the writer's buffer, then the filling one; all freed, writer ends */
        host_pwrite_fail = 0;
        port_boot_done = 1;
        lazymesh_commit();
        CHECK(!wb_buf && !wb_fly && !wb_spare && !wb_failed && !wb_async, "8d: boot done: buf %p fly %p spare %p",
              (void *)wb_buf, (void *)wb_fly, (void *)wb_spare);
        int gone = writer_gone();
        CHECK(gone, "8d: writer thread still running");
        CHECK(file_size() == (long)cache_end, "8d: file %ld end %u", file_size(), cache_end);
        ncommit = commit_all(20);
        idx_read(&ih);
        CHECK(ncommit > 0, "8d: after retry idx %u/%u n %u/%d", ih.committed, cache_end, ih.n, ent_n);
        okr = 1;
        for (int i = 0; i < 4; i++) {
            lazymesh_need(F[i].m);
            okr &= same(&F[i], "8d F", i);
        }
        for (int i = 0; i < NW; i++) {
            lazymesh_need(W[i].m);
            okr &= same(&W[i], "8d from the card", i);
        }
        printf("8d. boot done: retry wrote %u KB in order, buffers freed, writer ended %s; index covers all (%u "
               "entries); data from the card %s\n",
               (cache_end - good_end) >> 10, gone ? "ok" : "FAIL", ih.n, okr ? "ok" : "FAIL");
        CHECK(live_blocks - live0 == mesh_vecs(W, NW) + mesh_vecs(F, 6), "8d: blocks %ld, want %ld",
              live_blocks - live0, mesh_vecs(W, NW) + mesh_vecs(F, 6));

        /* 8e. exit path during boot: commit_final waits for the writer and writes everything */
#define NE 400
        static tmesh E[NE];
        long live1 = live_blocks;
        wb_phase();
        for (int i = 0; i < NE; i++)
            make_mesh(&E[i], 3000 + i * 7);
        host_wr_hold = 1;
        k = 0;
        while (k < NE && !(wb_fly && wb_len > 0))
            lazymesh_evict_ex(E[k++].m, 1, 0);
        CHECK(wb_fly && wb_len > 0, "8e: no buffer with the writer (%d meshes)", k);
        settled_committed = 0; /* the final call commits (settled, not committed yet) */
        ev_job.final = 1;
        ev_job.done = 0;
        pthread_create(&th, NULL, ev_thread, NULL);
        usleep(50000);
        int fwait = !ev_job.done;
        host_wr_hold = 0;
        pthread_join(th, NULL);
        ev_job.final = 0;
        idx_read(&ih);
        CHECK(fwait && ih.committed == cache_end && ih.n == (uint32_t)ent_n && !wb_fly && wb_len == 0,
              "8e: final commit: waited %d idx %u/%u n %u/%d fly %p len %u", fwait, ih.committed, cache_end, ih.n, ent_n,
              (void *)wb_fly, wb_len);
        port_boot_done = 1;
        lazymesh_commit();
        gone = writer_gone();
        CHECK(!wb_buf && gone, "8e: boot done: buf %p writer gone %d", (void *)wb_buf, gone);
        okr = 1;
        for (int i = 0; i < k; i++) {
            lazymesh_need(E[i].m);
            okr &= same(&E[i], "8e", i);
        }
        printf("8e. exit path during boot: waited for the writer %s, index covers all %s, data %s\n",
               fwait ? "ok" : "FAIL", ih.committed == cache_end ? "ok" : "FAIL", okr ? "ok" : "FAIL");

        /* 8f. stress: slow writer, a reader thread on random entries and the commit thread meanwhile */
        static tmesh S[400];
        wb_phase();
        for (int i = 0; i < 400; i++)
            make_mesh(&S[i], 5000 + i * 3);
        rd_e0 = ent_n;
        rd_stop = cm_stop = 0;
        rd_n = rd_bad = rd_ram = 0;
        host_wr_delay_us = 3000;
        wr0 = host_wr_calls;
        pthread_t rth, cth;
        pthread_create(&rth, NULL, rd_thread, NULL);
        pthread_create(&cth, NULL, cm_thread, NULL);
        for (int i = 0; i < 400; i++) {
            lazymesh_evict_ex(S[i].m, 1, 0);
            if (i % 50 == 49)
                usleep(5000);
        }
        usleep(20000);
        port_boot_done = 1;
        usleep(20000);
        rd_stop = 1;
        pthread_join(rth, NULL);
        cm_stop = 1;
        pthread_join(cth, NULL);
        host_wr_delay_us = 0;
        lazymesh_commit();
        gone = writer_gone();
        ncommit = commit_all(50);
        idx_read(&ih);
        okr = 1;
        for (int i = 0; i < 400; i++) {
            lazymesh_need(S[i].m);
            okr &= same(&S[i], "8f", i);
        }
        CHECK(rd_bad == 0 && rd_n > 100 && !wb_buf && gone && ncommit > 0,
              "8f: reads %u bad %u, buf %p gone %d commit %d", rd_n, rd_bad, (void *)wb_buf, gone, ncommit);
        printf("8f. stress: %u writer writes, %u concurrent entry reads (%u from RAM), %u bad; index covers all %s; "
               "data %s\n",
               host_wr_calls - wr0, rd_n, rd_ram, rd_bad, ncommit > 0 ? "ok" : "FAIL", okr ? "ok" : "FAIL");

        /* 8g. no RAM for the second buffer: the filling buffer is written on the evicting thread */
#define NG 300
        static tmesh G[NG];
        wb_phase();
        for (int i = 0; i < NG; i++)
            make_mesh(&G[i], 7000 + i * 11);
        lazymesh_evict_ex(G[0].m, 1, 0);
        CHECK(wb_buf != NULL, "8g: first buffer");
        host_soft_fail_wb = 1;
        wr0 = host_wr_calls;
        uint32_t pw0 = host_pwrite_calls;
        for (int i = 1; i < NG; i++)
            lazymesh_evict_ex(G[i].m, 1, 0);
        CHECK(!wb_async && wb_async_tried && !wb_fly && host_wr_calls == wr0 && host_pwrite_calls > pw0,
              "8g: async %d fly %p writer writes %u", wb_async, (void *)wb_fly, host_wr_calls - wr0);
        wb_inv("8g");
        ncommit = commit_all(20); /* without a writer the commit writes the filling buffer itself */
        port_boot_done = 1;
        lazymesh_commit();
        okr = 1;
        for (int i = 0; i < NG; i++) {
            lazymesh_need(G[i].m);
            okr &= same(&G[i], "8g", i);
        }
        CHECK(ncommit > 0 && !wb_buf, "8g: commit %d buf %p", ncommit, (void *)wb_buf);
        printf("8g. no second buffer: %u writes on the evicting thread, index covers all %s, data %s\n",
               host_pwrite_calls - pw0, ncommit > 0 ? "ok" : "FAIL", okr ? "ok" : "FAIL");
        long want = mesh_vecs(E, NE) + mesh_vecs(S, 400) + mesh_vecs(G, NG);
        CHECK(live_blocks - live1 == want, "8: blocks %ld, want %ld (a buffer left?)", live_blocks - live1, want);
        lz_ready = 1; /* section 5 re-evicts */
    }

    test_shade();

    /* 5. a damaged entry */
    {
        reevict_all();
        int i = 5;
        lazy_rec *r = find(M[i].m, 0);
        CHECK(r != NULL, "mesh 5 not lazy");
        if (r) {
            const cache_ent *c = &ents[r->ent];
            uint8_t x = 0;
            CHECK(pread(cache_fd, &x, 1, c->off + 3) == 1, "pread");
            x ^= 0x55;
            CHECK(pwrite(cache_fd, &x, 1, c->off + 3) == 1, "pwrite");
            lazymesh_need(M[i].m);
            int gone = access(INDEX_PATH, F_OK) != 0;
            CHECK(!resident(&M[i]) && lz_bad && gone, "damaged entry: resident %d bad %d index gone %d",
                  resident(&M[i]), lz_bad, gone);
            printf("5. damaged entry: mesh stays empty, index dropped: %s\n",
                   !resident(&M[i]) && lz_bad && gone ? "ok" : "FAIL");
        }
    }
    if (ext_run)
        test_ext();
    /* 6. qcache chunk size = newlib request2size */
    {
        int e = 0;
        for (size_t n = 0; n <= 600; n++) {
            uint32_t nb = (uint32_t)(n + 11 < 23 ? 16 : (n + 11) & ~(size_t)7); /* libc.a: cmp r3(n+11), #22; bhi */
            uint32_t q = n + 11 <= 22 ? 16u : (uint32_t)((n + 11) & ~(size_t)7); /* warband.c qc_req2chunk */
            e += nb != q || (nb - 4) < n || (nb & 7);
        }
        CHECK(!e, "request2size");
        printf("6. qcache chunk size formula: %s\n", e ? "FAIL" : "ok");
    }
    printf("%s: %d failures\n", fails ? "FAILED" : "ALL OK", fails);
    return fails != 0;
}
