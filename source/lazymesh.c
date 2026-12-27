/* Lazy mesh data.
 *
 * Warband loads every mesh of every .brf at startup and keeps its corners
 * (72 B each), vertices (24 B) and faces (6 B) in RAM: ~170 MB for Native.
 * Most of it (interiors, castles, arenas...) is only needed in a few scenes.
 *
 * After rglMesh::read, large meshes are written to a cache file on ux0 and
 * their three vectors are emptied. The data comes back when the mesh is
 * looked up (get_mesh, search_mesh, get_meshes_with_base_name), copied
 * (create_copy) or about to be uploaded to a VBO (fill_buffers). Empty
 * vectors are safe for everything else: loops just run zero times, as with
 * the LOD meshes freed earlier.
 *
 * The cache is kept across launches and is content-addressed:
 * - meshcache.bin is append-only data. Each entry is the three vectors of a
 *   mesh, keyed by XXH3_128 of their bytes plus their three sizes. Evicting
 *   a mesh whose key is already there writes nothing.
 * - meshcache.idx lists the entries. lazymesh_commit() syncs the data file,
 *   then writes the index to .tmp and renames it, so a committed index only
 *   references synced data. Anything after its committed size is a leftover
 *   of a killed run and is overwritten.
 * - meshcache.bin starts with a 16 B header whose random tag the index must
 *   carry: an older build truncates the .bin but leaves the index behind.
 * - Init checks the index (magic, version, exact size, checksum, every entry
 *   inside the committed size, data tag) or starts fresh. Every reload hashes the data
 *   again; on a mismatch the mesh stays empty and the index is deleted, so
 *   wrong data is never installed.
 * - An entry also holds the mesh's skin weights, morph keys and vertex groups (see "skin weights,
 *   morph keys, vertex groups"; off: noskinout).
 */
#include <kubridge.h>
#include "meshlod.h"
#include "devflag.h" /* release build: switch files */
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <so_util/so_util.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "loadprof.h"
#include "portlock.h"
#include "ptick.h"

/* xxHash from vitaGL, all static here; optimized even in Debug builds. */
#pragma GCC push_options
#pragma GCC optimize("O2")
#define XXH_INLINE_ALL
#define XXH_NO_STDLIB
#include <utils/xxhash_utils.h> /* from ${VITAGL_DIR}/source (vitaGL target) */
#pragma GCC pop_options

extern so_module so_mod;
void *malloc_warband(size_t size);
void free_warband(void *p);
void *realloc_warband(void *p, size_t size);
void *warband_alloc_soft(size_t size);           /* prefetch buffers (warband.c): newlib only, never the spill */
void *warband_shrink_soft(void *p, size_t size);
int port_flag(const char *name);                 /* bootcuts.c */
void wd_register(const char *tag);               /* stallwd.c */

#ifndef DATA_PATH
#define DATA_PATH   "ux0:data/warband/"
#endif
/* Native: meshcache.bin, meshcache.idx, lzhot.bin. A PC mod has its own set (meshcache_<module>.bin):
 * in one shared cache a few mods went over ENT_LOAD_MAX and every switch wrote it all again. */
static const char *cache_path(int i);
#define CACHE_PATH  cache_path(0)
#define INDEX_PATH  cache_path(1)
#define INDEX_TMP   cache_path(2)
#define LAZY_MIN    (8 * 1024)    /* smaller meshes stay in RAM */
#define TABLE_SIZE  16384         /* power of two, > number of meshes */
#define ENT_MAX     12288         /* cache entries (Native ~2600 per run, 1257 AD 6390) */
#define ENT_LOAD_MAX (ENT_MAX / 6 * 5) /* bigger index on disk: start fresh. A module over it writes its whole cache at every start */
#define EMAP_SIZE   16384         /* power of two, > ENT_MAX */
#define IDX_MAGIC   0x58495A4Cu   /* "LZIX" */
#define IDX_VER     3
#define DATA_MAGIC  0x54445A4Cu   /* "LZDT": meshcache.bin header */
#define QUIET_TICKS 3             /* commit after 3 commit calls with no evict */

#ifndef LZ_HOST_LAYOUT /* host test (extras/scripts/c48_test.c, 64-bit pointers) sets its own */
#define OFF_BASE    0xA0
#define OFF_VEC0    0x154         /* corners  */
#define OFF_VEC1    0x16C         /* vertices */
#define OFF_VEC2    0x184         /* faces    */
#define OFF_OWN_F   0x190
#define OFF_OWN_C   0x191
#define OFF_SKIN    0x160         /* vector<rglCorner_skin_data>, 20 B per corner */
#define OFF_GRP     0x178         /* vector<rglVertex_group> */
#define OFF_IPO     0x1B0         /* rglIpo<rglVertex_key>: keys, times, count */
#define OFF_IPON    0x1B8
#define OFF_STAGE   0x24          /* rglRenderer: staging buffer */
#define OFF_QUEUE   0x838         /* render queue (676 B apart): records begin, end */
#define OFF_RECMESH 0x834         /* render record: mesh */
#endif

typedef struct {
    uint8_t *mesh;                /* NULL: free slot, (uint8_t *)1: deleted */
    uint16_t ent;                 /* index into ents */
    uint8_t gamma : 1, faces : 1; /* faces: the mesh has its faces although its data is on the card (streaming, below) */
    uint8_t lod;                  /* far LOD mesh (.lod3/.lod4, patch.c): counted apart */
} lazy_rec;

typedef struct {                  /* on disk as is */
    uint64_t lo, hi;              /* XXH3_128 of the three vectors in order, then the ext part */
    uint32_t sz[3];
    uint32_t off;
    uint64_t ext4 : 22;           /* ext part (skin weights, morph keys), bytes / 4; 0: none */
    uint64_t cold4 : 20;          /* cold part (vertex groups) after it, bytes / 4; 0: none */
    uint64_t gh : 22;             /* key of the cold part */
} cache_ent;

static inline uint32_t ent_hot(const cache_ent *c) { /* bytes a reload reads */
    return c->sz[0] + c->sz[1] + c->sz[2] + ((uint32_t)c->ext4 << 2);
}
static inline uint32_t ent_cold(const cache_ent *c) {
    return (uint32_t)c->cold4 << 2;
}

typedef struct {                  /* meshcache.idx header, then n cache_ent */
    uint32_t magic, ver, n;
    uint32_t committed;           /* data bytes covered by this index */
    uint32_t ref;                 /* bytes referenced by the run that wrote it */
    uint32_t gen;                 /* must match the data file header */
    uint64_t chk;                 /* XXH3_64 of entries, seeded by the header */
} idx_hdr;

typedef struct {                  /* first bytes of meshcache.bin */
    uint32_t magic, ver, gen, zero;
} data_hdr;

#ifndef LZ_HOST_LAYOUT
_Static_assert(sizeof(lazy_rec) == 8, "lazy_rec size");
#endif
_Static_assert(sizeof(cache_ent) == 40, "cache_ent size");
_Static_assert(sizeof(idx_hdr) == 32, "idx_hdr size");

static void lz_gen_bump(void); /* pre-scan memo */
static void pf_init(void);
static void hot_flush(void);
void pg3_m2m_barrier(void); /* perfgame3.c: async merge queue */
void log_flush(unsigned max_ms); /* warband.c */
static lazy_rec table[TABLE_SIZE];
static int lazy_count;
static SceUID cache_fd = -1;
static uint32_t cache_end;        /* end of the last entry */
static SceKernelLwMutexWork lz_mutex;
/* serializes the index file operations (commit's remove + rename, index_drop) so that
 * commit no longer holds lz_mutex across card I/O. Order: lz_mutex -> lz_idx_mutex. */
static SceKernelLwMutexWork lz_idx_mutex;
static volatile int lz_commit_busy; /* lazymesh_commit running (commit thread or the exit path) */
static int lz_ready;
static uint32_t stat_evicted, stat_reloaded, stat_live; /* KB */
static uint32_t rel_kb;           /* reloaded data resident now (KB, approximate) */
static uint32_t rel_n;            /* live rel[] records (far LOD meshes < 1 KB add 0 to rel_kb) */
static uint32_t stat_reevicted;   /* KB re-evicted (memgov), cumulative */
/* far LOD meshes are mostly < 1 KB: bytes, not KB */
static uint32_t stat_lod_n, stat_lod_bytes, stat_lod_rel_n, stat_lod_rel_bytes;

const char *port_module(void);                   /* modsel.c, set before lazymesh_init */
static const char *cache_path(int i) {
    static char path[4][128];
    static const char *const base[4] = { "meshcache", "meshcache", "meshcache", "lzhot" };
    static const char *const ext[4] = { ".bin", ".idx", ".idx.tmp", ".bin" };
    if (!path[i][0]) {
        const char *m = port_module();
        int own = m && m[0] && strcmp(m, "Native");
        sceClibSnprintf(path[i], sizeof(path[i]), DATA_PATH "%s%s%s%s", base[i], own ? "_" : "", own ? m : "", ext[i]);
    }
    return path[i];
}

static cache_ent ents[ENT_MAX];   /* append-only; [0, ent_n) never change */
static uint16_t emap[EMAP_SIZE];  /* entry index + 1, 0: empty */
static uint8_t ent_used[ENT_MAX / 8], ent_bad[ENT_MAX / 8];
static int ent_n;
static uint32_t ref_bytes, loaded_ref;
static volatile int lz_open;      /* init done: mutex and cache_fd valid */
static volatile int lz_settled;   /* fill_buffers has run (startup loading done) */
static int lz_dirty, lz_bad, settled_committed;
static uint32_t evict_seq;
static uint32_t stat_written, stat_reused; /* KB */
static uint32_t data_gen;         /* tag shared by meshcache.bin and its index */

/* Write-behind buffers for cache appends during boot (one pwrite per WB_SIZE instead of thousands of
 * small appends), written by a writer thread (lz_wb): a full buffer goes to the writer and the other one
 * fills meanwhile; the evicting thread waits only while the writer still has the previous one (two
 * buffers: the card is slower than the evictions, a third would only delay the first wait). All under
 * lz_mutex:
 *  - [0, wb_base) is on the card, entries [0, wb_ent0) lie below it; the index never covers more;
 *  - wb_fly, if set, is with the writer (or written, not yet taken back): [wb_base, + wb_fly_len),
 *    entries [wb_ent0, wb_fly_ent); nobody writes into it until wb_reap takes it back;
 *  - wb_buf is the one filling: [wb_abase, + wb_len), wb_abase = wb_base + (wb_fly ? wb_fly_len : 0);
 *    cache_end = wb_abase + wb_len. An entry never spans two buffers;
 *  - reads of entries at or past wb_base copy from whichever buffer holds them;
 *  - the writer takes no lock; whoever holds lz_mutex next takes its buffer back (wb_reap), so waiting
 *    for it under lz_mutex cannot deadlock;
 *  - the periodic commit never waits for the card: it commits what is below wb_base and hands the
 *    filling buffer to an idle writer; the exit path and boot done write everything first;
 *  - a failed write stops eviction and keeps the buffers (the only copy of those meshes); one retry at
 *    boot done, in order.
 * The first buffer comes at the first append before port_boot_done, the second one and the writer at
 * the first hand-over; all go at boot done. No RAM for the first: direct writes; no second buffer or no
 * thread: the filling buffer is written on the evicting thread. Entries larger than WB_SIZE are
 * written directly. */
#define WB_SIZE (4u << 20)
#define WB_PRIO 158 /* just above the engine threads (159): it only starts each card write, then waits */
enum { WB_IDLE, WB_BUSY, WB_OK, WB_ERR, WB_ERR_SEEN };
extern volatile int port_boot_done; /* bootload.c */
static uint8_t *volatile wb_buf;
static volatile uint32_t wb_base;
static uint32_t wb_len, wb_abase;
static int wb_ent0, wb_tried, wb_failed, wb_end_tried;
static uint8_t *wb_fly, *wb_spare;
static uint32_t wb_fly_base, wb_fly_len;
static int wb_fly_ent;
static volatile int wb_fly_st, wb_fly_ret, wb_quit;
static int wb_async, wb_async_tried;
static SceUID wb_go = -1, wb_done = -1;
static int idx_n_done; /* entries in the index on the card (loaded or last written) */

#define BIT_GET(a, i) ((a)[(i) >> 3] & (1u << ((i) & 7)))
#define BIT_SET(a, i) ((a)[(i) >> 3] |= (uint8_t)(1u << ((i) & 7)))

static const unsigned vec_off[3] = { OFF_VEC0, OFF_VEC1, OFF_VEC2 };

static lazy_rec *find(uint8_t *mesh, int insert) {
    uint32_t h = ((uintptr_t)mesh >> 4) * 2654435761u;
    lazy_rec *tomb = NULL;
    for (unsigned i = 0; i < TABLE_SIZE; i++) {
        lazy_rec *r = &table[(h + i) & (TABLE_SIZE - 1)];
        if (r->mesh == mesh)
            return r;
        if (r->mesh == (uint8_t *)1) {
            if (!tomb) tomb = r;
            continue;
        }
        if (!r->mesh)
            return insert ? (tomb ? tomb : r) : NULL;
    }
    return insert ? tomb : NULL;
}

/* n parts, in order */
static void hash_vecs(void *const *p, const uint32_t *sz, int n, XXH128_hash_t *out) {
    XXH3_state_t st;
    XXH3_128bits_reset(&st);
    for (int i = 0; i < n; i++)
        if (sz[i])
            XXH3_128bits_update(&st, p[i], sz[i]);
    *out = XXH3_128bits_digest(&st);
}

/* ---- skin weights, morph keys, vertex groups ------------------------------------------------
 * A mesh holds three more kinds of data, which used to stay in RAM while its corners, vertices and
 * faces were on the card (1257 AD: 25.4 + 13.3 + 13.9 MB):
 *  - skin weights (+0x160, 20 B per corner). Read next to the corners only (VB fill, CPU skinning,
 *    merges, copies), so they go and come back with them: "ext" part of the entry.
 *  - morph keys (+0x1b0: rglVertex_key array, times, count). Every reader runs over the vertex or
 *    corner count, or over the sizes of the key's own two vectors, so those two vectors per key are
 *    in the ext part as well. The key array, the times and the count stay: party icons, item models,
 *    faces and presentations ask the count to know whether a mesh is animated.
 *  - vertex groups (+0x178: per bone a vector of vertex/weight pairs). Only generate_skin_data reads
 *    them, and rglMesh::read has already run it for every mesh with groups. It runs again when a mesh
 *    has more corners than weights (a skinned piece merged after an unskinned one). So they are the
 *    "cold" part of the entry: a reload does not bring them back, gen_skin_hook reads them for the
 *    one call that needs them. The outer array (16 B per bone, pairs empty) stays; copies take it
 *    over from their base mesh, so a mesh with empty pairs finds its entry by the base chain. A mesh
 *    whose vectors the engine cleared has no outer array and gets nothing.
 * Ext part: weights, the key vectors (positions, normals per key), their byte sizes, ext_tail. It is
 * covered by the entry's key; ext_tail holds the key of the cold part, so equal keys mean equal
 * groups. Cold part: XXH3_64 of the rest, group count, pair count, pairs per group, pairs.
 * Order: at a reload the ext data is in place before the corners, and the faces come last; at an
 * eviction the other way round. Off: ux0:data/warband/noskinout. */
typedef struct {
    uint8_t *b, *e, *c;           /* std::vector */
} evec;
typedef struct {
    int32_t bone;
    evec w;                       /* pairs: int vertex, float weight */
} egroup;
typedef struct {
    evec v[2];                    /* positions (per vertex), normals (per corner), 12 B each */
} ekey;
#ifndef LZ_HOST_LAYOUT
_Static_assert(sizeof(egroup) == 16 && sizeof(ekey) == 24, "engine structures");
#endif
typedef struct {
    uint32_t skin, nkeys, cold, gh;
} ext_tail;
#define EXT_MAX  ((1u << 24) - 4) /* cache_ent ext4 */
#define COLD_MAX ((1u << 22) - 4) /* cache_ent cold4 */
#define COLD_HDR 16

static int xt_on;                 /* noskinout: 0 */
/* bytes and meshes evicted at load by kind; on the card now: ext part, groups (these stay there) */
static uint32_t xt_skin_b, xt_skin_n, xt_key_b, xt_key_n, xt_grp_b, xt_grp_n, xt_ext_live, xt_cold_live;
static uint32_t xt_drop_b, xt_drop_n;      /* freed with dropped LOD meshes */
static uint32_t xt_gen_n, xt_gen_fail, xt_gen_skip; /* generate_skin_data with groups from the card */
int lz_xt_chk;                    /* skinout_chk (development): perfgame2.c, perfgame3.c */
static uint32_t xt_chk_n, xt_chk_hit;

typedef struct {
    const uint8_t *p[3];
    uint32_t sz[3];
    const uint8_t *skin;
    const ekey *keys;
    const egroup *grp;
    uint32_t ngrp, npair;
    uint32_t base, ext, hot;      /* bytes: three vectors, ext part, both */
    uint32_t keyb;
    ext_tail t;
    uint32_t cchk[2];
} mesh_img;
typedef int (*img_put)(void *ctx, const void *p, uint32_t n); /* 0 ok */

static inline uint32_t evec_len(const evec *v) {
    return (uint32_t)((uintptr_t)v->e - (uintptr_t)v->b);
}

static int img_hot(const mesh_img *im, img_put f, void *ctx) {
    for (int i = 0; i < 3; i++)
        if (im->sz[i] && f(ctx, im->p[i], im->sz[i]))
            return -1;
    if (!im->ext)
        return 0;
    if (im->t.skin && f(ctx, im->skin, im->t.skin))
        return -1;
    for (uint32_t k = 0; k < im->t.nkeys; k++)
        for (int j = 0; j < 2; j++) {
            uint32_t n = evec_len(&im->keys[k].v[j]);
            if (n && f(ctx, im->keys[k].v[j].b, n))
                return -1;
        }
    for (uint32_t k = 0; k < im->t.nkeys; k++) {
        uint32_t z[2] = { evec_len(&im->keys[k].v[0]), evec_len(&im->keys[k].v[1]) };
        if (f(ctx, z, sizeof(z)))
            return -1;
    }
    return f(ctx, &im->t, sizeof(im->t));
}

/* the cold part behind its check */
static int img_cold(const mesh_img *im, img_put f, void *ctx) {
    uint32_t h[2] = { im->ngrp, im->npair };
    if (f(ctx, h, sizeof(h)))
        return -1;
    for (uint32_t g = 0; g < im->ngrp; g++) {
        uint32_t n = evec_len(&im->grp[g].w) / 8;
        if (f(ctx, &n, sizeof(n)))
            return -1;
    }
    for (uint32_t g = 0; g < im->ngrp; g++) {
        uint32_t n = evec_len(&im->grp[g].w);
        if (n && f(ctx, im->grp[g].w.b, n))
            return -1;
    }
    return 0;
}

static int put_h128(void *ctx, const void *p, uint32_t n) {
    XXH3_128bits_update(ctx, p, n);
    return 0;
}
static int put_h64(void *ctx, const void *p, uint32_t n) {
    XXH3_64bits_update(ctx, p, n);
    return 0;
}
static int put_mem(void *ctx, const void *p, uint32_t n) {
    uint8_t **d = ctx;
    memcpy(*d, p, n);
    *d += n;
    return 0;
}
static int put_card(void *ctx, const void *p, uint32_t n) {
    uint32_t *off = ctx;
    if (sceIoPwrite(cache_fd, p, n, *off) != (int)n)
        return -1;
    *off += n;
    return 0;
}

static void img_hash(const mesh_img *im, XXH128_hash_t *out) {
    XXH3_state_t st;
    XXH3_128bits_reset(&st);
    img_hot(im, put_h128, &st);
    *out = XXH3_128bits_digest(&st);
}

/* What the mesh holds now. known: the entry it was reloaded from (its groups are on the card, the
 * ext part is as that entry has it); NULL: a mesh as rglMesh::read left it. Data of an unexpected
 * shape is left alone (ext 0: only the three vectors go). */
static void img_get(uint8_t *mesh, mesh_img *im, const cache_ent *known) {
    memset(im, 0, sizeof(*im));
    for (int i = 0; i < 3; i++) {
        void **v = (void **)(mesh + vec_off[i]);
        im->p[i] = v[0];
        im->sz[i] = (uint32_t)((uintptr_t)v[1] - (uintptr_t)v[0]);
    }
    im->base = im->sz[0] + im->sz[1] + im->sz[2];
    im->hot = im->base;
    if (known ? !known->ext4 : !xt_on)
        return;
    const evec *s = (const evec *)(mesh + OFF_SKIN), *g = (const evec *)(mesh + OFF_GRP);
    uint32_t skin = evec_len(s), nk = *(const uint32_t *)(mesh + OFF_IPON);
    const ekey *keys = *(const ekey *const *)(mesh + OFF_IPO);
    if (skin % 20 || skin > EXT_MAX || nk > 4096 || (nk && !keys))
        return;
    uint64_t kb = 0;
    for (uint32_t k = 0; k < nk; k++)
        for (int j = 0; j < 2; j++) {
            uint32_t n = evec_len(&keys[k].v[j]);
            if (n % 12)
                return;
            kb += n;
        }
    uint64_t ext = (uint64_t)skin + kb + (kb ? nk * 8 : 0) + sizeof(ext_tail);
    if (ext > EXT_MAX)
        return;
    if (known) {
        im->t.cold = ent_cold(known);
        im->t.gh = (uint32_t)known->gh;
    } else if (g->b && evec_len(g) % sizeof(egroup) == 0 && evec_len(g) / sizeof(egroup) <= 4096) {
        const egroup *grp = (const egroup *)g->b;
        uint32_t ng = evec_len(g) / sizeof(egroup);
        uint64_t np = 0;
        int ok = 1;
        for (uint32_t i = 0; i < ng && ok; i++) {
            uint32_t n = evec_len(&grp[i].w);
            ok = n % 8 == 0;
            np += n / 8;
        }
        if (ok && np && COLD_HDR + 4 * (uint64_t)ng + 8 * np <= COLD_MAX) {
            im->grp = grp;
            im->ngrp = ng;
            im->npair = (uint32_t)np;
            XXH3_state_t st;
            XXH3_64bits_reset(&st);
            img_cold(im, put_h64, &st);
            uint64_t h = XXH3_64bits_digest(&st);
            im->cchk[0] = (uint32_t)h;
            im->cchk[1] = (uint32_t)(h >> 32);
            im->t.cold = COLD_HDR + 4 * ng + 8 * (uint32_t)np;
            im->t.gh = im->cchk[0] & 0x3FFFFF;
        }
    }
    if (!skin && !kb && !im->t.cold) {
        memset(&im->t, 0, sizeof(im->t));
        return;
    }
    im->skin = s->b;
    im->keys = keys;
    im->keyb = (uint32_t)kb;
    im->t.skin = skin;
    im->t.nkeys = kb ? nk : 0;
    im->ext = (uint32_t)ext;
    im->hot = im->base + im->ext;
}

/* Empties what img describes (its blocks are freed). */
static void mesh_strip(uint8_t *mesh, const mesh_img *im) {
    void *old[3];
    for (int i = 2; i >= 0; i--) {
        void **v = (void **)(mesh + vec_off[i]);
        old[i] = v[0];
        v[0] = v[1] = v[2] = NULL;
        if (i == 2)
            __sync_synchronize();
    }
    __sync_synchronize();
    for (int i = 0; i < 3; i++)
        if (old[i])
            free_warband(old[i]);
    if (!im->ext)
        return;
    evec *s = (evec *)(mesh + OFF_SKIN);
    uint8_t *q = s->b;
    s->b = s->e = s->c = NULL;
    if (q)
        free_warband(q);
    ekey *keys = *(ekey **)(mesh + OFF_IPO);
    for (uint32_t k = 0; k < im->t.nkeys; k++)
        for (int j = 0; j < 2; j++) {
            evec *v = &keys[k].v[j];
            q = v->b;
            v->b = v->e = v->c = NULL;
            if (q)
                free_warband(q);
        }
    for (uint32_t g = 0; g < im->ngrp; g++) { /* at load only */
        evec *v = &((egroup *)((evec *)(mesh + OFF_GRP))->b)[g].w;
        q = v->b;
        v->b = v->e = v->c = NULL;
        if (q)
            free_warband(q);
    }
}

/* the ext part of an entry as blocks for the mesh */
typedef struct {
    uint8_t *skin;                /* the blob itself, shrunk; or NULL */
    uint32_t skin_n, nk;
    uint8_t **kp;                 /* nk * 2 blocks (NULL for an empty vector), then as many sizes */
    uint32_t *kz;
} ext_set;

static void ext_free(ext_set *s) {
    for (uint32_t i = 0; s->kp && i < s->nk * 2; i++)
        if (s->kp[i])
            free_warband(s->kp[i]);
    if (s->kp)
        free_warband(s->kp);
    if (s->skin)
        free_warband(s->skin);
    memset(s, 0, sizeof(*s));
}

/* Splits blob (n bytes, checked with the entry's key) and takes it over. 1 ok, 0 no memory or not
 * this mesh's shape; nothing stays allocated then. */
static int ext_open(const uint8_t *mesh, uint8_t *blob, uint32_t n, ext_set *s) {
    memset(s, 0, sizeof(*s));
    ext_tail t;
    int ok = n >= sizeof(t);
    if (ok) {
        memcpy(&t, blob + n - sizeof(t), sizeof(t));
        ok = t.nkeys <= 4096 && t.skin <= n - sizeof(t) && t.nkeys * 8 <= n - sizeof(t) - t.skin;
    }
    if (ok && t.nkeys) {
        const uint32_t *z = (const uint32_t *)(blob + n - sizeof(t) - t.nkeys * 8);
        uint64_t sum = 0;
        for (uint32_t i = 0; i < t.nkeys * 2; i++)
            sum += z[i];
        ok = t.skin + sum + t.nkeys * 8 + sizeof(t) == n && *(const uint32_t *)(mesh + OFF_IPON) == t.nkeys &&
             *(void *const *)(mesh + OFF_IPO);
        if (ok)
            s->kp = malloc_warband(t.nkeys * 2 * (sizeof(uint8_t *) + 4));
        ok = ok && s->kp;
        if (ok) {
            s->nk = t.nkeys;
            s->kz = (uint32_t *)(s->kp + t.nkeys * 2);
            memset(s->kp, 0, t.nkeys * 2 * sizeof(uint8_t *));
            memcpy(s->kz, z, t.nkeys * 8);
            const uint8_t *p = blob + t.skin;
            for (uint32_t i = 0; ok && i < t.nkeys * 2; i++) {
                if (!z[i])
                    continue;
                s->kp[i] = malloc_warband(z[i]);
                ok = s->kp[i] != NULL;
                if (ok)
                    memcpy(s->kp[i], p, z[i]);
                p += z[i];
            }
        }
    } else if (ok) {
        ok = t.skin + sizeof(t) == n;
    }
    if (!ok) {
        free_warband(blob);
        ext_free(s);
        return 0;
    }
    if (t.skin) {
        uint8_t *q = realloc_warband(blob, t.skin);
        s->skin = q ? q : blob; /* NULL (spill mode, no room for the copy): the block keeps its slack */
        s->skin_n = t.skin;
    } else {
        free_warband(blob);
    }
    return 1;
}

/* Hands the blocks to the mesh, before its corners and vertices are set. */
static void ext_install(uint8_t *mesh, ext_set *s) {
    ekey *keys = *(ekey **)(mesh + OFF_IPO);
    for (uint32_t i = 0; i < s->nk * 2; i++) {
        evec *v = &keys[i / 2].v[i & 1];
        v->b = s->kp[i];
        v->e = v->c = s->kp[i] ? s->kp[i] + s->kz[i] : NULL;
    }
    if (s->kp)
        free_warband(s->kp);
    if (s->skin) {
        evec *v = (evec *)(mesh + OFF_SKIN);
        v->b = s->skin;
        v->e = v->c = s->skin + s->skin_n;
    }
}

/* patch.c: a LOD mesh dropped for good (its corners, vertices and faces are freed already) keeps no
 * weights, keys and pairs either. */
void lazymesh_drop_ext(uint8_t *mesh) {
    if (!xt_on || !mesh[OFF_OWN_F] || !mesh[OFF_OWN_C])
        return;
    mesh_img im;
    img_get(mesh, &im, NULL);
    if (im.base || !im.ext)
        return;
    mesh_strip(mesh, &im);
    xt_drop_b += im.t.skin + im.keyb + im.npair * 8;
    xt_drop_n++;
}

/* Entry with this key, skipping entries that failed a reload; -1 if none. */
static int ent_find(const XXH128_hash_t *h, const mesh_img *im) {
    const uint32_t *sz = im->sz;
    for (unsigned i = 0; i < EMAP_SIZE; i++) {
        unsigned k = emap[((uint32_t)h->low64 + i) & (EMAP_SIZE - 1)];
        if (!k)
            return -1;
        const cache_ent *e = &ents[k - 1];
        if (e->lo == h->low64 && e->hi == h->high64 && e->sz[0] == sz[0] &&
            e->sz[1] == sz[1] && e->sz[2] == sz[2] && (uint32_t)e->ext4 << 2 == im->ext && ent_cold(e) == im->t.cold &&
            !BIT_GET(ent_bad, k - 1))
            return k - 1;
    }
    return -1;
}

static void ent_map_add(int idx) {
    for (unsigned i = 0; i < EMAP_SIZE; i++) {
        uint16_t *s = &emap[((uint32_t)ents[idx].lo + i) & (EMAP_SIZE - 1)];
        if (!*s) {
            *s = (uint16_t)(idx + 1);
            return;
        }
    }
}

static uint64_t index_chk(const idx_hdr *h, const cache_ent *e, uint32_t n) {
    uint64_t seed = XXH3_64bits(h, offsetof(idx_hdr, chk));
    return XXH3_64bits_withSeed(e, (size_t)n * sizeof(cache_ent), seed);
}

/* Reads and checks one index file into ents. Returns the entry count, or -1
 * with *why set. */
static int index_load(const char *path, uint32_t data_size, idx_hdr *out, const char **why) {
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) {
        *why = "missing";
        return -1;
    }
    idx_hdr h;
    SceOff fsz = sceIoLseek(fd, 0, SCE_SEEK_END);
    int ok = fsz >= (SceOff)sizeof(h) && sceIoPread(fd, &h, sizeof(h), 0) == (int)sizeof(h);
    *why = "corrupt";
    if (ok && (h.magic != IDX_MAGIC || h.ver != IDX_VER)) {
        *why = "old format";
        ok = 0;
    } else if (ok && h.n > ENT_LOAD_MAX) {
        *why = "too many entries (compaction)";
        ok = 0;
    }
    if (ok) {
        uint32_t len = h.n * sizeof(cache_ent);
        ok = fsz == (SceOff)sizeof(h) + len && h.committed <= data_size &&
             h.committed >= sizeof(data_hdr) && h.ref <= h.committed &&
             (!len || sceIoPread(fd, ents, len, sizeof(h)) == (int)len);
    }
    sceIoClose(fd);
    if (!ok)
        return -1;
    if (index_chk(&h, ents, h.n) != h.chk)
        return -1;
    for (uint32_t i = 0; i < h.n; i++) {
        uint64_t end = (uint64_t)ents[i].off + ((uint32_t)ents[i].ext4 << 2) + ent_cold(&ents[i]);
        for (int j = 0; j < 3; j++)
            end += ents[i].sz[j];
        if (ents[i].off < sizeof(data_hdr) || end > h.committed)
            return -1;
    }
    if ((uint64_t)h.committed - sizeof(data_hdr) > 2ull * h.ref) {
        *why = "mostly unused (compaction)";
        return -1;
    }
    *out = h;
    return (int)h.n;
}

void lazymesh_init(void) {
    sceKernelCreateLwMutex(&lz_mutex, "lazymesh", SCE_KERNEL_MUTEX_ATTR_RECURSIVE, 0, NULL);
    sceKernelCreateLwMutex(&lz_idx_mutex, "lazymesh_idx", 0, 0, NULL);
    plk[PLK_LZ].work = &lz_mutex;
    plk[PLK_LZIDX].work = &lz_idx_mutex;
    cache_fd = sceIoOpen(CACHE_PATH, SCE_O_RDWR | SCE_O_CREAT, 0777);
    if (cache_fd < 0) {
        sceClibPrintf("[lazy] cannot open cache: 0x%08X\n", cache_fd);
        return;
    }
    SceOff dsz = sceIoLseek(cache_fd, 0, SCE_SEEK_END);
    uint32_t data_size = dsz < 0 ? 0 : dsz > 0xFFFFFFFFll ? 0xFFFFFFFFu : (uint32_t)dsz;

    idx_hdr h;
    const char *why = "missing";
    int n = index_load(INDEX_PATH, data_size, &h, &why), from_tmp = 0;
    if (n < 0 && !strcmp(why, "missing")) {
        /* Killed between remove and rename in a commit: .tmp is complete. */
        n = index_load(INDEX_TMP, data_size, &h, &why);
        from_tmp = n >= 0;
    }
    if (n >= 0) {
        /* An older build truncates and rewrites meshcache.bin but keeps the
         * index: the data header tells. */
        data_hdr d;
        if (sceIoPread(cache_fd, &d, sizeof(d), 0) != (int)sizeof(d) || d.magic != DATA_MAGIC ||
            d.ver != IDX_VER || d.gen != h.gen || d.zero != 0)
            n = -1, why = "does not match data file";
    }
    if (n >= 0 && from_tmp && sceIoRename(INDEX_TMP, INDEX_PATH) < 0)
        n = -1, why = "rename failed";
    if (n >= 0) {
        data_gen = h.gen;
        ent_n = n;
        cache_end = h.committed;
        loaded_ref = h.ref;
        for (int i = 0; i < n; i++)
            ent_map_add(i);
        sceClibPrintf("[lazy] cache index: %d entries, %u KB, %u KB used last run\n",
                      n, h.committed >> 10, h.ref >> 10);
    } else {
        sceClibPrintf("[lazy] cache index %s, starting fresh\n", why);
        /* Index first: no index may ever point into truncated data. */
        sceIoRemove(INDEX_PATH);
        sceIoRemove(INDEX_TMP);
        ent_n = 0;
        loaded_ref = 0;
        if (data_size) {
            sceIoClose(cache_fd);
            cache_fd = sceIoOpen(CACHE_PATH, SCE_O_RDWR | SCE_O_CREAT | SCE_O_TRUNC, 0777);
            if (cache_fd < 0) {
                sceClibPrintf("[lazy] cannot open cache: 0x%08X\n", cache_fd);
                return;
            }
        }
        SceInt64 t = sceKernelGetSystemTimeWide();
        data_gen = (uint32_t)XXH3_64bits(&t, sizeof(t)) | 1;
        data_hdr d = { DATA_MAGIC, IDX_VER, data_gen, 0 };
        int ret = sceIoPwrite(cache_fd, &d, sizeof(d), 0);
        if (ret != (int)sizeof(d)) {
            sceClibPrintf("[lazy] cannot open cache: 0x%08X\n", ret);
            sceIoClose(cache_fd);
            cache_fd = -1;
            return;
        }
        cache_end = sizeof(d);
    }
    idx_n_done = ent_n;
    __sync_synchronize();
    lz_ready = 1;
    lz_open = 1;
    pf_init();
}

void lazymesh_shade_stats(const char *why);
static void log_stats(const char *why) {
    lazymesh_shade_stats(why);
    sceClibPrintf("[lazy] %s: %d meshes on card, evicted %u KB, reloaded %u KB, on card now %u KB; "
                  "far LOD %u meshes %u KB, reloaded %u (%u KB), cache entries %d; C37 reloaded resident %u KB, "
                  "re-evicted %u KB\n",
                  why, lazy_count, stat_evicted, stat_reloaded, stat_live,
                  stat_lod_n, stat_lod_bytes >> 10, stat_lod_rel_n, stat_lod_rel_bytes >> 10, ent_n, rel_kb,
                  stat_reevicted);
    if (!xt_on)
        return;
    sceClibPrintf("[skinout] %s: at load skin %u KB (%u meshes), keys %u KB (%u), groups %u KB (%u), dropped LODs %u KB "
                  "(%u); out of RAM now skin+keys %u KB, groups %u KB; skin rebuilt from card %u, failed %u, skipped %u\n",
                  why, xt_skin_b >> 10, xt_skin_n, xt_key_b >> 10, xt_key_n, xt_grp_b >> 10, xt_grp_n, xt_drop_b >> 10,
                  xt_drop_n, xt_ext_live >> 10, xt_cold_live >> 10, xt_gen_n, xt_gen_fail, xt_gen_skip);
    if (lz_xt_chk)
        sceClibPrintf("[skinout] chk: %u reads checked, %u of evicted data\n", xt_chk_n, xt_chk_hit);
}

/* For the mission hooks in warband.c (reads without the lock: a log line only). */
void lazymesh_log_stats(const char *why) {
    log_stats(why);
}

/* [mem] line: mesh data on the card now, reloaded so far (KB, cumulative), lazy mesh count. */
void lazymesh_mem_stats(uint32_t *card_kb, uint32_t *reloaded_kb, uint32_t *lazy_n) {
    *card_kb = stat_live;
    *reloaded_kb = stat_reloaded;
    *lazy_n = (uint32_t)lazy_count;
}

/* A card write of the boot buffers failed (lz_mutex held): eviction stops. */
static void wb_fail(uint32_t len, uint32_t base, int ret) {
    sceClibPrintf("[lazy] cache write failed (%u KB at %u: 0x%08X), stopping eviction\n", len >> 10, (unsigned)base,
                  ret);
    wb_failed = 1;
    lz_ready = 0;
}

/* [wb_base, end) and the entries below ent_end are on the card now (lz_mutex held). */
static void wb_written(uint32_t end, int ent_end) {
    wb_base = end;
    wb_ent0 = ent_end;
    if (wb_failed) { /* the retry wrote them: the next commit may cover them */
        wb_failed = 0;
        lz_dirty = 1;
    }
}

/* lz_wb: writes the buffer it is given, takes no lock (the state is published before wb_go is
 * signalled and does not change while WB_BUSY). Ends at boot done. */
static int wb_thread(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    wd_register("lz_wb");
    for (;;) {
        if (sceKernelWaitSema(wb_go, 1, NULL) < 0) {
            sceKernelDelayThread(1000);
            continue;
        }
        __sync_synchronize();
        if (wb_quit)
            break;
        if (wb_fly_st != WB_BUSY)
            continue;
        int ret = sceIoPwrite(cache_fd, wb_fly, wb_fly_len, wb_fly_base);
        wb_fly_ret = ret;
        __sync_synchronize();
        wb_fly_st = ret == (int)wb_fly_len ? WB_OK : WB_ERR;
        sceKernelSignalSema(wb_done, 1);
    }
    /* wb_stop_writer: nothing is with this thread and nobody waits for it any more */
    sceKernelDeleteSema(wb_go);
    sceKernelDeleteSema(wb_done);
    return sceKernelExitDeleteThread(0);
}

static int wb_start_writer(void) {
    wb_go = sceKernelCreateSema("lz_wb", 0, 0, 2, NULL);
    wb_done = sceKernelCreateSema("lz_wb_done", 0, 0, 1, NULL);
    SceUID th = wb_go >= 0 && wb_done >= 0 ? sceKernelCreateThread("lz_wb", wb_thread, WB_PRIO, 0x4000, 0, 0, NULL)
                                           : -1;
    if (th >= 0 && sceKernelStartThread(th, 0, NULL) >= 0)
        return 1;
    if (th >= 0)
        sceKernelDeleteThread(th);
    if (wb_go >= 0)
        sceKernelDeleteSema(wb_go);
    if (wb_done >= 0)
        sceKernelDeleteSema(wb_done);
    wb_go = wb_done = -1;
    return 0;
}

/* lz_mutex held, nothing with the writer: the thread ends. */
static void wb_stop_writer(void) {
    if (!wb_async)
        return;
    wb_async = 0;
    wb_quit = 1;
    __sync_synchronize();
    sceKernelSignalSema(wb_go, 1);
}

/* Takes the buffer back from the writer once it is written (lz_mutex held). wait: until then.
 * 0 nothing with the writer any more, 1 still writing (!wait), -1 its write failed (it stays). */
static int wb_reap(int wait) {
    if (!wb_fly)
        return 0;
    if (wb_fly_st == WB_BUSY) {
        if (!wait)
            return 1;
        while (wb_fly_st == WB_BUSY) /* a stale count only means one more turn */
            if (sceKernelWaitSema(wb_done, 1, NULL) < 0)
                sceKernelDelayThread(1000);
    }
    __sync_synchronize();
    if (wb_fly_st == WB_ERR) {
        wb_fly_st = WB_ERR_SEEN;
        wb_fail(wb_fly_len, wb_fly_base, wb_fly_ret);
    }
    if (wb_fly_st != WB_OK)
        return -1;
    wb_written(wb_fly_base + wb_fly_len, wb_fly_ent);
    wb_spare = wb_fly;
    wb_fly = NULL;
    wb_fly_st = WB_IDLE;
    return 0;
}

/* Gives the filling buffer (not empty) to the writer and fills the spare (lz_mutex held, nothing with
 * the writer). 0 handed over, -1 no writer or no second buffer: the caller writes it itself. */
static int wb_handoff(void) {
    if (!wb_async_tried) {
        wb_async_tried = 1;
        wb_spare = warband_alloc_soft(WB_SIZE);
        if (wb_spare)
            wb_async = wb_start_writer();
        if (!wb_async && wb_spare) {
            free_warband(wb_spare);
            wb_spare = NULL;
        }
    }
    if (!wb_async || !wb_spare || wb_fly || !wb_len)
        return -1;
    wb_fly = wb_buf;
    wb_fly_base = wb_abase;
    wb_fly_len = wb_len;
    wb_fly_ent = ent_n;
    wb_fly_st = WB_BUSY;
    wb_buf = wb_spare;
    wb_spare = NULL;
    wb_abase += wb_len;
    wb_len = 0;
    __sync_synchronize();
    sceKernelSignalSema(wb_go, 1);
    return 0;
}

/* Everything in the buffers onto the card in file order, waiting here (lz_mutex held): the writer's
 * buffer first (a failed one is written again on this thread), then the filling one. 0 ok, -1 failed
 * (eviction stops, the buffers keep their data). */
static int wb_flush(void) {
    if (!wb_buf)
        return 0;
    if (wb_reap(1) < 0) { /* the writer's write failed (reported now if not yet): again, here */
        int ret = sceIoPwrite(cache_fd, wb_fly, wb_fly_len, wb_fly_base);
        wb_fly_ret = ret;
        wb_fly_st = ret == (int)wb_fly_len ? WB_OK : WB_ERR;
        if (wb_reap(0) < 0)
            return -1;
    }
    if (!wb_len)
        return 0;
    int ret = sceIoPwrite(cache_fd, wb_buf, wb_len, wb_abase);
    if (ret != (int)wb_len) {
        wb_fail(wb_len, wb_abase, ret);
        return -1;
    }
    wb_written(wb_abase + wb_len, ent_n);
    wb_abase = wb_base;
    wb_len = 0;
    return 0;
}

/* The filling buffer is full (lz_mutex held): to the writer once it has finished the previous one
 * (the only wait), or written here. 0 ok, -1 failed. */
static int wb_next(void) {
    if (wb_reap(1) < 0)
        return -1;
    if (wb_handoff() == 0)
        return 0;
    return wb_flush();
}

/* After port_boot_done (commit thread, or the next eviction): write everything, free the buffers, end
 * the writer. One try. */
static void wb_boot_done(void) {
    if (!wb_buf || !port_boot_done || wb_end_tried)
        return;
    plk_lock(&lz_mutex, PLK_LZ);
    void *b = NULL, *s = NULL;
    int tried = 0;
    uint32_t kept = 0;
    if (wb_buf && !wb_end_tried) {
        wb_end_tried = tried = 1;
        if (wb_flush() == 0) {
            b = wb_buf;
            wb_buf = NULL; /* readers check it under lz_mutex: nobody uses b after the unlock */
        }
        s = wb_spare; /* holds no data */
        wb_spare = NULL;
        wb_stop_writer(); /* wb_flush waited for it: nothing is with it */
        kept = (wb_fly ? wb_fly_len : 0) + wb_len;
    }
    plk_unlock(&lz_mutex, PLK_LZ);
    if (!tried)
        return;
    if (s)
        free_warband(s);
    if (b)
        free_warband(b);
    else if (wb_buf)
        sceClibPrintf("[lazy] write buffer kept (%u KB not on the card)\n", kept >> 10);
}

/* pread of cache bytes [off, off + len) inside one entry; an entry not on the card yet is copied from
 * the buffer that holds it. wait 0 (prefetch worker): never waits for lz_mutex, fails instead (the
 * worker runs in missions, after the buffers are gone). wb_buf and wb_base only change under lz_mutex
 * and wb_base only grows, so a stale unlocked look at worst takes the lock for nothing. The writer may
 * be reading wb_fly at the same time; nobody writes into it. */
static int cache_pread(void *dst, uint32_t len, uint32_t off, int wait) {
    if (wb_buf && off >= wb_base) {
        if (wait)
            plk_lock(&lz_mutex, PLK_LZ);
        else if (!plk_trylock(&lz_mutex, PLK_LZ))
            return -1;
        int got = -2;
        if (wb_buf && off >= wb_base) {
            const uint8_t *src = NULL;
            if (wb_fly && off >= wb_fly_base && off - wb_fly_base + (uint64_t)len <= wb_fly_len)
                src = wb_fly + (off - wb_fly_base);
            else if (off >= wb_abase && off - wb_abase + (uint64_t)len <= wb_len)
                src = wb_buf + (off - wb_abase);
            got = -1;
            if (src) {
                memcpy(dst, src, len);
                got = (int)len;
            }
        }
        plk_unlock(&lz_mutex, PLK_LZ);
        if (got != -2)
            return got;
    }
    return sceIoPread(cache_fd, dst, len, off);
}

/* Called right after rglMesh::read. min: smallest mesh (bytes) that goes to the card;
 * lod: far LOD mesh (patch.c keeps .lod3/.lod4 with min 1: on the card until an agent
 * item is created with it, see create_copy_hook / get_ref_meta_hook). */
void lazymesh_evict_ex(uint8_t *mesh, uint32_t min, int lod) {
    if (!lz_ready || !mesh[OFF_OWN_F] || !mesh[OFF_OWN_C])
        return;
    mesh_img im;
    img_get(mesh, &im, NULL);
    uint32_t hot = im.hot, total = im.hot + im.t.cold;
    if (total < min || !im.base)
        return;
    if (wb_buf && port_boot_done)
        wb_boot_done();
    /* Only this thread touches the mesh now; hash without the lock. */
    XXH128_hash_t h;
    img_hash(&im, &h);
    plk_lock(&lz_mutex, PLK_LZ);
    if (wb_fly)
        wb_reap(0); /* the writer's buffer back if written (a failed write stops eviction here) */
    lazy_rec *r = find(mesh, 1);
    if (!lz_ready || !r || (r->mesh == mesh)) { /* write failed meanwhile, table full, or already lazy */
        plk_unlock(&lz_mutex, PLK_LZ);
        return;
    }
    int e = ent_find(&h, &im);
    if (e < 0) {
        if (ent_n >= ENT_MAX) {
            static int warned;
            if (!warned++)
                sceClibPrintf("[lazy] cache index full, meshes stay in RAM\n");
            plk_unlock(&lz_mutex, PLK_LZ);
            return;
        }
        if (!wb_tried && !port_boot_done) {
            wb_tried = 1;
            wb_buf = warband_alloc_soft(WB_SIZE);
            wb_base = wb_abase = cache_end;
            wb_len = 0;
            wb_ent0 = ent_n;
        }
        uint32_t off = cache_end;
        int err = (uint64_t)off + total > 0xFFFFFFFFu;
        if (!err && wb_buf && total <= WB_SIZE) {
            /* whole entry into the buffer; if it does not fit, the buffer goes to the writer first */
            if (wb_len + total > WB_SIZE)
                err = wb_next() < 0;
            if (!err) {
                uint8_t *d = wb_buf + wb_len;
                img_hot(&im, put_mem, &d);
                if (im.t.cold) {
                    put_mem(&d, im.cchk, sizeof(im.cchk));
                    img_cold(&im, put_mem, &d);
                }
                wb_len += total;
                off += total;
            }
        } else if (!err) {
            if (wb_buf) /* entries below wb_base must be on the card (waits for the writer) */
                err = wb_flush() < 0;
            if (!err)
                err = img_hot(&im, put_card, &off) < 0 ||
                      (im.t.cold && (put_card(&off, im.cchk, sizeof(im.cchk)) < 0 || img_cold(&im, put_card, &off) < 0));
            if (!err && wb_buf) {
                wb_base = wb_abase = off;
                wb_ent0 = ent_n + 1; /* this entry, added below */
            }
        }
        if (err) {
            sceClibPrintf("[lazy] cache write failed, stopping eviction\n");
            lz_ready = 0;
            plk_unlock(&lz_mutex, PLK_LZ);
            return;
        }
        e = ent_n;
        cache_ent *c = &ents[e];
        c->lo = h.low64;
        c->hi = h.high64;
        c->sz[0] = im.sz[0]; c->sz[1] = im.sz[1]; c->sz[2] = im.sz[2];
        c->ext4 = im.ext >> 2;
        c->cold4 = im.t.cold >> 2;
        c->gh = im.t.gh;
        c->off = cache_end;
        ent_map_add(e);
        ent_n++;
        cache_end = off;
        lz_dirty = 1;
        stat_written += total >> 10;
    } else {
        stat_reused += total >> 10;
    }
    if (!BIT_GET(ent_used, e)) {
        BIT_SET(ent_used, e);
        ref_bytes += total;
    }
    r->mesh = mesh;
    r->ent = (uint16_t)e;
    r->gamma = 0;
    r->faces = 0;
    r->lod = lod ? 1 : 0;
    if (lod) {
        stat_lod_n++;
        stat_lod_bytes += hot;
    }
    mesh_strip(mesh, &im);
    lazy_count++;
    evict_seq++;
    lz_gen_bump();
    stat_evicted += hot >> 10;
    stat_live += hot >> 10;
    if (im.ext) {
        xt_skin_b += im.t.skin;
        xt_skin_n += im.t.skin != 0;
        xt_key_b += im.keyb;
        xt_key_n += im.t.nkeys != 0;
        xt_grp_b += im.npair * 8;
        xt_grp_n += im.t.cold != 0;
        xt_ext_live += im.ext;
        xt_cold_live += im.t.cold;
    }
    if ((lazy_count & 511) == 1)
        log_stats("evict");
    plk_unlock(&lz_mutex, PLK_LZ);
}

void lazymesh_evict(uint8_t *mesh) {
    lazymesh_evict_ex(mesh, LAZY_MIN, 0);
}

/* A cache entry failed its check: no index may be written this run, and the
 * one on disk goes now, so the next init starts fresh. Called under lz_mutex. */
static void index_drop(void) {
    lz_bad = 1;
    plk_lock(&lz_idx_mutex, PLK_LZIDX);
    sceIoRemove(INDEX_TMP);       /* first: init would promote a lone .tmp */
    sceIoRemove(INDEX_PATH);
    plk_unlock(&lz_idx_mutex, PLK_LZIDX);
}

/* Writes meshcache.idx once evictions have been quiet for QUIET_TICKS calls,
 * or right after startup loading is done. Call about once a second from a
 * thread that can block on I/O (main.c lz_commit thread; no longer the
 * remote-control thread). lz_mutex is held only for bookkeeping, never across I/O (except the
 * write-behind flush of the exit path during boot). full: write the boot buffers first (exit path). */
static int commit_failures;
static void lazymesh_commit_impl(int full) {
    static uint32_t last_seq, quiet;
    if (!lz_open || commit_failures >= 3)
        return;
    /* Nothing to write and no eviction since the last call: no lock at all (stale reads only
     * delay a commit by one call; everything is checked again under the lock). */
    if ((!lz_dirty || lz_bad) && evict_seq == last_seq)
        return;
    idx_hdr h;
    plk_lock(&lz_mutex, PLK_LZ);
    if (evict_seq != last_seq) {
        last_seq = evict_seq;
        quiet = 0;
    } else if (quiet < QUIET_TICKS) {
        quiet++;
    }
    int settled = lz_settled;
    int go = lz_dirty && !lz_bad && (quiet >= QUIET_TICKS || (settled && !settled_committed));
    if (go && wb_buf) {
        /* The index covers only data on the card. The periodic call does not wait for the card: it
         * takes back a written buffer and gives the filling one to an idle writer (without a writer it
         * writes it here); the rest is committed by a later call. The exit path writes everything. */
        if (full)
            wb_flush();
        else if (wb_reap(0) == 0 && wb_len && wb_handoff() < 0)
            wb_flush();
        if (wb_ent0 == idx_n_done) { /* nothing new on the card yet */
            go = 0;
            if (wb_failed) /* nothing more until the retry at boot done (that sets lz_dirty again) */
                lz_dirty = 0;
        }
    }
    if (go) {
        memset(&h, 0, sizeof(h));
        h.magic = IDX_MAGIC;
        h.ver = IDX_VER;
        h.n = wb_buf ? wb_ent0 : ent_n;
        h.committed = wb_buf ? wb_base : cache_end;
        h.gen = data_gen;
        /* Before loading is done this run has not referenced everything yet. */
        h.ref = settled || ref_bytes > loaded_ref ? ref_bytes : loaded_ref;
        if (h.ref > h.committed)
            h.ref = h.committed;
        lz_dirty = wb_buf && !wb_failed && wb_ent0 < ent_n; /* write-behind: the rest later */
    }
    plk_unlock(&lz_mutex, PLK_LZ);
    if (!go)
        return;

    /* ents[0, h.n) do not change any more; evictions may append behind them. */
    const char *err = NULL;
    int ret = sceIoSyncByFd(cache_fd, 0);
    if (ret < 0) {
        err = "data sync";
    } else {
        h.chk = index_chk(&h, ents, h.n);
        SceUID fd = sceIoOpen(INDEX_TMP, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
        if (fd < 0) {
            err = "open";
            ret = fd;
        } else {
            int len = h.n * sizeof(cache_ent);
            if ((ret = sceIoWrite(fd, &h, sizeof(h))) != (int)sizeof(h) ||
                (len && (ret = sceIoWrite(fd, ents, len)) != len))
                err = "write";
            else if ((ret = sceIoSyncByFd(fd, 0)) < 0)
                err = "sync";
            int c = sceIoClose(fd);
            if (c < 0 && !err)
                err = "close", ret = c;
        }
    }
    /* index_drop sets lz_bad before it takes lz_idx_mutex, so a drop either sees the renamed
     * index and removes it, or this sees lz_bad and installs nothing. */
    plk_lock(&lz_idx_mutex, PLK_LZIDX);
    if (lz_bad) {
        sceIoRemove(INDEX_TMP);
        plk_unlock(&lz_idx_mutex, PLK_LZIDX);
        return;
    }
    if (!err) {
        sceIoRemove(INDEX_PATH);
        if ((ret = sceIoRename(INDEX_TMP, INDEX_PATH)) < 0)
            err = "rename";
    }
    if (err)
        sceIoRemove(INDEX_TMP);
    plk_unlock(&lz_idx_mutex, PLK_LZIDX);
    plk_lock(&lz_mutex, PLK_LZ);
    if (err) {
        lz_dirty = 1;
        commit_failures++;
    } else {
        idx_n_done = (int)h.n;
        if (settled)
            settled_committed = 1;
    }
    uint32_t written = stat_written, reused = stat_reused;
    plk_unlock(&lz_mutex, PLK_LZ);
    if (err)
        sceClibPrintf("[lazy] cache index commit failed (%s: 0x%08X)\n", err, ret);
    else
        sceClibPrintf("[lazy] cache index committed: %u entries, %u KB, %u KB used; this run wrote %u KB, reused %u KB\n",
                      h.n, h.committed >> 10, h.ref >> 10, written, reused);
}

/* Commit thread, once a second. Skipped while another commit runs. */
void lazymesh_commit(void) {
    if (__sync_lock_test_and_set(&lz_commit_busy, 1))
        return;
    wb_boot_done(); /* free the write buffers once boot is done */
    hot_flush(); /* the hot list saved at the last setup done */
    lazymesh_commit_impl(0);
    __sync_lock_release(&lz_commit_busy);
}

/* Exit path (GL thread, remote quit): waits up to max_ms for a running commit, then commits
 * once more (same conditions as the periodic call; during boot the write buffers go to the card
 * first). */
void lazymesh_commit_final(unsigned max_ms) {
    for (unsigned waited = 0; __sync_lock_test_and_set(&lz_commit_busy, 1); waited += 5) {
        if (waited >= max_ms)
            return;
        sceKernelDelayThread(5000);
    }
    lazymesh_commit_impl(1);
    __sync_lock_release(&lz_commit_busy);
}

static void (*remove_gamma_orig)(uint8_t *mesh);

/* fill_buffers' pre-scan memo. lazymesh_need takes the lock and probes the table for each of
 * the ~960 records a frame (1.3 us each at 53v53), although in battle nothing is lazy any more.
 * A mesh whose whole base chain was found resident is remembered with the generation lz_gen; the
 * next scan skips it while lz_gen is unchanged. lz_gen moves whenever residency can get worse:
 * every eviction (a mesh becomes lazy) and every destroyed mesh (a new mesh at the same address
 * may have another base chain). A reload only makes more meshes resident. Off: nolazymemo.
 * Two entries per slot: with one, 1200 draws shared slots so often that 770 of them took the long way every frame
 * (Floris, a castle's gate: 4.6 ms). An entry also knows the epoch of the mesh's last "seen" stamp (below): one stamp
 * per epoch is enough. A compact copy's entry (pointer | 1) stands for the stamp only. */
#define LZM_N 2048
static int lzmemo_on;
static volatile uint32_t lz_gen = 1;
typedef struct { uintptr_t m; uint32_t t; } lzm_ent; /* t: generation << 8 | epoch */
static lzm_ent lzm[LZM_N][2]; /* 32 KB */
static inline lzm_ent *lzm_slot(const uint8_t *m) {
    return lzm[((uint32_t)(uintptr_t)m >> 4) * 2654435761u >> 21]; /* 11 bits */
}
static inline void lzm_put(lzm_ent *e, uintptr_t m, uint32_t t) {
    if (e[0].m != m)
        e[1] = e[0];
    e[0].m = m;
    e[0].t = t;
}
volatile uint32_t lz_memo_hit, lz_memo_miss, lz_memo_bump;
static void lz_gen_bump(void) {
    __sync_fetch_and_add(&lz_gen, 1);
    lz_memo_bump++;
}

/* ---- re-eviction (memgov.c G1) ----------------------------------------------------------------
 * A reloaded mesh used to stay in RAM for the rest of the session (measured: reloaded 4 -> 10.8 MB in
 * 15 min). rel[] remembers every reloaded mesh (its cache entry, and whether it was ever needed
 * outside a mission). At the next mission setup, right after clear_all freed the old scene,
 * lazymesh_reevict() empties those needed only inside missions again, when their data still hashes
 * to the cache entry (no card write; a mesh changed since the reload stays). Every reader of mesh
 * vectors reloads through the hooks above (create_copy, reference copies and meta meshes, merges,
 * render with an empty face owner, fill_buffers' chain walk); the mission's own copies died in
 * clear_all, and anything built outside a mission has stamped its meshes (lazymesh_need).
 * Under lz_mutex. */
#define REL_SIZE 16384
typedef struct {
    uint8_t *mesh;                /* NULL free, (uint8_t *)1 deleted */
    uint16_t ent;
    uint8_t lod;
    uint8_t map_used;             /* RU_MAP: needed (reloaded or looked up) outside a mission; RU_SHADE */
} rel_rec;
#define RU_MAP   1
#define RU_SHADE 2                 /* base of a compacted scene copy (shaded scene copies, below) */
static rel_rec rel[REL_SIZE];
extern volatile int memgov_in_mission;
#include "hitch.h"

/* ---- re-eviction of meshes changed only by the gamma pass ------------------------------
 * A mesh evicted at load whose rglMesh::remove_gamma_from_vertex_colors was deferred (lazy_rec
 * gamma) gets the pass right after its reload, so its data no longer hashes to its cache entry:
 * the re-eviction above counted it "changed" and it stayed in RAM for the rest of the session (one
 * session, castle_2 siege after two field battles: 76 such meshes, 2.5 MB). Here the reload also
 * keeps a 32-bit key of the data as it is right after the pass (rel_gh, same index as rel[]). At
 * re-eviction a mesh whose data still has exactly that key (same sizes, nothing written since) is
 * emptied with lazy_rec gamma = 1: its next reload reads the cache entry (the data before the pass,
 * checked by its XXH3_128 key as always) and runs the same pass again, i.e. the data the engine had.
 * The pass reads only the corner colours (byte flag +0x191, corners +0x154, stride 72, +60) and
 * powf with constant arguments. Off: ux0:data/warband/nolzgamma (the earlier behaviour). */
static uint32_t rel_gh[REL_SIZE]; /* 64 KB */
static int lz_gamma_on = -1;
static int gamma_re_on(void) {
    if (lz_gamma_on < 0)
        lz_gamma_on = !port_flag("nolzgamma");
    return lz_gamma_on;
}
static inline uint32_t gh_key(const XXH128_hash_t *h) {
    uint32_t k = (uint32_t)h->low64 ^ (uint32_t)(h->high64 >> 32);
    return k ? k : 1;
}
static uint32_t gamma_key_now(uint8_t *mesh, const cache_ent *c) {
    mesh_img im;
    img_get(mesh, &im, c);
    XXH128_hash_t h;
    img_hash(&im, &h);
    return gh_key(&h);
}

static rel_rec *rel_find(uint8_t *mesh, int insert) {
    uint32_t h = ((uintptr_t)mesh >> 4) * 2654435761u;
    rel_rec *tomb = NULL;
    for (unsigned i = 0; i < REL_SIZE; i++) {
        rel_rec *r = &rel[(h + i) & (REL_SIZE - 1)];
        if (r->mesh == mesh)
            return r;
        if (r->mesh == (uint8_t *)1) {
            if (!tomb) tomb = r;
            continue;
        }
        if (!r->mesh)
            return insert ? (tomb ? tomb : r) : NULL;
    }
    return insert ? tomb : NULL;
}

static void rel_drop(rel_rec *x) {
    const cache_ent *c = &ents[x->ent];
    uint32_t kb = ent_hot(c) >> 10;
    rel_kb = rel_kb > kb ? rel_kb - kb : 0;
    if (rel_n)
        rel_n--;
    x->mesh = (uint8_t *)1;
    rel_gh[x - rel] = 0;
}

/* ---- one pread per mesh ------------------------------------------------------------------
 * An entry's three vectors lie back to back on the card (corners, vertices, faces, then the ext part,
 * written in that order at evict time). Measured: 732 preads for 244 meshes in a field load, 1.78 ms each, about
 * 0.75 ms of it per call whatever the size (fit over the size classes: ~0.75 ms + ~0.11 ms/KB).
 * Here the whole entry is read with one pread into one buffer, the same XXH3_128 key is checked over
 * it (XXH3 over the concatenation = the streamed hash of the three vectors, host test c48_test.c),
 * the vertex and face vectors get their own blocks (copied out), and the first non-empty vector keeps
 * the buffer, shrunk to its size (newlib splits a shrink in place). The engine gets three separate
 * blocks of the same sizes as before. Off: ux0:data/warband/nolzone (three preads, as before). */
static int lz_one_on = 1;
typedef struct {
    uint32_t us_m, us_p, n_p, us_h;
} lzr_t;
#define LZ_NOW() sceKernelGetProcessTimeLow()

/* Reads cache entry c into buf[4] (corners, vertices, faces, ext part; NULL for an empty one) and
 * checks its key. soft: blocks from warband_alloc_soft (prefetch worker), else malloc_warband. timed:
 * fills t. Returns 1 ok, 0 no memory or read failed, -1 hash mismatch; on failure nothing stays
 * allocated. Takes no lock (but cache_pread takes lz_mutex for an entry still in the write buffer). */
static int entry_read(const cache_ent *c, void *buf[4], int soft, int timed, lzr_t *t) {
    buf[0] = buf[1] = buf[2] = buf[3] = NULL;
    const uint32_t sz[4] = { c->sz[0], c->sz[1], c->sz[2], (uint32_t)c->ext4 << 2 };
    uint32_t total = ent_hot(c);
    if (!total)
        return 0;
    XXH128_hash_t h;
    if (lz_one_on) {
        int k = sz[0] ? 0 : sz[1] ? 1 : sz[2] ? 2 : 3; /* first non-empty vector: its data starts the buffer */
        uint32_t a = timed ? LZ_NOW() : 0;
        uint8_t *big = soft ? warband_alloc_soft(total) : malloc_warband(total);
        uint32_t b = timed ? LZ_NOW() : 0;
        int got = big ? cache_pread(big, total, c->off, !soft) : -1;
        if (timed) {
            t->us_m += b - a;
            t->us_p += LZ_NOW() - b;
            t->n_p++;
        }
        if (!big || got != (int)total) {
            if (big)
                free_warband(big);
            return 0;
        }
        uint32_t h0 = timed ? LZ_NOW() : 0;
        h = XXH3_128bits(big, total);
        if (timed)
            t->us_h += LZ_NOW() - h0;
        if (h.low64 != c->lo || h.high64 != c->hi) {
            free_warband(big);
            return -1;
        }
        uint32_t off = sz[k];
        for (int i = k + 1; i < 4; i++) {
            if (!sz[i])
                continue;
            buf[i] = soft ? warband_alloc_soft(sz[i]) : malloc_warband(sz[i]);
            if (!buf[i]) {
                for (int j = 0; j < 4; j++)
                    if (buf[j])
                        free_warband(buf[j]);
                free_warband(big);
                buf[0] = buf[1] = buf[2] = buf[3] = NULL;
                return 0;
            }
            memcpy(buf[i], big + off, sz[i]);
            off += sz[i];
        }
        if (total > sz[k]) {
            if (soft) {
                big = warband_shrink_soft(big, sz[k]);
            } else {
                void *q = realloc_warband(big, sz[k]);
                if (q) /* NULL (spill mode, no room for the copy): the block keeps its slack */
                    big = q;
            }
        }
        buf[k] = big;
        return 1;
    }
    uint32_t off = c->off;
    for (int i = 0; i < 4; i++) {
        if (!sz[i])
            continue;
        uint32_t a = timed ? LZ_NOW() : 0;
        buf[i] = soft ? warband_alloc_soft(sz[i]) : malloc_warband(sz[i]);
        uint32_t b = timed ? LZ_NOW() : 0;
        int got = buf[i] ? cache_pread(buf[i], sz[i], off, !soft) : -1;
        if (timed) {
            t->us_m += b - a;
            t->us_p += LZ_NOW() - b;
            t->n_p++;
        }
        if (!buf[i] || got != (int)sz[i]) {
            for (int j = 0; j <= i; j++)
                if (buf[j])
                    free_warband(buf[j]);
            buf[0] = buf[1] = buf[2] = buf[3] = NULL;
            return 0;
        }
        off += sz[i];
    }
    uint32_t h0 = timed ? LZ_NOW() : 0;
    hash_vecs(buf, sz, 4, &h);
    if (timed)
        t->us_h += LZ_NOW() - h0;
    if (h.low64 != c->lo || h.high64 != c->hi) {
        for (int j = 0; j < 4; j++)
            if (buf[j])
                free_warband(buf[j]);
        buf[0] = buf[1] = buf[2] = buf[3] = NULL;
        return -1;
    }
    return 1;
}

/* prefetch (below): a buffer set the worker read and checked for this entry, or 0 */
static int pf_take(unsigned ent, void *buf[4]);
static void hot_note(unsigned ent);
static volatile int hot_rec_on;
static volatile uint32_t pfs_hit, pfs_hit_b;

/* c87.c c87_fb_after: reloads that left a mesh empty (any thread) */
volatile uint32_t lz_reload_fail_n;
extern volatile int warband_no_wait_tid; /* warband.c: this thread's failed requests do not wait for relief */
extern uint32_t vgl_framecount;              /* vitaGL gxm.c */
static uint32_t lz_undrawn_n, lz_quick_n; /* copies left out of a frame; requests refused without a search */

static uint32_t lz_faces_n; /* records with the faces flag */
/* Brings the data of one mesh back. Returns 1 if the mesh was lazy. */
/* Streamed scenes (stream_pass): the models are read, checked and unpacked on their own thread, each into its own newlib
 * blocks (8 MB are free in a big town, but no 1 MB in one piece). The drawing thread asks for the nearest missing ones,
 * goes on without them and takes them in a later frame. Off: nostread. */
#define SR_KB       768
#define SR_MAX      48
static struct { uint32_t len; void *buf[4]; uint16_t ent; int8_t rc; } sr_job[SR_MAX];
static unsigned sr_n;                       /* the drawing thread's while sr_st != SR_READING */
enum { SR_IDLE, SR_READING, SR_READY };
#define SR_NOMEM    2 /* sr_job.rc */
static volatile int sr_st;
static SceUID sr_sema = -1;
static volatile int sr_ok, sr_tid;          /* sr_tid: the drawing thread while it takes models */
static uint32_t sr_jobs, sr_kb, sr_us, sr_failed, sr_unused;
extern volatile int warband_stream_tid;     /* warband.c: warband_alloc_soft serves this thread in spill mode too */

static int sr_find(unsigned ent) {
    for (unsigned i = 0; i < sr_n; i++)
        if (sr_job[i].ent == ent)
            return (int)i;
    return -1;
}

/* 1: buf is filled; -1: the reader found no memory for it, waiting included; 0: not here */
static int sr_take(unsigned ent, void *buf[4]) {
    if (!sr_tid || sr_st != SR_READY || sr_tid != sceKernelGetThreadId())
        return 0;
    int i = sr_find(ent);
    if (i < 0 || sr_job[i].rc != 1)
        return i >= 0 && sr_job[i].rc == SR_NOMEM ? -1 : 0;
    for (int k = 0; k < 4; k++)
        buf[k] = sr_job[i].buf[k], sr_job[i].buf[k] = NULL;
    sr_job[i].rc = 0;
    return 1;
}

/* drawing thread, sr_st != SR_READING: what nobody took goes back */
static void sr_clear(void) {
    for (unsigned i = 0; i < sr_n; i++) {
        if (sr_job[i].rc != 1)
            continue;
        sr_unused++;
        for (int k = 0; k < 4; k++)
            if (sr_job[i].buf[k])
                free_warband(sr_job[i].buf[k]);
        sr_job[i].rc = 0;
    }
    sr_n = 0;
    sr_st = SR_IDLE;
}

static int sr_thread(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    wd_register("lz_stream");
    warband_stream_tid = sceKernelGetThreadId();
    for (;;) {
        if (sceKernelWaitSema(sr_sema, 1, NULL) < 0) {
            sceKernelDelayThread(100000);
            continue;
        }
        uint32_t t0 = sceKernelGetProcessTimeLow();
        for (unsigned i = 0; i < sr_n; i++) {
            /* -1: the drawing thread reads this one itself */
            sr_job[i].rc = (int8_t)entry_read(&ents[sr_job[i].ent], sr_job[i].buf, 1, 0, NULL);
            if (!sr_job[i].rc) /* newlib in pieces: the spill, as the drawing thread would */
                sr_job[i].rc = (int8_t)entry_read(&ents[sr_job[i].ent], sr_job[i].buf, 0, 0, NULL);
            if (sr_job[i].rc == 1) {
                sr_kb += sr_job[i].len >> 10;
            } else {
                sr_failed++;
                if (!sr_job[i].rc)
                    sr_job[i].rc = SR_NOMEM;
            }
        }
        sr_us += sceKernelGetProcessTimeLow() - t0;
        sr_jobs++;
        __sync_synchronize();
        sr_st = SR_READY;
    }
    return 0;
}

static int reload_one(uint8_t *mesh) {
    uint32_t hz_t0 = sceKernelGetProcessTimeLow();
    lazy_rec *r = find(mesh, 0);
    if (!r)
        return 0;
    const cache_ent *c = &ents[r->ent];
    if (BIT_GET(ent_bad, r->ent))  /* failed its check before: stays empty */
        return 0;
    uint32_t total = ent_hot(c);
    void *buf[4] = { NULL, NULL, NULL, NULL };
    /* [loadprof]: inside the load window malloc, pread and hash are timed apart */
    int lpw = lp_win;
    lzr_t lt = { 0, 0, 0, 0 };
    int from_pf = pf_take(r->ent, buf);
    if (!from_pf)
        from_pf = sr_take(r->ent, buf);
    /* The drawing thread in a streamed scene: every request that fails searches all the full pools, 25-70 ms, and the
     * copies of one house asked several times a frame (1257 AD's Jerusalem: 7 fps). A size that found nothing is not
     * asked for again for some frames. */
    static uint32_t no_len, no_frame;
    int quick = warband_no_wait_tid && warband_no_wait_tid == sceKernelGetThreadId();
    if (from_pf < 0 || (quick && !from_pf && no_len && total >= no_len && vgl_framecount - no_frame < 12)) {
        lz_reload_fail_n++;
        lz_quick_n++;
        return 0;
    }
    if (from_pf) {
        pfs_hit++;
        pfs_hit_b += total;
    } else {
        int rc = entry_read(c, buf, 0, lpw, &lt);
        if (rc == 0) {
            lz_reload_fail_n++;
            sceClibPrintf("[lazy] reload failed (%u bytes), mesh %p stays empty\n", total, mesh);
            if (quick) {
                no_len = total;
                no_frame = vgl_framecount;
            }
            return 0;
        }
        if (rc < 0) {
            lz_reload_fail_n++;
            sceClibPrintf("[lazy] cache entry %u hash mismatch, mesh %p stays empty, index dropped\n",
                          (unsigned)r->ent, mesh);
            BIT_SET(ent_bad, r->ent);
            index_drop();
            return 0;
        }
    }
    ext_set xs;
    memset(&xs, 0, sizeof(xs));
    if (buf[3] && !ext_open(mesh, buf[3], (uint32_t)c->ext4 << 2, &xs)) {
        lz_reload_fail_n++;
        sceClibPrintf("[lazy] skin/key data not restored (%u bytes), mesh %p stays empty\n",
                      (unsigned)c->ext4 << 2, mesh);
        for (int i = 0; i < 3; i++)
            if (buf[i])
                free_warband(buf[i]);
        return 0;
    }
    pg3_m2m_barrier(); /* no queued merge may be reading this mesh's vectors */
    /* skin weights and keys first, faces last: deform_mesh_Imp compares corners with weights, and
     * rglMesh::render takes a mesh with faces as resident, both without the lock */
    ext_install(mesh, &xs);
    __sync_synchronize();
    static const uint8_t order[3] = { 1, 0, 2 };
    for (int k = 0; k < 3; k++) {
        int i = order[k];
        void **v = (void **)(mesh + vec_off[i]);
        if (i == 2) {
            __sync_synchronize();
            if (r->faces) { /* streaming: they are there already, someone may be reading them */
                if (buf[2])
                    free_warband(buf[2]);
                break;
            }
        }
        v[0] = buf[i];
        v[1] = v[2] = buf[i] ? (uint8_t *)buf[i] + c->sz[i] : NULL;
    }
    xt_ext_live -= (uint32_t)c->ext4 << 2;
    int gamma = r->gamma;
    if (r->faces)
        lz_faces_n--;
    r->faces = 0;
    if (r->lod) {
        stat_lod_rel_n++;
        stat_lod_rel_bytes += total;
    }
    int ent = r->ent, lod = r->lod;
    r->mesh = (uint8_t *)1;
    lazy_count--;
    stat_reloaded += total >> 10;
    stat_live -= total >> 10;
    uint32_t gk = 0;
    if (gamma && remove_gamma_orig) {
        remove_gamma_orig(mesh);
        if (gamma_re_on()) /* the key of the data right after the pass */
            gk = gamma_key_now(mesh, c);
    }
    {
        rel_rec *x = rel_find(mesh, 1);
        if (x) {
            if (x->mesh != mesh) {
                rel_kb += total >> 10;
                rel_n++;
            }
            x->mesh = mesh;
            x->ent = (uint16_t)ent;
            x->lod = (uint8_t)lod;
            x->map_used = memgov_in_mission ? 0 : RU_MAP;
            rel_gh[x - rel] = gk;
        }
    }
    if (hot_rec_on)
        hot_note((unsigned)ent); /* learned for the next load of this site */
    uint32_t hz_d = sceKernelGetProcessTimeLow() - hz_t0;
    hz_us[HZ_LAZY] += hz_d;
    hz_n[HZ_LAZY] += total >> 10;
    if (lpw)
        lp_lazy_note(total, lod, hz_d, lt.us_m, lt.us_p, lt.n_p, lt.us_h);
    return 1;
}

/* Reloaded data resident now (KB). */
uint32_t lazymesh_resident_kb(void) {
    return rel_kb;
}

/* "seen" stamps for the in-mission re-eviction (memgov.c relief): every mesh the GL thread's
 * fill_buffers pre-scan or the game thread's rglMesh::render meets stamps itself and its base chain
 * with the current epoch (lock-free byte store into a 64 K hashed table; memgov_frame advances the
 * epoch every 64 game frames). A collision only keeps a mesh resident. */
static volatile uint8_t lz_seen[65536];
static volatile uint8_t lz_epoch = 1;
static inline void lz_stamp(uint8_t *m) {
    uint8_t e = lz_epoch;
    for (int d = 0; m && d < 8; d++) {
        lz_seen[(((uint32_t)(uintptr_t)m >> 4) * 2654435761u) >> 16] = e;
        if (m[OFF_OWN_F] && m[OFF_OWN_C])
            break;
        m = *(uint8_t **)(m + OFF_BASE);
    }
}
static inline int lz_recent(const uint8_t *m, unsigned ticks) {
    uint8_t s = lz_seen[(((uint32_t)(uintptr_t)m >> 4) * 2654435761u) >> 16];
    return s && (uint8_t)(lz_epoch - s) <= ticks;
}
void lazymesh_epoch_tick(void) {
    uint8_t e = (uint8_t)(lz_epoch + 1);
    lz_epoch = e ? e : 1;
}

#include "memgov.h"
static void faces_drop(lazy_rec *r) {
    void **v = (void **)(r->mesh + OFF_VEC2);
    void *q = v[0];
    v[0] = v[1] = v[2] = NULL;
    __sync_synchronize();
    if (q)
        free_warband(q);
    r->faces = 0;
    lz_faces_n--;
}
/* mission bit 0 clear: G1; set: inside a mission (memgov relief), meshes seen in the last 2 epochs
 * stay. Bit 1 (LZ_REEVICT_KEEP_LOD): far LOD meshes (.lod3/.lod4) stay resident. */
int lazymesh_reevict(lazy_reevict_t *o, int flags) {
    int mission = flags & 1, keep_lod = flags & LZ_REEVICT_KEEP_LOD;
    memset(o, 0, sizeof(*o));
    if (!lz_ready || !lz_open)
        return 0;
    uint32_t t0 = sceKernelGetProcessTimeLow();
    plk_lock(&lz_mutex, PLK_LZ);
    for (unsigned i = 0; lz_faces_n && !(flags & LZ_REEVICT_SHADE) && i < TABLE_SIZE; i++) {
        lazy_rec *r = &table[i];
        if (!r->mesh || r->mesh == (uint8_t *)1 || !r->faces || (mission && lz_recent(r->mesh, 2)))
            continue;
        faces_drop(r);
    }
    for (unsigned i = 0; i < REL_SIZE; i++) {
        rel_rec *x = &rel[i];
        uint8_t *mesh = x->mesh;
        if (!mesh || mesh == (uint8_t *)1)
            continue;
        if ((flags & LZ_REEVICT_SHADE) && !(x->map_used & RU_SHADE))
            continue;
        if ((x->map_used & RU_MAP) && !(flags & LZ_REEVICT_ALL)) {
            o->map_used++;
            continue;
        }
        if (mission && lz_recent(mesh, 2)) {
            o->visible++;
            continue;
        }
        if (keep_lod && x->lod) {
            o->lod_kept++;
            continue;
        }
        if (!mesh[OFF_OWN_F] || !mesh[OFF_OWN_C]) { /* does not own its vectors any more */
            o->not_owner++;
            continue;
        }
        const cache_ent *c = &ents[x->ent];
        if (BIT_GET(ent_bad, x->ent)) {
            o->changed++;
            continue;
        }
        mesh_img im;
        img_get(mesh, &im, c);
        const uint32_t *sz = im.sz;
        if (sz[0] != c->sz[0] || sz[1] != c->sz[1] || sz[2] != c->sz[2] || !(sz[0] | sz[1] | sz[2]) ||
            im.ext != (uint32_t)c->ext4 << 2) {
            o->changed++;
            o->ch_size++;
            o->ch_kb += im.hot >> 10;
            continue;
        }
        XXH128_hash_t h;
        img_hash(&im, &h);
        int regamma = 0;
        if (h.low64 != c->lo || h.high64 != c->hi) {
            /* changed only by the gamma pass at its reload: emptied, the next reload redoes it */
            uint32_t gk = rel_gh[x - rel];
            if (!gk || !gamma_re_on() || gh_key(&h) != gk) {
                o->changed++; /* changed since the reload (vertex colours...): stays in RAM */
                o->ch_gamma += gk != 0;
                o->ch_kb += im.hot >> 10;
                continue;
            }
            regamma = 1;
        }
        lazy_rec *r = find(mesh, 1);
        if (!r || r->mesh == mesh) /* table full (or already lazy: cannot happen) */
            continue;
        r->mesh = mesh;
        r->ent = x->ent;
        r->gamma = regamma != 0;
        r->faces = 0;
        r->lod = x->lod;
        mesh_strip(mesh, &im);
        xt_ext_live += im.ext;
        uint32_t kb = im.hot >> 10;
        lazy_count++;
        stat_live += kb;
        stat_reevicted += kb;
        o->n++;
        o->kb += kb;
        if (x->lod)
            o->lod_n++;
        if (regamma) {
            o->gamma_n++;
            o->gamma_kb += kb;
        }
        rel_drop(x);
    }
    if (o->n)
        lz_gen_bump(); /* fill_buffers' memo: these meshes are lazy again */
    plk_unlock(&lz_mutex, PLK_LZ);
    o->hash_ms = (sceKernelGetProcessTimeLow() - t0) / 1000;
    return (int)o->n;
}

/* G2 (memgov.c): the epoch moves on by n, so stamps from before (the mission just left) are older
 * than the 2 epochs the recency bit keeps; the map frames until G2 stamp with the new epoch. */
void lazymesh_epoch_skip(int n) {
    while (n-- > 0)
        lazymesh_epoch_tick();
}

/* [mem] line: reloaded data resident now, split into needed outside a mission (map_used, never
 * re-evicted) and mission-only (G1, G2, relief candidates). KB from the cache entry sizes. */
void lazymesh_split_kb(uint32_t *map_kb, uint32_t *mis_kb, uint32_t *map_n, uint32_t *mis_n) {
    uint32_t mk = 0, sk = 0, mn = 0, sn = 0;
    if (lz_open) {
        plk_lock(&lz_mutex, PLK_LZ);
        for (unsigned i = 0; i < REL_SIZE; i++) {
            const rel_rec *x = &rel[i];
            if (!x->mesh || x->mesh == (uint8_t *)1)
                continue;
            const cache_ent *c = &ents[x->ent];
            uint32_t b = ent_hot(c);
            if (x->map_used & RU_MAP)
                mk += b, mn++;
            else
                sk += b, sn++;
        }
        plk_unlock(&lz_mutex, PLK_LZ);
    }
    *map_kb = mk >> 10;
    *mis_kb = sk >> 10;
    *map_n = mn;
    *mis_n = sn;
}

/* measurement only (no freeing yet): GPU buffers that
 * rglRenderer::fill_buffers keeps in the data-owner meshes (VB id +0x214, IB id +0x238; the GLuint is
 * vitaGL's vbo*: ptr, size, alloc_func, last_frame) for the meshes the lazy tables know: evicted now
 * (table[]) and reloaded (rel[]). Idle: last drawn more than idle_frames vitaGL frames ago. Reads only
 * (under lz_mutex, so no mesh in the tables is destroyed meanwhile). */
extern uint32_t vgl_framecount; /* vitaGL gxm.c */
static void glbuf_one(const uint8_t *m, int evicted, uint32_t idle_frames, lz_glbuf_t *o) {
    uint32_t now = vgl_framecount;
    for (int k = 0; k < 2; k++) {
        uintptr_t id = *(const uint32_t *)(m + (k ? 0x238 : 0x214));
        if (!id || (id & 3))
            continue;
        const uint32_t *b = (const uint32_t *)id; /* ptr, size, alloc_func, last_frame */
        int32_t sz = (int32_t)b[1];
        uint32_t lf = b[3];
        uint32_t by = sz > 0 && sz < (64 << 20) ? (uint32_t)sz : 0;
        o->n++;
        o->bytes += by;
        if (evicted) {
            o->ev_n++;
            o->ev_bytes += by;
        } else if (lf == 0xFFFFFFFFu || now - lf > idle_frames) {
            o->idle_n++;
            o->idle_bytes += by;
        }
    }
}
void lazymesh_glbuf_stats(lz_glbuf_t *o, uint32_t idle_frames) {
    memset(o, 0, sizeof(*o));
    if (!lz_open)
        return;
    plk_lock(&lz_mutex, PLK_LZ);
    for (unsigned i = 0; i < TABLE_SIZE; i++) {
        const uint8_t *m = table[i].mesh;
        if (m && m != (uint8_t *)1) {
            o->meshes++;
            glbuf_one(m, 1, idle_frames, o);
        }
    }
    for (unsigned i = 0; i < REL_SIZE; i++) {
        const uint8_t *m = rel[i].mesh;
        if (m && m != (uint8_t *)1) {
            o->meshes++;
            glbuf_one(m, 0, idle_frames, o);
        }
    }
    plk_unlock(&lz_mutex, PLK_LZ);
}

/* c87.c: is this mesh's data on the card now (lazy, reloaded by the fill_buffers pre-scan when
 * drawn)? Then sz = the three vector sizes the reload will install (cache entry). 0: resident (or not a
 * lazy mesh). Under lz_mutex. */
int lazymesh_evicted_sizes(uint8_t *mesh, uint32_t sz[3]) {
    if (!lz_open || !lazy_count || !mesh)
        return 0;
    int r = 0;
    plk_lock(&lz_mutex, PLK_LZ);
    lazy_rec *x = find(mesh, 0);
    if (x && x->mesh == mesh && !BIT_GET(ent_bad, x->ent)) {
        const cache_ent *c = &ents[x->ent];
        sz[0] = c->sz[0];
        sz[1] = c->sz[1];
        sz[2] = c->sz[2];
        r = 1;
    }
    plk_unlock(&lz_mutex, PLK_LZ);
    return r;
}

/* ---- shaded scene copies -------------------------------------------------------------------------
 * Mission::shade_object_meshes (0xe44a8, in setup_battle_scene) runs rglScene::shade_mesh on every
 * mesh of every scene object. shade_mesh takes a full copy of the base mesh's corners and vertices
 * (copy on write, 0x111778) and writes only three colour words of each corner (+60, +64, +68).
 * 1257 AD's town square: 804 copies, 28 MB. The copy is read for one thing, its vertex buffer.
 * Here, as soon as shade_mesh returns, the copy is compared with its base: equal but for those
 * words, the copy keeps the words that differ (sh_blob: per word nothing, one value, or one per
 * corner) and its corners and vertices are freed. It still owns its corners (+0x191 = 1, vectors
 * empty), its faces are the base's as before.
 * - Vertex buffer (first draw, or sent again after vitaGL's stand-in): fill_buffers_hook makes it
 *   before the engine's pass, with set_vb_callback on a stand-in mesh that points to the base's
 *   corners, then puts the colours in. No full copy is made for it, and the engine finds a clean mesh.
 * - Anything else that asks for the data (lazymesh_need: lookups, merges) or changes it (the vertex and
 *   colour writers hooked below) gets the full copy back first (sh_full); that mesh is an ordinary one
 *   again from then on.
 * - No word differs (most copies: 1257 AD's square, 475 of 475): the mesh gives the copy back and is a
 *   reference to its base again (+0x191 = 0), as before shade_mesh. The engine then draws it from the
 *   base's vertex buffer: one buffer per model instead of one per object. No record.
 * - The words that do differ are mostly one constant (0x808080 in +68: 284 copies of 25 models in that
 *   square). Copies whose buffers would be the same (sh_grp: base, layout, colours) share one: the
 *   first draw makes it, the others take its id. The engine deletes a mesh's buffer in ~rglMesh and in
 *   fill_buffers, so a mesh leaves the group before either can happen (its id is zeroed, the last one
 *   keeps it): sh_del from the destructor hook, sh_detach in the pre-scan for a mesh that got its full
 *   copy back and was changed. Sent again (stand-in retry): into the same id, for all of them.
 * - The base is a resource mesh of the lazy tables: never destroyed in a session, reloaded from the
 *   card when needed. Its entry is checked by hash, so the rebuilt data is the data copied from.
 * - The record goes with the mesh (~rglMesh, lazymesh_forget).
 * Not compacted: skinned or keyed meshes, materials the engine merges on the CPU each frame (they read
 * the vertices), bases that are not in the lazy tables (small), copies with any other difference.
 * Under lz_mutex. Off: ux0:data/warband/noshadeout. */
#ifndef LZ_HOST_LAYOUT
#define OFF_MAT 0x134
static inline const uint8_t *mat_shader(const uint8_t *mat) { return *(const uint8_t *const *)(mat + 0x14c); }
#endif
typedef struct {
    uint8_t *base;
    uint32_t n, nv;               /* corners, vertices */
    uint32_t bytes;               /* of this block */
    uint8_t mode[3];              /* corner words 15, 16, 17: 0 as the base, 1 one value, 2 one per corner */
    uint8_t busy;                 /* 1: the GL thread is reading it (sh_upload); 2: and frees it afterwards */
    uint8_t grp;                  /* shared vertex buffer: sh_g index + 1 */
    uint8_t full;                 /* the full copy is back, the buffer still shared */
    uint32_t col[];
} sh_blob;
typedef struct {
    uint8_t *mesh;                /* NULL free, (uint8_t *)1 deleted */
    sh_blob *b;
} sh_rec;
#define SH_SIZE 4096              /* power of two */
static sh_rec sh_tab[SH_SIZE];
typedef struct {
    const uint8_t *base;
    uint32_t id, n, col[2];       /* GL buffer, corners, the two colour words in it (one value each) */
    uint16_t refs;                /* meshes with this id; 0: free */
    uint8_t lay, mode;
} sh_grp;
static sh_grp sh_g[255];
static volatile uint32_t sh_fullg; /* records with .full */
static uint32_t sh_join_n, sh_join_kb;
static int sh_on;
static volatile uint32_t sh_n;    /* live records */
static uint32_t sh_live_kb, sh_col_b; /* live: KB freed, bytes of colours */
static uint32_t sh_made_n, sh_made_kb, sh_vb_n, sh_vb_kb, sh_full_n, sh_full_kb, sh_fail_n;
static uint32_t sh_ref_n, sh_ref_kb;  /* copies given back: nothing differed */
enum { SK_BASE, SK_MERGE, SK_SKIN, SK_DIFF, SK_MEM, SK_N };
static uint32_t sh_skip_n[SK_N], sh_skip_kb[SK_N];

static sh_rec *sh_find(const uint8_t *mesh) {
    uint32_t h = ((uint32_t)(uintptr_t)mesh >> 4) * 2654435761u >> 20;
    for (unsigned i = 0; i < SH_SIZE; i++) {
        sh_rec *r = &sh_tab[(h + i) & (SH_SIZE - 1)];
        if (r->mesh == mesh)
            return r;
        if (!r->mesh)
            return NULL;
    }
    return NULL;
}
static int sh_put(uint8_t *mesh, sh_blob *b) {
    if (sh_n >= SH_SIZE / 4 * 3)
        return 0;
    uint32_t h = ((uint32_t)(uintptr_t)mesh >> 4) * 2654435761u >> 20;
    for (unsigned i = 0; i < SH_SIZE; i++) {
        sh_rec *r = &sh_tab[(h + i) & (SH_SIZE - 1)];
        if (!r->mesh || r->mesh == (uint8_t *)1) {
            r->b = b;
            r->mesh = mesh;
            sh_n++;
            return 1;
        }
    }
    return 0;
}
static inline uint32_t sh_data_b(const sh_blob *b) { return b->n * 72 + b->nv * 24; }
/* The mesh gives up the shared buffer: the last one keeps the id as its own. Under lz_mutex. */
static void sh_leave(uint8_t *mesh, sh_blob *b) {
    sh_grp *g = &sh_g[b->grp - 1];
    b->grp = 0;
    if (--g->refs) {
        *(uint32_t *)(mesh + 0x214) = 0;
        *(uint32_t *)(mesh + 0x21c) = 0;
    }
}
static void sh_del(sh_rec *r) {
    if (r->b->grp)
        sh_leave(r->mesh, r->b);
    if (r->b->full)
        sh_fullg--;
    else
        sh_live_kb -= sh_data_b(r->b) >> 10;
    sh_col_b -= r->b->bytes;
    if (r->b->busy)
        r->b->busy = 2;
    else
        free_warband(r->b);
    r->b = NULL;
    r->mesh = (uint8_t *)1;
    if (--sh_n == 0) /* mission over: no deleted slots left behind */
        memset(sh_tab, 0, sizeof(sh_tab));
}
/* Lock-free: owns its corners but has none, faces from the base. With records alive this is a compact
 * copy (or a copy of an empty mesh, which has no record and is left alone). */
static inline int sh_empty(uint8_t *m) {
    return sh_n && m[OFF_OWN_C] && !m[OFF_OWN_F] && !*(void **)(m + vec_off[0]);
}
/* The base with its data in place, or NULL. */
static const uint8_t *sh_base(const sh_blob *b) {
    if (!find(b->base, 0) && !rel_find(b->base, 0))
        return NULL;
    reload_one(b->base);
    rel_rec *x = rel_find(b->base, 0);
    if (x)
        x->map_used |= RU_SHADE;
    if (evec_len((const evec *)(b->base + vec_off[0])) != b->n * 72 ||
        evec_len((const evec *)(b->base + vec_off[1])) != b->nv * 24)
        return NULL;
    return b->base;
}
/* colour word k (0-2) of every corner: values v[i * step], or NULL (as the base) */
static const uint32_t *sh_col(const sh_blob *b, int k, uint32_t *step) {
    const uint32_t *p = b->col;
    for (int i = 0; i < k; i++)
        p += b->mode[i] == 2 ? b->n : b->mode[i];
    *step = b->mode[k] == 2;
    return b->mode[k] ? p : NULL;
}

/* what the vertex buffer's layout depends on (fill_buffers 0x1ed90c, set_vb_callback) */
static inline uint32_t sh_layout(const uint8_t *mat) {
    const uint8_t *sh = mat_shader(mat);
    uint32_t sf = *(const uint32_t *)(sh + 0xa0);
    return ((sf & 0x20000000) ? sf >> 30 : 0) | ((*(const uint32_t *)(sh + 0x2f4) & 31) == 24) << 2;
}
/* game thread, right after shade_mesh */
static void sh_compact(uint8_t *mesh) {
    evec *cv = (evec *)(mesh + vec_off[0]), *vv = (evec *)(mesh + vec_off[1]);
    if (!mesh[OFF_OWN_C] || mesh[OFF_OWN_F] || !cv->b)
        return;
    uint32_t n = evec_len(cv) / 72, nv = evec_len(vv) / 24;
    uint8_t *base = *(uint8_t **)(mesh + OFF_BASE);
    const uint8_t *mat = *(const uint8_t **)(mesh + OFF_MAT);
    int why = -1, ref = 0;
    sh_blob *b = NULL;
    plk_lock(&lz_mutex, PLK_LZ);
    rel_rec *x = NULL;
    if (!base || !base[OFF_OWN_F] || !base[OFF_OWN_C] || !(x = rel_find(base, 0)))
        why = SK_BASE;
    else if (sh_n && sh_find(mesh)) /* shaded again while its buffer is shared */
        why = SK_DIFF;
    else if (evec_len((evec *)(mesh + OFF_SKIN)) || evec_len((evec *)(mesh + OFF_GRP)) ||
             *(uint32_t *)(mesh + OFF_IPON) || !mat || *(const int32_t *)(mat_shader(mat) + 0xa0) < 0)
        why = SK_SKIN;
    else if ((*(const uint32_t *)(mat + 0xa4) & 0x40000) ||
             ((*(const uint32_t *)(mat + 0xa4) & 0x80000) && nv < 256)) /* rglMesh::render 0x1de07c, limit 30 */
        why = SK_MERGE;
    else {
        const evec *bc = (const evec *)(base + vec_off[0]), *bv = (const evec *)(base + vec_off[1]);
        int same = evec_len(cv) == n * 72 && evec_len(bc) == n * 72 && evec_len(vv) == nv * 24 &&
                   evec_len(bv) == nv * 24 && !memcmp(vv->b, bv->b, nv * 24);
        uint32_t diff[3] = { 0, 0, 0 }, var[3] = { 0, 0, 0 };
        const uint32_t *c = (const uint32_t *)cv->b, *d = (const uint32_t *)bc->b, *c0 = c;
        for (uint32_t i = 0; same && i < n; i++, c += 18, d += 18) {
            uint32_t e = 0;
            for (int k = 0; k < 15; k++)
                e |= c[k] ^ d[k];
            same = !e;
            for (int k = 0; k < 3; k++) {
                diff[k] |= c[15 + k] ^ d[15 + k];
                var[k] |= c[15 + k] ^ c0[15 + k];
            }
        }
        const uint8_t *bmat = *(const uint8_t *const *)(base + OFF_MAT);
        if (!same) {
            why = SK_DIFF;
        } else if (!(diff[0] | diff[1] | diff[2]) && bmat && mat_shader(bmat) &&
                   (bmat == mat || sh_layout(bmat) == sh_layout(mat))) {
            ref = 1;
        } else {
            uint32_t w = 0;
            for (int k = 0; k < 3; k++)
                w += !diff[k] ? 0 : var[k] ? n : 1;
            uint32_t bytes = sizeof(sh_blob) + w * 4;
            b = malloc_warband(bytes);
            if (b) {
                b->base = base;
                b->n = n;
                b->nv = nv;
                b->bytes = bytes;
                b->busy = b->grp = b->full = 0;
                uint32_t *o = b->col;
                for (int k = 0; k < 3; k++) {
                    b->mode[k] = !diff[k] ? 0 : var[k] ? 2 : 1;
                    uint32_t m = b->mode[k] == 2 ? n : b->mode[k];
                    for (uint32_t i = 0; i < m; i++)
                        *o++ = c0[i * 18 + 15 + k];
                }
            }
            if (!b || !sh_put(mesh, b)) {
                if (b)
                    free_warband(b);
                why = SK_MEM;
            }
        }
    }
    if (why >= 0) {
        sh_skip_n[why]++;
        sh_skip_kb[why] += (n * 72 + nv * 24) >> 10;
        plk_unlock(&lz_mutex, PLK_LZ);
        return;
    }
    pg3_m2m_barrier();
    x->map_used |= RU_SHADE;
    if (ref) {
        mesh[OFF_OWN_C] = 0;
        __sync_synchronize();
    }
    uint8_t *old[2] = { cv->b, vv->b };
    cv->b = cv->e = cv->c = NULL;
    vv->b = vv->e = vv->c = NULL;
    __sync_synchronize();
    free_warband(old[0]);
    if (old[1])
        free_warband(old[1]);
    if (ref) {
        sh_ref_n++;
        sh_ref_kb += (n * 72 + nv * 24) >> 10;
        plk_unlock(&lz_mutex, PLK_LZ);
        return;
    }
    sh_live_kb += sh_data_b(b) >> 10;
    sh_col_b += b->bytes;
    sh_made_n++;
    sh_made_kb += sh_data_b(b) >> 10;
    plk_unlock(&lz_mutex, PLK_LZ);
}

/* The full copy again; the record goes. 0: not a compact copy, or no memory / no base (it stays empty). */
static int sh_full(uint8_t *mesh) {
    plk_lock(&lz_mutex, PLK_LZ);
    sh_rec *r = sh_empty(mesh) ? sh_find(mesh) : NULL;
    if (!r) {
        plk_unlock(&lz_mutex, PLK_LZ);
        return 0;
    }
    sh_blob *b = r->b;
    const uint8_t *base = sh_base(b);
    uint8_t *c = base ? malloc_warband(b->n * 72) : NULL, *v = c && b->nv ? malloc_warband(b->nv * 24) : NULL;
    if (!c || (b->nv && !v)) {
        if (c)
            free_warband(c);
        if (sh_fail_n++ < 8)
            sceClibPrintf("[shadeout] full copy of mesh %p failed (%s, %u KB), it stays empty\n", mesh,
                          base ? "no memory" : "base not available", (unsigned)(sh_data_b(b) >> 10));
        lz_reload_fail_n++;
        plk_unlock(&lz_mutex, PLK_LZ);
        return 0;
    }
    memcpy(c, *(void *const *)(base + vec_off[0]), b->n * 72);
    if (v)
        memcpy(v, *(void *const *)(base + vec_off[1]), b->nv * 24);
    for (int k = 0; k < 3; k++) {
        uint32_t st;
        const uint32_t *p = sh_col(b, k, &st);
        for (uint32_t i = 0; p && i < b->n; i++)
            ((uint32_t *)c)[i * 18 + 15 + k] = p[i * st];
    }
    pg3_m2m_barrier();
    evec *cv = (evec *)(mesh + vec_off[0]), *vv = (evec *)(mesh + vec_off[1]);
    vv->b = v;
    vv->e = vv->c = v ? v + b->nv * 24 : NULL;
    __sync_synchronize();
    cv->e = cv->c = c + b->n * 72;
    cv->b = c;
    sh_full_n++;
    sh_full_kb += sh_data_b(b) >> 10;
    if (b->grp && sh_g[b->grp - 1].refs > 1) { /* the buffer is still right: kept until the mesh changes */
        sh_live_kb -= sh_data_b(b) >> 10;
        b->full = 1;
        sh_fullg++;
    } else {
        sh_del(r);
    }
    plk_unlock(&lz_mutex, PLK_LZ);
    return 1;
}

/* fill_buffers' own test (0x1ed7e0..0x1ed808): will it make this owner's vertex buffer? */
static inline int vb_dirty(const uint8_t *o) {
    return o[0x210] || *(const uint32_t *)(o + 0x208) != *(const uint32_t *)(o + 0x20c) ||
           *(const uint32_t *)(o + 0x200) != *(const uint32_t *)(o + 0x204);
}
static int stage_on; /* render staging buffer, below */
static uint32_t stage_cap = 4u << 20;
void glGenBuffers_mt(int n, uint32_t *ids);          /* gl_mt_gen.c, gl_mt.c: the engine's imports */
void glDeleteBuffers_mt(int n, const uint32_t *ids);
void glBindBuffer_mt(uint32_t target, uint32_t id);
void glBufferData_mt(uint32_t target, int size, const void *data, uint32_t usage);
extern volatile uint32_t c87_bd_regs[3];             /* c87.c: owner of the buffer being sent */
static void (*sh_vb_cb)(uint8_t *mesh, uint8_t *out, const uint32_t *flags); /* set_vb_callback 0x1f160c */

static void sh_release(sh_blob *b) {
    plk_lock(&lz_mutex, PLK_LZ);
    int gone = b->busy == 2;
    b->busy = 0;
    if (gone)
        free_warband(b);
    plk_unlock(&lz_mutex, PLK_LZ);
}

/* GL thread, before the engine's pass: an ordinary mesh again (sh_full) that will get a new buffer */
static void sh_detach(uint8_t *m) {
    plk_lock(&lz_mutex, PLK_LZ);
    sh_rec *r = sh_find(m);
    if (r && r->b->full)
        sh_del(r);
    plk_unlock(&lz_mutex, PLK_LZ);
}
/* What decides the bytes of a copy's buffer besides its base and layout; 0: one value per corner */
static int sh_gkey(const sh_blob *b, uint32_t lay, sh_grp *k) {
    int w = lay & 4 ? 1 : 0; /* as in sh_upload */
    uint32_t st;
    if (b->mode[w] == 2 || b->mode[2] == 2)
        return 0;
    const uint32_t *p = sh_col(b, w, &st), *q = sh_col(b, 2, &st);
    memset(k, 0, sizeof(*k));
    k->base = b->base;
    k->n = b->n;
    k->col[0] = p ? *p : 0;
    k->col[1] = q ? *q : 0;
    k->mode = (uint8_t)(b->mode[w] | b->mode[2] << 1);
    k->lay = (uint8_t)lay;
    return 1;
}
static inline void sh_clean(uint8_t *m) {
    m[0x210] = 0;
    *(uint32_t *)(m + 0x20c) = *(uint32_t *)(m + 0x208);
    *(uint32_t *)(m + 0x204) = *(uint32_t *)(m + 0x200);
}
/* Under lz_mutex, GL thread. 1: the mesh has the buffer of an equal copy now; *drop: the one it had (made before the
 * first of them, or left on vitaGL's stand-in when there was no memory). */
static int sh_join(uint8_t *m, sh_blob *b, uint32_t lay, uint32_t *drop) {
    sh_grp k;
    if (b->grp && sh_g[b->grp - 1].lay != lay)
        sh_leave(m, b); /* another shader: another buffer */
    if (b->grp || !sh_gkey(b, lay, &k))
        return 0;
    for (unsigned i = 0; i < sizeof(sh_g) / sizeof(sh_g[0]); i++) {
        sh_grp *g = &sh_g[i];
        if (!g->refs || g->base != k.base || g->lay != k.lay || g->mode != k.mode || g->n != k.n ||
            g->col[0] != k.col[0] || g->col[1] != k.col[1] || g->refs == 0xFFFF)
            continue;
        g->refs++;
        b->grp = (uint8_t)(i + 1);
        *drop = *(uint32_t *)(m + 0x214);
        *(uint32_t *)(m + 0x21c) = b->n;
        *(uint32_t *)(m + 0x214) = g->id;
        sh_clean(m);
        sh_join_n++;
        return 1;
    }
    return 0;
}
static void sh_found(uint8_t *m, sh_blob *b, uint32_t lay) { /* its new buffer is there for others */
    sh_grp k;
    if (b->grp || !sh_gkey(b, lay, &k))
        return;
    for (unsigned i = 0; i < sizeof(sh_g) / sizeof(sh_g[0]); i++)
        if (!sh_g[i].refs) {
            k.id = *(uint32_t *)(m + 0x214);
            k.refs = 1;
            sh_g[i] = k;
            b->grp = (uint8_t)(i + 1);
            return;
        }
}

/* GL thread, in fill_buffers_hook: what fill_buffers does for a vertex buffer (0x1ed80c..0x1ed9a8). On
 * failure the mesh is left as it is, still dirty, and fb_core takes its record out of the queue. The engine must not
 * see it: it deletes a static mesh's old buffer first (0x1ed878), and this one may be shared (sh_join). The others of
 * the group then drew from whatever mesh got the same id next (big flat triangles all over 1257 AD's Jerusalem), and
 * the second copy deleted it again: heap broken, crash in glDeleteBuffers.
 * Returns 1 if the engine is to handle the mesh. */
static int sh_upload(uint8_t *rend, uint8_t *m) {
    const uint8_t *mat = *(const uint8_t **)(m + OFF_MAT);
    const uint8_t *sh = mat ? mat_shader(mat) : NULL;
    if (!sh)
        return 0;
    uint32_t sf = *(const uint32_t *)(sh + 0xa0), fl = 0x02000053;
    if (sf & 0x20000000) { /* 0x1ed90c */
        if (sf >> 31) {    /* a layout with skin weights: not made here */
            sh_full(m);
            sh_detach(m);
            return !sh_empty(m);
        }
        if (sf & 0x40000000)
            fl = 0x02000153;
    }
    uint32_t lay = sh_layout(mat);
    plk_lock(&lz_mutex, PLK_LZ);
    sh_rec *r = sh_find(m);
    if (!r) { /* a copy of an empty mesh */
        plk_unlock(&lz_mutex, PLK_LZ);
        return 1;
    }
    sh_blob *b = r->b;
    uint32_t drop = 0;
    if (sh_join(m, b, lay, &drop)) {
        sh_join_kb += (b->n * (fl & 0x100 ? 64 : 40)) >> 10;
        plk_unlock(&lz_mutex, PLK_LZ);
        if (drop)
            glDeleteBuffers_mt(1, &drop);
        return 0;
    }
    int shared = b->grp != 0; /* sent again: same id for all of the group */
    const uint8_t *base = sh_base(b); /* stays: re-eviction closes the GL gate first */
    b->busy = 1;
    plk_unlock(&lz_mutex, PLK_LZ);
    /* position 3, normal 3, colour 1, second colour 1, uv 2 words, tangents 6 */
    uint32_t stride = 10 + ((fl & 0x100) ? 6 : 0), bytes = b->n * stride * 4;
    uint8_t *tmp = NULL, *buf = stage_on && bytes <= stage_cap ? *(uint8_t **)(rend + OFF_STAGE) : NULL;
    if (base && !buf)
        buf = tmp = malloc_warband(bytes);
    if (!base || !buf) {
        if (sh_fail_n++ < 8)
            sceClibPrintf("[shadeout] vertex buffer of mesh %p failed (%s, %u KB)\n", m,
                          base ? "no memory" : "base not available", (unsigned)(bytes >> 10));
        lz_reload_fail_n++;
        sh_release(b);
        return 0;
    }
    uint64_t s8[0x310 / 8]; /* stand-in mesh: the copy's material, the base's data */
    uint8_t *s = (uint8_t *)s8;
    memset(s, 0, sizeof(s8));
    memcpy(s + OFF_MAT, m + OFF_MAT, sizeof(void *));
    s[OFF_OWN_C] = s[OFF_OWN_F] = 1;
    for (int k = 0; k < 2; k++)
        memcpy(s + vec_off[k], base + vec_off[k], sizeof(evec));
    sh_vb_cb(s, buf, &fl);
    int col = (*(const uint32_t *)(sh + 0x2f4) & 31) == 24; /* set_vb_callback: +64 or +60 */
    for (int k = 0; k < 2; k++) {
        uint32_t st;
        const uint32_t *p = sh_col(b, k ? 2 : col, &st);
        uint32_t *o = (uint32_t *)buf + 6 + k;
        for (uint32_t i = 0; p && i < b->n; i++, o += stride)
            *o = p[i * st];
    }
    uint32_t n = b->n;
    uint32_t *id = (uint32_t *)(m + 0x214), *cap = (uint32_t *)(m + 0x21c);
    if (*id && !shared && !(n <= *cap && *(uint32_t *)(m + 0x20c) == 1)) {
        glDeleteBuffers_mt(1, id);
        *id = 0;
    }
    if (!*id) {
        uint32_t ni = 0;
        glGenBuffers_mt(1, &ni);
        *id = ni;
        *cap = n;
    }
    if (shared) /* c87.c fix_empty zeroes it */
        *cap = n;
    glBindBuffer_mt(0x8892, *id);
    c87_bd_regs[0] = (uint32_t)(uintptr_t)m;
    c87_bd_regs[2] = (uint32_t)(so_mod.text_base + 0x1ed994);
    glBufferData_mt(0x8892, (int)bytes, buf, *(uint32_t *)(m + 0x208) == 1 ? 0x88E8 : 0x88E4);
    c87_bd_regs[2] = 0;
    sh_clean(m);
    if (tmp)
        free_warband(tmp);
    plk_lock(&lz_mutex, PLK_LZ);
    if (b->busy == 1) /* still this mesh's record */
        sh_found(m, b, lay);
    plk_unlock(&lz_mutex, PLK_LZ);
    sh_release(b);
    sh_vb_n++;
    sh_vb_kb += bytes >> 10;
    return 0;
}

/* End of a scene's setup. Each copy with colours per corner needs a vertex buffer of its own: 1257 AD's London has
 * 1193 copies, 19 MB, with 11 MB of graphics memory left, and what finds none is not drawn. Over the budget the models
 * whose copies ask for most go back to their base (as the copies nothing was shaded in): drawn from one buffer, lit
 * like the model itself. Bump-mapped ones keep their record with "no lamp" for all corners and share a buffer (sh_join):
 * the model's own 0 in that word is a lamp's direction, joints of walls glowed with it at night. */
static uint32_t sh_gain(uint32_t bytes, uint32_t n) { /* one buffer stays */
    return n ? bytes - bytes / n : 0;
}
void lazymesh_shade_budget(uint32_t budget_kb) {
    enum { MODELS = 512 };
    typedef struct {
        const uint8_t *base;
        uint32_t bytes;
        uint16_t n;
        uint8_t plain;
    } model;
    if (!sh_n)
        return;
    model *t = malloc_warband(MODELS * sizeof(model));
    if (!t)
        return;
    memset(t, 0, MODELS * sizeof(model));
    uint32_t total = 0, was = 0, copies = 0, models = 0, left = 0;
    plk_lock(&lz_mutex, PLK_LZ);
    for (int pass = 0; pass < 2; pass++) {
        for (unsigned i = 0; i < SH_SIZE; i++) {
            sh_rec *r = &sh_tab[i];
            uint8_t *m = r->mesh;
            if (!m || m == (uint8_t *)1 || r->b->full || r->b->busy || r->b->grp || *(uint32_t *)(m + 0x214))
                continue;
            const uint8_t *mat = *(const uint8_t *const *)(m + OFF_MAT);
            const uint8_t *bmat = *(const uint8_t *const *)(r->b->base + OFF_MAT);
            sh_grp k;
            if (!mat || !mat_shader(mat) || sh_gkey(r->b, sh_layout(mat), &k))
                continue; /* one colour: shares its buffer anyway */
            uint32_t h = ((uint32_t)(uintptr_t)r->b->base >> 4) * 2654435761u >> 23, d = 0;
            while (d < MODELS && t[h].base && t[h].base != r->b->base)
                h = (h + 1) % MODELS, d++;
            if (d == MODELS)
                continue;
            if (!pass) {
                uint32_t b = r->b->n * ((sh_layout(mat) & 1) ? 64 : 40);
                t[h].base = r->b->base;
                t[h].bytes += b;
                t[h].n++;
                total += b;
            } else if (t[h].plain) {
                uint32_t st, *lamp = (uint32_t *)sh_col(r->b, 2, &st);
                if ((sh_layout(mat) & 4) && r->b->mode[1] != 2 && lamp) {
                    *lamp = 0x808080;
                    r->b->mode[2] = 1;
                    copies++;
                    continue;
                }
                if (!bmat || !mat_shader(bmat) || (bmat != mat && sh_layout(bmat) != sh_layout(mat))) {
                    left++;
                    continue;
                }
                sh_del(r);
                m[OFF_OWN_C] = 0;
                copies++;
            }
        }
        if (pass)
            break;
        was = total;
        while (total > budget_kb << 10) {
            int best = -1;
            for (int i = 0; i < MODELS; i++)
                if (t[i].n > 1 && !t[i].plain &&
                    (best < 0 || sh_gain(t[i].bytes, t[i].n) > sh_gain(t[best].bytes, t[best].n)))
                    best = i;
            if (best < 0)
                break;
            t[best].plain = 1;
            total -= sh_gain(t[best].bytes, t[best].n);
            models++;
        }
        if (!models)
            break;
        pg3_m2m_barrier();
    }
    plk_unlock(&lz_mutex, PLK_LZ);
    free_warband(t);
    if (was > 1u << 20 || models)
        sceClibPrintf("[shadeout] copies with colours per corner ask %u KB of buffers, room for %u KB: %u copies of %u models lit like the "
                      "model (%u could not), %u KB stay\n", was >> 10, budget_kb, copies, models, left, total >> 10);
}

/* memgov.c idle_release, the GL thread kept out: the copies' buffers not drawn since keep_since go, the longest idle
 * first, until about want bytes. The next draw makes them again (sh_upload). */
uint32_t c87_buf_idle(uint32_t id, uint32_t keep_since); /* c87.c: bytes, 0 if drawn since */
uint32_t lazymesh_shade_idle(uint32_t now, uint32_t frames, uint32_t want, unsigned *count) {
    static const uint8_t times[3] = { 8, 3, 1 };
    uint32_t got = 0;
    *count = 0;
    if (!sh_n)
        return 0;
    plk_lock(&lz_mutex, PLK_LZ);
    for (int pass = 0; pass < 3 && got < want; pass++) {
        uint32_t since = now - frames * times[pass];
        uint8_t gone[sizeof(sh_g) / sizeof(sh_g[0]) + 1];
        memset(gone, 0, sizeof(gone));
        for (unsigned i = 0; i < SH_SIZE; i++) { /* a shared buffer with a full or busy copy stays */
            sh_rec *r = &sh_tab[i];
            if (r->mesh && r->mesh != (uint8_t *)1 && r->b->grp && (r->b->full || r->b->busy))
                gone[r->b->grp] = 2;
        }
        for (unsigned i = 0; i < SH_SIZE; i++) {
            sh_rec *r = &sh_tab[i];
            uint8_t *m = r->mesh;
            if (!m || m == (uint8_t *)1 || r->b->full || r->b->busy)
                continue;
            uint32_t *id = (uint32_t *)(m + 0x214);
            unsigned g = r->b->grp;
            if (!*id || (g && gone[g] == 2))
                continue;
            if (!g || !gone[g]) {
                uint32_t b = got < want ? c87_buf_idle(*id, since) : 0;
                if (!b) {
                    if (g)
                        gone[g] = 2;
                    continue;
                }
                uint32_t del = *id;
                glDeleteBuffers_mt(1, &del); /* queued: after the next swap */
                got += b;
                ++*count;
            }
            if (g) {
                gone[g] = 1;
                r->b->grp = 0;
                sh_g[g - 1].refs = 0;
            }
            *id = 0;
            *(uint32_t *)(m + 0x21c) = 0;
            m[0x210] = 1;
        }
    }
    plk_unlock(&lz_mutex, PLK_LZ);
    return got;
}

/* A mesh goes: its record with it. Under lz_mutex. */
static void sh_forget(uint8_t *mesh) {
    sh_rec *r = sh_n ? sh_find(mesh) : NULL;
    if (r)
        sh_del(r);
}

#ifndef WARBAND_RELEASE
static void mg_print(void);
#endif
void lazymesh_shade_stats(const char *why) {
#ifndef WARBAND_RELEASE
    if (!strcmp(why, "setup done"))
        mg_print();
#endif
    if (!sh_on || (!sh_made_n && !sh_ref_n && !sh_skip_n[SK_BASE] && !sh_skip_n[SK_DIFF] && !sh_skip_n[SK_SKIN]))
        return;
    sceClibPrintf("[shadeout] %s: same as the base again %u (%u KB); live %u copies, %u KB out of RAM, colours %u KB; so far compacted %u (%u KB), buffers "
                  "sent %u (%u KB), shared %u (%u KB), full copies back %u (%u KB), failed %u; not compacted: base not in the lazy tables "
                  "%u (%u KB), merged on the CPU %u (%u KB), skinned/keyed %u (%u KB), other data changed %u (%u KB), "
                  "no memory %u (%u KB)\n",
                  why, sh_ref_n, sh_ref_kb, (unsigned)sh_n, sh_live_kb, sh_col_b >> 10, sh_made_n, sh_made_kb, sh_vb_n, sh_vb_kb, sh_join_n, sh_join_kb, sh_full_n,
                  sh_full_kb, sh_fail_n, sh_skip_n[SK_BASE], sh_skip_kb[SK_BASE], sh_skip_n[SK_MERGE],
                  sh_skip_kb[SK_MERGE], sh_skip_n[SK_SKIN], sh_skip_kb[SK_SKIN], sh_skip_n[SK_DIFF],
                  sh_skip_kb[SK_DIFF], sh_skip_n[SK_MEM], sh_skip_kb[SK_MEM]);
}

void lazymesh_need(uint8_t *mesh);
static void (*shade_mesh_orig)(void *scene, uint8_t *mesh, void *frame, int flags);
static void shade_mesh_hook(void *scene, uint8_t *mesh, void *frame, int flags) {
    uintptr_t ra = (uintptr_t)__builtin_return_address(0) - so_mod.text_base;
    lazymesh_need(mesh); /* shaded again: the colours are read; else the base, for the copy */
    shade_mesh_orig(scene, mesh, frame, flags);
    if (sh_on && (ra == 0xe45c0 || ra == 0xe4688)) /* shade_object_meshes */
        sh_compact(mesh);
}
/* Writers of corners and vertices (all of them take the copy as theirs when +0x191 is set). None is
 * called for scene object meshes after the shading; if one ever is, it finds the full copy. */
typedef uint32_t (*sh_wr_fn)(uint8_t *m, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e);
#define SH_WRITER(id)                                                                                      \
    static sh_wr_fn sh_wr_##id;                                                                            \
    static uint32_t sh_wr_##id##_h(uint8_t *m, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e) { \
        if (__builtin_expect(sh_empty(m), 0))                                                              \
            sh_full(m);                                                                                    \
        return sh_wr_##id(m, a, b, c, d, e);                                                               \
    }
SH_WRITER(scale)
SH_WRITER(scale3)
SH_WRITER(move)
SH_WRITER(rotate)
SH_WRITER(color)
SH_WRITER(alpha)
SH_WRITER(spray)
SH_WRITER(shadev)
SH_WRITER(normal)
SH_WRITER(morph)

/* Reloads mesh and every base mesh it shares data with. */
void lazymesh_need(uint8_t *mesh) {
    if (!mesh || (!lazy_count && !sh_n))
        return;
    plk_lock(&lz_mutex, PLK_LZ);
    int stamp = !memgov_in_mission; /* meshes needed outside a mission are never re-evicted */
    for (int depth = 0; mesh && depth < 8; depth++) {
        if (sh_empty(mesh))
            sh_full(mesh);
        if (!reload_one(mesh) && hot_rec_on) { /* a reloaded mesh still resident counts too */
            rel_rec *x = rel_find(mesh, 0);
            if (x)
                hot_note(x->ent);
        }
        if (stamp) {
            rel_rec *x = rel_find(mesh, 0);
            if (x)
                x->map_used |= RU_MAP;
        }
        if (mesh[OFF_OWN_F] && mesh[OFF_OWN_C])
            break;
        mesh = *(uint8_t **)(mesh + OFF_BASE);
    }
    static uint32_t last_logged;
    int log_now = 0;
    if (stat_reloaded > last_logged + 4096) {
        last_logged = stat_reloaded;
        log_now = 1;
    }
    plk_unlock(&lz_mutex, PLK_LZ);
    if (log_now)
        log_stats("reload"); /* after the unlock (reads without the lock, a log line only) */
}

/* lazymesh_need with the memo (fill_buffers pre-scan, GL thread) */
static void lazymesh_need_memo(uint8_t *mesh) {
    if (!mesh || (!lazy_count && !sh_n))
        return;
    lzm_ent *e = lzm_slot(mesh);
    uint32_t g = lz_gen << 8, ep = lz_epoch;
    __sync_synchronize();
    for (int w = 0; w < 2; w++)
        if (e[w].m == (uintptr_t)mesh && (e[w].t & ~0xffu) == g) {
            if ((e[w].t & 0xff) != ep) {
                lz_stamp(mesh);
                e[w].t = g | ep;
            }
            lz_memo_hit++;
            return;
        }
    lz_stamp(mesh);
    lz_memo_miss++;
    lazymesh_need(mesh);
    /* same walk as lazymesh_need: remember only if nothing on it is lazy now */
    int all = 1;
    plk_lock(&lz_mutex, PLK_LZ);
    uint8_t *x = mesh;
    for (int depth = 0; x && depth < 8; depth++) {
        if (find(x, 0) || sh_empty(x)) {
            all = 0;
            break;
        }
        if (x[OFF_OWN_F] && x[OFF_OWN_C])
            break;
        x = *(uint8_t **)(x + OFF_BASE);
    }
    plk_unlock(&lz_mutex, PLK_LZ);
    if (all)
        lzm_put(e, (uintptr_t)mesh, g | ep); /* g was read before the walk: an eviction since then makes this entry stale */
}
static void lz_stamp_copy(uint8_t *m) {
    lzm_ent *e = lzm_slot(m);
    uintptr_t k = (uintptr_t)m | 1;
    uint32_t ep = lz_epoch;
    if ((e[0].m == k && e[0].t == ep) || (e[1].m == k && e[1].t == ep))
        return;
    lz_stamp(m);
    lzm_put(e, k, ep);
}

/* rglMesh destructor: forget the record so a new mesh at the same address
 * is not filled with stale data. */
void lazymesh_forget(uint8_t *mesh) {
    if (!lazy_count && !rel_n && !sh_n) /* review: rel_kb can be 0 with live records (meshes < 1 KB) */
        return;
    lz_gen_bump(); /* a new mesh at this address may have another base chain */
    plk_lock(&lz_mutex, PLK_LZ);
    sh_forget(mesh);
    lazy_rec *r = find(mesh, 0);
    if (r) {
        const cache_ent *c = &ents[r->ent];
        stat_live -= ent_hot(c) >> 10;
        xt_ext_live -= (uint32_t)c->ext4 << 2;
        xt_cold_live -= ent_cold(c);
        if (r->faces) /* the engine frees them with the mesh */
            lz_faces_n--;
        r->faces = 0;
        r->mesh = (uint8_t *)1;
        lazy_count--;
    }
    rel_rec *x = rel_find(mesh, 0); /* a destroyed mesh is no re-eviction candidate */
    if (x) {
        xt_cold_live -= ent_cold(&ents[x->ent]);
        rel_drop(x);
    }
    plk_unlock(&lz_mutex, PLK_LZ);
}

/* ---- vertex groups for generate_skin_data ---- */

/* Entry that holds the groups of this mesh (pairs empty): its own, or that of the mesh it was copied
 * from. Only base pointers read from the live mesh and its direct base are looked up, none is
 * followed further (a base may be gone once the copy owns its data). Under lz_mutex. */
static const cache_ent *grp_entry(uint8_t *mesh, const egroup *g, uint32_t ng) {
    uint8_t *m = mesh;
    for (int d = 0; d < 3 && m && m != (uint8_t *)1 && !((uintptr_t)m & 3); d++) {
        lazy_rec *r = find(m, 0);
        rel_rec *x = r ? NULL : rel_find(m, 0);
        if (r || x) {
            const cache_ent *c = &ents[r ? r->ent : x->ent];
            const evec *o = (const evec *)(m + OFF_GRP);
            if (!c->cold4 || !o->b || evec_len(o) != ng * sizeof(egroup))
                return NULL;
            for (uint32_t i = 0; i < ng; i++)
                if (((const egroup *)o->b)[i].bone != g[i].bone)
                    return NULL;
            return c;
        }
        if (d < 2)
            m = *(uint8_t **)(m + OFF_BASE);
    }
    return NULL;
}

/* Group array with its pairs behind it, one block; NULL: no memory, read failed or not these groups. */
static egroup *grp_load(const cache_ent *c, const egroup *g, uint32_t ng) {
    uint32_t n = ent_cold(c), head = ng * sizeof(egroup);
    if (n < COLD_HDR + 4 * ng)
        return NULL;
    uint8_t *b = malloc_warband(head + n);
    if (!b)
        return NULL;
    uint8_t *p = b + head;
    uint32_t h[4];
    int ok = cache_pread(p, n, c->off + ent_hot(c), 1) == (int)n;
    if (ok) {
        memcpy(h, p, sizeof(h));
        uint64_t x = XXH3_64bits(p + 8, n - 8);
        ok = h[0] == (uint32_t)x && h[1] == (uint32_t)(x >> 32) && (h[0] & 0x3FFFFF) == c->gh && h[2] == ng &&
             COLD_HDR + 4 * (uint64_t)ng + 8 * (uint64_t)h[3] == n;
    }
    const uint32_t *cnt = (const uint32_t *)(p + COLD_HDR);
    uint8_t *q = p + COLD_HDR + 4 * ng;
    egroup *o = (egroup *)b;
    for (uint32_t i = 0; ok && i < ng; i++) {
        if (cnt[i] > (uint32_t)(p + n - q) / 8) {
            ok = 0;
            break;
        }
        o[i].bone = g[i].bone;
        o[i].w.b = q;
        q += cnt[i] * 8;
        o[i].w.e = o[i].w.c = q;
    }
    if (!ok) {
        free_warband(b);
        return NULL;
    }
    return o;
}

static void (*gen_skin_orig)(uint8_t *mesh);
static void gen_skin_hook(uint8_t *mesh) {
    evec *gv = (evec *)(mesh + OFF_GRP);
    const egroup *g = (const egroup *)gv->b;
    uint32_t ng = evec_len(gv) / sizeof(egroup), i = 0;
    while (i < ng && g[i].w.b == g[i].w.e)
        i++;
    if (!xt_on || i < ng || !ng) { /* no groups, or pairs in place (rglMesh::read) */
        gen_skin_orig(mesh);
        return;
    }
    plk_lock(&lz_mutex, PLK_LZ);
    const evec *co = (const evec *)(mesh + vec_off[0]), *sk = (const evec *)(mesh + OFF_SKIN);
    if (find(mesh, 0) || (rel_find(mesh, 0) && evec_len(sk) / 20 >= evec_len(co) / 72)) {
        xt_gen_skip++; /* evicted, or a reload was putting the data in place while the caller compared */
        plk_unlock(&lz_mutex, PLK_LZ);
        return;
    }
    const cache_ent *c = grp_entry(mesh, g, ng);
    egroup *t = c ? grp_load(c, g, ng) : NULL;
    if (t) {
        evec keep = *gv;
        gv->b = (uint8_t *)t;
        gv->e = gv->c = (uint8_t *)(t + ng);
        gen_skin_orig(mesh);
        *gv = keep;
        free_warband(t);
        xt_gen_n++;
    } else {
        /* the engine's result for a mesh with bones and no pairs: all weights 0 */
        if (xt_gen_fail++ < 8)
            sceClibPrintf("[skinout] groups of mesh %p not found (%s, %u bones)\n", mesh, c ? "read failed" : "no entry",
                          (unsigned)ng);
        gen_skin_orig(mesh);
    }
    plk_unlock(&lz_mutex, PLK_LZ);
}

/* ---- skinout_chk (development) ----
 * Every reader of skin weights and keys passes here with its mesh; one whose data owner is evicted,
 * or back without weights/keys, is counted and the first 8 are logged with the caller. what: 0 CPU
 * or palette skinning, 1 key interpolation, 2 VB fill, 3 copy of the weights, 4 copy of the keys. */
#ifndef WARBAND_RELEASE
void lazymesh_chk(uint8_t *mesh, int what, uintptr_t ra) {
    static const char *const nm[5] = { "skinning", "key interpolation", "VB fill", "skin copy", "key copy" };
    if (!mesh || !lz_open)
        return;
    uint8_t *o = mesh;
    for (int d = 0; what < 3 && o && !o[OFF_OWN_C] && d < 8; d++)
        o = *(uint8_t **)(o + OFF_BASE);
    if (!o)
        return;
    uint32_t nk = *(const uint32_t *)(o + OFF_IPON);
    if (what == 1 && (!nk || *(const float *)(mesh + OFF_IPO - 4) == *(const float *)(mesh + OFF_IPO - 8)))
        return; /* the engine's first tests: nothing is read */
    const char *bad = NULL;
    plk_lock(&lz_mutex, PLK_LZ);
    xt_chk_n++;
    lazy_rec *r = find(o, 0);
    rel_rec *x = r ? NULL : rel_find(o, 0);
    if (r) {
        if (ents[r->ent].ext4)
            bad = "evicted";
    } else if (x && ents[x->ent].ext4) {
        uint32_t nc = evec_len((const evec *)(o + vec_off[0])) / 72;
        const ekey *k = *(const ekey *const *)(o + OFF_IPO);
        if (evec_len((const evec *)(o + OFF_GRP)) && evec_len((const evec *)(o + OFF_SKIN)) / 20 < nc)
            bad = "resident without weights";
        else if (nk && k && evec_len((const evec *)(o + vec_off[1])) && !evec_len(&k[0].v[0]))
            bad = "resident without keys";
    }
    unsigned hit = bad ? ++xt_chk_hit : 0;
    plk_unlock(&lz_mutex, PLK_LZ);
    if (hit && hit <= 8)
        sceClibPrintf("[skinout] chk hit %u: %s, mesh %p owner %p %s, caller lib+0x%x\n", hit, nm[what], mesh, o, bad,
                      (unsigned)(ra - so_mod.text_base));
}
static void *(*skin_cp_orig)(void *d, uint8_t *s);
static void *skin_cp_hook(void *d, uint8_t *s) {
    lazymesh_chk(s - OFF_SKIN, 3, (uintptr_t)__builtin_return_address(0));
    return skin_cp_orig(d, s);
}
static void *(*ipo_cp_orig)(void *d, uint8_t *s);
static void *ipo_cp_hook(void *d, uint8_t *s) {
    lazymesh_chk(s - OFF_IPO, 4, (uintptr_t)__builtin_return_address(0));
    return ipo_cp_orig(d, s);
}
#endif

/* ---- prefetch worker -------------------------------------------------------------------
 * Measured: during setup_battle_scene the game thread reads 227-244 lazy meshes back (5.5-6.3 MB,
 * 1.3-1.4 s), mostly in mob_entities, create_agent and equip_agent, while 2 of the 3 cores idle (no
 * frame is drawn during the setup). Terrain building comes first (1.3 s field, 5.8 s siege).
 *  - Hot list: every cache entry a mesh needed during a setup (reloaded, or reloaded earlier and still
 *    resident) is noted in first-need order (key lo64, at most HOT_CAP). At setup done the list is
 *    saved by the lz_commit thread to ux0:data/warband/lzhot.bin: a slot per site (HOT_SLOTS, least
 *    recently saved replaced) and slot 0 for "the last mission". Only XXH3 keys of the port's own
 *    mesh cache, no game data. A slot is checked by its XXH3_64 (a torn write is ignored).
 *  - Job: memgov G1 (old scene freed, re-eviction done) starts it with a byte budget. The worker
 *    (thread lz_prefetch, priority 165, below the engine's 159) reads the site's slot (else the last
 *    mission's, at half the budget), maps the keys to cache entries that are lazy now, and reads them
 *    in list order with entry_read (one pread, XXH3 check) into newlib blocks from
 *    warband_alloc_soft. The budget bounds the bytes read and not yet taken; memgov sets it from
 *    newlib free at G1 and from the terrain prediction at set_key (0 for sieges/towns until then).
 *  - Hand-over: reload_one (under lz_mutex, any thread) asks pf_take for its entry: a READY set is
 *    taken as is (the data was checked against the same key); an entry being read is waited for (200
 *    us sleeps, at most PF_WAIT_US, then the game thread reads it itself and the worker frees its
 *    copy); a queued one is skipped by the worker and read by the caller. Locks: pf_mutex (slots) is
 *    never held across I/O, malloc or a sleep; lz_mutex -> pf_mutex is the only nesting; the worker
 *    takes lz_mutex only to map keys, never while a read is in flight.
 *  - End: lazymesh_pf_end (setup done) stops the job; the worker frees every set not taken.
 * Off: ux0:data/warband/nolzpf (no thread, no prefetch; the hot list is still learned). */
#define PF_MAX       1024
#define PF_WAIT_US   1500000u
#define PF_PRIO      165
#define HOT_PATH     cache_path(3)
#define HOT_MAGIC    0x54484C4Cu /* "LLHT" */
#define HOT_VER      1
#define HOT_SLOTS    48
#define HOT_CAP      1024
#define HOT_DIR_OFF  32
#define HOT_DATA_OFF 4096
#define HOT_EMPTY    (-2)
#define HOT_LAST     (-1)

typedef struct {
    int32_t site;
    uint32_t n, seq, pad;
    uint64_t chk;
} hot_dir_t;
typedef struct {
    uint32_t magic, ver, slots, cap, pad[4];
} hot_hdr_t;
_Static_assert(sizeof(hot_dir_t) == 24, "hot_dir_t size");
_Static_assert(sizeof(hot_hdr_t) == 32, "hot_hdr_t size");
_Static_assert(HOT_DIR_OFF + HOT_SLOTS * sizeof(hot_dir_t) <= HOT_DATA_OFF, "lzhot.bin directory");

enum { PF_NONE, PF_QUEUED, PF_READING, PF_READY, PF_TAKEN, PF_FAILED, PF_SKIPPED };
typedef struct {
    uint16_t ent;
    volatile uint8_t st;
    volatile uint8_t abandon;
    void *buf[4];
} pf_slot_t;
static pf_slot_t pf[PF_MAX];
static uint16_t pf_of_ent[ENT_MAX];      /* slot + 1 in the running job (pf_mutex) */
static int pf_n;
static volatile int pf_live, pf_stop, pf_busy;
static volatile uint32_t pf_budget, pf_held;
static SceKernelLwMutexWork pf_mutex, hot_io_mutex;
static SceUID pf_sema = -1;
static int pf_on = -1, pf_ok;
static int pf_site;
/* last job (the [lzpf] line, [loadprof] c48 line) */
static uint32_t pfs_listed, pfs_queued, pfs_read, pfs_read_b, pfs_read_us, pfs_wait, pfs_wait_us, pfs_skip,
    pfs_unused, pfs_unused_b, pfs_fail, pfs_bwait, pfs_budget_max, pfs_lazy_ms;
static const char *pfs_src = "none";
static int pfs_done;

/* hot list of the running setup (lz_mutex) and the one waiting to be saved (pf_mutex) */
static uint64_t hot_rec[HOT_CAP];
static int hot_rec_n, hot_rec_site;
static uint8_t hot_rec_seen[ENT_MAX / 8];
static uint64_t hot_save[HOT_CAP];
static int hot_save_n, hot_save_site;
static volatile int hot_save_pending;
/* lzhot.bin directory in RAM (hot_io_mutex) */
static hot_dir_t hot_dir[HOT_SLOTS];
static int hot_loaded;
static uint32_t hot_seq;
static uint64_t pf_keys[HOT_CAP];

static void hot_note(unsigned ent) {
    if (ent >= ENT_MAX || BIT_GET(hot_rec_seen, ent))
        return;
    BIT_SET(hot_rec_seen, ent);
    if (hot_rec_n < HOT_CAP)
        hot_rec[hot_rec_n++] = ents[ent].lo;
}

static uint64_t hot_chk(const uint64_t *k, uint32_t n, int32_t site) {
    return XXH3_64bits_withSeed(k, (size_t)n * 8, (uint64_t)(uint32_t)site * 0x9E3779B97F4A7C15ull + n);
}

/* hot_io_mutex held. Reads (or creates in RAM) the directory. */
static void hot_load_dir(void) {
    if (hot_loaded)
        return;
    hot_loaded = 1;
    for (int i = 0; i < HOT_SLOTS; i++)
        hot_dir[i].site = HOT_EMPTY, hot_dir[i].n = 0, hot_dir[i].seq = 0, hot_dir[i].chk = 0;
    SceUID fd = sceIoOpen(HOT_PATH, SCE_O_RDONLY, 0);
    if (fd < 0)
        return;
    hot_hdr_t h;
    hot_dir_t d[HOT_SLOTS];
    if (sceIoPread(fd, &h, sizeof(h), 0) == (int)sizeof(h) && h.magic == HOT_MAGIC && h.ver == HOT_VER &&
        h.slots == HOT_SLOTS && h.cap == HOT_CAP &&
        sceIoPread(fd, d, sizeof(d), HOT_DIR_OFF) == (int)sizeof(d)) {
        for (int i = 0; i < HOT_SLOTS; i++) {
            if (d[i].n > HOT_CAP)
                continue;
            hot_dir[i] = d[i];
            if (d[i].seq > hot_seq)
                hot_seq = d[i].seq;
        }
    }
    sceIoClose(fd);
}

/* hot_io_mutex held. Keys of the slot for site (n, 0 if none or damaged). */
static int hot_read_slot(int32_t site, uint64_t *out) {
    int s = -1;
    for (int i = 0; i < HOT_SLOTS; i++)
        if (hot_dir[i].site == site && hot_dir[i].n) {
            s = i;
            break;
        }
    if (s < 0)
        return 0;
    uint32_t n = hot_dir[s].n;
    SceUID fd = sceIoOpen(HOT_PATH, SCE_O_RDONLY, 0);
    if (fd < 0)
        return 0;
    int ok = sceIoPread(fd, out, n * 8, HOT_DATA_OFF + (SceOff)s * HOT_CAP * 8) == (int)(n * 8);
    sceIoClose(fd);
    if (!ok || hot_chk(out, n, site) != hot_dir[s].chk)
        return 0;
    return (int)n;
}

/* lz_commit thread (lazymesh_commit): writes a list saved at setup done. */
static void hot_flush(void) {
    if (!hot_save_pending)
        return;
    __sync_synchronize();
    sceKernelLockLwMutex(&hot_io_mutex, 1, NULL);
    hot_load_dir();
    SceUID fd = sceIoOpen(HOT_PATH, SCE_O_RDWR | SCE_O_CREAT, 0777);
    int ok = fd >= 0;
    if (ok) {
        hot_hdr_t h;
        SceOff sz = sceIoLseek(fd, 0, SCE_SEEK_END);
        if (sz < HOT_DATA_OFF || sceIoPread(fd, &h, sizeof(h), 0) != (int)sizeof(h) || h.magic != HOT_MAGIC ||
            h.ver != HOT_VER || h.slots != HOT_SLOTS || h.cap != HOT_CAP) {
            memset(&h, 0, sizeof(h));
            h.magic = HOT_MAGIC;
            h.ver = HOT_VER;
            h.slots = HOT_SLOTS;
            h.cap = HOT_CAP;
            for (int i = 0; i < HOT_SLOTS; i++)
                hot_dir[i].site = HOT_EMPTY, hot_dir[i].n = 0, hot_dir[i].seq = 0, hot_dir[i].chk = 0;
            ok = sceIoPwrite(fd, &h, sizeof(h), 0) == (int)sizeof(h) &&
                 sceIoPwrite(fd, hot_dir, sizeof(hot_dir), HOT_DIR_OFF) == (int)sizeof(hot_dir);
        }
    }
    /* the site's slot and slot 0 ("the last mission") */
    int32_t sites[2] = { hot_save_site, HOT_LAST };
    for (int w = 0; ok && w < 2; w++) {
        int32_t site = sites[w];
        if (w == 0 && site < 0)
            continue;
        int s = -1;
        if (site == HOT_LAST) {
            s = 0;
        } else {
            for (int i = 1; i < HOT_SLOTS && s < 0; i++)
                if (hot_dir[i].site == site)
                    s = i;
            for (int i = 1; i < HOT_SLOTS && s < 0; i++)
                if (hot_dir[i].site == HOT_EMPTY)
                    s = i;
            if (s < 0) {
                s = 1;
                for (int i = 2; i < HOT_SLOTS; i++)
                    if (hot_dir[i].seq < hot_dir[s].seq)
                        s = i;
            }
        }
        hot_dir_t d;
        d.site = site;
        d.n = (uint32_t)hot_save_n;
        d.seq = ++hot_seq;
        d.pad = 0;
        d.chk = hot_chk(hot_save, d.n, site);
        ok = sceIoPwrite(fd, hot_save, d.n * 8, HOT_DATA_OFF + (SceOff)s * HOT_CAP * 8) == (int)(d.n * 8) &&
             sceIoPwrite(fd, &d, sizeof(d), HOT_DIR_OFF + (SceOff)s * sizeof(d)) == (int)sizeof(d);
        if (ok)
            hot_dir[s] = d;
    }
    if (fd >= 0)
        sceIoClose(fd);
    sceKernelUnlockLwMutex(&hot_io_mutex, 1);
    __sync_synchronize();
    hot_save_pending = 0;
    if (!ok)
        sceClibPrintf("[lzpf] hot list save failed (fd 0x%08X)\n", fd);
}

/* lz_mutex held: first entry with this lo64 key that passed its checks so far */
static int ent_find_lo(uint64_t lo) {
    for (unsigned i = 0; i < EMAP_SIZE; i++) {
        unsigned k = emap[((uint32_t)lo + i) & (EMAP_SIZE - 1)];
        if (!k)
            return -1;
        if (ents[k - 1].lo == lo && !BIT_GET(ent_bad, k - 1))
            return (int)k - 1;
    }
    return -1;
}

static int pf_take(unsigned ent, void *buf[4]) {
    if (!pf_live || ent >= ENT_MAX)
        return 0;
    uint32_t t0 = 0;
    int waited = 0, got = 0;
    for (;;) {
        sceKernelLockLwMutex(&pf_mutex, 1, NULL);
        unsigned k = pf_of_ent[ent];
        pf_slot_t *s = k ? &pf[k - 1] : NULL;
        int st = s ? s->st : PF_NONE;
        if (st == PF_READY) {
            for (int i = 0; i < 4; i++)
                buf[i] = s->buf[i], s->buf[i] = NULL;
            s->st = PF_TAKEN;
            pf_held -= ent_hot(&ents[ent]);
            got = 1;
        } else if (st == PF_QUEUED) {
            s->st = PF_SKIPPED; /* needed now: the caller reads it, the worker passes it */
            pfs_skip++;
        } else if (st == PF_READING) {
            if (!waited) {
                waited = 1;
                t0 = sceKernelGetProcessTimeLow();
            } else if (sceKernelGetProcessTimeLow() - t0 > PF_WAIT_US) {
                s->abandon = 1; /* the worker frees its copy */
                st = PF_NONE;
            }
        }
        sceKernelUnlockLwMutex(&pf_mutex, 1);
        if (st != PF_READING)
            break;
        sceKernelDelayThread(200);
    }
    if (waited) {
        pfs_wait++;
        pfs_wait_us += sceKernelGetProcessTimeLow() - t0;
    }
    return got;
}

static void pf_run(void) {
    uint32_t t_job = sceKernelGetProcessTimeLow();
    /* 1. the site's list, else the last mission's at half the budget */
    sceKernelLockLwMutex(&hot_io_mutex, 1, NULL);
    hot_load_dir();
    int n = pf_site >= 0 ? hot_read_slot(pf_site, pf_keys) : 0;
    pfs_src = n ? "site" : "none";
    int half = 0;
    if (!n && (n = hot_read_slot(HOT_LAST, pf_keys)) > 0)
        pfs_src = "last mission", half = 1;
    sceKernelUnlockLwMutex(&hot_io_mutex, 1);
    pfs_listed = (uint32_t)n;
    /* 2. keys -> lazy entries */
    static uint8_t lazyb[ENT_MAX / 8];
    plk_lock(&lz_mutex, PLK_LZ);
    memset(lazyb, 0, sizeof(lazyb));
    for (unsigned i = 0; i < TABLE_SIZE; i++)
        if ((uintptr_t)table[i].mesh > 1)
            BIT_SET(lazyb, table[i].ent);
    sceKernelLockLwMutex(&pf_mutex, 1, NULL);
    pf_n = 0;
    for (int i = 0; i < n && pf_n < PF_MAX && !pf_stop; i++) {
        int e = ent_find_lo(pf_keys[i]);
        if (e < 0 || !BIT_GET(lazyb, e) || pf_of_ent[e])
            continue;
        pf_slot_t *s = &pf[pf_n];
        s->ent = (uint16_t)e;
        s->abandon = 0;
        memset(s->buf, 0, sizeof(s->buf));
        s->st = PF_QUEUED;
        pf_of_ent[e] = (uint16_t)(++pf_n);
    }
    pfs_queued = (uint32_t)pf_n;
    __sync_synchronize();
    pf_live = 1;
    sceKernelUnlockLwMutex(&pf_mutex, 1);
    plk_unlock(&lz_mutex, PLK_LZ);
    /* 3. read in list order within the budget */
    int stopped_mem = 0;
    for (int i = 0; i < pf_n && !pf_stop; i++) {
        pf_slot_t *s = &pf[i];
        const cache_ent *c = &ents[s->ent];
        uint32_t total = ent_hot(c);
        sceKernelLockLwMutex(&pf_mutex, 1, NULL);
        if (s->st != PF_QUEUED) {
            sceKernelUnlockLwMutex(&pf_mutex, 1);
            continue;
        }
        uint32_t b = half ? pf_budget / 2 : pf_budget;
        if (b > pfs_budget_max)
            pfs_budget_max = b;
        if (!b || (pf_held && pf_held + total > b)) { /* one entry over the budget goes alone */
            sceKernelUnlockLwMutex(&pf_mutex, 1);
            pfs_bwait++;
            sceKernelDelayThread(5000);
            i--;
            continue;
        }
        s->st = PF_READING;
        pf_held += total;
        sceKernelUnlockLwMutex(&pf_mutex, 1);
        void *buf[4];
        uint32_t r0 = sceKernelGetProcessTimeLow();
        int rc = entry_read(c, buf, 1, 0, NULL);
        uint32_t r_us = sceKernelGetProcessTimeLow() - r0;
        void *drop[4] = { NULL, NULL, NULL, NULL };
        sceKernelLockLwMutex(&pf_mutex, 1, NULL);
        if (rc == 1 && !s->abandon && !pf_stop) {
            for (int k = 0; k < 4; k++)
                s->buf[k] = buf[k];
            s->st = PF_READY;
            pfs_read++;
            pfs_read_b += total;
            pfs_read_us += r_us;
        } else {
            if (rc == 1)
                for (int k = 0; k < 4; k++)
                    drop[k] = buf[k];
            s->st = PF_FAILED;
            pf_held -= total;
            if (rc != 1)
                pfs_fail++;
        }
        sceKernelUnlockLwMutex(&pf_mutex, 1);
        for (int k = 0; k < 4; k++)
            if (drop[k])
                free_warband(drop[k]);
        if (rc == 0) { /* no newlib room (or a read error): this job ends here */
            stopped_mem = 1;
            break;
        }
    }
    /* 4. until the setup is done, then give back what was not taken */
    while (!pf_stop)
        sceKernelDelayThread(10000);
    sceKernelLockLwMutex(&pf_mutex, 1, NULL);
    pf_live = 0;
    __sync_synchronize();
    sceKernelUnlockLwMutex(&pf_mutex, 1);
    /* reload_one checks pf_live under pf_mutex only through pf_take's first test; a caller that
     * passed it waits for pf_mutex and then finds pf_of_ent cleared below */
    sceKernelLockLwMutex(&pf_mutex, 1, NULL);
    for (int i = 0; i < pf_n; i++) {
        pf_slot_t *s = &pf[i];
        pf_of_ent[s->ent] = 0;
        if (s->st == PF_READY) {
            pfs_unused++;
            pfs_unused_b += ent_hot(&ents[s->ent]);
            sceKernelUnlockLwMutex(&pf_mutex, 1);
            for (int k = 0; k < 4; k++)
                if (s->buf[k])
                    free_warband(s->buf[k]);
            sceKernelLockLwMutex(&pf_mutex, 1, NULL);
            memset(s->buf, 0, sizeof(s->buf));
        }
        s->st = PF_NONE;
    }
    pf_n = 0;
    pf_held = 0;
    sceKernelUnlockLwMutex(&pf_mutex, 1);
    pfs_lazy_ms = (sceKernelGetProcessTimeLow() - t_job) / 1000;
    sceClibPrintf("[lzpf] site %d: list %s %u keys, %u lazy queued; read %u (%u KB, %u ms on this thread), "
                  "taken %u (%u KB), waited %u times %u ms, skipped %u, unused %u (%u KB), failed %u%s; budget max "
                  "%u KB, %u budget waits; job %u ms\n",
                  pf_site, pfs_src, pfs_listed, pfs_queued, pfs_read, pfs_read_b >> 10, pfs_read_us / 1000, pfs_hit,
                  pfs_hit_b >> 10, pfs_wait, pfs_wait_us / 1000, pfs_skip, pfs_unused, pfs_unused_b >> 10, pfs_fail,
                  stopped_mem ? " (stopped: no newlib room)" : "", pfs_budget_max >> 10, pfs_bwait, pfs_lazy_ms);
    pfs_done = 1;
}

static int pf_thread(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    wd_register("lz_prefetch");
    for (;;) {
        if (sceKernelWaitSema(pf_sema, 1, NULL) < 0) {
            sceKernelDelayThread(100000);
            continue;
        }
        pf_run();
        __sync_synchronize();
        pf_busy = 0;
    }
    return 0;
}

static void pf_init(void) {
    pf_on = !port_flag("nolzpf");
    lz_one_on = !port_flag("nolzone");
    sceKernelCreateLwMutex(&pf_mutex, "lz_prefetch", 0, 0, NULL);
    sceKernelCreateLwMutex(&hot_io_mutex, "lz_hot_io", 0, 0, NULL);
    if (pf_on) {
        pf_sema = sceKernelCreateSema("lz_prefetch", 0, 0, 1, NULL);
        SceUID th = pf_sema >= 0 ? sceKernelCreateThread("lz_prefetch", pf_thread, PF_PRIO, 0x4000, 0, 0, NULL) : -1;
        pf_ok = th >= 0 && sceKernelStartThread(th, 0, NULL) >= 0;
    }
    if (!port_flag("nostread")) {
        sr_sema = sceKernelCreateSema("lz_stream", 0, 0, 1, NULL);
        SceUID th = sr_sema >= 0 ? sceKernelCreateThread("lz_stream", sr_thread, 159, 0x4000, 0, 0, NULL) : -1;
        sr_ok = th >= 0 && sceKernelStartThread(th, 0, NULL) >= 0;
    }
    sceClibPrintf("[lzpf] C48: one pread per mesh %s, prefetch worker %s, far LOD kept at G1 %s; C48c: gamma "
                  "meshes re-evicted %s\n",
                  lz_one_on ? "on" : "off (nolzone)", pf_ok ? "on" : pf_on ? "FAILED" : "off (nolzpf)",
                  port_flag("nolodkeep") ? "off (nolodkeep)" : "on (field/village/interior, head >= 96 MB)",
                  gamma_re_on() ? "on" : "off (nolzgamma)");
}

int lazymesh_lodkeep_on(void) {
    static int v = -1;
    if (v < 0)
        v = !port_flag("nolodkeep");
    return v;
}

/* memgov G1 (game thread, inside the setup): hot list recording starts; the job too if the worker
 * is free. budget: bytes the worker may hold read and not yet taken. */
void lazymesh_pf_start(int site, uint32_t budget) {
    if (!lz_open)
        return;
    plk_lock(&lz_mutex, PLK_LZ);
    hot_rec_n = 0;
    hot_rec_site = site;
    memset(hot_rec_seen, 0, sizeof(hot_rec_seen));
    hot_rec_on = 1;
    plk_unlock(&lz_mutex, PLK_LZ);
    pfs_hit = pfs_hit_b = pfs_wait = pfs_wait_us = pfs_skip = 0;
    pfs_listed = pfs_queued = pfs_read = pfs_read_b = pfs_read_us = pfs_unused = pfs_unused_b = 0;
    pfs_fail = pfs_bwait = pfs_budget_max = pfs_lazy_ms = 0;
    pfs_src = "none";
    pfs_done = 0;
    if (!pf_ok || pf_busy) {
        if (pf_ok)
            sceClibPrintf("[lzpf] worker still busy with the last job, no prefetch this time\n");
        return;
    }
    pf_stop = 0;
    pf_site = site;
    pf_budget = budget;
    pf_busy = 1;
    __sync_synchronize();
    sceKernelSignalSema(pf_sema, 1);
}

void lazymesh_pf_budget(uint32_t budget) {
    pf_budget = budget;
}

/* warband.c setup_scene_hook, setup done (game thread) */
void lazymesh_pf_end(void) {
    if (!lz_open || !hot_rec_on)
        return;
    pf_stop = 1;
    plk_lock(&lz_mutex, PLK_LZ);
    hot_rec_on = 0;
    if (hot_rec_n >= 8 && !hot_save_pending) {
        memcpy(hot_save, hot_rec, (size_t)hot_rec_n * 8);
        hot_save_n = hot_rec_n;
        hot_save_site = hot_rec_site;
        __sync_synchronize();
        hot_save_pending = 1;
    }
    plk_unlock(&lz_mutex, PLK_LZ);
}

/* [loadprof] c48 line (loadprof.c lp_report, game thread) */
void lazymesh_c48_stats(uint32_t *listed, uint32_t *queued, uint32_t *read, uint32_t *read_kb, uint32_t *hit,
                        uint32_t *hit_kb, uint32_t *wait, uint32_t *wait_ms, uint32_t *skip, uint32_t *budget_kb,
                        const char **src, int *one_on, int *pf_state) {
    *listed = pfs_listed;
    *queued = pfs_queued;
    *read = pfs_read;
    *read_kb = pfs_read_b >> 10;
    *hit = pfs_hit;
    *hit_kb = pfs_hit_b >> 10;
    *wait = pfs_wait;
    *wait_ms = pfs_wait_us / 1000;
    *skip = pfs_skip;
    *budget_kb = pfs_budget_max >> 10;
    *src = pfs_src;
    *one_on = lz_one_on;
    *pf_state = pf_ok ? 1 : pf_on ? -1 : 0;
}

/* ------------------------------------------------------------------------ */
/* Hooks. Trampolines (first two original instructions + jump back) live in */
/* so_util's RWX patch arena; every hooked prologue is checked to be         */
/* PC-independent before it is copied.                                       */
/* ------------------------------------------------------------------------ */

uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]) {
    uint32_t *orig = (uint32_t *)fn;
    if (orig[0] != expect[0] || orig[1] != expect[1]) {
        sceClibPrintf("[lazy] prologue mismatch at %08X: %08X %08X\n", fn - so_mod.text_base, orig[0], orig[1]);
        return 0;
    }
    if (so_mod.patch_head + 16 > so_mod.patch_base + so_mod.patch_size)
        return 0;
    uint32_t *t = (uint32_t *)so_mod.patch_head;
    so_mod.patch_head += 16;
    t[0] = orig[0];
    t[1] = orig[1];
    t[2] = 0xE51FF004;            /* ldr pc, [pc, #-4] */
    t[3] = fn + 8;
    kuKernelFlushCaches(t, 16);
    hook_addr(fn, hook);
    return (uintptr_t)t;
}

static void *(*get_mesh_orig)(void *mgr, void *name);
static void *(*search_mesh_orig)(void *mgr, void *name);
static void *(*create_copy_orig)(uint8_t *mesh);
static void (*get_with_base_orig)(void **ret, void *mgr, void *name);
static int (*fill_buffers_orig)(uint8_t *rend, const unsigned *count, uint8_t *flag);
static void *(*dtor_orig)(uint8_t *mesh);

static void *get_mesh_hook(void *mgr, void *name) {
    void *m = get_mesh_orig(mgr, name);
    lazymesh_need(m);
    return m;
}

static void *search_mesh_hook(void *mgr, void *name) {
    void *m = search_mesh_orig(mgr, name);
    lazymesh_need(m);
    return m;
}

/* create_copy and create_reference_copy take over the base pointer, no vectors (0xad178, 0x1afe48): a
 * compact scene copy stays compact. */
static inline uint8_t *copy_source(uint8_t *mesh) {
    return mesh && sh_empty(mesh) ? *(uint8_t **)(mesh + OFF_BASE) : mesh;
}
static void *create_copy_hook(uint8_t *mesh) {
    lazymesh_need(copy_source(mesh));
    return create_copy_orig(mesh);
}

/* std::vector<rglMesh*> returned by value: r0 = result, r1 = this, r2 = name. */
static void get_with_base_hook(void **ret, void *mgr, void *name) {
    get_with_base_orig(ret, mgr, name);
    for (uint8_t **p = (uint8_t **)ret[0]; p && p < (uint8_t **)ret[1]; p++)
        lazymesh_need(*p);
}

/* ---- render staging buffer ----------------------------------------------------------------
 * fill_buffers allocates a 16.4 MB staging buffer at its first call (0x1ed558: new[] 0x1060000,
 * kept at rend+0x24 until ~rglRenderer) and fills one VB (set_vb_callback) or, without perfgame3.c's
 * ibdirect, one IB at a time into it; glBufferData copies it out at once. Each upload reloads
 * rend+0x24 (0x1ed938/0x1ed980, 0x1ed708/0x1ed7ac), nothing else reads it (static scan of every
 * rglRenderer method). Here rend+0x24 is set to a small buffer (stage_cap, 4 MB) before the engine's
 * first call, so the engine never allocates its own. Before each call the largest upload of the
 * call is bounded (corners x 96 B, the largest vertex stride; faces bytes for the IB); when it is
 * bigger than the small buffer a temporary one of that size takes its place for this call only.
 * Same bytes uploaded; ~12 MB newlib back for the whole run. Off: ux0:data/warband/nostagecap;
 * size: stagecap = MB. */
size_t warband_read_mb(const char *path, size_t def); /* warband.c */
#define STG_N 4
static struct { uint8_t *rend; void *small; } stg[STG_N];
volatile uint32_t stage_need_max, stage_temp_n, stage_temp_max, stage_small_n;
static uint32_t stage_temp_logged;

static inline uint8_t *own_chain(uint8_t *m, unsigned flag_off) {
    for (int d = 0; m && !m[flag_off] && d < 8; d++)
        m = *(uint8_t **)(m + OFF_BASE);
    return m && m[flag_off] ? m : NULL;
}

/* Upper bound of the staging bytes one call of fill_buffers can write: same tests as its first pass. */
static size_t stage_need(uint8_t *rend, unsigned count) {
    size_t need = 0;
    for (unsigned q = 0; q < count; q++) {
        uint8_t **b = *(uint8_t ***)(rend + q * 676 + 0x838);
        uint8_t **e = *(uint8_t ***)(rend + q * 676 + 0x83C);
        for (; b && b < e; b++) {
            if (!*b)
                continue;
            uint8_t *mesh = *(uint8_t **)(*b + 0x834);
            if (!mesh)
                continue;
            /* IB (0x1ed61c..0x1ed7b8): mesh, or its base when +0x190 is clear */
            uint8_t *m = mesh[0x190] ? mesh : *(uint8_t **)(mesh + OFF_BASE);
            if (m && (m[0x230] || *(uint32_t *)(m + 0x228) != *(uint32_t *)(m + 0x22c))) {
                uint8_t *f = own_chain(m, 0x190);
                if (f) {
                    size_t ib = *(uint32_t *)(f + 0x188) - *(uint32_t *)(f + 0x184);
                    if (ib > need)
                        need = ib;
                }
            }
            /* VB (0x1ed7d4..0x1ed990): mesh, or its base when +0x191 is clear */
            uint8_t *o = mesh[0x191] ? mesh : *(uint8_t **)(mesh + OFF_BASE);
            if (o && (o[0x210] || *(uint32_t *)(o + 0x208) != *(uint32_t *)(o + 0x20c) ||
                      *(uint32_t *)(o + 0x200) != *(uint32_t *)(o + 0x204))) {
                uint8_t *c = own_chain(o, 0x191);
                if (c) {
                    size_t vb = (size_t)((*(uint32_t *)(c + 0x158) - *(uint32_t *)(c + 0x154)) / 72) * 96;
                    if (vb > need)
                        need = vb;
                }
            }
        }
    }
    return need;
}

static void stage_init(void) {
    static const struct { uint32_t at, w; } sw[] = {
        { 0x1ed54c, 0xe5950024 }, /* ldr r0, [r5, #36] */
        { 0x1ed554, 0x1a000003 }, /* bne 0x1ed568 (buffer already there) */
        { 0x1ed55c, 0xe3400106 }, /* movt r0, #0x106 */
        { 0x1ed564, 0xe5850024 }, /* str r0, [r5, #36] */
        { 0x1ed708, 0xe5942024 }, /* IB: ldr r2, [r4, #36] */
        { 0x1ed7ac, 0xe5942024 },
        { 0x1ed938, 0xe5941024 }, /* VB: ldr r1, [r4, #36] -> set_vb_callback */
        { 0x1ed980, 0xe5942024 }, /* VB: ldr r2, [r4, #36] -> glBufferData */
    };
    stage_on = !dev_file(DATA_PATH "nostagecap");
    for (unsigned i = 0; stage_on && i < sizeof(sw) / sizeof(sw[0]); i++)
        if (*(uint32_t *)(so_mod.text_base + sw[i].at) != sw[i].w) {
            sceClibPrintf("[c24] staging buffer site mismatch at %x\n", (unsigned)sw[i].at);
            stage_on = 0;
        }
    size_t cap = warband_read_mb(DATA_PATH "stagecap", stage_cap);
    stage_cap = cap > (16u << 20) ? (16u << 20) : (uint32_t)cap;
}

/* GL thread, before fill_buffers_orig. Returns a temporary buffer to give back afterwards. */
static void *stage_before(uint8_t *rend, unsigned count) {
    void **slot = (void **)(rend + 0x24);
    int k = -1;
    for (int i = 0; i < STG_N; i++)
        if (stg[i].rend == rend) {
            k = i;
            break;
        }
    if (!*slot) {
        if (k < 0)
            for (int i = 0; i < STG_N; i++)
                if (!stg[i].rend) {
                    k = i;
                    break;
                }
        if (k < 0)
            return NULL; /* engine allocates its own 16 MB */
        void *b = malloc_warband(stage_cap);
        if (!b)
            return NULL;
        stg[k].rend = rend;
        stg[k].small = b;
        *slot = b;
        stage_small_n++;
        sceClibPrintf("[c24] render staging buffer %u KB (engine: 16768 KB), larger uploads get a temporary one\n",
                      stage_cap >> 10);
    }
    if (k < 0 || *slot != stg[k].small)
        return NULL;
    pg3_m2m_barrier(); /* no queued merge may grow a batch mesh after the bound is taken */
    size_t need = stage_need(rend, count);
    if (need > stage_need_max)
        stage_need_max = (uint32_t)need;
    if (need <= stage_cap)
        return NULL;
    void *t = malloc_warband(need);
    if (!t) {
        sceClibPrintf("[mem] staging: %u KB temporary buffer failed, out of memory\n", (unsigned)(need >> 10));
        log_flush(500);
        __builtin_trap(); /* never upload past the small buffer */
    }
    *slot = t;
    stage_temp_n++;
    if (need > stage_temp_max)
        stage_temp_max = (uint32_t)need;
    if (need > stage_temp_logged) {
        stage_temp_logged = (uint32_t)need;
        sceClibPrintf("[mem] staging: temporary %u KB buffer (bound) for one upload, %u so far\n",
                      (unsigned)(need >> 10), stage_temp_n);
    }
    return t;
}

void lazymesh_stage_stats(uint32_t *cap_kb, uint32_t *need_max_kb, uint32_t *temps, uint32_t *temp_max_kb) {
    *cap_kb = stage_on && stage_small_n ? stage_cap >> 10 : 0;
    *need_max_kb = stage_need_max >> 10;
    *temps = stage_temp_n;
    *temp_max_kb = stage_temp_max >> 10;
}

/* rglRenderer::fill_buffers walks render queues q < *count: records at
 * rend + q*676 + 0x838 .. +0x83C, mesh at record + 0x834. It sizes the
 * vertex and index buffers from the mesh vectors, so reload first. */
/* [gth4] "gl serial": fill_buffers time (pre-scan included) and the pre-scan alone, GL thread */
volatile uint32_t lz_fb_us, lz_fb_scan_us, lz_fb_n, lz_fb_recs;
uint32_t c87_fb_before(uint8_t *rend, const unsigned *count);               /* c87.c: C stand-in retries */
void c87_fb_after(uint8_t *rend, const unsigned *count, uint32_t token);
/* ---- streaming of very big scenes ---------------------------------------------------------------
 * A drawn mesh used to keep its corners and vertices in RAM although only its GPU buffers and its faces
 * (their number is the draw's) are read from then on. 1257 AD's Antioch: the first frame brought all
 * 16 MB of the scene's models at once and nothing was left for the buffers, no building was drawn.
 * In a mod's big scene (memgov.c) instead:
 * - rglMesh::render needs only the faces of a mesh on the card: they alone are read (lz_faces_load).
 * - fill_buffers gets the meshes whose buffers are to be made in small batches (stream_pass, one queue
 *   with the batch's records and without the second pass, which the full call does); after each batch
 *   the meshes go back to the card, only their faces stay (lazy_rec.faces).
 * - The pre-scan of the full call then skips meshes with clean buffers.
 * Anything else that asks for the data (lazymesh_need) reloads it as always. Meshes with skin weights or
 * keys, changed ones and those used on the map keep the old way. Off: nostream. */
#define ST_BATCH_KB 1536
#define ST_MAX      4096
#define ST_LOADS    6             /* a mesh streamed more often in one scene stays in RAM, */
#define ST_OFTEN_KB 2048          /* as long as these are no more than this */
static uint32_t st_often_kb;
static volatile int lz_stream;
extern volatile int warband_no_wait_tid; /* warband.c: this thread's failed requests do not wait for relief */
static uint8_t st_loads[ENT_MAX];
static uint32_t st_again_kb; /* read a second time or more in this scene */
static uint32_t st_n, st_kb, st_kept_kb, st_batches, st_faces_n, st_faces_kb;
#define ST_FRAME_KB 384          /* read in one frame, the nearest models first; the others are not drawn yet */
typedef struct { uint32_t off; uint32_t len; uint8_t *rec, *root; uint8_t **at; float d; uint16_t ent; } st_item;
static uint32_t st_frames, st_late_n, st_fail_n;
/* A model that found no memory: every try searched all the full pools, 26 ms, four times a frame (6 fps before one house).
 * Its next try comes ST_WAIT frames later. */
#define ST_WAIT     20
static uint16_t st_wait[ENT_MAX];

static st_item st_it[ST_MAX];

void lazymesh_stream(int on) {
    static int allowed = -1;
    if (allowed < 0)
        allowed = !port_flag("nostream");
    on = on && allowed;
    if (on)
        memset(st_loads, 0, sizeof(st_loads)), st_often_kb = 0, st_frames = 0, memset(st_wait, 0, sizeof(st_wait));
    if (on || lz_stream)
        sceClibPrintf("[stream] %s; so far %u meshes %u KB sent in %u batches, %u KB left in RAM, faces of %u meshes %u KB\n",
                      on ? "on" : "off", (unsigned)st_n, (unsigned)st_kb, (unsigned)st_batches, (unsigned)st_kept_kb,
                      (unsigned)st_faces_n, (unsigned)st_faces_kb);
    lz_stream = on;
}

int lazymesh_streaming(void) { return lz_stream; }

/* the mesh whose vectors a drawn mesh ends at */
static inline uint8_t *st_root(uint8_t *m) {
    if (sh_empty(m))
        m = *(uint8_t **)(m + OFF_BASE);
    for (int d = 0; m && d < 8; d++) {
        if (m[OFF_OWN_F] && m[OFF_OWN_C])
            return m;
        m = *(uint8_t **)(m + OFF_BASE);
    }
    return NULL;
}
/* will fill_buffers make a buffer for it (its own two tests), or does it have no faces? */
static int st_dirty(uint8_t *m) {
    uint8_t *f = m[OFF_OWN_F] ? m : *(uint8_t **)(m + OFF_BASE), *c = m[OFF_OWN_C] ? m : *(uint8_t **)(m + OFF_BASE);
    if (!f || !c || vb_dirty(c) || f[0x230] || *(uint32_t *)(f + 0x228) != *(uint32_t *)(f + 0x22c))
        return 1;
    f = own_chain(m, OFF_OWN_F);
    return !f || *(void **)(f + OFF_VEC2) == *(void **)(f + OFF_VEC2 + 4);
}

/* render_hook (game thread): 1 if the empty mesh got its faces, 0: the full reload is needed */
static int lz_faces_load(uint8_t *m) {
    int ok = 0;
    if (!m[OFF_OWN_C])
        return 0;
    plk_lock(&lz_mutex, PLK_LZ);
    lazy_rec *r = find(m, 0);
    const cache_ent *c = r ? &ents[r->ent] : NULL;
    if (r && r->faces)
        ok = 1;
    else if (r && !BIT_GET(ent_bad, r->ent) && !c->ext4 && c->sz[0] && c->sz[2] && c->sz[2] % 6 == 0) {
        uint16_t *b = malloc_warband(c->sz[2]);
        if (b && cache_pread(b, c->sz[2], c->off + c->sz[0] + c->sz[1], 1) == (int)c->sz[2]) {
            uint32_t n = c->sz[0] / 72, k = 0; /* no hash for a part: every index must be a corner */
            while (k < c->sz[2] / 2 && b[k] < n)
                k++;
            ok = k == c->sz[2] / 2;
        }
        if (ok) {
            void **v = (void **)(m + OFF_VEC2);
            v[1] = v[2] = (uint8_t *)b + c->sz[2];
            __sync_synchronize();
            v[0] = b;
            r->faces = 1;
            lz_faces_n++;
            st_faces_n++;
            st_faces_kb += c->sz[2] >> 10;
        } else if (b)
            free_warband(b);
    }
    plk_unlock(&lz_mutex, PLK_LZ);
    return ok;
}

/* GL thread, after its buffers were made: the data goes, the faces stay (lazymesh_reevict's tests) */
static uint8_t *cp_base; /* corner_cp_hook: a copy is being taken from it */
static int st_strip(uint8_t *mesh) {
    rel_rec *x = rel_find(mesh, 0);
    if (!x || mesh == cp_base || (x->map_used & RU_MAP) || !mesh[OFF_OWN_F] || !mesh[OFF_OWN_C] || BIT_GET(ent_bad, x->ent) ||
        (st_loads[x->ent] >= ST_LOADS && st_often_kb + ((ents[x->ent].sz[0] + ents[x->ent].sz[1]) >> 10) <= ST_OFTEN_KB)) {
        if (x && st_loads[x->ent] >= ST_LOADS)
            st_often_kb += (ents[x->ent].sz[0] + ents[x->ent].sz[1]) >> 10;
        return 0;
    }
    const cache_ent *c = &ents[x->ent];
    mesh_img im;
    img_get(mesh, &im, c);
    if (im.sz[0] != c->sz[0] || im.sz[1] != c->sz[1] || im.sz[2] != c->sz[2] || im.ext || c->ext4 || !im.sz[2])
        return 0;
    XXH128_hash_t h;
    img_hash(&im, &h);
    int regamma = 0;
    if (h.low64 != c->lo || h.high64 != c->hi) {
        uint32_t gk = rel_gh[x - rel];
        if (!gk || !gamma_re_on() || gh_key(&h) != gk)
            return 0;
        regamma = 1;
    }
    lazy_rec *r = find(mesh, 1);
    if (!r || r->mesh == mesh)
        return 0;
    if (st_loads[x->ent])
        st_again_kb += im.hot >> 10;
    if (st_loads[x->ent] < 255)
        st_loads[x->ent]++;
    r->mesh = mesh;
    r->ent = x->ent;
    r->gamma = regamma;
    r->faces = 1;
    r->lod = x->lod;
    lz_faces_n++;
    for (int i = 0; i < 2; i++) {
        void **v = (void **)(mesh + vec_off[i]), *q = v[0];
        v[0] = v[1] = v[2] = NULL;
        __sync_synchronize();
        if (q)
            free_warband(q);
    }
    lazy_count++;
    stat_live += im.hot >> 10;
    stat_reevicted += im.hot >> 10;
    rel_drop(x);
    return 1;
}

/* the records set to NULL leave the queues */
static void st_drop(uint8_t *rend, unsigned count) {
    for (unsigned q = 0; q < count; q++) {
        uint8_t **b = *(uint8_t ***)(rend + q * 676 + OFF_QUEUE);
        uint8_t ***pe = (uint8_t ***)(rend + q * 676 + OFF_QUEUE + sizeof(void *));
        uint8_t **e = *pe, **o = b;
        for (; b && b < e; b++)
            if (*b)
                *o++ = *b;
        if (o && o != e)
            *pe = o;
    }
}

static int st_cmp_d(const void *a, const void *b) {
    float x = ((const st_item *)a)->d, y = ((const st_item *)b)->d;
    return x < y ? -1 : x > y;
}
/* 2 MB of models in one frame stopped the game for 0.4 s at every corner of a big town. Keeps the nearest ones up to
 * ST_FRAME_KB; the records of the others leave the queues, the next frames ask again. */
static unsigned st_budget(unsigned n) {
    uint32_t sum = 0;
    unsigned k = 0;
    qsort(st_it, n, sizeof(st_it[0]), st_cmp_d);
    for (; k < n; k++) {
        unsigned j = 0;
        while (j < k && st_it[j].root != st_it[k].root)
            j++;
        if (j < k)
            continue; /* a copy of one that is read anyway */
        if (k && sum + st_it[k].len > ST_FRAME_KB << 10)
            break;
        sum += st_it[k].len;
    }
    if (k == n)
        return n;
    for (unsigned i = k; i < n; i++)
        *st_it[i].at = NULL;
    st_late_n += n - k;
    return k;
}

/* What the reader has brought (and models too big for it, one a frame) comes first in st_it; the others leave
 * this frame's queues and stay behind it, nearest first, for sr_ask. */
static unsigned st_ready(unsigned n) {
    unsigned k = 0;
    int have = sr_st == SR_READY, big = -1;
    qsort(st_it, n, sizeof(st_it[0]), st_cmp_d);
    for (unsigned i = 0; i < n; i++) {
        int take = have && sr_find(st_it[i].ent) >= 0;
        if (!take && st_it[i].len > SR_KB << 10 && (big < 0 || st_it[big].root == st_it[i].root))
            take = 1;
        if (!take) {
            *st_it[i].at = NULL;
            continue;
        }
        st_item t = st_it[i];
        memmove(&st_it[k + 1], &st_it[k], (i - k) * sizeof(t));
        st_it[k] = t;
        if (t.len > SR_KB << 10)
            big = (int)k;
        k++;
    }
    st_late_n += n - k;
    return k;
}

static int sr_cmp(const void *a, const void *b) {
    uint32_t x = ents[*(const uint16_t *)a].off, y = ents[*(const uint16_t *)b].off;
    return x < y ? -1 : x > y;
}
static void sr_ask(const st_item *it, unsigned n) {
    uint32_t sum = 0;
    uint16_t want[SR_MAX];
    unsigned k = 0;
    if (sr_st == SR_READING)
        return;
    sr_clear();
    for (unsigned i = 0; i < n && k < SR_MAX; i++) {
        unsigned j = 0;
        while (j < k && want[j] != it[i].ent)
            j++;
        if (j < k || it[i].len > SR_KB << 10)
            continue;
        if (sum + it[i].len > SR_KB << 10)
            break;
        want[k++] = it[i].ent;
        sum += it[i].len;
    }
    if (!k)
        return;
    qsort(want, k, sizeof(want[0]), sr_cmp); /* card order */
    for (unsigned i = 0; i < k; i++) {
        sr_job[i].ent = want[i];
        sr_job[i].len = ent_hot(&ents[want[i]]);
        sr_job[i].rc = 0;
        memset(sr_job[i].buf, 0, sizeof(sr_job[i].buf));
    }
    sr_n = k;
    __sync_synchronize();
    sr_st = SR_READING;
    if (sceKernelSignalSema(sr_sema, 1) < 0)
        sr_st = SR_IDLE, sr_n = 0;
}

static int st_cmp(const void *a, const void *b) {
    uint32_t x = ((const st_item *)a)->off, y = ((const st_item *)b)->off;
    return x < y ? -1 : x > y;
}

static int fb_core(uint8_t *rend, const unsigned *count, uint8_t *flag);
static void stream_pass(uint8_t *rend, const unsigned *count, uint8_t *flag) {
    unsigned n = 0, off = 0;
    plk_lock(&lz_mutex, PLK_LZ);
    for (unsigned q = 0; q < *count; q++) {
        uint8_t **b = *(uint8_t ***)(rend + q * 676 + OFF_QUEUE);
        uint8_t **e = *(uint8_t ***)(rend + q * 676 + OFF_QUEUE + sizeof(void *));
        for (; b && b < e && n < ST_MAX; b++) {
            uint8_t *m = *b ? *(uint8_t **)(*b + OFF_RECMESH) : NULL;
            if (!m || !st_dirty(m))
                continue;
            uint8_t *root = st_root(m);
            lazy_rec *r = root ? find(root, 0) : NULL;
            if (!r || BIT_GET(ent_bad, r->ent))
                continue; /* in RAM already: the full call makes its buffers */
            uint16_t w = st_wait[r->ent]; /* 0: none; the counter may wrap */
            if (w && (uint16_t)(w - (uint16_t)st_frames - 1) < ST_WAIT) {
                *b = NULL;
                off++;
                continue;
            }
            const float *at = (const float *)(*b + 0x80), *cam = (const float *)(rend + 0x638 + q * 676 + 0x170);
            float dx = at[0] - cam[0], dy = at[1] - cam[1], dz = at[2] - cam[2];
            st_it[n++] = (st_item){ ents[r->ent].off, ent_hot(&ents[r->ent]), *b, root, b, dx * dx + dy * dy + dz * dz, r->ent };
        }
    }
    plk_unlock(&lz_mutex, PLK_LZ);
    if (!n) {
        if (off)
            st_drop(rend, *count);
        return;
    }
    unsigned n_all = n;
    int bg = sr_ok && st_frames > 2;
    if (bg)
        n = st_ready(n);
    else if (st_frames > 2)
        n = st_budget(n);
    qsort(st_it, n, sizeof(st_it[0]), st_cmp); /* card order; the copies of one model together */
    static uint8_t *recs[256];
    uint8_t ***qb = (uint8_t ***)(rend + OFF_QUEUE), ***qe = (uint8_t ***)(rend + OFF_QUEUE + sizeof(void *));
    uint8_t **sb = *qb, **se = *qe, sf = rend[0x814];
    const unsigned one = 1;
    sr_tid = bg ? sceKernelGetThreadId() : 0;
    for (unsigned i = 0; i < n;) {
        unsigned k = 0, len = 0, i0 = i;
        for (; i < n && k < 256; i++) {
            uint32_t add = i > i0 && st_it[i].root == st_it[i - 1].root ? 0 : st_it[i].len;
            if (k && len + add > ST_BATCH_KB << 10)
                break;
            len += add;
            recs[k++] = st_it[i].rec;
        }
        *qb = recs;
        *qe = recs + k;
        rend[0x814] = sf | 1; /* 0x1eda04: no second pass for this queue */
        warband_no_wait_tid = sceKernelGetThreadId(); /* what finds no memory comes later */
        fb_core(rend, &one, flag);
        warband_no_wait_tid = 0;
        *qb = sb;
        *qe = se;
        rend[0x814] = sf;
        pg3_m2m_barrier(); /* no queued merge may be reading these vectors */
        plk_lock(&lz_mutex, PLK_LZ);
        for (unsigned j = i0; j < i; j++) {
            if (j > i0 && st_it[j].root == st_it[j - 1].root)
                continue;
            if (st_strip(st_it[j].root))
                st_n++, st_kb += st_it[j].len >> 10;
            else
                st_kept_kb += st_it[j].len >> 10;
        }
        plk_unlock(&lz_mutex, PLK_LZ);
        lz_gen_bump();
        st_batches++;
    }
    sr_tid = 0;
    if (bg)
        sr_ask(st_it + n, n_all - n);
    unsigned failed = 0;
    plk_lock(&lz_mutex, PLK_LZ);
    for (unsigned i = 0; i < n; i++) { /* still on the card and without its buffers: not in the full call either */
        lazy_rec *r = find(st_it[i].root, 0);
        uint8_t *m = *(uint8_t **)(st_it[i].rec + OFF_RECMESH);
        if (!r || !m || !st_dirty(m))
            continue;
        uint16_t w = (uint16_t)(st_frames + ST_WAIT);
        st_wait[r->ent] = w ? w : 1;
        *st_it[i].at = NULL;
        failed++;
    }
    plk_unlock(&lz_mutex, PLK_LZ);
    st_fail_n += failed;
    if (off || failed || n != n_all) /* .at points into the queues: closed up here, once */
        st_drop(rend, *count);
    static uint32_t logged;
    if (st_kb > logged + 2048) {
        logged = st_kb;
        sceClibPrintf("[stream] %u records in this frame (%u put off, %u without memory so far); reader %u jobs %u KB %u ms, %u failed, %u unused; %u copies left out, %u requests not searched for; %u KB again; so far %u meshes %u KB in %u batches, %u KB left in RAM, faces %u KB\n",
                      n, (unsigned)st_late_n, (unsigned)st_fail_n, (unsigned)sr_jobs, (unsigned)sr_kb,
                      (unsigned)(sr_us / 1000), (unsigned)sr_failed, (unsigned)sr_unused, (unsigned)lz_undrawn_n, (unsigned)lz_quick_n, (unsigned)st_again_kb, (unsigned)st_n, (unsigned)st_kb, (unsigned)st_batches, (unsigned)st_kept_kb, (unsigned)st_faces_kb);
    }
}

#ifndef WARBAND_RELEASE
/* streamed scenes: buffers whose bytes change although nobody sent them again */
static struct { const uint8_t *o; uint32_t id, ptr, h; } gc_tab[8192];
static uint32_t gc_said, gc_n, gc_bad, gc_empty;
static uint32_t cp_n, cp_kb, cp_fail;
static uint32_t gc_hash(uint32_t id, uint32_t *ptr) {
    const uint32_t *b = (const uint32_t *)(uintptr_t)id;
    uint32_t h = 0, n = b[1] / 4;
    *ptr = b[0];
    if (!b[0] || !n)
        return 0;
    for (uint32_t k = 0; k < 6; k++)
        h = h * 31 + ((const volatile uint32_t *)(uintptr_t)b[0])[(uint64_t)(n - 1) * k / 5];
    return h | 1;
}
static void gc_scan(uint8_t *rend, const unsigned *count, int after) {
    for (unsigned q = 0; q < *count; q++) {
        uint8_t **b = *(uint8_t ***)(rend + q * 676 + OFF_QUEUE), **e = *(uint8_t ***)(rend + q * 676 + OFF_QUEUE + 4);
        for (; b && b < e; b++) {
            uint8_t *m = *b ? *(uint8_t **)(*b + OFF_RECMESH) : NULL;
            for (int ib = 0; m && ib < 2; ib++) {
                uint8_t *o = m[ib ? OFF_OWN_F : OFF_OWN_C] ? m : *(uint8_t **)(m + OFF_BASE);
                uint32_t id = o ? *(uint32_t *)(o + (ib ? 0x238 : 0x214)) : 0, ptr;
                if (!o)
                    continue;
                int dirty = ib ? o[0x230] || *(uint32_t *)(o + 0x228) != *(uint32_t *)(o + 0x22c) : vb_dirty(o);
                uint32_t i = ((((uint32_t)(uintptr_t)o >> 4) * 2654435761u) >> 19) ^ (uint32_t)ib;
                if (!after) {
                    if (dirty && gc_tab[i].o == o + ib)
                        gc_tab[i].o = NULL;
                    continue;
                }
                const char *nm = *(const char *const *)(m + 8);
                if (!id || (id & 3)) {
                    if (gc_empty++ < 20)
                        sceClibPrintf("[gchk] %s %s: no buffer (id %x)\n", nm ? nm : "?", ib ? "faces" : "corners", (unsigned)id);
                    continue;
                }
                uint32_t h = gc_hash(id, &ptr);
                gc_n++;
                if (!h && gc_empty++ < 40) {
                    const uint8_t *f = own_chain(m, OFF_OWN_F), *c = own_chain(m, OFF_OWN_C);
                    lazy_rec *r = find(o, 0);
                    sceClibPrintf("[gchk] %s %s: EMPTY buffer ptr %x size %u; mesh has %u faces, %u corners, own %d/%d, lazy %d, compact %d, dirty %d\n",
                                  nm ? nm : "?", ib ? "faces" : "corners", (unsigned)ptr, (unsigned)((const uint32_t *)(uintptr_t)id)[1],
                                  f ? (unsigned)evec_len((const evec *)(f + OFF_VEC2)) / 6 : 0,
                                  c ? (unsigned)evec_len((const evec *)(c + vec_off[0])) / 72 : 0, m[OFF_OWN_F], m[OFF_OWN_C],
                                  r != NULL, sh_empty(m), dirty);
                }
                if (gc_tab[i].o == o + ib && gc_tab[i].id == id && (gc_tab[i].h != h || gc_tab[i].ptr != ptr)) {
                    gc_bad++;
                    if (gc_said++ < 60)
                        sceClibPrintf("[gchk] %s %s CHANGED: ptr %x -> %x, size %u, hash %x -> %x, own %d/%d, compact %d, fr %u\n",
                                      nm ? nm : "?", ib ? "faces" : "corners", (unsigned)gc_tab[i].ptr, (unsigned)ptr,
                                      (unsigned)((const uint32_t *)(uintptr_t)id)[1], (unsigned)gc_tab[i].h, (unsigned)h,
                                      m[OFF_OWN_F], m[OFF_OWN_C], sh_empty(m), (unsigned)vgl_framecount);
                }
                gc_tab[i].o = o + ib;
                gc_tab[i].id = id;
                gc_tab[i].ptr = ptr;
                gc_tab[i].h = h;
            }
        }
    }
    static uint32_t t;
    if (after && ++t % 100 == 0)
        sceClibPrintf("[gchk] %u checked, %u changed, %u empty; corner copies saved %u (%u KB), failed %u\n",
                      (unsigned)gc_n, (unsigned)gc_bad, (unsigned)gc_empty, (unsigned)cp_n, (unsigned)cp_kb,
                      (unsigned)cp_fail);
}
#endif
/* GL thread: the corners, vertices and faces meshlod.c asks for, from memory or from the card */
static void lod_feed(void) {
    const uint8_t *f;
    uint32_t rd = 0;
    int more = 0;
    while ((f = meshlod_want())) {
        more = 1;
        uint8_t *c = own_chain((uint8_t *)f, OFF_OWN_C);
        plk_lock(&lz_mutex, PLK_LZ);
        lazy_rec *r = c ? find(c, 0) : NULL;
        if (!c || *(uint8_t **)(c + 0x160) != *(uint8_t **)(c + 0x164) || *(uint32_t *)(c + 0x208) == 1 ||
            (r && (c != f || ents[r->ent].ext4 || BIT_GET(ent_bad, r->ent)))) {
            meshlod_never(f); /* skinned, or changed every frame */
        } else if (r) {
            const cache_ent *e = &ents[r->ent];
            uint32_t n = ent_hot(e);
            uint8_t *b = rd < 128 << 10 ? meshlod_room(f, e->sz[0], e->sz[1], e->sz[2], 1) : NULL;
            if (b && cache_pread(b, n, e->off, 1) == (int)n) {
                rd += n;
                meshlod_note(f, b, e->sz[0], b + e->sz[0], e->sz[1], b + e->sz[0] + e->sz[1], e->sz[2]);
            }
        } else {
            uint8_t **v0 = (uint8_t **)(c + OFF_VEC0), **v1 = (uint8_t **)(c + OFF_VEC1), **v2 = (uint8_t **)(f + OFF_VEC2);
            uint32_t n0 = (uint32_t)(v0[1] - v0[0]), n1 = (uint32_t)(v1[1] - v1[0]), n2 = (uint32_t)(v2[1] - v2[0]);
            const uint8_t *mat = *(const uint8_t *const *)(f + 0x134);
            /* No model behind it (a prop's lit copy has one) and not leaves: the ground, layer on layer, piece beside piece. */
            if (!mat || (!*(const uint32_t *)(f + 0xa0) && !(*(const uint32_t *)(mat + 0xa4) & 0x3000))) {
#ifndef WARBAND_RELEASE
                static unsigned said;
                const char *nm = *(const char *const *)(f + 8);
                if (said++ < 40)
                    sceClibPrintf("[mlod] whole: %s, %u corners, %u faces, flags %x\n", nm ? nm : "?", (unsigned)(n0 / 72), (unsigned)(n2 / 6),
                                  mat ? (unsigned)*(const uint32_t *)(mat + 0xa4) : 0);
#endif
                meshlod_never(f);
            } else if (meshlod_room(f, n0, n1, n2, 0))
                meshlod_note(f, v0[0], n0, v1[0], n1, v2[0], n2);
        }
        plk_unlock(&lz_mutex, PLK_LZ);
    }
    meshlod_go(more);
}
/* A big mod scene: Terrain_generator::build_flora_meshes_for_set merges its trees and bushes into some 40 meshes, 7 MB of
 * corners in the CDRAM tier. They are sent once and die with the scene, so the corners and vertices go when the buffer is
 * there (the faces stay: rglMesh::render drops a mesh without them). The site is the corner vector's push_back, which
 * only merged meshes use. Off: nostmerged. */
#define MERGE_SITE 0xac69c
uint32_t warband_cdram_site(const void *p); /* warband.c */
extern void *vgl_oom_dummy;                 /* vitaGL */
static uint32_t sm_n, sm_kb;
static void st_merged(uint8_t *rend, const unsigned *count) {
    static int on = -1;
    if (on < 0)
        on = !port_flag("nostmerged");
    if (!on)
        return;
    for (unsigned q = 0; q < *count; q++) {
        uint8_t **b = *(uint8_t ***)(rend + q * 676 + OFF_QUEUE);
        uint8_t **e = *(uint8_t ***)(rend + q * 676 + OFF_QUEUE + sizeof(void *));
        for (; b && b < e; b++) {
            uint8_t *m = *b ? *(uint8_t **)(*b + OFF_RECMESH) : NULL;
            if (!m || !m[OFF_OWN_F] || !m[OFF_OWN_C])
                continue;
            uint8_t **c = (uint8_t **)(m + OFF_VEC0), **v = (uint8_t **)(m + OFF_VEC1);
            if (c[1] - c[0] < 32768 || warband_cdram_site(c[0]) != MERGE_SITE)
                continue;
            const uint32_t *vb = *(const uint32_t *const *)(m + 0x214); /* vitaGL's record: data, size */
            if (*(uint8_t **)(m + 0x160) != *(uint8_t **)(m + 0x164) || vb_dirty(m) || !vb || !vb[0] ||
                (void *)(uintptr_t)vb[0] == vgl_oom_dummy || *(const uint32_t *)(m + 0x21c) != (uint32_t)(c[1] - c[0]) / 72)
                continue;
            if (!meshlod_known(m) && st_frames < 400)
                continue; /* its distant forms are made from them */
            plk_lock(&lz_mutex, PLK_LZ);
            if (!find(m, 0) && !rel_find(m, 0) && !(sh_n && sh_find(m)) && m != cp_base) {
                uint8_t *q0 = c[0], *q1 = v[0];
                uint32_t kb = (uint32_t)((c[2] - c[0]) + (v[2] - v[0])) >> 10;
                c[0] = c[1] = c[2] = v[0] = v[1] = v[2] = NULL;
                __sync_synchronize();
                free_warband(q0);
                if (q1)
                    free_warband(q1);
                sm_n++;
                sm_kb += kb;
                const char *nm = *(const char *const *)(m + 8);
                sceClibPrintf("[stream] merged mesh %s: its %u KB leave the memory (%u so far, %u KB)\n", nm ? nm : "?",
                              (unsigned)kb, (unsigned)sm_n, (unsigned)sm_kb);
            }
            plk_unlock(&lz_mutex, PLK_LZ);
        }
    }
}

#ifndef WARBAND_RELEASE
static int gchk_on = -1; /* gchk: the test build's search for changed buffers, 8 ms a frame in Jerusalem */
volatile uint32_t lz_hook_us;
#endif
int port_module_is_native(void); /* modsel.c */
static int fill_buffers_hook(uint8_t *rend, const unsigned *count, uint8_t *flag) {
    int st = __builtin_expect(lz_stream, 0) && count && *count;
    meshlod_begin();
#ifndef WARBAND_RELEASE
    uint32_t hk0 = sceKernelGetProcessTimeLow();
    if (gchk_on < 0)
        gchk_on = port_flag("gchk");
    if (st && gchk_on)
        gc_scan(rend, count, 0);
#endif
    if (st) {
        st_frames++;
    } else if (!lz_stream && sr_st == SR_READY) {
        sr_clear();
    }
    if (st && lazy_count)
        stream_pass(rend, count, flag);
    if (st)
        warband_no_wait_tid = sceKernelGetThreadId();
    int r = fb_core(rend, count, flag);
    warband_no_wait_tid = 0;
#ifndef WARBAND_RELEASE
    if (st && gchk_on)
        gc_scan(rend, count, 1);
#endif
    if (st) {
        meshlod_choose(rend, *count);
        lod_feed();
    } else if (count && *count && !port_module_is_native())
        meshlod_early();
    if (st && st_frames > 60 && (st_frames & 7) == 0) {
        pg3_m2m_barrier(); /* no queued merge may be reading these vectors */
        st_merged(rend, count);
    }
#ifndef WARBAND_RELEASE
    lz_hook_us += sceKernelGetProcessTimeLow() - hk0;
#endif
    return r;
}
#ifndef WARBAND_RELEASE
/* streamed scenes: does a mesh draw from a vertex buffer that was made in another layout than its own? */
static struct { const uint8_t *o; uint32_t lay; char mat[24]; } vl_tab[4096];
static uint32_t vl_lay(const uint8_t *m, const char **nm) {
    const uint8_t *mat = *(const uint8_t *const *)(m + 0x134), *sh = mat ? *(const uint8_t *const *)(mat + 0x14c) : NULL;
    *nm = "?";
    for (int o = 0; mat && o <= 12; o += 4)
        if (*(const uint8_t *const *)(mat + o + 4) == mat + o + 16) {
            *nm = (const char *)(mat + o + 16);
            break;
        }
    uint32_t f = sh ? *(const uint32_t *)(sh + 0xa0) : 0;
    return f & 0x20000000 ? 1 + (f >> 30) : 0;
}
static void vl_check(const uint8_t *m) {
    static uint32_t said;
    const uint8_t *o = m[OFF_OWN_C] ? m : *(uint8_t *const *)(m + OFF_BASE);
    const char *nm;
    if (!o || said >= 60)
        return;
    uint32_t lay = vl_lay(m, &nm), i = (((uint32_t)(uintptr_t)o >> 4) * 2654435761u) >> 20;
    for (int k = 0; k < 64 && vl_tab[i].o && vl_tab[i].o != o; k++)
        i = (i + 1) & 4095;
    if (vl_tab[i].o != o || vb_dirty(o)) {
        vl_tab[i].o = o;
        vl_tab[i].lay = lay;
        sceClibStrncpy(vl_tab[i].mat, nm, sizeof(vl_tab[i].mat) - 1);
    } else if (vl_tab[i].lay != lay) {
        said++;
        const char *a = *(const char *const *)(m + 8), *b = *(const char *const *)(o + 8);
        sceClibPrintf("[vlay] mesh %s (material %s, layout %u) draws from %s made for %s, layout %u\n", a ? a : "?", nm,
                      (unsigned)lay, b ? b : "?", vl_tab[i].mat, (unsigned)vl_tab[i].lay);
    }
}
#endif
static int fb_core(uint8_t *rend, const unsigned *count, uint8_t *flag) {
    uint32_t t0 = sceKernelGetProcessTimeLow();
    if (!lz_settled)
        lz_settled = 1;            /* startup loading is done: commit the index now */
    /* buffers vitaGL bound to its zeroed stand-in get their dirty byte back (before the pre-scan,
     * so a lazy mesh is reloaded and the staging bound below sees the re-upload) */
    uint32_t c87_tok = c87_fb_before(rend, count);
    unsigned sh_pend = 0, sh_gone = 0;
    if ((lazy_count || sh_n) && count) {
        unsigned n = 0;
        for (unsigned q = 0; q < *count; q++) {
            uint8_t **b = *(uint8_t ***)(rend + q * 676 + OFF_QUEUE);
            uint8_t **e = *(uint8_t ***)(rend + q * 676 + OFF_QUEUE + sizeof(void *));
            for (; b && b < e; b++, n++)
                if (*b) {
                    if (b + 6 < e && b[6]) /* a record and a mesh are read here for the first time in the frame */
                        __builtin_prefetch(b[6] + OFF_RECMESH);
                    if (b + 3 < e && b[3])
                        __builtin_prefetch(*(uint8_t **)(b[3] + OFF_RECMESH) + OFF_OWN_F);
                    uint8_t *m = *(uint8_t **)(*b + OFF_RECMESH);
                    if (!m)
                        continue;
#ifndef WARBAND_RELEASE
                    if (__builtin_expect(lz_stream, 0) && gchk_on > 0)
                        vl_check(m);
#endif
                    if (__builtin_expect(lz_stream, 0) && !st_dirty(m)) { /* only its faces are read */
                        lz_stamp(m);
                        continue;
                    }
                    if (sh_empty(m)) { /* compact copy: only its base is needed, for the faces and the buffer */
                        if (lzmemo_on)
                            lz_stamp_copy(m);
                        else
                            lz_stamp(m);
                        sh_pend += vb_dirty(m) != 0;
                        m = *(uint8_t **)(m + OFF_BASE);
                    } else if (__builtin_expect(sh_fullg != 0, 0) && m[OFF_OWN_C] && vb_dirty(m)) {
                        sh_detach(m);
                    }
                    if (!lzmemo_on)
                        lz_stamp(m); /* seen stamp (the memo path stamps itself) */
                    if (lzmemo_on)
                        lazymesh_need_memo(m);
                    else
                        lazymesh_need(m);
                }
        }
        lz_fb_recs += n;
    }
    void *stage_tmp = stage_on && count ? stage_before(rend, *count) : NULL;
    for (unsigned q = 0; sh_pend && q < *count; q++) { /* first draws of compact copies */
        uint8_t **b = *(uint8_t ***)(rend + q * 676 + OFF_QUEUE);
        uint8_t **e = *(uint8_t ***)(rend + q * 676 + OFF_QUEUE + sizeof(void *));
        for (; b && b < e; b++) {
            uint8_t *m = *b ? *(uint8_t **)(*b + OFF_RECMESH) : NULL;
            if (m && sh_empty(m) && vb_dirty(m) && !sh_upload(rend, m) && sh_empty(m) && vb_dirty(m)) {
                *b = NULL; /* not drawn in this frame */
                sh_gone++;
                lz_undrawn_n++;
            }
        }
    }
    if (sh_gone)
        st_drop(rend, *count);
    uint32_t t1 = sceKernelGetProcessTimeLow();
    int r = fill_buffers_orig(rend, count, flag);
    c87_fb_after(rend, count, c87_tok); /* new stand-in binds noted, retries checked */
    if (stage_tmp) {
        for (int i = 0; i < STG_N; i++)
            if (stg[i].rend == rend)
                *(void **)(rend + 0x24) = stg[i].small;
        free_warband(stage_tmp);
    }
    lz_fb_scan_us += t1 - t0;
    lz_fb_us += sceKernelGetProcessTimeLow() - t0;
    lz_fb_n++;
    return r;
}

int lazymesh_dtor_hooked(void) { return dtor_orig != NULL; } /* c87.c: ~rglMesh is seen */
void c87_mesh_gone(uint8_t *mesh); /* c87.c: a destroyed mesh leaves the retry table */
static void *dtor_hook(uint8_t *mesh) {
    c87_mesh_gone(mesh); /* cheap when the table is empty */
    meshlod_forget(mesh);
    if (__builtin_expect(lp_win, 0)) { /* [loadprof]: port and engine part, 1 of 4 timed */
        static uint32_t lp_k;
        if ((++lp_k & 3) == 0) {
            uint32_t t0 = sceKernelGetProcessTimeLow();
            pg3_m2m_barrier();
            uint32_t t1 = sceKernelGetProcessTimeLow();
            lazymesh_forget(mesh);
            uint32_t t2 = sceKernelGetProcessTimeLow();
            void *r = dtor_orig(mesh);
            uint32_t t3 = sceKernelGetProcessTimeLow();
            lp_dtor_note(1, t1 - t0, t2 - t1, t3 - t2);
            return r;
        }
        lp_dtor_note(0, 0, 0, 0);
    }
    pg3_m2m_barrier(); /* finish queued merges before any mesh goes away */
    lazymesh_forget(mesh);
    return dtor_orig(mesh);
}

static void remove_gamma_hook(uint8_t *mesh) {
    if (lazy_count) {
        plk_lock(&lz_mutex, PLK_LZ);
        lazy_rec *r = find(mesh, 0);
        if (r) {
            r->gamma = 1;          /* applied after reload */
            plk_unlock(&lz_mutex, PLK_LZ);
            return;
        }
        plk_unlock(&lz_mutex, PLK_LZ);
    }
    remove_gamma_orig(mesh);
}

/* Reference meta meshes hold the resource meshes themselves (no copy), and
 * Face_instance::read builds deform keys from them at load time. Reload every
 * LOD mesh: count at +0x70, LOD l vector at +0x34 + l*12. */
static void *(*get_ref_meta_orig)(void *mgr, void *name);
static void *get_ref_meta_hook(void *mgr, void *name) {
    uint8_t *mm = get_ref_meta_orig(mgr, name);
    if (mm && lazy_count) {
        int n = *(int *)(mm + 0x70);
        if (n > 8)
            n = 8;
        for (int l = 0; l < n; l++) {
            uint8_t **b = *(uint8_t ***)(mm + 0x34 + l * 12);
            uint8_t **e = *(uint8_t ***)(mm + 0x38 + l * 12);
            for (; b && b < e; b++)
                lazymesh_need(*b);
        }
    }
    return mm;
}

#ifndef WARBAND_RELEASE
/* what the scene's plant batches are made of (gov_sites) */
static struct { uint8_t *s; char name[28]; uint32_t n, c, v; } mg_t[256];
static void mg_add(uint8_t *s) {
    static int on = -1;
    if (on < 0)
        on = port_flag("gov_sites");
    if (!on || !s)
        return;
    unsigned i = ((uint32_t)(uintptr_t)s >> 5) * 2654435761u >> 24, k;
    for (k = 0; k < 256 && mg_t[i].s && mg_t[i].s != s; k++)
        i = (i + 1) & 255;
    if (k == 256)
        return;
    if (!mg_t[i].s) {
        const char *nm = *(const char *const *)(s + 8);
        mg_t[i].s = s;
        sceClibStrncpy(mg_t[i].name, nm ? nm : "?", sizeof(mg_t[i].name) - 1);
        mg_t[i].c = (*(uint32_t *)(s + 0x158) - *(uint32_t *)(s + 0x154)) / 72;
        mg_t[i].v = (*(uint32_t *)(s + 0x170) - *(uint32_t *)(s + 0x16c)) / 24;
    }
    mg_t[i].n++;
}
static void mg_print(void) {
    uint32_t tc = 0, tv = 0;
    for (int i = 0; i < 256; i++)
        tc += mg_t[i].n * mg_t[i].c, tv += mg_t[i].n * mg_t[i].v;
    if (!tc)
        return;
    sceClibPrintf("[merge] since the last scene: %u corners (%u KB), %u vertices (%u KB)\n", tc, tc * 72 >> 10, tv, tv * 24 >> 10);
    for (int r = 0; r < 30; r++) {
        int b = 0;
        for (int i = 1; i < 256; i++)
            if (mg_t[i].n * mg_t[i].c > mg_t[b].n * mg_t[b].c)
                b = i;
        if (mg_t[b].n * mg_t[b].c * 72 < 40000)
            break;
        sceClibPrintf("[merge] %s: %u x %u corners = %u KB\n", mg_t[b].name, mg_t[b].n, mg_t[b].c, mg_t[b].n * mg_t[b].c * 72 >> 10);
        mg_t[b].n = 0;
    }
    memset(mg_t, 0, sizeof(mg_t));
}
#endif

/* Merges read the source mesh directly (equipment pieces, flora, grass). */
static void (*add_mesh_aux_orig)(void *d, uint8_t *s, void *f, int b, unsigned fl, int x);
static void add_mesh_aux_hook(void *d, uint8_t *s, void *f, int b, unsigned fl, int x) {
    lazymesh_need(s);
#ifndef WARBAND_RELEASE
    mg_add(s);
#endif
    add_mesh_aux_orig(d, s, f, b, fl, x);
}

static void (*add_point_up_orig)(void *d, uint8_t *s, void *f, unsigned fl);
static void add_point_up_hook(void *d, uint8_t *s, void *f, unsigned fl) {
    lazymesh_need(s);
#ifndef WARBAND_RELEASE
    mg_add(s);
#endif
    add_point_up_orig(d, s, f, fl);
}

static void *(*create_ref_copy_orig)(uint8_t *mesh);
static void *create_ref_copy_hook(uint8_t *mesh) {
    lazymesh_need(copy_source(mesh));
    return create_ref_copy_orig(mesh);
}

/* rglMesh::render drops a mesh whose data owner has no faces before it is
 * queued, so a lazy mesh would stay invisible. Lock-free fast path: only
 * meshes whose owner is empty go to lazymesh_need. */
static void (*render_orig)(uint8_t *mesh, void *ctx, void *frame);
extern volatile uint32_t pg_mesh_render_n; /* perfgame2.c [gth4] */
extern volatile int pg_in_sk;
extern volatile uint32_t pg_mesh_render_sk_n;
extern const uint8_t *pg3_rm_mesh, *pg3_rm_ctx; /* perfgame3.c map morph cap */
extern const float *pg3_rm_frame;
/* First start with an empty shader cache: the loading screen can be drawn while the directx thread
 * is still compiling, before init_resources has bound the core materials (material +0x14c == 0).
 * rglMesh::render reads that shader without a check, so such meshes are skipped until bound. */
static uint8_t *render_rm;
static uint32_t render_unbound_n;
static int render_material_unbound(uint8_t *mesh) {
    uint8_t *base = *(uint8_t **)(mesh + OFF_BASE); /* render also reads the base mesh's material */
    uint8_t *bmat = base ? *(uint8_t **)(base + 0x134) : NULL;
    if (bmat && *(void **)(bmat + 0x14c) == NULL)
        return 1;
    uint8_t *mat = *(uint8_t **)(mesh + 0x134);
    if (mat)
        return *(void **)(mat + 0x14c) == NULL;
    if (!render_rm)
        render_rm = (uint8_t *)so_symbol(&so_mod, "rgl_rm");
    if (!render_rm || !*(void **)(render_rm + 0x4c0))
        return 1;
    mat = *(uint8_t **)(render_rm + 0x4c8); /* cached "default" material, 0 until first use */
    return mat && *(void **)(mat + 0x14c) == NULL;
}

/* std::vector<rglCorner>::operator= (0xaa358): the first of the five copies with which a mesh takes its base's data
 * as its own, in 35 places of the engine (clothes coloured per person, distant bodies deformed on the CPU, a material
 * with another vertex layout, ...). When the base's corners are on the card the copy would stay empty for good: body
 * parts missing, and its triangles drawn from whatever buffer was bound before. The base comes back first, and
 * st_strip leaves it alone until the next one is copied. */
static void *(*corner_cp_orig)(void *d, uint8_t *s);
#ifndef WARBAND_RELEASE
static uint32_t cp_n, cp_kb, cp_fail;
#endif
static void *corner_cp_hook(void *d, uint8_t *s) {
    if (lazy_count && d != s) {
        uint8_t *b = s - vec_off[0];
        plk_lock(&lz_mutex, PLK_LZ);
        cp_base = b;
        if (*(void **)s == *(void **)(s + 4) && find(b, 0)) {
            reload_one(b);
#ifndef WARBAND_RELEASE
            uint32_t n = *(uint32_t *)(s + 4) - *(uint32_t *)s;
            const char *nm = *(const char *const *)(b + 8);
            cp_fail += n == 0;
            cp_kb += n >> 10;
            if (cp_n++ < 24)
                sceClibPrintf("[cpc] %s: corners were on the card, %u KB back, for lib+0x%x\n", nm ? nm : "?", (unsigned)(n >> 10),
                              (unsigned)((uintptr_t)__builtin_return_address(0) - so_mod.text_base));
#endif
        }
        plk_unlock(&lz_mutex, PLK_LZ);
    }
    return corner_cp_orig(d, s);
}

static void render_hook(uint8_t *mesh, void *ctx, void *frame) {
    if (render_material_unbound(mesh)) {
        if ((render_unbound_n++ & 1023) == 0)
            sceClibPrintf("[boot] mesh drawn before its material has a shader: skipped (%u so far)\n", (unsigned)render_unbound_n);
        return;
    }
    pg_mesh_render_n++;
    if (pg_in_sk)
        pg_mesh_render_sk_n++;
    if (lazy_count) {
        lz_stamp(mesh); /* seen stamp (game thread) */
        uint8_t *o = mesh;
        for (int d = 0; o && !o[OFF_OWN_F] && d < 8; d++)
            o = *(uint8_t **)(o + OFF_BASE);
        if (o && *(uint32_t *)(o + 0x184) == *(uint32_t *)(o + 0x188) && !(lz_stream && lz_faces_load(o)))
            lazymesh_need(sh_empty(mesh) ? o : mesh); /* a compact copy stays compact */
    }
    if (__builtin_expect(ptk_labels_out, 0) && mesh[OFF_OWN_C] && mesh[OFF_OWN_F] && *(uint32_t *)(mesh + 0x184) == *(uint32_t *)(mesh + 0x188) &&
        *(uint32_t *)(mesh + 0x154) == *(uint32_t *)(mesh + 0x158))
        return; /* a name on the map that is not made again yet */
    /* perfgame3.c morph cap: camera and position for check_deform_to_time (called inside) */
    pg3_rm_mesh = mesh;
    pg3_rm_ctx = ctx;
    pg3_rm_frame = frame;
    render_orig(mesh, ctx, frame);
    pg3_rm_mesh = NULL;
}

#define HOOK(sym, hook, var, e0, e1) do {                                         \
        static const uint32_t ex[2] = { e0, e1 };                                \
        uintptr_t f = so_symbol(&so_mod, sym);                                    \
        uintptr_t t = f ? make_trampoline(f, (uintptr_t)&hook, ex) : 0;           \
        if (!t) { sceClibPrintf("[lazy] hook failed: %s\n", sym); ok = 0; }      \
        *(uintptr_t *)&var = t;                                                   \
    } while (0)

/* rglParticle_system::render: add_particle_to_mesh (0x1e5ed4) grows the particle mesh's vectors without a
 * check, with no memory left it wrote through NULL (1257 AD's Jerusalem). A particle whose growth would not
 * fit is left out of the frame. */
static void particle_c(void *ps, const void *part, void *frame, uint8_t *mesh, const void *cam) {
    static const uint16_t off[3] = { 0x154, 0x16c, 0x184 }, slack[3] = { 72 * 64, 24 * 64, 6 * 64 };
    void *t[3] = { NULL, NULL, NULL };
    int ok = 1;
    for (int i = 0; i < 3 && ok; i++) {
        uint8_t *const *v = (uint8_t *const *)(mesh + off[i]);
        if ((size_t)(v[2] - v[1]) < slack[i]) /* full soon: is there a block for the doubled vector? */
            ok = (t[i] = malloc_warband((size_t)(v[1] - v[0]) * 2 + slack[i])) != NULL;
    }
    for (int i = 0; i < 3; i++)
        if (t[i])
            free_warband(t[i]);
    if (ok)
        ((void (*)(void *, const void *, void *, uint8_t *, const void *))(so_mod.text_base + 0x1e5ed4))(ps, part, frame, mesh, cam);
}

/* Called from so_patch. Returns 0 if any hook failed (eviction then stays off). */
int lazymesh_patch(void) {
    int ok = 1;
    {
        lzmemo_on = !dev_file(DATA_PATH "nolazymemo");
    }
    stage_init();
    HOOK("_ZN19rglResource_manager8get_meshERK9rglString", get_mesh_hook, get_mesh_orig,
         0xE92D4070, 0xE24DD098);
    HOOK("_ZN19rglResource_manager11search_meshERK9rglString", search_mesh_hook, search_mesh_orig,
         0xE92D47F0, 0xE1A09000);
    HOOK("_ZN7rglMesh11create_copyEv", create_copy_hook, create_copy_orig,
         0xE92D4070, 0xE1A05000);
    HOOK("_ZN19rglResource_manager25get_meshes_with_base_nameERK9rglString", get_with_base_hook, get_with_base_orig,
         0xE92D4FF0, 0xE24DD0BC);
    HOOK("_ZN11rglRenderer12fill_buffersERKjRb", fill_buffers_hook, fill_buffers_orig,
         0xE92D4FF0, 0xE24DD024);
    HOOK("_ZN7rglMeshD1Ev", dtor_hook, dtor_orig,
         0xE92D48F0, 0xE1A04000);
    HOOK("_ZN7rglMesh31remove_gamma_from_vertex_colorsEv", remove_gamma_hook, remove_gamma_orig,
         0xE92D47F0, 0xED2D8B08);
    HOOK("_ZN19rglResource_manager23get_reference_meta_meshERK9rglString", get_ref_meta_hook, get_ref_meta_orig,
         0xE92D47F0, 0xE1A04000);
    HOOK("_ZN7rglMesh12add_mesh_auxEPKS_RK15rglMatrix_frameijb", add_mesh_aux_hook, add_mesh_aux_orig,
         0xE92D4FF0, 0xED2D8B0C);
    HOOK("_ZN7rglMesh17add_point_up_meshEPKS_RK15rglMatrix_framej", add_point_up_hook, add_point_up_orig,
         0xE92D4FF0, 0xED2D8B10);
    HOOK("_ZNSt6vectorI9rglCornerSaIS0_EEaSERKS2_", corner_cp_hook, corner_cp_orig, 0xE92D4FF0, 0xE24DD004);
    HOOK("_ZN7rglMesh21create_reference_copyEv", create_ref_copy_hook, create_ref_copy_orig,
         0xE92D4830, 0xE1A04000);
    HOOK("_ZN7rglMesh6renderEP17rglRender_contextRK15rglMatrix_frame", render_hook, render_orig,
         0xE92D4BF0, 0xE24DD0D8);
    if (!port_flag("noshadeout")) {
        int all = ok;
        ok = 1;
        HOOK("_ZN8rglScene10shade_meshEP7rglMeshRK15rglMatrix_framei", shade_mesh_hook, shade_mesh_orig, 0xE92D4FF0,
             0xED2D8B10);
        HOOK("_ZN7rglMesh14scale_verticesEf", sh_wr_scale_h, sh_wr_scale, 0xE92D4830, 0xE1A04000);
        HOOK("_ZN7rglMesh14scale_verticesERK7rglVec3bf", sh_wr_scale3_h, sh_wr_scale3, 0xE92D4FF0, 0xED2D8B06);
        HOOK("_ZN7rglMesh18translate_verticesERK11rglTrueVec3", sh_wr_move_h, sh_wr_move, 0xE92D4BF0, 0xE1A08000);
        HOOK("_ZN7rglMesh15rotate_verticesERK7rglMat3", sh_wr_rotate_h, sh_wr_rotate, 0xE92D48F0, 0xE1A04000);
        HOOK("_ZN7rglMesh16set_vertex_colorEi", sh_wr_color_h, sh_wr_color, 0xE92D4070, 0xE1A04000);
        HOOK("_ZN7rglMesh22set_vertex_color_alphaEf", sh_wr_alpha_h, sh_wr_alpha, 0xE92D48F0, 0xE1A04000);
        HOOK("_Z16spray_color_meshP7rglMeshRK15rglMatrix_frameRK7rglVec3RKfS8_S6_", sh_wr_spray_h, sh_wr_spray,
             0xE92D4FF0, 0xED2D8B10);
        HOOK("_ZN7rglMesh14shade_verticesEv", sh_wr_shadev_h, sh_wr_shadev, 0xE92D41F0, 0xE1A08000);
        HOOK("_ZN7rglMesh26move_vertices_along_normalERKf", sh_wr_normal_h, sh_wr_normal, 0xE92D41F0, 0xE1A04000);
        HOOK("_ZN7rglMesh17set_base_to_morphERKf", sh_wr_morph_h, sh_wr_morph, 0xE92D4010, 0xE1A04000);
        *(uintptr_t *)&sh_vb_cb = so_symbol(&so_mod, "_ZN7rglMesh15set_vb_callbackEPhRKm");
        sh_on = ok && sh_vb_cb; /* every writer must be seen, or no copy is compacted */
        ok = all;
    }
    sceClibPrintf("[shadeout] %s\n", sh_on ? "on" : "off");
    if (!port_flag("noskinout")) {
        int all = ok;
        ok = 1;
        HOOK("_ZN7rglMesh18generate_skin_dataEv", gen_skin_hook, gen_skin_orig, 0xE92D4FF0, 0xE24DD0B4);
        xt_on = ok; /* without it the groups could not come back: all three kinds stay in RAM */
#ifndef WARBAND_RELEASE
        if (xt_on && port_flag("skinout_chk")) {
            HOOK("_ZNSt6vectorI19rglCorner_skin_dataSaIS0_EEaSERKS2_", skin_cp_hook, skin_cp_orig, 0xE92D4BF0,
                 0xE1A09000);
            HOOK("_ZN6rglIpoI13rglVertex_keyEaSERKS1_", ipo_cp_hook, ipo_cp_orig, 0xE92D41F0, 0xE1A08001);
            lz_xt_chk = 1;
        }
#endif
        ok = all;
    }
    if (!ptick_patch_call(0x1e5ea4, 0x1e5ed4, (uintptr_t)&particle_c))
        sceClibPrintf("[lazy] particle call not as expected\n");
    sceClibPrintf("[skinout] %s%s\n", xt_on ? "on" : "off", lz_xt_chk ? ", check mode" : "");
    return ok;
}
