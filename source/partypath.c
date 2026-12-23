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
static unsigned n_path, n_cut, n_sum, n_max;

static int path_hook(void *mf, int a, int b, int *face, vec4 *point, int *len, void *p5, void *p6, void *p7, void *p8,
                     void *p9) {
    uint8_t *party = (uint8_t *)face - P_FACES;
    *len = 0;
    int r = path_orig(mf, a, b, t_face, t_point, len, p5, p6, p7, p8, p9);
    int n = *len;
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
    chunk_orig = (void (*)(void *))make_trampoline(cf, (uintptr_t)&chunk_hook, cx);
    if (chunk_orig)
        warband_ph_on(port_flag("ph_canary"));
    sceClibPrintf("[party] records keep %d path steps%s%s\n", PATH_K, walk_orig ? "" : ", NO WALK HOOK",
                  chunk_orig ? "" : ", chunks not used");
}
