/*
 * meshlod.c - distant models are drawn with fewer triangles
 *
 * The engine's own low detail models are few: of the 475,000 triangles of 1257 AD's Antioch 25,000 have one, and the
 * port draws scene props at full detail always. Here every model of 100 triangles and more gets up to four shorter
 * index lists (meshoptimizer's simplifier) over the vertices it already has, each with the largest distance its
 * surface, its picture or the light in its corners moved. Only in streamed scenes (lazymesh.c): the world map's ground
 * is one mesh beside the other, and their borders must meet. After fill_buffers a draw record gets the shortest list whose error is under LOD_PX pixels at the
 * model's distance; nothing else of the engine changes.
 *
 * The lists are made in batches in one block of memory taken at the start: big scenes leave newlib in small pieces. The
 * GL thread copies what a batch needs from memory or from the mesh cache, a thread of low priority simplifies, the GL
 * thread puts the lists into buffers. Until then a model is drawn whole. Off: ux0:data/warband/nomeshlod.
 */
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include "../lib/meshoptimizer/meshoptimizer.h"
#include "meshlod.h"
#include "occlude.h"

void *malloc_warband(size_t n);
void free_warband(void *p);
int port_flag(const char *name);
void glGenBuffers_mt(int n, uint32_t *ids);
void glDeleteBuffers_mt(int n, const uint32_t *ids);
void glBindBuffer_mt(uint32_t target, uint32_t id);
void glBufferData_mt(uint32_t target, int size, const void *data, uint32_t usage);
void c87_prio_done(void); /* c87.c */
extern void *vgl_oom_dummy;

#define LEVELS 4
#define MIN_TRIS 100
#define LOD_PX 1.5f
#define SLOTS 4096 /* power of two */
#define ARENA_KB 1536
#define COPY_KB 512 /* of it for the copies of one batch */
#define BATCH 64
#define SHAPES_KB 320 /* the shapes for occlude.c */
#define SHAPE_R 3.0f /* m */
#define SHAPE_TRIS 400
#define SEE_THROUGH 0x3718 /* material flags: no depth, blend, alpha test */
#define BLENDED 0x700
/* the simplifier's own, two index lists, the result: as measured, and the most it can take (a two sided model) */
#define VF 6 /* floats of a copied corner: place, texture place, brightness */
#define NEED_A(nv, nf) ((nv) * 256u + (nf) * 58u)
#define NEED_B(nv, nf) ((nv) * 222u + (nf) * 104u)
#define NEED(nv, nf) ((NEED_A(nv, nf) > NEED_B(nv, nf) ? NEED_A(nv, nf) : NEED_B(nv, nf)) + 20000u)
#define LISTS(nf) ((nf) * 15u + 16u) /* the finished lists of a model, at most */
#define DEAD ((lod_ent *)1)

typedef struct lod_ent {
    const uint8_t *mesh; /* the owner of the faces; NULL: gone while its lists were made */
    float *vtx;          /* in the arena: x y z u v per corner; then all its lists */
    uint16_t *src;
    uint32_t nv, nf, ver; /* ver: the faces' version, mesh + 0x228 */
    uint8_t state, nl;
    float c[3], r;
    float err[LEVELS];
    uint32_t cnt[LEVELS], ibo[LEVELS];
    occ_shape occ;
    uint8_t clear; /* its material can be seen through */
} lod_ent;
enum { ST_WAIT, ST_LIVE, ST_NONE };
enum { PH_FILL, PH_WORK, PH_SEND }; /* the arena belongs to: the GL thread, the worker, the GL thread */

static lod_ent *tab[SLOTS];
static uint32_t tab_n;
static uint8_t *arena, *wk_top, *wk_end, *shapes; /* finished lists grow down from the arena's end to wk_end */
static uint32_t slack; /* bytes left for more lists while every model of the batch still finds its room */
static uint32_t shapes_n;
static uint32_t top; /* bytes of copies */
static lod_ent *bt[BATCH];
static uint32_t bt_n;
static volatile int phase;
static uint32_t trash[4096], trash_n;
#define WANT 8
static const uint8_t *want[WANT]; /* drawn without an entry: lazymesh.c brings their data */
static uint32_t want_n;
static SceKernelLwMutexWork mtx;
static SceUID sema = -1;
static int state = -1;
#ifndef WARBAND_RELEASE
static uint32_t s_none, s_big, s_wkmax;
static uint32_t s_made, s_us, s_tris, s_ltris, s_kb, s_drawn, s_was, s_rec, s_hit, s_fr, s_drop;
#endif
#define LOCK() sceKernelLockLwMutex(&mtx, 1, NULL)
#define UNLOCK() sceKernelUnlockLwMutex(&mtx, 1)

static void meshlod_forget_locked(const uint8_t *m);
static inline uint32_t slot(const uint8_t *m) { return ((uint32_t)(uintptr_t)m >> 3) * 2654435761u >> 20; }
static lod_ent *lookup(const uint8_t *m) {
    for (uint32_t i = slot(m), k = 0; k < SLOTS; k++, i = (i + 1) & (SLOTS - 1)) {
        if (!tab[i])
            return NULL;
        if (tab[i] != DEAD && tab[i]->mesh == m)
            return tab[i];
    }
    return NULL;
}

/* the simplifier frees in reverse order */
static void *wk_alloc(size_t n) {
    uint8_t *p = (uint8_t *)(((uintptr_t)wk_top + 15) & ~(uintptr_t)15);
    if (p + n > wk_end)
        return malloc_warband(n);
    wk_top = p + n;
#ifndef WARBAND_RELEASE
    if ((uint32_t)(wk_top - arena) > s_wkmax)
        s_wkmax = (uint32_t)(wk_top - arena);
#endif
    return p;
}
static void wk_free(void *p) {
    if ((uint8_t *)p >= arena && (uint8_t *)p < arena + ARENA_KB * 1024)
        wk_top = p;
    else if (p)
        free_warband(p);
}

/* the larger triangles of a model, from a list that is near enough to it */
static void shape(lod_ent *e, const uint16_t *t, uint32_t ni) {
    enum { NV = 700, HS = 2048 };
    float *v = wk_alloc(NV * 12), amin = 0.3f;
    uint16_t *o = wk_alloc(SHAPE_TRIS * 6), *tb = wk_alloc(HS * 2);
    uint32_t n, nv;
again:
    n = nv = 0;
    memset(tb, 0xff, HS * 2);
    for (uint32_t i = 0; i < ni; i += 3) {
        const float *a = e->vtx + t[i] * VF, *b = e->vtx + t[i + 1] * VF, *c = e->vtx + t[i + 2] * VF;
        float u[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] }, w[3] = { c[0] - a[0], c[1] - a[1], c[2] - a[2] };
        float x = u[1] * w[2] - u[2] * w[1], y = u[2] * w[0] - u[0] * w[2], z = u[0] * w[1] - u[1] * w[0];
        if (x * x + y * y + z * z < 4 * amin * amin)
            continue;
        if (n == SHAPE_TRIS || nv > NV - 3) {
            amin *= 1.6f;
            goto again;
        }
        for (int k = 0; k < 3; k++) { /* corners at one place are one vertex here */
            const float *q = e->vtx + t[i + k] * VF;
            uint32_t h[3];
            memcpy(h, q, 12);
            uint32_t at = ((h[0] * 73856093u ^ h[1] * 19349663u ^ h[2] * 83492791u) >> 7) % HS;
            while (tb[at] != 0xffff && memcmp(v + tb[at] * 3, q, 12))
                at = (at + 1) % HS;
            if (tb[at] == 0xffff) {
                memcpy(v + nv * 3, q, 12);
                tb[at] = (uint16_t)nv++;
            }
            o[n * 3 + k] = tb[at];
        }
        n++;
    }
    uint32_t bytes = (nv * 12 + n * 6 + 3) & ~3u;
    if (n < 2 || shapes_n + bytes > SHAPES_KB * 1024u)
        return;
    float *d = (float *)(shapes + shapes_n);
    shapes_n += bytes;
    memcpy(d, v, nv * 12);
    memcpy(d + nv * 3, o, n * 6);
    e->occ = (occ_shape){ d, (const uint16_t *)(d + nv * 3), (uint16_t)nv, (uint16_t)n };
}

static void make(lod_ent *e) {
    static const float step[LEVELS] = { 0.03f, 0.1f, 0.3f, 0.8f }; /* m */
    float lo[3] = { 1e9f, 1e9f, 1e9f }, hi[3] = { -1e9f, -1e9f, -1e9f };
    for (uint32_t i = 0; i < e->nv; i++)
        for (int k = 0; k < 3; k++) {
            float v = e->vtx[i * VF + k];
            lo[k] = v < lo[k] ? v : lo[k];
            hi[k] = v > hi[k] ? v : hi[k];
        }
    float ext = 0, r2 = 0;
    for (int k = 0; k < 3; k++) {
        float d = hi[k] - lo[k];
        e->c[k] = (lo[k] + hi[k]) * 0.5f;
        r2 += d * d * 0.25f;
        ext = d > ext ? d : ext;
    }
    e->r = sqrtf(r2);
    if (!(ext > 1e-3f && ext < 1e4f))
        return;
    uint32_t ni = e->nf * 3, room = e->nv * VF * 4 + ni * 2, kept = 0; /* the lists take the copy's place at the end */
    wk_top = (uint8_t *)e->vtx + room;
    uint16_t *keep = wk_alloc(room);
    unsigned *cur = wk_alloc(ni * 4), *out = wk_alloc(ni * 4);
    double aw = 0, at = 0;
    for (uint32_t i = 0; i < ni; i += 3) {
        const float *p = e->vtx + (cur[i] = e->src[i]) * VF, *q = e->vtx + (cur[i + 1] = e->src[i + 1]) * VF,
                    *r = e->vtx + (cur[i + 2] = e->src[i + 2]) * VF;
        float u[5], w[5];
        for (int k = 0; k < 5; k++)
            u[k] = q[k] - p[k], w[k] = r[k] - p[k];
        float x = u[1] * w[2] - u[2] * w[1], y = u[2] * w[0] - u[0] * w[2], z = u[0] * w[1] - u[1] * w[0];
        aw += sqrtf(x * x + y * y + z * z);
        at += fabsf(u[3] * w[4] - u[4] * w[3]);
    }
    /* a texture that slides counts half of the way it slides; a tenth more or less light on a corner as 20 cm: three
     * quarters of the triangles of 1257 AD's towns have their shadows in the corners */
    float s = at > 1e-9 ? sqrtf((float)(aw / at)) / ext : 0.0f, wt[3] = { 0.5f, 0.5f, 2.0f };
    for (uint32_t i = 0; i < e->nv; i++)
        e->vtx[i * VF + 3] *= s, e->vtx[i * VF + 4] *= s, e->vtx[i * VF + 5] /= ext;
    float acc = 0;
    for (int k = 0; k < LEVELS && e->nf >= MIN_TRIS; k++) {
        float left = (step[k] - acc) / ext, err = 0;
        if (step[k] > ext * 0.3f)
            break;
        if (left <= 0)
            continue;
        uint32_t g = meshopt_simplifyWithAttributes(out, cur, ni, e->vtx, e->nv, VF * 4, e->vtx + 3, VF * 4, wt, 3, NULL, 0, left,
                                                    meshopt_SimplifyPermissive, &err);
        if (g < 36 || (kept + g) * 2 > room || (kept + g) * 2 > e->nf * 15)
            break;
        if (g >= ni * 4 / 5)
            continue;
        for (uint32_t i = 0; i < g; i++)
            keep[kept + i] = (uint16_t)out[i];
        kept += g;
        acc += err * ext;
        e->err[e->nl] = acc;
        e->cnt[e->nl++] = g;
        memcpy(cur, out, g * sizeof(*cur));
        ni = g;
    }
    if (e->r >= SHAPE_R && !e->clear && occlude_on()) {
        const uint16_t *t = e->src;
        uint32_t n = e->nf * 3, at_ = 0;
        for (int k = 0; k < e->nl && e->err[k] <= 0.15f; k++) {
            t = keep + at_;
            n = e->cnt[k];
            at_ += n;
        }
        shape(e, t, n);
    }
    wk_end -= (kept * 2 + 15) & ~15u;
    memmove(wk_end, keep, kept * 2);
    e->vtx = (float *)wk_end;
}

static int worker(SceSize n, void *p) {
    (void)n, (void)p;
    for (;;) {
        sceKernelWaitSema(sema, 1, NULL);
        if (phase != PH_WORK)
            continue;
        __sync_synchronize();
#ifndef WARBAND_RELEASE
        uint32_t t0 = sceKernelGetProcessTimeLow();
#endif
        wk_end = arena + ARENA_KB * 1024;
        for (uint32_t i = bt_n; i-- > 0;) /* the last copy first: what lies behind a copy is free */
            if (bt[i]->mesh)
                make(bt[i]);
#ifndef WARBAND_RELEASE
        s_made += bt_n;
        s_us += sceKernelGetProcessTimeLow() - t0;
#endif
        __sync_synchronize();
        phase = PH_SEND;
    }
    return 0;
}

static int start(void) {
    if (state < 0) {
        state = 0;
        if (!port_flag("nomeshlod") && sceKernelCreateLwMutex(&mtx, "meshlod", 0, 0, NULL) >= 0) {
            sema = sceKernelCreateSema("meshlod", 0, 0, 0x7FFFFFFF, NULL);
            SceUID th = sema >= 0 ? sceKernelCreateThread("meshlod", worker, 180, 0x8000, 0, 0, NULL) : -1;
            if (th >= 0 && sceKernelStartThread(th, 0, NULL) >= 0) {
                meshopt_setAllocator(wk_alloc, wk_free);
                arena = malloc_warband((ARENA_KB + SHAPES_KB) * 1024);
                shapes = arena + ARENA_KB * 1024;
                state = arena != NULL;
                if (state)
                    occlude_start();
            }
        }
        sceClibPrintf("[mlod] %s\n", state ? "on" : "off");
    }
    return state;
}

static inline const uint8_t *owner(const uint8_t *m, unsigned flag) {
    for (int d = 0; m && !m[flag] && d < 8; d++)
        m = *(const uint8_t *const *)(m + 0xa0);
    return m && m[flag] ? m : NULL;
}

const uint8_t *meshlod_want(void) { return want_n ? want[--want_n] : NULL; } /* GL thread */
static void enter(lod_ent *e) {
    LOCK();
    uint32_t i = slot(e->mesh);
    while (tab[i] && tab[i] != DEAD)
        i = (i + 1) & (SLOTS - 1);
    tab[i] = e;
    tab_n++;
    UNLOCK();
}
void meshlod_never(const uint8_t *f) { /* it is drawn whole, always */
    lod_ent *e = malloc_warband(sizeof(*e));
    if (!e)
        return;
    memset(e, 0, sizeof(*e));
    e->mesh = f;
    e->ver = *(const uint32_t *)(f + 0x228);
    e->state = ST_NONE;
    enter(e);
#ifndef WARBAND_RELEASE
    s_none++;
#endif
}
int meshlod_known(const uint8_t *m) {
    int r = 0;
    LOCK();
    for (uint32_t i = slot(m), k = 0; k < SLOTS && tab[i] && !r; k++, i = (i + 1) & (SLOTS - 1))
        r = tab[i] != DEAD && tab[i]->mesh == m;
    UNLOCK();
    return r;
}
/* GL thread. Room for the copy of a mesh; raw: its three vectors one after the other, as the mesh cache has them, will be
 * read there first. NULL: not in this batch */
void *meshlod_room(const uint8_t *f, uint32_t cn, uint32_t vn, uint32_t fn, int raw) {
    uint32_t nf = fn / 6, nc = cn / 72, copy = nc * VF * 4 + nf * 6;
    if (nf < 2 || !nc || !vn || nc >= 0x10000) {
        meshlod_never(f);
        return NULL;
    }
    if (copy + NEED(nc, nf) > ARENA_KB * 1024u || cn + vn + fn > ARENA_KB * 1024u) {
#ifndef WARBAND_RELEASE
        s_big++;
#endif
        meshlod_never(f);
        return NULL;
    }
    if (phase != PH_FILL || bt_n == BATCH || (bt_n && top + copy > COPY_KB * 1024u) ||
        (bt_n && slack < LISTS(nf)) || top + copy + NEED(nc, nf) > ARENA_KB * 1024u || (raw && top + cn + vn + fn > ARENA_KB * 1024u))
        return NULL;
    return arena + top;
}
/* GL thread, after meshlod_room: the vectors may lie in the room itself */
void meshlod_note(const uint8_t *f, const uint8_t *cb, uint32_t cn, const uint8_t *vb, uint32_t vn, const uint8_t *fb, uint32_t fn) {
    uint32_t nf = fn / 6, nc = cn / 72, nv = vn / 24;
    float *o = (float *)(arena + top);
    int ok = 1, a0 = 255, a1 = 0;
    for (uint32_t i = 0; i < nc && ok; i++) { /* 24 bytes from 72: never overtakes */
        const uint8_t *s = cb + i * 72;
        uint32_t ix = *(const uint16_t *)(s + 0x38);
        float uv[3];
        memcpy(uv, s + 48, 8);
        uv[2] = (s[60] + s[61] + s[62]) * (1.0f / 765.0f);
        a0 = s[63] < a0 ? s[63] : a0, a1 = s[63] > a1 ? s[63] : a1;
        if ((ok = ix < nv)) {
            memcpy(o + i * VF, vb + ix * 24, 12);
            memcpy(o + i * VF + 3, uv, 12);
        }
    }
    const uint8_t *mt = *(const uint8_t *const *)(f + 0x134);
    if (mt && (*(const uint32_t *)(mt + 0xa4) & BLENDED) && a1 - a0 > 16) { /* it fades out from corner to corner, on another one */
        meshlod_never(f);
        return;
    }
    uint16_t *src = (uint16_t *)(o + nc * VF);
    memmove(src, fb, nf * 6);
    for (uint32_t i = 0; i < nf * 3 && ok; i++)
        ok = src[i] < nc;
    lod_ent *e = ok ? malloc_warband(sizeof(*e)) : NULL;
    if (!e) {
        if (!ok)
            meshlod_never(f);
        return;
    }
    memset(e, 0, sizeof(*e));
    e->mesh = f;
    e->nf = nf;
    e->nv = nc;
    e->ver = *(const uint32_t *)(f + 0x228);
    e->state = ST_WAIT;
    const uint8_t *mat = *(const uint8_t *const *)(f + 0x134);
    e->clear = !mat || (*(const uint32_t *)(mat + 0xa4) & SEE_THROUGH);
    e->vtx = o;
    e->src = src;
    top = (top + nc * VF * 4 + nf * 6 + 15) & ~15u;
    uint32_t left = ARENA_KB * 1024u - (top + NEED(nc, nf) < ARENA_KB * 1024u ? top + NEED(nc, nf) : ARENA_KB * 1024u);
    slack = bt_n && slack - LISTS(nf) < left ? slack - LISTS(nf) : left;
    bt[bt_n++] = e;
    enter(e);
}
/* GL thread, after what was wanted in this frame */
void meshlod_go(int more) {
    static uint32_t was;
    int full = bt_n == was; /* nothing joined in this frame: what still waits needs the room these have */
    was = bt_n;
    if (phase == PH_FILL && bt_n && (!more || full || top > COPY_KB * 512u || bt_n > BATCH / 2)) {
        __sync_synchronize();
        phase = PH_WORK;
        sceKernelSignalSema(sema, 1);
    }
}

static void drop(uint32_t i) { /* locked */
    lod_ent *e = tab[i];
    tab[i] = tab[(i + 1) & (SLOTS - 1)] ? DEAD : NULL;
    tab_n--;
    if (e->state == ST_WAIT) {
        e->mesh = NULL; /* meshlod_begin frees it */
        return;
    }
    if (e->state == ST_LIVE)
        for (int k = 0; k < e->nl; k++)
            if (e->ibo[k] && trash_n < sizeof(trash) / sizeof(trash[0]))
                trash[trash_n++] = e->ibo[k];
    free_warband(e);
#ifndef WARBAND_RELEASE
    s_drop++;
#endif
}
static void meshlod_forget_locked(const uint8_t *m) {
    for (uint32_t i = slot(m), k = 0; k < SLOTS && tab[i]; k++, i = (i + 1) & (SLOTS - 1))
        if (tab[i] != DEAD && tab[i]->mesh == m) {
            drop(i);
            break;
        }
}
void meshlod_forget(const uint8_t *m) { /* any thread: the mesh is destroyed */
    if (state != 1 || !tab_n)
        return;
    LOCK();
    meshlod_forget_locked(m);
    UNLOCK();
}
static volatile int all_out;
void meshlod_left_mission(void) { all_out = 1; } /* the next scene makes its own */

/* GL thread, before fill_buffers: finished lists go to buffers */
void meshlod_begin(void) {
    if (state != 1)
        return;
    if (all_out) {
        all_out = 0;
        while (phase == PH_WORK)
            sceKernelDelayThread(1000);
        occlude_reset();
        LOCK();
        shapes_n = 0;
        for (uint32_t i = 0; i < SLOTS; i++)
            if (tab[i] && tab[i] != DEAD) {
                if (trash_n > sizeof(trash) / sizeof(trash[0]) - LEVELS) {
                    glDeleteBuffers_mt((int)trash_n, trash);
                    trash_n = 0;
                }
                drop(i);
            }
        memset(tab, 0, sizeof(tab));
        UNLOCK();
    }
    if (trash_n) {
        LOCK();
        glDeleteBuffers_mt((int)trash_n, trash);
        trash_n = 0;
        UNLOCK();
    }
    if (phase != PH_SEND)
        return;
    __sync_synchronize();
    LOCK();
    for (uint32_t sent = 0; bt_n && sent < 128 * 1024;) {
        lod_ent *e = bt[--bt_n];
        if (!e->mesh) {
            free_warband(e);
            continue;
        }
        const uint16_t *idx = (const uint16_t *)e->vtx;
        uint32_t at = 0, all = 0, hi = 0;
        for (int k = 0; k < e->nl; k++)
            all += e->cnt[k];
        for (uint32_t i = 0; i < all; i++)
            hi = idx[i] > hi ? idx[i] : hi;
        if (hi >= e->nv) { /* never seen; the GPU would read outside the vertices */
            sceClibPrintf("[mlod] a list is not right, left out\n");
            e->nl = 0;
        }
        int nl = 0;
        for (; nl < e->nl; nl++) {
            uint32_t id = 0;
            glGenBuffers_mt(1, &id);
            if (!id)
                break;
            glBindBuffer_mt(0x8893, id);
            c87_prio_done(); /* the engine's last buffer: its mesh may be gone by now */
            glBufferData_mt(0x8893, (int)e->cnt[nl] * 2, idx + at, 0x88E4);
            const void *p = *(const void *const *)(uintptr_t)id; /* vitaGL: the id is its buffer record */
            if (!p || p == vgl_oom_dummy) {
                glDeleteBuffers_mt(1, &id);
                break;
            }
            e->ibo[nl] = id;
            at += e->cnt[nl];
        }
        sent += at * 2;
        e->nl = (uint8_t)nl;
        e->vtx = NULL;
        e->state = nl ? ST_LIVE : ST_NONE;
#ifndef WARBAND_RELEASE
        s_kb += at * 2 >> 10;
#endif
    }
    UNLOCK();
    if (!bt_n) {
        top = 0;
        phase = PH_FILL;
    }
}

/* GL thread, on the map of a mod: the block of memory now, while newlib still has one. In a big scene it would come from
 * memory without a cache, and the lists took ten times as long. */
void meshlod_early(void) {
    if (state < 0)
        start();
}

/* GL thread, after fill_buffers: the records of every view choose their list */
void meshlod_choose(uint8_t *rend, unsigned count) {
    if (!start())
        return;
    want_n = 0;
    static float px = -1.0f;
    if (px < 0) {
        px = LOD_PX;
#ifndef WARBAND_RELEASE
        static const char *const nm[3] = { "lodpx1", "lodpx2", "lodpx3" };
        for (int i = 0; i < 3; i++)
            if (port_flag(nm[i]))
                px = (float)(i + 1);
#endif
    }
    LOCK();
    for (unsigned q = 0; q < count; q++) {
        const uint8_t *ctx = rend + 0x638 + q * 676;
        uint8_t **b = *(uint8_t ***)(ctx + 0x200), **e = *(uint8_t ***)(ctx + 0x204);
        const float *cam = (const float *)(ctx + 0x170);
        float right = *(const float *)(ctx + 0x184), near = *(const float *)(ctx + 0x190);
        float h = near > 1e-4f ? right / near : 0.0f;
        if (!(h > 0.02f && h < 3.0f))
            continue;
        float k = 480.0f / (h * px);
        int occ = q == 0 && occlude_view(ctx, h);
        for (; b && b < e; b++) {
            uint8_t *rec = *b;
            const uint8_t *m = rec ? *(const uint8_t *const *)(rec + 0x834) : NULL;
            if (!m || !(m = owner(m, 0x190)))
                continue;
            uint32_t ni = *(uint32_t *)(rec + 0x81c);
#ifndef WARBAND_RELEASE
            s_rec++;
            s_was += ni / 3;
            s_drawn += ni / 3;
#endif
            const uint8_t *mat = *(const uint8_t *const *)(rec + 4);
            uint32_t mf = mat ? *(const uint32_t *)(mat + 0xa4) : 0;
            if (*(uint32_t *)(rec + 0xc) || (ni < MIN_TRIS * 3 && !occ))
                continue;
            const lod_ent *l = lookup(m);
            if (!l) {
                if (want_n < WANT && tab_n + want_n < SLOTS / 2) {
                    uint32_t w = 0;
                    while (w < want_n && want[w] != m)
                        w++;
                    if (w == want_n)
                        want[want_n++] = m;
                }
                continue;
            }
            if (l->ver != *(const uint32_t *)(m + 0x228)) { /* new faces: made again */
                meshlod_forget_locked(m);
                continue;
            }
            if (l->state != ST_LIVE && !(occ && l->state == ST_NONE && l->r > 0))
                continue;
            const float *f = (const float *)(rec + 0x50); /* its frame: three axes, place */
            float s2 = 0, d2 = 0, mid[3];
            for (int i = 0; i < 3; i++) {
                float n = f[i * 4] * f[i * 4] + f[i * 4 + 1] * f[i * 4 + 1] + f[i * 4 + 2] * f[i * 4 + 2];
                mid[i] = f[12 + i] + f[i] * l->c[0] + f[4 + i] * l->c[1] + f[8 + i] * l->c[2];
                float d = mid[i] - cam[i];
                s2 = n > s2 ? n : s2;
                d2 += d * d;
            }
            float s = sqrtf(s2), d = sqrtf(d2) - l->r * s;
            if (occ) {
                occlude_take(mat && !(mf & SEE_THROUGH) ? &l->occ : NULL, f, mid, l->r * s, d);
            }
            if (l->state != ST_LIVE || *(uint32_t *)(rec + 0x4c) != *(const uint32_t *)(m + 0x238) || ni != l->nf * 3)
                continue;
            int best = -1;
            for (int i = 0; i < l->nl && l->err[i] * s * k < d; i++)
                best = i;
            if (best < 0)
                continue;
            *(uint32_t *)(rec + 0x4c) = l->ibo[best];
            *(uint32_t *)(rec + 0x81c) = l->cnt[best];
#ifndef WARBAND_RELEASE
            s_hit++;
            s_drawn -= l->nf - l->cnt[best] / 3;
#endif
        }
        if (occ)
            occlude_go();
    }
    UNLOCK();
#ifndef WARBAND_RELEASE
    if (++s_fr >= 100) {
        sceClibPrintf("[mlod] /fr: %u records, %u with fewer triangles: %uK -> %uK | models %u (%u never, %u too big), made %u in %u ms, dropped %u, buffers %u KB, arena %u KB used\n",
                      (unsigned)(s_rec / s_fr), (unsigned)(s_hit / s_fr), (unsigned)(s_was / s_fr / 1000), (unsigned)(s_drawn / s_fr / 1000),
                      (unsigned)tab_n, (unsigned)s_none, (unsigned)s_big, (unsigned)s_made, (unsigned)(s_us / 1000), (unsigned)s_drop, (unsigned)s_kb, (unsigned)(s_wkmax >> 10));
        s_rec = s_hit = s_was = s_drawn = s_fr = 0;
    }
#endif
}
