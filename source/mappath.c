/*
 * mappath.c -- the way search of the parties on the world map
 *
 * rglManifold::get_path_bwn_faces 0x1c2860 finds a party's way over the map: a best first search over the map's triangles
 * (41000-45000 of them), each a record of 136 bytes spread over 6.1 MB. A far target, or one that cannot be reached (across
 * the sea), made it look at tens of thousands of them: 80-100 ms in one frame, the stutter seen while riding.
 *
 * Here the same search runs over a copy of what it needs, 32 bytes a face, one cache line each, and with 8 byte heap
 * entries. The arithmetic, the heap's moves and so the order in which faces are looked at are the engine's: the way found
 * is the same one, bit for bit (extras/scripts/mappath_test.sh runs both on the maps of the game and the mods). A target
 * that no way leads to is known from the start: every face carries the number of the piece of land it belongs to.
 *
 * The copy is made at the first search after a map was built and checked against the engine's data while it is made; what
 * does not fit the search here (more than three edges, costs of its own, too many faces) is left to the engine.
 */
#include <stdint.h>
#include <string.h>
#include "mappath.h"
#ifdef MAPPATH_HOST
#include "mappath_host.h"
#else
#include <math.h>
#include <stdlib.h>
#define PA(a) ((void *)(uintptr_t)(a))
#define PLD(a) __builtin_prefetch(a)
#endif
#pragma GCC optimize("no-fast-math")

typedef uint32_t __attribute__((may_alias)) u32a;
typedef float __attribute__((may_alias)) f32a;
#define R32(a) (*(const u32a *)PA(a))
#define RI(a) (*(const int32_t __attribute__((may_alias)) *)PA(a))
#define RF(a) (*(const f32a *)PA(a))

/* rglManifold: vector of faces, vector of edges (36 bytes) */
#define M_FACES 0x0c
#define M_FEND  0x10
#define M_EDGES 0x18
/* its face, 136 bytes: number of edges, then */
#define F_SIZE  136
#define F_EDGE  0x14
#define F_NB    0x28 /* face behind each edge, -1: none */
#define F_COST  0x38
#define F_MID   0x74
#define E_SIZE  36
#define E_MID   0x14 /* what the engine copies to the way's points */

#define NONE 0xffffu
typedef struct {
    uint16_t nb[3];
    uint8_t shut;    /* bit i: the edge costs more than 1000 */
    uint8_t odd;     /* a face leads here that is not behind one of its own edges (odd_from) */
    float x, y, z;
    uint16_t land;   /* number of the piece of land */
    uint16_t seen;   /* search that came here last */
    float g;         /* cost up to here */
    uint16_t from;
    uint16_t pad;
} face_t;
typedef struct { int32_t f; uint32_t face; } que_t;
_Static_assert(sizeof(face_t) == 32, "face_t");

static face_t *fc;
static void *fc_mem;
static que_t *hp;
static int nf, cap, ready; /* ready: 1 usable, -1 this map is left to the engine */
#define ODD_N 256
static uint16_t odd_from[ODD_N], odd_to[ODD_N]; /* three faces on one edge: neighbours one way only */
static int n_odd;
static uint32_t key_faces;
static uint16_t turn;

static inline float vfsqrt(float x) {
#ifdef MAPPATH_HOST
    return sqrtf(x);
#else
    float r;
    __asm__("vsqrt.f32 %0, %1" : "=t"(r) : "t"(x));
    return r;
#endif
}
static inline int32_t bits(float f) {
    int32_t i;
    memcpy(&i, &f, 4);
    return i;
}

void mappath_forget(void) { ready = 0; }
void mappath_drop(void) {
    free(fc_mem);
    free(hp);
    fc_mem = NULL, fc = NULL, hp = NULL;
    cap = ready = 0;
}

static int root(int i) { /* of the union tree kept in g's place while the copy is made */
    uint32_t *p = (uint32_t *)hp;
    while (p[i] != (uint32_t)i)
        i = (int)(p[i] = p[p[i]]);
    return i;
}

static int build(uint32_t mf) {
    uint32_t base = R32(mf + M_FACES), bytes = R32(mf + M_FEND) - base;
    int n = (int)(bytes / F_SIZE);
    if (!base || n < 2 || n >= (int)NONE)
        return 0;
    if (n > cap) {
        mappath_drop();
        fc_mem = malloc((size_t)n * sizeof(face_t) + 31);
        hp = malloc((size_t)HEAP_N * sizeof(que_t) > (size_t)n * 4 ? (size_t)HEAP_N * sizeof(que_t) : (size_t)n * 4);
        if (!fc_mem || !hp) {
            mappath_drop();
            return 0;
        }
        fc = (face_t *)(((uintptr_t)fc_mem + 31) & ~(uintptr_t)31);
        cap = n;
    }
    nf = n;
    n_odd = 0;
    uint32_t *up = (uint32_t *)hp;
    for (int i = 0; i < n; i++) {
        uint32_t f = base + (uint32_t)i * F_SIZE;
        face_t *c = &fc[i];
        c->x = RF(f + F_MID), c->y = RF(f + F_MID + 4), c->z = RF(f + F_MID + 8);
        c->seen = 0, c->shut = 0, c->odd = 0, c->from = 0, c->g = 0, c->pad = 0;
        up[i] = (uint32_t)i;
    }
    for (int i = 0; i < n; i++) {
        uint32_t f = base + (uint32_t)i * F_SIZE;
        face_t *c = &fc[i];
        int e = RI(f);
        if (e < 0 || e > 3)
            return 0;
        for (int k = 0; k < 3; k++) {
            int m = k < e ? RI(f + F_NB + 4 * (uint32_t)k) : -1;
            c->nb[k] = NONE;
            if (m == -1)
                continue;
            if (m < 0 || m >= n || m == i)
                return 0;
            c->nb[k] = (uint16_t)m;
            float cost = RF(f + F_COST + 4 * (uint32_t)k), dx = c->x - fc[m].x, dy = c->y - fc[m].y, dz = c->z - fc[m].z;
            if (!(cost <= 1000.0f))
                c->shut |= (uint8_t)(1 << k);
            else {
                if (bits(cost) != bits(vfsqrt(dx * dx + dy * dy + dz * dz)))
                    return 0;
                int a = root(i), b = root(m);
                if (a != b)
                    up[a > b ? a : b] = (uint32_t)(a > b ? b : a);
            }
            uint32_t g = base + (uint32_t)m * F_SIZE;
            int back = 0;
            for (int j = 0; j < 3 && j < RI(g); j++)
                back |= RI(g + F_NB + 4 * (uint32_t)j) == i;
            if (!back) {
                if (n_odd == ODD_N)
                    return 0;
                fc[m].odd = 1;
                odd_from[n_odd] = (uint16_t)i, odd_to[n_odd++] = (uint16_t)m;
            }
        }
    }
    for (int i = 0; i < n; i++)
        fc[i].land = (uint16_t)root(i);
    /* the engine reads flags of the neighbour too, only for the two masks, which are 0 on the map */
    key_faces = base;
    turn = 0;
    return 1;
}

int mappath_reaches(int a, int b) { /* 0: surely no way */
    const face_t *t = &fc[b];
    int land = fc[a].land;
    if (t->land == land)
        return 1;
    for (int k = 0; t->odd && k < n_odd; k++)
        if (odd_to[k] == b && fc[odd_from[k]].land == land)
            return 1;
    for (int k = 0; k < 3; k++) /* the search ends when it touches the target, also over an edge that is shut */
        if (t->nb[k] != NONE && fc[t->nb[k]].land == land)
            return 1;
    return 0;
}

int mappath_made(void) { return ready; }
int mappath_ready(uint32_t mf) {
    if (ready && (R32(mf + M_FACES) != key_faces || (R32(mf + M_FEND) - key_faces) / F_SIZE != (uint32_t)nf))
        ready = 0;
    if (!ready) {
        ready = build(mf) ? 1 : -1;
        if (ready < 0)
            key_faces = R32(mf + M_FACES), nf = (int)((R32(mf + M_FEND) - key_faces) / F_SIZE);
    }
    return ready > 0;
}

/* the search: 1 found, 0 no way, -1 leave it to the engine (nothing was changed). most: the engine's answer, whether the
 * cost stayed under 10000 */
static int search(int a, int b, int player, int *steps, int *most) {
    if (++turn == 0) {
        for (int i = 0; i < nf; i++)
            fc[i].seen = 0;
        turn = 1;
    }
    const uint16_t now = turn;
    face_t *const F = fc;
    que_t *const H = hp;
    const float ax = F[a].x, ay = F[a].y, az = F[a].z, bx = F[b].x, by = F[b].y, bz = F[b].z;
    const float rest = 1.0f - (player ? 0.8f : 0.25f);
    const int32_t limit = bits(player ? 1000000.0f : 10000.0f);
    float top = 0;
    int n = 1, count = 0;
    F[a].seen = now, F[a].from = (uint16_t)a, F[a].g = 0;
    H[0].f = 0, H[0].face = (uint32_t)a;
    int32_t last = 0;
    while (F[b].seen != now && n > 0 && last < limit) {
        count++;
        const uint32_t cur = H[0].face;
        last = H[0].f;
        const face_t *c = &F[cur];
        for (int k = 0; k < 3; k++)
            if (c->nb[k] != NONE)
                PLD(&F[c->nb[k]]);
        /* std::pop_heap */
        if (--n > 0) {
            const que_t v = H[n];
            int hole = 0, child = 0;
            while (child < (n - 1) / 2) {
                child = 2 * (child + 1);
                child -= H[child].f > H[child - 1].f;
                H[hole] = H[child];
                hole = child;
            }
            if (!(n & 1) && child == (n - 2) / 2) {
                child = 2 * (child + 1);
                H[hole] = H[child - 1];
                hole = child - 1;
            }
            while (hole > 0) {
                int up = (hole - 1) / 2;
                if (!(H[up].f > v.f))
                    break;
                H[hole] = H[up];
                hole = up;
            }
            H[hole] = v;
        }
        const float g = c->g;
        for (int k = 0; k < 3; k++) {
            const uint32_t m = c->nb[k];
            if (m == NONE)
                continue;
            face_t *t = &F[m];
            if (t->seen == now)
                continue;
            t->seen = now;
            t->from = (uint16_t)cur;
            if (c->shut >> k & 1)
                continue;
            float dx = c->x - t->x, dy = c->y - t->y, dz = c->z - t->z;
            const float cost = vfsqrt(dx * dx + dy * dy + dz * dz);
            dx = ax - t->x, dy = ay - t->y, dz = az - t->z;
            const float d0 = dx * dx + dy * dy + dz * dz;
            dx = bx - t->x, dy = by - t->y, dz = bz - t->z;
            const float d1 = dx * dx + dy * dy + dz * dz;
            if (!(d0 > 0) || n >= HEAP_N)
                return -1;
            if (g > top)
                top = g;
            const float to = cost + g;
            que_t v;
            v.f = bits(to + vfsqrt(d1) / vfsqrt(d0) * (rest * to));
            v.face = m;
            t->g = to;
            int hole = n++;
            while (hole > 0) { /* std::push_heap */
                int up = (hole - 1) / 2;
                if (!(H[up].f > v.f))
                    break;
                H[hole] = H[up];
                hole = up;
            }
            H[hole] = v;
        }
    }
    *steps = count;
    *most = top < 10000.0f;
    return F[b].seen == now;
}

/* the engine's function without its two masks (0 on the map): -1 when it has to do it itself */
int mappath_find(uint32_t mf, int a, int b, int player, int *face, float *point, int *len, int *steps) {
    if (!mappath_ready(mf) || (unsigned)a >= (unsigned)nf || (unsigned)b >= (unsigned)nf || a == b)
        return -1;
    int most = 0, n = 0;
    *steps = 0;
    if (!mappath_reaches(a, b)) {
        *len = 0;
        return 0;
    }
    int r = search(a, b, player, steps, &most);
    if (r < 0)
        return -1;
    if (!r) {
        *len = 0;
        return 0;
    }
    for (int i = b; i != a; i = fc[i].from)
        if (++n >= WAY_N) /* longer than the engine's own buffer */
            return -1;
    /* n steps back to a: the way is a, ..., b, at most 1024 faces */
    int keep = n + 1 < 1024 ? n + 1 : 1024, i = b;
    for (int k = n; k > 0; k--, i = fc[i].from)
        if (k < keep)
            face[k] = i;
    face[0] = a;
    *len = keep;
    uint32_t base = R32(mf + M_FACES), edges = R32(mf + M_EDGES);
    for (int k = 1; k < keep; k++) { /* the middle of the edge between two faces */
        uint32_t f = base + (uint32_t)face[k - 1] * F_SIZE;
        uint32_t e = 0;
        for (uint32_t j = 0; (int)j < RI(f); j++)
            if (RI(f + F_NB + 4 * j) == face[k]) {
                e = j;
                break;
            }
        memcpy(point + 4 * (k - 1), PA(edges + R32(f + F_EDGE + 4 * e) * E_SIZE + E_MID), 16);
    }
    memcpy(point + 4 * (keep - 1), PA(base + (uint32_t)face[keep - 1] * F_SIZE + F_MID), 16);
    return most;
}
