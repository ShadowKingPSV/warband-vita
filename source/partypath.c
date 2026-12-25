/*
 * partypath.c -- map party records without the 1024 step path
 *
 * Every party on the map (Party, 0x5D10 bytes, 16 to a chunk) holds the path it walks as two fixed
 * arrays: int face[1024] at +0x318 and rglVec3 point[1024] at +0x1318, 20 KB of its 23 KB. Paths are
 * a few dozen steps. The arrays are touched by three functions only: Manifold::get_path_bwn_faces
 * (writes them, called from Party::compute_path and do_ai_move), do_ai_move's look-ahead loop and
 * Party::process_ai_path. Here
 *  - get_path_bwn_faces writes to two buffers of our own and the first PATH_K steps go to the record,
 *    the points moved down to +0x518, right behind the PATH_K faces (five movw offsets changed);
 *  - a longer path is walked in parts: when its last kept step is reached the target is put back and
 *    the engine is asked for a new path from there (the engine itself cuts paths at 1024 steps);
 *  - the 17 KB behind the points are free in every record. warband.c uses them as a memory tier
 *    ("party records"), first for the small blocks of a loading scene. Chunks are kept and used
 *    again when the engine deletes them, so a block may live longer than its party.
 * No field moves, saves are untouched. Off: ux0:data/warband/nopartypath. ph_canary: records shortened,
 * the free part filled with a pattern and checked instead of used.
 */
#include <kubridge.h>
#include <psp2/kernel/clib.h>
#include <stdint.h>
#include <string.h>

#include <so_util/so_util.h>
#include "mappath.h"

extern so_module so_mod;
int port_flag(const char *name);
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);
void warband_ph_on(int canary);
void warband_ph_want(int on);

#define PATH_K 128
#define P_FACES 0x318
#define P_GOAL 0x308    /* x, y the path was asked for */
#define P_TARGET 0x310  /* x, y walked to now */
#define P_LEN 0x531C
#define P_ACTIVE 0x532C
#define P_ASK 0x5334
#define P_CUT 0xD18     /* ours: first word behind the kept points */

typedef struct { float x, y, z, w; } vec4;
typedef int (*path_fn)(void *, int, int, int *, vec4 *, int *, void *, void *, void *, void *, void *);
typedef void (*party_fn)(uint8_t *);
static path_fn path_orig;
static party_fn walk_orig;
static void (*chunk_orig)(void *);
static int t_face[1024];
static vec4 t_point[1024];
static unsigned n_path, n_cut, n_sum, n_max, n_engine; /* n_engine: searches left to the engine */
static int map_ok;
#ifndef WARBAND_RELEASE
static int map_check;
static unsigned n_check;
#endif
static void (*map_orig)(void *);
static void map_hook(void *game) { /* Game::init_map 0x30d7e0: the map's faces get their costs */
    mappath_forget();
    map_orig(game);
    mappath_forget();
}
#ifndef WARBAND_RELEASE
#include <psp2/kernel/processmgr.h>
static unsigned t_us, t_pops, t_max, t_lines;
void partypath_times(unsigned *us, unsigned *pops, unsigned *most, unsigned *engine, unsigned *checked) { /* since the last call */
    *us = t_us, *pops = t_pops, *most = t_max, *engine = n_engine, *checked = n_check;
    t_us = t_pops = t_max = 0;
}
#endif

/* the map scene's tick (perfgame.c): the search's copy of the map takes 0.1 s to make. Made here it falls into the
 * first frame of the map, after a load or a battle, and not into the first steps of a ride. */
void partypath_warm(uintptr_t scene) {
    if (map_ok && !mappath_made())
        mappath_ready(*(uint32_t *)(scene + 0xb8)); /* the scene's manifold, as Party::compute_path takes it (0x1c27fc) */
}
static int path_hook(void *mf, int a, int b, int *face, vec4 *point, int *len, void *p5, void *p6, void *p7, void *p8,
                     void *p9) {
    uint8_t *party = (uint8_t *)face - P_FACES;
    *len = 0;
#ifndef WARBAND_RELEASE
    uint32_t t0 = sceKernelGetProcessTimeLow();
#endif
    int r = -1;
    if (map_ok && *(int *)p7 == 0 && *(int *)p8 == 0)
        r = mappath_find((uint32_t)(uintptr_t)mf, a, b, *(uint8_t *)p9, t_face, (float *)t_point, len, (int *)p5);
#ifndef WARBAND_RELEASE
    if (r >= 0 && map_check) { /* test builds: the engine's search must find the same */
        static int c_face[1024], c_len, c_steps, tell;
        static vec4 c_point[1024];
        n_check++;
        int q = path_orig(mf, a, b, c_face, c_point, &c_len, &c_steps, p6, p7, p8, p9);
        if ((q != r || c_len != *len || memcmp(c_face, t_face, (size_t)c_len * 4) || memcmp(c_point, t_point, (size_t)c_len * 16)) && tell++ < 20)
            sceClibPrintf("[path] DIFFERENT: %d -> %d, engine %d length %d steps %d, here %d %d %d\n", a, b, q, c_len, c_steps, r, *len, *(int *)p5);
    }
#endif
    if (r < 0) {
        n_engine++;
        r = path_orig(mf, a, b, t_face, t_point, len, p5, p6, p7, p8, p9);
    }
    int n = *len;
#ifndef WARBAND_RELEASE
    t0 = sceKernelGetProcessTimeLow() - t0;
    t_us += t0;
    t_pops += (unsigned)*(int *)p5;
    if (t0 > t_max)
        t_max = t0;
    if (t0 > 5000 && t_lines < 400) {
        t_lines++;
        const float *pos = (const float *)(party + 0x130);
        sceClibPrintf("[path] party %d at %d,%d flags %08x: face %d -> %d, %d steps looked at, path %d, r %d, %u us%s\n", *(int *)(party + 8),
                      (int)pos[0], (int)pos[1], *(unsigned *)(party + 0x230), a, b, *(int *)p5, n, r, t0, *(uint8_t *)p9 ? ", player" : "");
    }
#endif
    (void)point;
    n_path++;
    if (n > 0) {
        n_sum += (unsigned)n;
        if ((unsigned)n > n_max)
            n_max = (unsigned)n;
    }
    int cut = n > PATH_K;
    if (cut) {
        n_cut++;
        *len = n = PATH_K;
    }
    if (n > 0) {
        memcpy(face, t_face, (size_t)n * sizeof(int));
        memcpy(face + PATH_K, t_point, (size_t)n * sizeof(vec4));
    }
    *(uint32_t *)(party + P_CUT) = cut ? 0x43555421u : 0;
    return r;
}

static void walk_hook(uint8_t *party) {
    int was = *(int *)(party + P_ACTIVE);
    walk_orig(party);
    if (was && !*(int *)(party + P_ACTIVE) && *(uint32_t *)(party + P_CUT) == 0x43555421u) {
        *(uint32_t *)(party + P_CUT) = 0;
        memcpy(party + P_TARGET, party + P_GOAL, 8);
        *(int *)(party + P_ASK) = 1;
    }
}

/* rglHash_vector<Party>::add_new_chunk: its new[] is a chunk of records (warband.c alloc_impl) */
static void chunk_hook(void *v) {
    warband_ph_want(1);
    chunk_orig(v);
    warband_ph_want(0);
}

void partypath_stats(unsigned *paths, unsigned *mean, unsigned *longest, unsigned *cut) {
    *paths = n_path;
    *mean = n_path ? n_sum / n_path : 0;
    *longest = n_max;
    *cut = n_cut;
}

void partypath_patch(void) {
    if (port_flag("nopartypath")) {
        sceClibPrintf("[party] full records (nopartypath)\n");
        return;
    }
    uintptr_t tb = so_mod.text_base;
    /* movw rX, #0x1318 / #0x131c / #0x1328 -> #0x518 / #0x51c / #0x528 */
    static const struct { uint32_t off, was, now; } w[] = {
        { 0x1c7a14, 0xE3012318, 0xE3002518 }, { 0x1c7a18, 0xE301331C, 0xE300351C }, { 0x1c7b10, 0xE3011318, 0xE3001518 },
        { 0x1c7b14, 0xE301231C, 0xE300251C }, { 0x1c89e8, 0xE301B328, 0xE300B528 },
    };
    static const uint32_t px[2] = { 0xE92D4FF0, 0xED2D8B10 }, wx[2] = { 0xE92D4FF0, 0xE24DD024 },
                          cx[2] = { 0xE92D4FF0, 0xED2D8B02 };
    uintptr_t pf = so_symbol(&so_mod, "_ZN11rglManifold18get_path_bwn_facesEiiPiP7rglVec3RiS3_RKfRKiS7_RKb");
    uintptr_t wf = so_symbol(&so_mod, "_ZN5Party15process_ai_pathEv");
    uintptr_t cf = so_symbol(&so_mod, "_ZN14rglHash_vectorI5PartyE13add_new_chunkEv");
    int ok = pf && wf && cf && !memcmp((void *)pf, px, 8) && !memcmp((void *)wf, wx, 8) && !memcmp((void *)cf, cx, 8);
    for (unsigned i = 0; i < sizeof(w) / sizeof(w[0]); i++)
        ok = ok && *(const uint32_t *)(tb + w[i].off) == w[i].was;
    if (!ok) {
        sceClibPrintf("[party] full records (site mismatch)\n");
        return;
    }
    /* all or nothing: the path writer first, nothing else is changed when a trampoline is refused */
    path_orig = (path_fn)make_trampoline(pf, (uintptr_t)&path_hook, px);
    if (!path_orig) {
        sceClibPrintf("[party] full records (no trampoline)\n");
        return;
    }
    for (unsigned i = 0; i < sizeof(w) / sizeof(w[0]); i++) {
        kuKernelCpuUnrestrictedMemcpy((void *)(tb + w[i].off), &w[i].now, 4);
        kuKernelFlushCaches((void *)(tb + w[i].off), 4);
    }
    walk_orig = (party_fn)make_trampoline(wf, (uintptr_t)&walk_hook, wx);
    /* the search itself in C (mappath.c); it needs to know when a map is built */
    static const uint32_t ix[2] = { 0xE92D4FF0, 0xE24DD024 };
    if (!port_flag("nomappath"))
        map_orig = (void (*)(void *))make_trampoline(tb + 0x30d7e0, (uintptr_t)&map_hook, ix);
    map_ok = map_orig != NULL;
#ifndef WARBAND_RELEASE
    map_check = port_flag("mappathcheck");
#endif
    chunk_orig = (void (*)(void *))make_trampoline(cf, (uintptr_t)&chunk_hook, cx);
    if (chunk_orig)
        warband_ph_on(port_flag("ph_canary"));
    sceClibPrintf("[party] records keep %d path steps%s%s%s\n", PATH_K, walk_orig ? "" : ", NO WALK HOOK",
                  chunk_orig ? "" : ", chunks not used", map_ok ? ", ways searched in C" : "");
}
