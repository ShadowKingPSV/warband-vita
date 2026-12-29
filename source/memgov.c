/*
 * memgov.c - memory governor around mission setup.
 *
 * Measured on the device, castle_24 siege: setup needed ~65 MB while ~73 MB was left after 15 minutes of play, with
 * fragmentation on top; the game died at the end of setup. Here, at every mission setup:
 *
 *   G1 (Mission::clear_all inside setup_battle_scene, warband.c): the old scene is freed and the new
 *   one not built yet. Steps, each logged with what it freed:
 *     music  the music sample of slot 0 is released (patch.c port_music_release: 0.7-6.8 MB of FMOD
 *            data in the CDRAM spill); the engine starts the track of the new situation by itself.
 *            Off: nogov_music.
 *     lazy   meshes reloaded from meshcache.bin during earlier missions, and needed only inside
 *            missions, are emptied again (lazymesh_reevict: no card write, the data is still in
 *            the cache). The GL thread is first kept out of rglRenderer::render_all (perfgame2.c
 *            gate) and queued mesh merges are drained (perfgame3.c). Off: nogov_lazy.
 *   Terrain (Terrain_generator::set_key, called once by setup_battle_scene after the scene objects
 *   are loaded): the terrain key gives the grid (size x/y in word 3, polygon size 2 + the low two bits of
 *   word 5: castle_24 458x456 m / 3 m = 153 x 153 vertices). A predicted setup need (scene class base +
 *   2.03 KB per vertex, fitted to device runs of the castle_31 and castle_24 sieges) is set against the
 *   headroom: "[gov] terrain ..." line, "big scene" when the grid is over 15000 vertices or the
 *   predicted end headroom is under 12 MB.
 *   Manifold (rglManifold::recompute 0xe34fc, every caller): the edges vector (+0x18 begin, +0x1c end,
 *   +0x20 capacity, 36 B per edge) grew by doubling from empty: 2304 -> 4608 -> 9216 KB at castle_24,
 *   old and new buffer live together at each step (13.8 MB peak). recompute adds at most one edge per
 *   face corner (one emplace site, 0xe375c), so the capacity is set once to end + sum of the face
 *   corner counts (faces +0xc/+0x10, 136 B each, count at +0). Same edges, same order. Off: nogov_edges.
 *   Setup done: "[gov] done ..." with the predicted and the actual need and OK/LOW
 *   (OK: newlib free >= 8 MB and the spill not full).
 *
 * Headroom = newlib free (mallinfo) + reserve chunks held + spill PHYCONT free + spill CDRAM free
 * (+ multiplayer_data tier free).
 * Everything off: ux0:data/warband/nogov (lines and hooks too).
 *
 * Second stage (castle_24 siege with the steps above: setup LOW, then out of memory 3 minutes into the battle in
 * rglStable_vector<Agent>::add_free_ids, a 379 KB new[] for 16 reinforcement agents, with newlib
 * 1.1 MB free and fragmented, the spill full and vitaGL below its 4 MB emergency keep):
 *  - multiplayer_data tier (warband.c): +15 MB cached spill for requests up to 48 KB, canaries checked
 *    at G1, setup done, map and every 600 frames. nogov_mpbss off, gov_mpbcanary canary run only.
 *  - tableaus: in sieges, town sieges, town centres or with less than 48 MB headroom at G1, new
 *    tableau render targets keep the engine's /4 size (hiresgear.c 'tab' doubles it otherwise):
 *    nogov_tablow. Idle pooled tableau RT materials (created by Tableau_material, returned to
 *    rglResource_manager's pool by its garbage_collect) are deleted after G1 and after a relief by
 *    the GL thread at the start of its next render_all (review fix, memgov_tab_free_gl): nogov_tabfree.
 *  - relief (memgov_frame, end of a game frame, every 32 frames or right after a failed request):
 *    low = headroom under 12 MB (or newlib under 3 MB with under 2 MB spill), critical = under 5 MB
 *    or a failed request. low: tableaus low-res, idle tableau RTs deleted, lazy meshes reloaded in
 *    this mission and not seen by the renderer for 2 epochs (~10 s) emptied again (nogov_lazymis;
 *    stops for the mission when half of it comes back within 30 s); critical also drops the music
 *    track and holds new tracks until 20 s after the pressure ends (nogov_musichold). Every 15 s at
 *    most, 2 s after a failed request. nogov_relief turns the relief off.
 *  - rescue (warband.c): a request about to fail takes back a reserve chunk, waits for the relief
 *    (other threads), then the emergency tier down to a 1 MB keep: nogov_rescue. memgov_frame
 *    re-arms one 4 MB rescue chunk in spill mode when newlib has room again.
 *  - terrain (off: nogov_terrain): a siege or town scene over 15000 grid vertices whose predicted
 *    end headroom is under 10 MB gets the next polygon size (castle_24 3 -> 4 m: 153x153 -> 115x115).
 *    Visible change (terrain shape), so off unless the file is there; the line says what it would do.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <kubridge.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <so_util/so_util.h>
#include "texswap.h"
#include "meshlod.h"
#include "mappath.h"
#include "bootcuts.h"
#include "obbio.h"
const char *port_module(void);
int port_module_is_native(void);
#include "ptick.h"
#include "memgov.h"
#include "hitch.h"
#include "loadprof.h"
#include "mapents.h"
#include "scnsurf.h"
#include <vitaGL.h>     /* vglMemFree */

extern so_module so_mod;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);
void sl_begin(void); /* setupsites.c */
void sl_end(void);
void *new_warband(unsigned size);
void free_warband(void *p);
void pg3_m2m_barrier(void);
const char *vis_mission_site_id(const void *mission, int *idx); /* visitors.c */

volatile int memgov_in_mission;
static int gov_on, gov_music_on, gov_lazy_on, gov_edges_on;
static int gov_tablow_on, gov_tabfree_on, gov_relief_on, gov_lazymis_on, gov_musichold_on, gov_terrain_on;
static int gov_g2_on, gov_maprelief_on; /* G2, map relief */
extern volatile int port_in_setup;
static void tab_mission_start(const char *scene_class, size_t head);
/* graphics memory (c87.c) */
extern int c87_glfree_on, c87_tablow_on;
int c87_glfree(const char *where, uint32_t keep_since, uint32_t want, char *out, unsigned cap);
extern volatile uint32_t c87_gf_pend_bytes; /* c87.c: released, deleted at the next render_all */
uint32_t gl_mt_pend_bytes(void);            /* gl_mt.c: dead meshes' buffers, back after the next swaps */
/* vitaGL pool free as it will be at the first frame: free now + B's list + the deferred
 * deletes (the old scene's buffers at G1: no frame is presented during setup) */
void warband_ph_log(const char *where);
static size_t c87_vgl_free_soon(size_t *now, size_t *soon_extra) {
    size_t vf = vglMemFree(VGL_MEM_RAM) + vglMemFree(VGL_MEM_VRAM) + vglMemFree(VGL_MEM_PHYCONT);
    size_t x = (size_t)c87_gf_pend_bytes + gl_mt_pend_bytes();
    if (now)
        *now = vf;
    if (soon_extra)
        *soon_extra = x;
    return vf + x;
}
extern uint32_t vgl_framecount;
static uint32_t c87_left_frame;
static int gl_gate_close(unsigned max_ms, unsigned *waited_ms);
static void gl_gate_open(void);
static void glbuf_line(const char *where);
static const char *classify_name(const char *s);

/* per setup (game thread) */
static void *g_mission;
const uint8_t *memgov_mission(void) { return g_mission; }
extern volatile int warband_mpb_hot; /* warband.c */
static int g_done_g1, g_terrain_seen, g_verts, g_big;
static size_t g_head_begin, g_head_g1, g_need_pred;
static int g_big_cls; /* siege, town siege or town centre */
/* thresholds: keep reloaded meshes at G1, keep far LOD meshes, lazy prefetch */
static int gov_g1keep_on = 1;
#define G1KEEP_HEAD   (96u << 20)
#define G1KEEP_NFREE  (48u << 20)
#define G1KEEP_RES_KB (10u * 1024)
#define LODKEEP_HEAD  (96u << 20) /* was 48 MB */
#define PF_NFREE_MIN  (64u << 20)
#define PF_CAP_SMALL  (6u << 20)
#define PF_CAP_BIG    (4u << 20)
#define PF_END_KEEP_KB (24 * 1024)
#define PF_END_KEEP_BIG_KB (48 * 1024) /* sieges, town sieges, town centres */
#define SHADE_NFREE   (16u << 20)      /* setup done below this: bases of shaded copies re-evicted */
static unsigned g_music_kb, g_lazy_kb;
static char g_scene[40];
static unsigned g_edges_kb_saved;
static SceInt64 g_t0;

#define KB(x) ((unsigned)((x) >> 10))

static void head_now(gov_head_t *h) {
    warband_mem_head(h);
}

/* A new music track inside a mission (patch.c start_track_hook): a track is one compressed sample of
 * 0.7-6.8 MB (most about 3 MB), loaded whole. Late in a session a town centre had no room for it: the
 * 2.8 MB request failed in every tier and only the emergency path served it. It starts when one tier
 * has room for 3.5 MB (CDRAM or PHYCONT spill, or newlib above its 4 MB floor); otherwise the start is
 * skipped and the engine's check_music asks again later (silence until then). Off: nomusicroom. */
int memgov_music_room(void) {
    static int on = -1;
    if (on < 0)
        on = !port_flag("nomusicroom");
    if (!on || !gov_on || !memgov_in_mission)
        return 1;
    gov_head_t h;
    head_now(&h);
    const size_t need = 3584u << 10;
    return h.cd_free >= need || h.phy_free >= need || h.nfree >= need + (4u << 20);
}

static void scene_id(void *mission, char *out, unsigned cap) {
    int idx = -1;
    const char *id = vis_mission_site_id(mission, &idx);
    unsigned k = 0;
    for (; id && k + 1 < cap && id[k] > ' ' && id[k] < 127; k++)
        out[k] = id[k];
    if (!k)
        k = (unsigned)sceClibSnprintf(out, cap, "site %d", idx);
    out[k] = 0;
}

/* ---- tableau RT pool (rgl_rm +0x464/+0x468: every render target material; +0x94 in use,
 * +0x150 its texture, texture +0xb4/+0xb8 width/height, as rglResource_manager::
 * get_free_render_target_material 0x1f6a64 reads them). Only materials Tableau_material::
 * create_material_instance returned (hiresgear.c cmi_hook reports them) are ever deleted, and only
 * while idle in the pool; the shadow maps' and strategic entities' materials are left alone.
 * rglResource_manager::delete_render_target_material (0x1f6d6c) deletes the texture, unlinks the
 * material from the +0x470 owner list, the +0x4ac list and the +0x464 pool, and frees it. -------- */
#define TAB_SET 1024
static void *tab_set[TAB_SET];
static volatile int tab_set_lock;
static unsigned tab_set_drop;
static uint8_t *g_rm;
static void (*del_rt_mat)(void *rm, void *mat);

/* The engine's own delete_render_target_material calls (0x1f6d6c hooked in memgov_patch; nothing
 * in the port shows whether it makes any). A material it deletes must leave tab_set: the pointer
 * would stay, and another render target material allocated at the same address later (a shadow
 * map's: same size) would pass for an idle tableau RT in tab_pool_walk and be deleted under the
 * engine. No tab_set_lock here: the walk holds it across del_rt_mat and the caller's locks are
 * not known, so the slot is cleared with one compare-and-swap instead. The walk calls the
 * trampoline (del_rt_mat), not this hook. Off: nogov_tabhook. */
static unsigned tab_set_gone;
static void del_rt_hook(void *rm, void *mat) {
    if (mat)
        for (int i = 0; i < TAB_SET; i++)
            if (tab_set[i] == mat && __sync_bool_compare_and_swap(&tab_set[i], mat, NULL)) {
                if (++tab_set_gone <= 4 || (tab_set_gone & 63) == 0)
                    sceClibPrintf("[gov] the engine deleted a tracked tableau RT itself: forgotten (%u so far)\n",
                                  tab_set_gone);
                break;
            }
    del_rt_mat(rm, mat);
}

void memgov_tab_created(void *mat) {
    if (!mat || !del_rt_mat)
        return;
    while (__sync_lock_test_and_set(&tab_set_lock, 1))
        ;
    int fi = -1;
    for (int i = 0; i < TAB_SET; i++) {
        if (tab_set[i] == mat) {
            fi = -2;
            break;
        }
        if (!tab_set[i] && fi < 0)
            fi = i;
    }
    if (fi >= 0)
        tab_set[fi] = mat;
    else if (fi == -1)
        tab_set_drop++;
    __sync_lock_release(&tab_set_lock);
}

typedef struct {
    unsigned pooled, busy, busy_kb, idle, idle_kb, freed, freed_kb, ours;
} tabpool_t;

static unsigned rt_kb(const uint8_t *m) {
    const uint8_t *t = *(uint8_t *const *)(m + 0x150);
    if (!t || ((uintptr_t)t & 3))
        return 0;
    int w = *(const int *)(t + 0xb4), h = *(const int *)(t + 0xb8);
    return w > 0 && h > 0 && w <= 4096 && h <= 4096 ? (unsigned)(w * h * 4) >> 10 : 0;
}

/* The caller holds directx_cs (cs_try below), so the directx/GL thread is not in
 * directx_thread_step_inner (render_all, shadow map setup: the other users of the pool);
 * do_free only from memgov_tab_free_gl (GL thread, directx_cs + directx_buffer_cs held). */
static void tab_pool_walk(int do_free, tabpool_t *o) {
    memset(o, 0, sizeof(*o));
    if (!g_rm)
        return;
    while (__sync_lock_test_and_set(&tab_set_lock, 1))
        ;
    uint8_t **b = *(uint8_t ***)(g_rm + 0x464), **e = *(uint8_t ***)(g_rm + 0x468);
    if (((uintptr_t)b & 3) || e < b || e - b > 8192) {
        __sync_lock_release(&tab_set_lock);
        return;
    }
    for (int i = (int)(e - b) - 1; i >= 0; i--) {
        b = *(uint8_t ***)(g_rm + 0x464);
        e = *(uint8_t ***)(g_rm + 0x468);
        if (i >= e - b)
            continue;
        uint8_t *m = b[i];
        if (!m || ((uintptr_t)m & 3))
            continue;
        o->pooled++;
        unsigned kb = rt_kb(m);
        if (*(const int *)(m + 0x94)) {
            o->busy++;
            o->busy_kb += kb;
            continue;
        }
        o->idle++;
        o->idle_kb += kb;
        int k = -1;
        for (int j = 0; j < TAB_SET; j++)
            if (tab_set[j] == m) {
                k = j;
                break;
            }
        if (k < 0)
            continue;
        o->ours++;
        if (!do_free)
            continue;
        tab_set[k] = NULL;
        del_rt_mat(g_rm, m);
        o->freed++;
        o->freed_kb += kb;
    }
    __sync_lock_release(&tab_set_lock);
}

/* ---- where idle tableau RTs may be deleted (review fix) -------------------------------------------
 * A first version called delete_render_target_material from the game thread (G1, and the relief
 * in memgov_frame after Render3DEnvironment, with the GL gate closed). Three problems, from the
 * disassembly:
 *  - rglTexture::_delete_Imp (0x212cb4) calls glDeleteTextures / glDeleteRenderbuffers. From a thread
 *    other than the GL owner gl_mt.c drops those calls ("[gl_mt] drop"), so the GPU memory stayed
 *    allocated and its ids were lost: a vitaGL leak instead of a gain.
 *  - the inlined ~rglMaterial (0x1f6f04..0x1f6f98) does unlock(directx_buffer_cs), lock(directx_cs),
 *    lock(directx_buffer_cs), unlock(directx_cs): its caller must hold directx_buffer_cs. After
 *    Render3DEnvironment the game thread does not, so the relief would have left that recursive mutex
 *    held by the game thread (render_all's trylock then fails for 2 s every frame).
 *  - directx_thread (0x242bf8) holds directx_cs around directx_thread_step_inner, i.e. also while it
 *    is parked at the memgov gate in front of render_all. The relief closed that gate and then waited
 *    for directx_cs inside ~rglMaterial: a deadlock (frozen game) right after the frame was handed over.
 * Now the game thread only asks (memgov_tab_req); the GL thread deletes at the start of its next
 * outermost render_all (perfgame2.c ra_h, before the engine's own code), as the GL owner, holding
 * directx_cs and directx_buffer_cs twice (so the ~rglMaterial dance never releases it to another
 * thread while the pool slot pointer it computed earlier is still in use). Only trylock: when
 * another thread holds either one the request waits for the next frame, nothing blocks.
 * The engine's critical sections are { int count; pthread mutex (bionic); attr }; lock = mutex lock
 * then count - 1, unlock = count + 1 then mutex unlock (render_all, Render3DEnvironment). */
volatile int memgov_tab_req;            /* game thread: please delete idle tableau RTs */
static uint8_t *cs_dx, *cs_buf;         /* directx_cs, directx_buffer_cs */
static unsigned tab_gl_busy, tab_gl_runs, tab_gl_freed, tab_gl_freed_kb;
int pthread_mutex_trylock_soloader(void *mutex); /* reimpl/pthr.c (bionic wrapper) */
int pthread_mutex_unlock_soloader(void *mutex);
int gl_mt_is_owner(void);                        /* gl_mt.c */

static int cs_try(uint8_t *cs) {
    if (!cs || pthread_mutex_trylock_soloader(cs + 4))
        return 0;
    __sync_fetch_and_sub((volatile int *)cs, 1);
    return 1;
}
static void cs_leave(uint8_t *cs) {
    __sync_fetch_and_add((volatile int *)cs, 1);
    pthread_mutex_unlock_soloader(cs + 4);
}

/* Pool figures for a [gov] line (game thread). 0 if directx_cs was busy (nothing read). */
static int tab_pool_stats(tabpool_t *o) {
    memset(o, 0, sizeof(*o));
    if (!del_rt_mat || !cs_try(cs_dx))
        return 0;
    tab_pool_walk(0, o);
    cs_leave(cs_dx);
    return 1;
}

/* perfgame2.c ra_h: GL thread, outermost render_all, before the engine's code. */
void memgov_tab_free_gl(void) {
    if (!memgov_tab_req || !del_rt_mat || !gl_mt_is_owner())
        return;
    if (!cs_try(cs_dx)) {
        tab_gl_busy++;
        return;
    }
    if (!cs_try(cs_buf)) {
        cs_leave(cs_dx);
        tab_gl_busy++;
        return;
    }
    int second = cs_try(cs_buf); /* recursive and ours now: always succeeds */
    /* cleared before the walk, not after it: a request the game thread sets while the walk runs
     * (new idle RTs it has just counted) stays for the next render_all instead of being wiped */
    memgov_tab_req = 0;
    __sync_synchronize();
    tabpool_t tp;
    tab_pool_walk(1, &tp);
    if (second)
        cs_leave(cs_buf);
    cs_leave(cs_buf);
    cs_leave(cs_dx);
    tab_gl_runs++;
    tab_gl_freed += tp.freed;
    tab_gl_freed_kb += tp.freed_kb;
    if (tp.freed || tab_gl_runs <= 4)
        sceClibPrintf("[gov] tableau RTs deleted on the GL thread: pool %u RT (busy %u = %u KB, idle %u = %u KB), "
                      "deleted %u = %u KB; %u runs, %u KB in all, %u busy retries\n",
                      tp.pooled, tp.busy, tp.busy_kb, tp.idle, tp.idle_kb, tp.freed, tp.freed_kb, tab_gl_runs,
                      tab_gl_freed_kb, tab_gl_busy);
}

/* ---- relief state (game thread) ---- */
static SceInt64 g_relief_t, g_hold_t;
static int g_mis_lazy_off;
static uint32_t g_mis_evict_kb, g_mis_res_after;
static SceInt64 g_mis_evict_t;
static unsigned g_relief_n;

/* G2 state (game thread) */
static int g2_pending;
static unsigned g2_n;
static uint32_t g2_kb, g2_res_after;
static SceInt64 g2_t;
volatile uint32_t memgov_map_nfree_kb;

/* Render records. A frame's meshes go into pages of 256 records (526 KB each, kept for good); when a frame draws more
 * than any before, rglRenderer::add_mesh_to_render takes one more page and clears it without a look at the pointer.
 * In 1257 AD's London (14 pages in the first frames) that request came after the models had taken the memory: the
 * game crashed. A mesh for which there is no page is not drawn in that frame now.
 * Both threads go over all records several times a frame, and a page asked for in a battle came from memory the CPU
 * does not cache (CDRAM spill, vitaGL's pools): 660 draws in Gekokujo then cost 6 ms more to sort and 5 us more each.
 * So a scene with memory to spare gets its pages before its ground is built. */
#define REC_PAGE  0x83800u
#define REC_FIELD 4 /* 1024 draws: the crowded battles of Native */
#define REC_SIEGE 6
#define REC_AHEAD 8
#define REC_VEC   0xaf38 /* rglRenderer: pages (begin, end, capacity), +0xc page in use, +0x10 records in it */
void *new_warband(size_t size); /* warband.c */
void *warband_cached_block(size_t size); /* warband.c */
void *warband_phy_block(unsigned size); /* warband.c */
void farcull_scene(unsigned props); /* farcull.c */
static void (*add_mesh)(uint8_t *rend, uint8_t *ctx, uint8_t *mesh);
static void *rec_ahead[REC_AHEAD];
static int rec_n, rec_slow;  /* pages set aside; the first ones that are not cached */
static int rec_given = 1;    /* pages the engine has: one from its constructor */
static uint32_t rec_fail_fr, rec_lost;
/* one page more set aside; any 0: cached memory or none */
static int rec_more(int any) {
    if (rec_n >= REC_AHEAD)
        return 0;
    void *p = warband_cached_block(REC_PAGE);
    int slow = !p;
    if (slow && any && !(p = warband_phy_block(REC_PAGE)))
        p = new_warband(REC_PAGE);
    if (!p)
        return 0;
    if (slow) {
        memmove(rec_ahead + 1, rec_ahead, (size_t)rec_n * sizeof(rec_ahead[0]));
        rec_ahead[0] = p;
        rec_slow++;
    } else
        rec_ahead[rec_n] = p;
    rec_n++;
    sceClibPrintf("[gov] page of render records at %p%s\n", p, slow ? ", not cached" : "");
    return 1;
}
static void *rec_take(void) {
    rec_slow -= rec_n == rec_slow;
    return rec_ahead[--rec_n];
}
static void *rec_page_c(uint32_t size) {
    if (size != REC_PAGE)
        return new_warband(size);
    if (!rec_n && !rec_more(1))
        return NULL;
    rec_given++;
    return rec_take();
}
static void add_mesh_c(uint8_t *rend, uint8_t *ctx, uint8_t *mesh) {
    const uint32_t *v = (const uint32_t *)(rend + REC_VEC);
    if (__builtin_expect(v[4] == 255, 0)) { /* this mesh gets the last record: the engine sees to the next page now */
        uint32_t pages = (v[1] - v[0]) / 4;
        if (v[3] + 1 >= pages && !rec_n && ((rec_lost && vgl_framecount - rec_fail_fr < 30) || !rec_more(1))) {
            if (!rec_lost++ || vgl_framecount - rec_fail_fr >= 30) {
                rec_fail_fr = vgl_framecount;
                sceClibPrintf("[gov] no memory for page %u of render records: the frame goes without its last "
                              "meshes (%u so far)\n", (unsigned)pages + 1, (unsigned)rec_lost);
            }
            return;
        }
    }
    add_mesh(rend, ctx, mesh);
}
static void rec_drop(void) {
    rec_slow = 0;
    while (rec_n)
        free_warband(rec_ahead[--rec_n]);
}
/* pages: the engine's included */
static void rec_reserve(int pages, int any) {
    int n0 = rec_n;
    while (rec_given + rec_n < pages && rec_more(any))
        ;
    if (rec_n > n0)
        sceClibPrintf("[gov] %d pages of render records set aside, the engine has %d\n", rec_n, rec_given);
}
static int rec_want, rec_any; /* the scene being set up */
static int gov_rec_on;
int shadowauto_may(const char *scene); /* shadowauto.c */
#define ROOMY_KB (32 * 1024) /* left after a scene's setup: it can have more than it needs */
/* rglStable_vector<Mission_object> at Mission + 0xc324: slots, pages of 16 (+0x14), 664 bytes each, +4 in use */
static unsigned scene_objects(const uint8_t *mission) {
    uint8_t *const *page = *(uint8_t *const *const *)(mission + 0xc338);
    unsigned n = 0;
    for (int i = 0, e = *(const int *)(mission + 0xc324); page && i < e; i++)
        n += *(const int *)(page[i >> 4] + (i & 15) * 664 + 4) != 0;
    return n;
}
static int rec_patch(void) {
    uintptr_t t = so_mod.text_base;
    add_mesh = (void *)(t + 0x1f08ac);
    return ptick_patch_call(0x1f0954, 0x352b90, (uintptr_t)&rec_page_c) &&      /* add_mesh_to_render, operator new */
           ptick_patch_call(0x1de25c, 0x1f08ac, (uintptr_t)&add_mesh_c) &&      /* rglMesh::render */
           ptick_patch_call(0x1ed484, 0x1f08ac, (uintptr_t)&add_mesh_c);        /* prepare_render_contexts */
}

void memgov_left_mission(const char *why) {
    warband_ph_log(why);
    int was_in = memgov_in_mission;
    if (was_in) {
        meshlod_left_mission();
        texswap_left();
    }
    memgov_in_mission = 0;
    lazymesh_stream(0);
    rec_drop();
    if (was_in)
        c87_left_frame = vgl_framecount; /* G2 keeps the buffers drawn from here on */
    if (!gov_on)
        return;
    /* G2: armed when a mission was really left; it runs after the early clear (warband.c). The
     * epoch moves on by 3 now, so the mission's seen stamps are too old for the recency bit and only
     * what the map/menu draws until then is kept. */
    if (was_in && gov_g2_on && gov_lazy_on) {
        g2_pending = 1;
        lazymesh_epoch_skip(3);
    } else if (was_in && c87_glfree_on)
        g2_pending = 1; /* the buffer release (B) also runs with nogov_g2 / nogov_lazy (memgov_g2's B-only branch) */
    /* the battle's idle tableau RTs go now (GL thread, next render_all), not only at the next
     * mission's G1: the world map after battles can be short of vitaGL memory. Only after a
     * mission, not at every Map_window::activate (town menus). */
    if (was_in && gov_tabfree_on) {
        tabpool_t tp;
        if (tab_pool_stats(&tp) && tp.ours) {
            memgov_tab_req = 1;
            sceClibPrintf("[gov] left mission (%s): pool %u RT (busy %u = %u KB, idle %u = %u KB), %u idle tableau RT "
                          "to delete on the GL thread\n",
                          why, tp.pooled, tp.busy, tp.busy_kb, tp.idle, tp.idle_kb, tp.ours);
        }
    }
    if (gov_tab_low)
        sceClibPrintf("[gov] tableau low-res off (%s)\n", why);
    gov_tab_low = 0;
    if (gov_music_hold)
        sceClibPrintf("[gov] music hold off (%s)\n", why);
    gov_music_hold = 0;
    g_mis_lazy_off = 0;
    g_mis_evict_kb = 0;
    warband_mpb_check(why);
}

/* build_terrain takes 2 m + the low two bits of key word 5. Jerusalem in 1257 AD (791 m, 115000 collision faces) does not
 * fit with 5 m, so a scene the cap below gives more has four bits read. Not for the others: the next two bits are the
 * scene's "no grass" (add_flora 0x11be74). Such a coarse scene has none either then. */
static unsigned poly_max = 5;
static const uint32_t poly_ldr[2] = { 0xE5906010, 0xE5906020 }; /* ldr r6, [r0, #16], #32: _rgl_two_to_the_power_table */
static void poly_bits4(int want) {
    static int now;
    if (want == now || poly_max <= 5)
        return;
    uint32_t *at = (uint32_t *)(so_mod.text_base + 0xddd2c);
    kuKernelCpuUnrestrictedMemcpy(at, &poly_ldr[want], 4);
    kuKernelFlushCaches(at, 4);
    now = want;
}

void memgov_setup_begin(void *mission) {
    memgov_in_mission = 1; /* reloads from here on belong to missions */
    lazymesh_stream(0);
    g_mission = mission;
    mapents_forget();
    g_done_g1 = g_terrain_seen = g_verts = g_big = g_big_cls = 0;
    warband_mpb_hot = 0;
    g_need_pred = 0;
    g_music_kb = g_lazy_kb = g_edges_kb_saved = 0;
    g_scene[0] = 0;
    rec_want = rec_any = 0;
    rec_drop();
    poly_bits4(0);
    char name[sizeof(g_scene)];
    scene_id(mission, name, sizeof(name));
    scnsurf_begin(mission, shadowauto_may(name));
    g_t0 = sceKernelGetProcessTimeWide();
    ptick_gqidx_release(); /* map quad index (up to ~0.8 MB) not needed in the battle */
    mappath_drop();        /* the way search's copy of the map (1.6 MB): made again at the first search on the map */
    void enginefix_counts(const char *where);
    enginefix_counts("mission setup start");
    if (!gov_on)
        return;
    gov_head_t h;
    head_now(&h);
    g_head_begin = gov_head_bytes(&h);
}

/* ---- G1 ------------------------------------------------------------------------------------ */

/* render_all begins with a wait of up to 2 s for a lock that this thread holds during a scene's setup (0x1ec6c0), and
 * the gate counts that as busy: 200 ms were not enough in Antioch (1257 AD), its models stayed in memory and there was
 * none for the buffers of its houses. */
#define GATE_SETUP_MS 3000
/* Keeps the GL thread out of render_all; 0 if it did not leave within max_ms (then no hold). */
static int gl_gate_close(unsigned max_ms, unsigned *waited_ms) {
    *waited_ms = 0;
    if (!gov_gl_hooked)
        return 0;
    gov_gl_hold = 1;
    __sync_synchronize();
    uint32_t t0 = sceKernelGetProcessTimeLow();
    while (gov_gl_in) {
        if (sceKernelGetProcessTimeLow() - t0 > max_ms * 1000u) {
            gov_gl_hold = 0;
            __sync_synchronize();
            *waited_ms = max_ms;
            return 0;
        }
        sceKernelDelayThread(500);
    }
    *waited_ms = (sceKernelGetProcessTimeLow() - t0) / 1000;
    return 1;
}

static void gl_gate_open(void) {
    __sync_synchronize();
    gov_gl_hold = 0;
}

/* c87.c c87_glfree (B): resource mesh buffers not drawn since keep_since are released. Needs the
 * GL thread out of render_all (gate) and no queued merge; gate_held: the caller holds the gate. */
#define C87_GLFREE_BELOW (20u << 20) /* a fresh session's map has ~23 MB: no work while there is room */
/* at G1 only the oldest idle buffers go, until the pools (with what comes back at the first
 * frame) reach this; the newer ones stay warm for the coming scene (fewer re-uploads in its first frames) */
#define C87_G1_TARGET (22u << 20)
static void c87_free_gated(const char *where, uint32_t keep_since, int gate_held, int g1) {
    if (!gov_on || !c87_glfree_on)
        return;
    size_t vf, extra, soon = c87_vgl_free_soon(&vf, &extra);
    if (soon >= C87_GLFREE_BELOW) {
        sceClibPrintf("[gov] c87 glfree %s: not needed (vgl free %u KB + %u KB coming back >= %u KB)\n", where,
                      KB(vf), KB(extra), KB(C87_GLFREE_BELOW));
        return;
    }
    uint32_t want = g1 ? (uint32_t)(C87_G1_TARGET - soon) : 0;
    char b[640];
    unsigned waited = 0;
    int closed = 0;
    if (!gate_held) {
        pg3_m2m_barrier();
        closed = gl_gate_close(400, &waited);
        if (!closed) {
            sceClibPrintf("[gov] c87 glfree %s: skipped (GL thread %s after %u ms)\n", where,
                          gov_gl_hooked ? "busy" : "gate not hooked", waited);
            return;
        }
    }
    c87_glfree(where, keep_since, want, b, sizeof(b));
    if (closed)
        gl_gate_open();
    sceClibPrintf("[gov] c87 glfree %s (vgl free before %u KB, %u KB coming back from deferred deletes)\n", b,
                  KB(vf), KB(extra));
}

void memgov_g1(void *mission) {
    if (!gov_on || g_done_g1)
        return;
    g_done_g1 = 1;
    g2_pending = 0; /* a G2 the early clear never ran (setup came first) is G1's work now */
    uint32_t t0 = sceKernelGetProcessTimeLow();
    gov_head_t h0, h1, h2;
    head_now(&h0);
    scene_id(mission, g_scene, sizeof(g_scene));

    /* music */
    char mus[64] = "off (nogov_music)";
    if (gov_music_on) {
        int tr = port_music_release();
        head_now(&h1);
        if (tr >= 0) {
            g_music_kb = h0.fmod > h1.fmod ? KB(h0.fmod - h1.fmod) : 0;
            sceClibSnprintf(mus, sizeof(mus), "track %d released, fmod -%u KB", tr, g_music_kb);
        } else
            sceClibSnprintf(mus, sizeof(mus), "none playing");
    } else
        h1 = h0;

    /* lazy re-eviction (idle tableau RTs are only counted here; the GL thread deletes them,
     * memgov_tab_free_gl) */
    char lz[384] = "off (nogov_lazy)";
    char tb[128] = "off (nogov_tabfree)";
    tabpool_t tp;
    memset(&tp, 0, sizeof(tp));
    /* The re-eviction only where the coming scene needs the room. A field, village, interior
     * or meeting scene with plenty of headroom keeps the meshes reloaded by earlier missions (they
     * mostly come straight back: measured 2.8-3.3 MB and 0.5-0.8 s in consecutive missions), as
     * long as they stay under G1KEEP_RES_KB; sieges, town sieges and town centres always re-evict.
     * When re-evicting, far LOD meshes (.lod3/.lod4, all of them 1957 KB, after one battle
     * ~0.3-0.5 MB) stay resident unless the headroom is under LODKEEP_HEAD. Off: nog1keep, nolodkeep.
     * Not for sieges, town sieges and town centres (device session: castle_2 after two field
     * battles kept 112 far LOD meshes, 426 KB), and only with head >= 96 MB (was 48 MB). */
    const char *cls = classify_name(g_scene);
    int big_cls = !strcmp(cls, "siege") || !strcmp(cls, "town siege") || !strcmp(cls, "town centre");
    size_t head1 = gov_head_bytes(&h1);
    if (gov_lazy_on) {
        unsigned waited = 0;
        uint32_t res0 = lazymesh_resident_kb();
        int keep_all = gov_g1keep_on && !big_cls && head1 >= G1KEEP_HEAD && h1.nfree >= G1KEEP_NFREE &&
                       res0 <= G1KEEP_RES_KB;
        int flags = lazymesh_lodkeep_on() && !big_cls && head1 >= LODKEEP_HEAD ? LZ_REEVICT_KEEP_LOD : 0;
        if (keep_all) {
            sceClibSnprintf(lz, sizeof(lz),
                            "kept (C48: %s scene, head %u KB, nfree %u KB, resident reloaded %u KB <= %u KB)", cls,
                            KB(head1), KB(h1.nfree), res0, (unsigned)G1KEEP_RES_KB);
        } else if ((pg3_m2m_barrier(), gl_gate_close(400, &waited))) {
            lazy_reevict_t o;
            lazymesh_reevict(&o, flags);
            gl_gate_open();
            g_lazy_kb = o.kb;
            sceClibSnprintf(lz, sizeof(lz),
                            "%u meshes %u KB (far LOD %u, %u far LOD kept%s; gamma %u = %u KB) in %u ms; kept: %u "
                            "changed (%u KB: size %u, after gamma %u), %u used outside missions, %u not owners; "
                            "resident reloaded %u -> %u KB; GL wait %u ms",
                            o.n, o.kb, o.lod_n, o.lod_kept,
                            flags ? "" : big_cls ? ", siege/town" : ", low head or nolodkeep", o.gamma_n, o.gamma_kb,
                            o.hash_ms, o.changed, o.ch_kb, o.ch_size, o.ch_gamma, o.map_used, o.not_owner, res0,
                            lazymesh_resident_kb(), waited);
        } else
            sceClibSnprintf(lz, sizeof(lz), "skipped (GL thread %s after %u ms), resident reloaded %u KB",
                            gov_gl_hooked ? "busy" : "gate not hooked", waited, res0);
    }
    { /* the names on the map */
        unsigned waited = 0, n = 0, kb = 0;
        if ((pg3_m2m_barrier(), gl_gate_close(400, &waited))) {
            kb = ptick_labels_release(&n);
            gl_gate_open();
        }
        if (n || waited >= 400)
            sceClibPrintf("[gov] names on the map: %u given back, %u KB (GL wait %u ms)\n", n, kb, waited);
    }
    /* idle mesh buffers (old scene cleared); before the prefetch job starts loading meshes */
    c87_free_gated("G1", vgl_framecount - 64, 0, 1);
    if (gov_tabfree_on) {
        if (tab_pool_stats(&tp)) {
            if (tp.ours)
                memgov_tab_req = 1;
            sceClibSnprintf(tb, sizeof(tb), "pool %u RT (busy %u = %u KB, idle %u = %u KB), %u idle tableau RT %s",
                            tp.pooled, tp.busy, tp.busy_kb, tp.idle, tp.idle_kb, tp.ours,
                            tp.ours ? "to delete on the GL thread" : "");
        } else
            sceClibSnprintf(tb, sizeof(tb), "pool not read (directx_cs busy)");
    }
    head_now(&h2);
    g_head_g1 = gov_head_bytes(&h2);
    /* the lazy prefetch job; sieges and towns get their budget at set_key */
    {
        int site = -1;
        vis_mission_site_id(mission, &site);
        g_big_cls = big_cls;
        uint32_t budget = !big_cls && h2.nfree >= PF_NFREE_MIN ? PF_CAP_SMALL : 0;
        lazymesh_pf_start(site, budget);
    }
    uint32_t us = sceKernelGetProcessTimeLow() - t0;
    hz_us[HZ_GOV] += us;
    hz_n[HZ_GOV]++;
    size_t a = gov_head_bytes(&h0), b = g_head_g1;
#ifdef PERF_BUILD
    sl_begin();
#endif
    sceClibPrintf("[gov] G1 %s: head %u KB (nfree %u, rsv %u, spill phy %u cdram %u mpbss %u free; vgl phy %u) | "
                  "music: %s | lazy: %s | tableau: %s | head -> %u KB (%+d KB) in %u ms\n",
                  g_scene, KB(a), KB(h0.nfree), KB(h0.rsv), KB(h0.phy_free), KB(h0.cd_free), KB(h0.mpb_free),
                  KB(h0.vgl_phy), mus, lz, tb, KB(b), (int)((long)b - (long)a) / 1024, us / 1000);
    tab_mission_start(classify_name(g_scene), b);
    warband_mpb_check("G1");
    glbuf_line("G1"); /* measurement */
}

/* ---- measurement: GPU buffers of the lazy tables' meshes (nothing freed) --------------------------- */
static void glbuf_line(const char *where) {
    lz_glbuf_t g;
    lazymesh_glbuf_stats(&g, 900); /* ~30 s at 30 fps */
    sceClibPrintf("[gov] glbuf %s: %u lazy-table meshes hold %u VB/IB = %u KB (vbo size); on reloaded meshes idle > "
                  "900 frames %u = %u KB; on evicted meshes %u = %u KB (measurement only, nothing freed)\n",
                  where, g.meshes, g.n, g.bytes >> 10, g.idle_n, g.idle_bytes >> 10, g.ev_n, g.ev_bytes >> 10);
}

/* ---- G2: lazy re-eviction on the world map / main menu after a mission -----------------------------
 * Meshes reloaded inside a mission stayed resident until the next G1 (5-9 MB per mission on the
 * map: a town fight +5.0 MB lazy, a Custom Battle then the map +10.2 MB). Here, right
 * after the early clear freed the old scene (warband.c, 30 map/menu frames after activate), the
 * same body as G1: m2m barrier, GL gate, lazymesh_reevict. Kept: meshes needed outside a mission
 * (map_used), and with the recency bit every mesh drawn since the mission was left (the epoch moved on
 * by 3 at memgov_left_mission, so the mission's own stamps are old), far LOD meshes when the headroom
 * is >= 96 MB (as G1). Every reader reloads through the lazymesh hooks, as after G1. Only when a mission
 * was really left (memgov_left_mission's was_in). Off: nogov_g2. */
void memgov_g2(const char *where) {
    if (!gov_on || !g2_pending)
        return;
    g2_pending = 0;
    if (port_in_setup)
        return;
    if (!gov_g2_on || !gov_lazy_on) {
        c87_free_gated(where, c87_left_frame, 0, 0); /* B runs without the lazy part too */
        return;
    }
    uint32_t t0 = sceKernelGetProcessTimeLow();
    gov_head_t h0, h1;
    head_now(&h0);
    size_t head0 = gov_head_bytes(&h0);
    uint32_t res0 = lazymesh_resident_kb();
    int flags = 1 | (lazymesh_lodkeep_on() && head0 >= LODKEEP_HEAD ? LZ_REEVICT_KEEP_LOD : 0);
    unsigned waited = 0;
    char lz[320];
    lazy_reevict_t o;
    memset(&o, 0, sizeof(o));
    if ((pg3_m2m_barrier(), gl_gate_close(400, &waited))) {
        lazymesh_reevict(&o, flags);
        c87_free_gated(where, c87_left_frame, 1, 0); /* B: buffers not drawn since the mission was left */
        gl_gate_open();
        sceClibSnprintf(lz, sizeof(lz),
                        "lazy %u meshes %u KB (far LOD %u, gamma %u = %u KB) in %u ms; kept: map_used %u, drawn since "
                        "the mission %u, changed %u (%u KB), far LOD %u%s, not owners %u; resident %u -> %u KB; GL wait "
                        "%u ms",
                        o.n, o.kb, o.lod_n, o.gamma_n, o.gamma_kb, o.hash_ms, o.map_used, o.visible, o.changed,
                        o.ch_kb, o.lod_kept, flags & LZ_REEVICT_KEEP_LOD ? "" : " (low head or nolodkeep)",
                        o.not_owner, res0, lazymesh_resident_kb(), waited);
    } else
        sceClibSnprintf(lz, sizeof(lz), "skipped (GL thread %s after %u ms), resident %u KB",
                        gov_gl_hooked ? "busy" : "gate not hooked", waited, res0);
    head_now(&h1);
    size_t head1 = gov_head_bytes(&h1);
    g2_n++;
    g2_kb = o.kb;
    g2_res_after = lazymesh_resident_kb();
    g2_t = sceKernelGetProcessTimeWide();
    uint32_t us = sceKernelGetProcessTimeLow() - t0;
    hz_us[HZ_GOV] += us;
    hz_n[HZ_GOV]++;
    sceClibPrintf("[gov] G2 %s (%u): %s | head %u -> %u KB (%+d KB), nfree %u -> %u KB in %u ms\n", where, g2_n, lz,
                  KB(head0), KB(head1), (int)((long)head1 - (long)head0) / 1024, KB(h0.nfree), KB(h1.nfree),
                  us / 1000);
    glbuf_line(where);
}

/* ---- map relief: newlib low outside missions ---------------------------------------------------
 * memgov_frame's head counts ~30 MB of idle spill phy/mpbss, so the mission relief never fired
 * on the map even at nfree 4 MB (all parties shown with the Ctrl+T cheat). Outside missions, newlib free under 16 MB (every 32
 * frames, at most every 60 s): the G2 re-eviction with the recency bit (meshes drawn in the last 2
 * epochs stay), the idle tableau RT request, a glbuf line. The icon deform cap (perfgame3.c) reads
 * memgov_map_nfree_kb by itself (no new icon copies under 24 MB). Off: nogov_maprelief. */
#define MAPRELIEF_NFREE (16u << 20)
static SceInt64 g_maprelief_t;
static unsigned g_maprelief_n;
static void map_relief(const gov_head_t *h0) {
    uint32_t t0 = sceKernelGetProcessTimeLow();
    size_t head0 = gov_head_bytes(h0);
    uint32_t res0 = lazymesh_resident_kb();
    char lz[256] = "off (nogov_lazy)";
    if (gov_lazy_on) {
        unsigned waited = 0;
        lazy_reevict_t o;
        memset(&o, 0, sizeof(o));
        pg3_m2m_barrier();
        if (gl_gate_close(200, &waited)) {
            lazymesh_reevict(&o, 1);
            gl_gate_open();
            sceClibSnprintf(lz, sizeof(lz),
                            "%u meshes %u KB (gamma %u) in %u ms; kept: %u seen, %u map, %u changed, %u not owners; "
                            "resident %u -> %u KB",
                            o.n, o.kb, o.gamma_n, o.hash_ms, o.visible, o.map_used, o.changed, o.not_owner, res0,
                            lazymesh_resident_kb());
        } else
            sceClibSnprintf(lz, sizeof(lz), "skipped (GL thread busy %u ms)", waited);
    }
    if (gov_tabfree_on)
        memgov_tab_req = 1;
    gov_head_t h1;
    head_now(&h1);
    size_t head1 = gov_head_bytes(&h1);
    uint32_t us = sceKernelGetProcessTimeLow() - t0;
    hz_us[HZ_GOV] += us;
    hz_n[HZ_GOV]++;
    g_maprelief_n++;
    /* thrash check: what came back since the last G2 (no mission in between: G2 is per mission) */
    long back = g2_t ? (long)res0 - (long)g2_res_after : 0;
    sceClibPrintf("[gov] map relief %u: nfree %u KB < %u KB | lazy: %s | tableau: %s | since the last G2 (%u KB "
                  "re-evicted %u s ago): %+ld KB came back | nfree -> %u KB, head %u -> %u KB in %u ms\n",
                  g_maprelief_n, KB(h0->nfree), KB(MAPRELIEF_NFREE), lz,
                  gov_tabfree_on ? "idle RT delete asked of the GL thread" : "off", g2_kb,
                  g2_t ? (unsigned)((sceKernelGetProcessTimeWide() - g2_t) / 1000000) : 0, back, KB(h1.nfree),
                  KB(head0), KB(head1), us / 1000);
    glbuf_line("map relief");
}

/* ---- terrain key: scene size and predicted need -------------------------------------------- */

/* vita_faces.txt: faces and corners of a scene's props; 0 = no line */
static int scene_hint(const char *scene, unsigned *faces, unsigned *corners) {
    static char *txt;
    static int tried;
    if (!scene[0] || port_module_is_native())
        return 0;
    if (!tried) {
        tried = 1;
        char path[160];
        snprintf(path, sizeof(path), DATA_PATH "patch/Modules/%s/vita_faces.txt", port_module());
        FILE *f = vio_fopen(path, "rb");
        if (f) {
            static char buf[16384];
            size_t n = fread(buf, 1, sizeof(buf) - 1, f);
            fclose(f);
            buf[n] = 0;
            txt = buf;
        }
    }
    size_t l = strlen(scene);
    for (char *p = txt; p && *p; p = strchr(p, '\n'), p = p ? p + 1 : p)
        if (!strncmp(p, scene, l) && p[l] == ' ') {
            char *e;
            *faces = strtoul(p + l, &e, 10);
            *corners = strtoul(e, NULL, 10);
            return 1;
        }
    return 0;
}

typedef struct {
    const char *name;
    unsigned base_kb;
} scene_class;

static scene_class classify(const char *s) {
    scene_class c = { "other", 4096 };
    if (strstr(s, "castle_") && !strstr(s, "interior") && !strstr(s, "prison") && !strstr(s, "town_"))
        c.name = "siege", c.base_kb = 19046; /* castle_31 / castle_24 device fit */
    else if (strstr(s, "walls")) /* town_1_walls; 1257 AD: walls_pskov, london_walls */
        c.name = "town siege", c.base_kb = 19046;
    else if (strstr(s, "_center") || strstr(s, "center_"))
        c.name = "town centre", c.base_kb = 25600; /* props; no clean device figure yet */
    else if (strstr(s, "random_scene") || strstr(s, "field") || strstr(s, "quick_battle"))
        c.name = "field", c.base_kb = 2765;
    else if (strstr(s, "village_"))
        c.name = "village", c.base_kb = 8192;
    return c;
}

static const char *classify_name(const char *s) {
    return classify(s).name;
}

/* tableau size for this mission (G1). */
static void tab_mission_start(const char *cls, size_t head) {
    int big_class = !strcmp(cls, "siege") || !strcmp(cls, "town siege") || !strcmp(cls, "town centre");
    /* also when vitaGL's pools are short: a field battle chose /2 with head >= 48 MB while vitaGL had
     * 2.4 MB, and its first two failures were /2 tableau RTs (349664 B, /4: 87520 B). Measured as at the
     * first frame (B's list and the deferred deletes back), against what a field battle still needs
     * after setup (7-11 MB): /4 below 16 MB. Off: noc87_tablow. */
    size_t vf_now, vf_extra, vf = c87_vgl_free_soon(&vf_now, &vf_extra);
    int vlow = c87_tablow_on && vf < (16u << 20);
    int low = gov_tablow_on && (big_class || head < (48u << 20) || vlow);
    gov_tab_low = low;
    if (gov_tablow_on)
        sceClibPrintf("[gov] tableau %s for %s (%s, head %u KB, vgl free %u KB + %u KB coming back%s)\n",
                      low ? "low-res (/4)" : "normal (/2)", g_scene, cls, KB(head), KB(vf_now), KB(vf_extra),
                      vlow ? " < 16 MB: c87" : "");
}

int terrgrid_patch(void); /* terrgrid.c: keeps the painted ground in place on a coarser grid */
extern int terrgrid_from, terrgrid_to;
static void (*set_key_orig)(uint32_t *key, const void *str);
static void set_key_body(uint32_t *key, const void *str);
static void set_key_hook(uint32_t *key, const void *str) {
    int lp_t = lp_enter(LPB_SETKEY); /* [loadprof] */
    set_key_body(key, str);
    lp_leave(lp_t);
}
/* vertices along a side of `m` metres, as build_terrain cuts it (0xdddf0): 40 to 250 cells */
static unsigned terr_verts(unsigned m, unsigned ps) {
    unsigned n = m / ps;
    return (n > 250 ? 250 : n < 40 ? 40 : n) + 1;
}
#define TERR_KEEP_KB (10 * 1024) /* what a scene is to leave free */
/* What terrain costs: 1690 bytes a vertex, and 900 for those over 28000 (1257 AD's mountain battle with all that
 * stands on it: 60 MB with 27889 vertices, 104 MB with 63001; since then 390 bytes a vertex less, scnsurf.c). */
static unsigned terr_kb(int verts) {
    unsigned v = (unsigned)verts, a = v > 28000 ? 28000 : v;
    return (a * 1690u + (v - a) * 900u) / 1024u;
}
static int memgov_squeeze(unsigned want, const char *what);
static size_t g_head_key; /* what was free when the prediction was made */
static void set_key_body(uint32_t *key, const void *str) {
    set_key_orig(key, str);
    extern volatile int port_in_setup;
    if (!gov_on || !port_in_setup || g_terrain_seen)
        return;
    g_terrain_seen = 1;
#ifndef WARBAND_RELEASE
    /* "x y polygon" for every scene, to measure what terrain costs */
    FILE *tk = port_flag("terrkey") ? fopen(DATA_PATH "terrkey", "r") : NULL;
    if (tk) {
        unsigned x, y, q;
        if (fscanf(tk, "%u %u %u", &x, &y, &q) == 3 && x < 1024 && y < 1024 && q >= 2 && q <= 5) {
            key[3] = (key[3] & ~0xFFFFFu) | x | y << 10;
            key[5] = (key[5] & ~3u) | (q - 2);
        }
        fclose(tk);
    }
#endif
    unsigned sx = key[3] & 0x3FF, sy = (key[3] >> 10) & 0x3FF;
    unsigned ps = 2 + (key[5] & 3); /* build_terrain 0xddd3c: 2 to 5 m; the bits above are the grass */
    unsigned nx = terr_verts(sx, ps), ny = terr_verts(sy, ps);
    g_verts = (int)(nx * ny);
    if (!g_scene[0])
        scene_id(g_mission, g_scene, sizeof(g_scene));
    scene_class c = classify(g_scene);
    unsigned need_kb = c.base_kb + terr_kb(g_verts), whole_kb = c.base_kb + (unsigned)g_verts * 2080u / 1024u;
    gov_head_t h;
    head_now(&h);
    size_t head = gov_head_bytes(&h);
#ifndef WARBAND_RELEASE
    FILE *th = port_flag("terrhead") ? fopen(DATA_PATH "terrhead", "r") : NULL; /* MB free, for the decision only */
    if (th) {
        unsigned mb;
        if (fscanf(th, "%u", &mb) == 1 && mb < 400)
            head = (size_t)mb << 20;
        fclose(th);
    }
#endif
    int whole = shadowauto_may(g_scene) && KB(head) >= whole_kb + ROOMY_KB; /* character shadows need it (scnsurf.c) */
    scnsurf_choose(whole);
    if (whole)
        need_kb = whole_kb;
    g_need_pred = (size_t)need_kb << 10;
    g_head_key = head;
    long end_kb = (long)KB(head) - (long)need_kb;
    g_big = g_verts > 15000 || end_kb < 12 * 1024;
    warband_mpb_hot = g_big && !port_module_is_native();
    /* prefetch budget from the prediction: what stays above 24 MB at the predicted end, at most
     * 4 MB (sieges, towns) / 6 MB, and at most half of newlib free over 32 MB. Sieges, town sieges
     * and town centres keep 48 MB (the town centre class has no clean device figure; one run had 0.2 MB left) */
    {
        long b_kb = end_kb - (g_big_cls ? PF_END_KEEP_BIG_KB : PF_END_KEEP_KB),
             cap_kb = (long)((g_big_cls ? PF_CAP_BIG : PF_CAP_SMALL) >> 10);
        long nl_kb = ((long)KB(h.nfree) - 32 * 1024) / 2;
        if (b_kb > cap_kb)
            b_kb = cap_kb;
        if (b_kb > nl_kb)
            b_kb = nl_kb;
        lazymesh_pf_budget(b_kb > 0 ? (uint32_t)b_kb << 10 : 0);
    }
    sceClibPrintf("[gov] terrain %s (%s): %ux%u m, poly %u m, grid %ux%u = %d vertices; predicted setup need %u KB "
                  "(base %u + terrain %u), head now %u KB (nfree %u, mpbss %u), predicted end head %ld KB%s\n",
                  g_scene, c.name, sx, sy, ps, nx, ny, g_verts, need_kb, c.base_kb, need_kb - c.base_kb, KB(head),
                  KB(h.nfree), KB(h.mpb_free), end_kb, g_big ? " -> BIG SCENE" : "");
    /* Terrain (off: nogov_terrain): a coarser polygon size for a scene of over 15000 vertices that would not leave
     * TERR_KEEP_KB, up to poly_max. The multiplayer_data tier counts half (small requests only).
     * Mods have scenes of 840 m or 1023 m at 2 m: build_terrain stops at 250 cells, so only 500 m of them exist. The
     * key gets that size, or a coarser grid would cover more ground with as many vertices. */
    long end_cons_kb = end_kb - (long)KB(h.mpb_free) / 2;
    if (g_verts > 15000 && end_cons_kb < TERR_KEEP_KB && ps < poly_max) {
        unsigned ex = sx > 250 * ps ? 250 * ps : sx, ey = sy > 250 * ps ? 250 * ps : sy;
        unsigned ps2 = ps, nx2, ny2, saved_kb;
        do {
            ps2++;
            nx2 = terr_verts(ex, ps2), ny2 = terr_verts(ey, ps2);
            saved_kb = terr_kb(g_verts) - terr_kb((int)(nx2 * ny2));
        } while (ps2 < poly_max && nx2 * ny2 > 15000 && end_cons_kb + (long)saved_kb < TERR_KEEP_KB);
        if (gov_terrain_on) {
            key[3] = (key[3] & ~0xFFFFFu) | ex | ey << 10;
            poly_bits4(ps2 > 5);
            key[5] = (key[5] & ~(ps2 > 5 ? 15u : 3u)) | (ps2 - 2);
            terrgrid_from = (int)ps;
            terrgrid_to = (int)ps2;
            g_verts = (int)(nx2 * ny2);
            g_need_pred -= (size_t)saved_kb << 10;
            end_kb += (long)saved_kb;
        }
        sceClibPrintf("[gov] terrain cap %s%s: poly %u -> %u m, grid %ux%u -> %ux%u = %u vertices, ~%u KB less "
                      "(predicted end head %ld KB without the multiplayer_data half)\n",
                      g_scene, gov_terrain_on ? "" : " (off, nogov_terrain)", ps, ps2, nx, ny, nx2, ny2, nx2 * ny2,
                      saved_kb, end_cons_kb);
    }
    if (end_kb - (long)KB(h.mpb_free) / 2 < TERR_KEEP_KB) /* still tight: the map's models go too, they come back with the map */
        memgov_squeeze((unsigned)g_need_pred, "the scene");
    if (gov_rec_on) {
        unsigned objs = scene_objects(g_mission);
        rec_any = objs >= 1000;
        rec_want = rec_any ? (int)(objs / 256) + 1 : g_big_cls ? REC_SIEGE : REC_FIELD;
        if (!rec_any && end_kb >= ROOMY_KB)
            rec_reserve(rec_want, 0);
        else if (rec_any && g_big && !port_module_is_native())
            rec_reserve(REC_FIELD, 0); /* cached ones only: after the setup of 1257 AD's Jerusalem there were none left */
    }
}

/* ---- manifold edges: one exact reservation instead of doubling ------------------------------- */

/* Before a large request late in the setup, with less than this left after it: the squeeze first. Without it the
 * request empties the last tiers, vitaGL's among them, and the small ones behind it find nothing (1257 AD's London:
 * 2035 props, 24 MB of models read during the setup). */
#define ROOM_KB (20 * 1024)
static void memgov_room(size_t want, const char *what) {
    gov_head_t h;
    head_now(&h);
    if (g_big || gov_head_bytes(&h) < want + ((size_t)ROOM_KB << 10)) /* a big scene: always, its trees and what is shaded take 30 MB more */
        memgov_squeeze((unsigned)want, what);
}
static void (*recompute_orig)(uint8_t *mf);
static void mf_reserve_scene(uint8_t *mf);
/* The edges recompute will append, counted the way it pairs them (0xe364c-0xe3824): corner a->b is
 * new unless b->a came before it and is still in a's row of 32. 0: not counted (no room, odd data). */
static uint32_t edges_exact(uint8_t *mf, uint32_t corners) {
    uint8_t *fb = *(uint8_t **)(mf + 0xc), *fe = *(uint8_t **)(mf + 0x10);
    uint32_t nv = (uint32_t)(*(uint8_t **)(mf + 4) - *(uint8_t **)mf) / 36, made = 0;
    uint32_t *start = new_warband((2 * nv + 1 + corners) * 4);
    if (!start)
        return 0;
    uint32_t *cnt = start + nv + 1, *row = cnt + nv;
    memset(start, 0, (2 * nv + 1) * 4);
    for (uint8_t *f = fb; f < fe; f += 136) {
        int n = *(int *)f;
        uint32_t *v = (uint32_t *)(f + 4);
        for (int i = 0; i < n; i++) {
            if (n > 4 || v[i] >= nv) {
                free_warband(start);
                return 0;
            }
            start[v[i] + 1]++;
        }
    }
    for (uint32_t i = 0; i < nv; i++)
        start[i + 1] += start[i];
    for (uint8_t *f = fb; f < fe; f += 136) {
        int n = *(int *)f;
        uint32_t *v = (uint32_t *)(f + 4);
        for (int i = 0; i < n; i++) {
            uint32_t a = v[i], b = v[i + 1 < n ? i + 1 : 0], k = 0;
            if (a != b)
                while (k < cnt[a] && row[start[a] + k] != b)
                    k++;
            else
                k = cnt[a];
            if (k < cnt[a])
                continue;
            made++;
            if (cnt[b] < 32)
                row[start[b] + cnt[b]++] = a;
        }
    }
    free_warband(start);
    return made;
}
static unsigned flora_faces(void);
/* A mod's field with trees: the engine draws their kinds and places anew for every battle, so on the same ground Gekokujo's
 * battles took 24 to 66 MB, and the prediction above knows the ground only. An hour into the game, with 86 MB free before
 * one of them, 3 MB were left for the buffers of what is drawn: soldiers and menu texts were missing. How many trees there
 * are tells little about the need, so the most measured counts. When that does not leave ROOM_KB, the map's models go before
 * the trees' bodies and merged models are made (they come back with the map); when even that is not enough the surface is
 * thinned: 5 to 15 MB, no character shadows in that battle. Off: nogov_flora. */
#define TREES_MOST_KB (45 * 1024) /* 70 MB - what the prediction says for that ground */
static void flora_room(void) {
    static int off = -1;
    if (off < 0)
        off = port_flag("nogov_flora");
    if (off || !gov_on || !g_terrain_seen || port_module_is_native() || scnsurf_props() ||
        strcmp(classify(g_scene).name, "field"))
        return;
    unsigned faces = flora_faces();
    if (faces < 4000)
        return;
    gov_head_t h;
    head_now(&h);
    size_t head = gov_head_bytes(&h), used = g_head_key > head ? g_head_key - head : 0;
    size_t left = g_need_pred + (TREES_MOST_KB << 10) > used ? g_need_pred + (TREES_MOST_KB << 10) - used : 0;
    long end_kb = (long)KB(head) - (long)KB(left);
    int test = 0;
#ifndef WARBAND_RELEASE
    test = port_flag("noc87_floratest");
#endif
    if (end_kb >= ROOM_KB && !test)
        return;
    memgov_squeeze((unsigned)left, "the trees");
    head_now(&h);
    long after_kb = (long)KB(gov_head_bytes(&h)) - (long)KB(left);
    int thin = !scnsurf_thin() && (after_kb < ROOM_KB / 2 || test);
    if (thin)
        scnsurf_choose(0);
    sceClibPrintf("[mem] trees of %s: %u faces, at most %u KB still to come, %ld KB left then, %ld KB without the map's models%s\n",
                  g_scene, faces, KB(left), end_kb, after_kb, thin ? ", surface thinned" : "");
}
static void recompute_hook(uint8_t *mf) {
    const uintptr_t site = (uintptr_t)__builtin_return_address(0) - so_mod.text_base;
    if (site == 0xd9b70 && scnsurf_again(mf)) { /* all props are in */
        memgov_room(0, "what follows the props");
        return;
    }
    if (site == 0x11d884)
        flora_room();
    uint32_t end_want = 0;
    int lp_t = 0, lp_b = LPB_RECOMP;
    if (lp_win) { /* [loadprof]: build_manifold's call (0x11d880) and setup_battle_scene's (0xd9b6c) apart */
        lp_b = site == 0x11d884 ? LPB_RECOMP1 : site == 0xd9b70 ? LPB_RECOMP2 : LPB_RECOMP;
        lp_t = lp_enter(LPB_GOVEDGE);
    }
    if (gov_edges_on) {
        uint8_t *fb = *(uint8_t **)(mf + 0xc), *fe = *(uint8_t **)(mf + 0x10);
        uint8_t **e = (uint8_t **)(mf + 0x18); /* begin, end, capacity */
        if (fb && fe > fb && ((uintptr_t)(fe - fb) % 136) == 0) {
            uint32_t corners = 0;
            for (uint8_t *f = fb; f < fe; f += 136) {
                int n = *(int *)f;
                if (n > 0)
                    corners += (uint32_t)(n < 32 ? n : 32);
            }
            uint32_t have = (uint32_t)(e[1] - e[0]) / 36, cap = (uint32_t)(e[2] - e[0]) / 36;
            if (corners >= 16384)
                memgov_room((size_t)corners * 36, "manifold edges");
            uint32_t made = corners >= 16384 ? edges_exact(mf, corners) : 0;
            uint32_t want = have + (made ? made : corners);
            end_want = made ? want : 0;
            if (want > cap && want < (64u << 20) / 36) {
                uint8_t *nb = new_warband(want * 36);
                if (!nb && memgov_squeeze(want * 36, "manifold edges"))
                    nb = new_warband(want * 36);
                if (nb) {
                    if (have)
                        memcpy(nb, e[0], (size_t)have * 36);
                    if (e[0])
                        free_warband(e[0]);
                    e[0] = nb;
                    e[1] = nb + (size_t)have * 36;
                    e[2] = nb + (size_t)want * 36;
                    unsigned kb = (want * 36) >> 10;
                    /* what doubling would have reached: the next power of two over the corner count */
                    uint32_t dbl = 1;
                    while (dbl < want)
                        dbl <<= 1;
                    unsigned dbl_kb = (unsigned)(((uint64_t)dbl * 36) >> 10);
                    if (kb >= 512)
                        sceClibPrintf("[gov] manifold edges: %u faces, reserved %u edges = %u KB (doubling: up to %u KB, "
                                      "peak with the copy %u KB)\n",
                                      (unsigned)((fe - fb) / 136), want, kb, dbl_kb, dbl_kb + dbl_kb / 2);
                    if (dbl_kb > kb)
                        g_edges_kb_saved += dbl_kb - kb;
                }
            }
        }
    }
    lp_leave(lp_t);
    lp_t = lp_enter(lp_b);
    recompute_orig(mf);
    lp_leave(lp_t);
    if (end_want) {
        uint32_t got = (uint32_t)(*(uint8_t **)(mf + 0x1c) - *(uint8_t **)(mf + 0x18)) / 36;
        if (got != end_want)
            sceClibPrintf("[gov] manifold edges: counted %u, engine made %u\n", (unsigned)end_want, (unsigned)got);
    }
    if (site == 0x11d884 && !scnsurf_terrain(mf))
        mf_reserve_scene(mf); /* the terrain is in, the props come next */
}

/* ---- manifold face / vertex vectors: gentle growth instead of doubling-----------------------
 * rglManifold::add_extra_face appends faces one at a time (std::vector<rglManifold_face>::_M_default_append
 * 0x1070c0, 136-byte faces) and the vertex vector grows the same way (0x1072f8, 36 bytes). A town
 * centre late in a session reached 33023 faces (4.5 MB): the next face asked libstdc++ for double,
 * 9 MB in one block while the old 4.5 MB was still live, operator new returned NULL and the copy loop
 * wrote to address 0x88 (device crash, setup of scn_town_15_center). Both element types are copied
 * with memcpy / NEON loads by the engine itself (trivially relocatable). Before the original runs, a
 * vector of 512 KB or more that is out of room gets size + max(n, size / 8) elements here; the original
 * then appends in place. If that allocation fails the original runs unchanged. Off: nogov_mfgrow. */
static int gov_mfgrow_on;
static unsigned mfgrow_n, mfgrow_fail;

/* ---- squeeze: a large setup request out of room (issue #5) -----------------------------------
 * Late in a long session (75-115 min) newlib was at ~9 MB free in small holes and the spill was full;
 * a town or castle scene's manifold then asked 6.7-7.9 MB in one block and the game crashed during
 * setup. memgov_frame's relief does not run in setup (port_in_setup), and the rescue path only waits
 * for it on other threads. On the game thread, before such a request gives up: every lazy mesh that
 * still owns its data goes, the map's too (11-15 MB resident in those logs, all map meshes; they
 * reload when the map draws them), and the request is retried by the caller. At most once per
 * 2 s. Off: nogov_squeeze. */
static int gov_squeeze_on, gov_squeeze_test; /* gov_squeeze_test: the first large manifold growth squeezes (device test) */
static unsigned squeeze_n;
static SceInt64 squeeze_t;
static int memgov_squeeze(unsigned want, const char *what) {
    if (!gov_squeeze_on || !gov_lazy_on || (gov_game_tid && sceKernelGetThreadId() != gov_game_tid))
        return 0;
    SceInt64 now = sceKernelGetProcessTimeWide();
    if (squeeze_t && now - squeeze_t < 2ll * 1000 * 1000)
        return 0;
    squeeze_t = now;
    gov_head_t h0, h1;
    head_now(&h0);
    uint32_t res0 = lazymesh_resident_kb(), t0 = sceKernelGetProcessTimeLow();
    unsigned waited = 0;
    lazy_reevict_t o;
    memset(&o, 0, sizeof(o));
    pg3_m2m_barrier();
    int ok = gl_gate_close(port_in_setup ? GATE_SETUP_MS : 200, &waited);
    if (ok) {
        lazymesh_reevict(&o, LZ_REEVICT_ALL);
        gl_gate_open();
    }
    head_now(&h1);
    unsigned k = ++squeeze_n;
    sceClibPrintf("[gov] squeeze %u: %s needs %u KB; lazy %s %u meshes %u KB, resident %u -> %u KB; nfree %u -> %u KB "
                  "in %u ms\n",
                  k, what, want >> 10, ok ? "re-evicted" : "skipped (GL thread busy)", o.n, o.kb, res0,
                  lazymesh_resident_kb(), KB(h0.nfree), KB(h1.nfree), (sceKernelGetProcessTimeLow() - t0) / 1000);
    return ok && o.kb;
}
static void (*face_app_orig)(uint8_t **v, unsigned n);
static void (*vert_app_orig)(uint8_t **v, unsigned n);
static void mf_pregrow(uint8_t **v, unsigned n, unsigned elem) {
    if (!gov_mfgrow_on || !n || !v[0])
        return;
    size_t size = (size_t)(v[1] - v[0]) / elem, cap = (size_t)(v[2] - v[0]) / elem;
    if (size + n <= cap || size * elem < (512u << 10))
        return;
    size_t add = size / 8 > n ? size / 8 : n;
    if (size > 60000 && add > 2000 && n < 2000)
        add = 2000; /* a finished scene: only stragglers follow */
    size_t want = size + add;
    if (want * elem >= (64u << 20))
        return;
    if (gov_squeeze_test && !squeeze_n)
        memgov_squeeze((unsigned)(want * elem), "test");
    uint8_t *nb = new_warband((unsigned)(want * elem));
    if (!nb && memgov_squeeze((unsigned)(want * elem), elem == 136 ? "manifold faces" : "manifold vertices"))
        nb = new_warband((unsigned)(want * elem));
    if (!nb && add > n) { /* the smallest growth that still avoids libstdc++'s doubling */
        want = size + n;
        nb = new_warband((unsigned)(want * elem));
    }
    if (!nb) {
        mfgrow_fail++;
        sceClibPrintf("[gov] manifold %s: %u KB not available (%u fails)\n", elem == 136 ? "faces" : "vertices",
                      (unsigned)((want * elem) >> 10), mfgrow_fail);
        return;
    }
    memcpy(nb, v[0], size * elem);
    free_warband(v[0]);
    v[0] = nb;
    v[1] = nb + size * elem;
    v[2] = nb + want * elem;
    unsigned k = ++mfgrow_n;
    if (k <= 8 || (k & 63) == 0)
        sceClibPrintf("[gov] manifold %s grown %u -> %u (%u KB, doubling would ask %u KB) %u times\n",
                      elem == 136 ? "faces" : "vertices", (unsigned)size, (unsigned)want,
                      (unsigned)((want * elem) >> 10), (unsigned)((size * 2 * elem) >> 10), k);
}
/* Mods: a town of a few hundred detailed houses appends 50000 faces to the terrain's (Gekokujo's
 * scn_town_1_center: 61000 faces = 8 MB, 8 MB of vertices). Even gentle growth then holds two copies
 * and leaves holes no later block fits in: out of memory at 59000 faces (device crash). The mod tool
 * writes vita_faces.txt, one line per heavy scene: name, faces and corners of its props. Both
 * vectors get their final size once, before the props. Without the file (Native) nothing changes. */
static void mf_reserve(uint8_t **v, unsigned add, unsigned elem, const char *what) {
    size_t size = (size_t)(v[1] - v[0]) / elem, cap = (size_t)(v[2] - v[0]) / elem;
    size_t want = size + add;
    if (!v[0] || want <= cap || want * elem >= (32u << 20))
        return;
    uint8_t *nb = elem == 136 && want * elem >= (4u << 20) ? warband_phy_block((unsigned)(want * elem)) : NULL;
    int phy = nb != NULL;
    if (!nb)
        nb = new_warband((unsigned)(want * elem));
    if (!nb && memgov_squeeze((unsigned)(want * elem), what))
        nb = new_warband((unsigned)(want * elem));
    sceClibPrintf("[gov] manifold %s of %s: %u, room for %u (%u KB)%s\n", what, g_scene, (unsigned)size, (unsigned)want,
                  (unsigned)((want * elem) >> 10), !nb ? " NOT available" : phy ? " in vgl phy" : "");
    if (!nb)
        return;
    memcpy(nb, v[0], size * elem);
    free_warband(v[0]);
    v[0] = nb;
    v[1] = nb + size * elem;
    v[2] = nb + want * elem;
}
static uint8_t *mf_resv; /* the scene's manifold when it was reserved, for the line at setup done */
/* Faces the placed trees will add (Terrain_generator::add_flora_bodies 0x112730, after the props;
 * the three sets are filled before build_manifold). Set: count, -, array of 164 B: kind, variation at
 * +100. Kind 168 B: variations at +152, their array (188 B, body at +148) at +164. */
static unsigned body_faces(uint8_t *part) {
    static uintptr_t vt_manifold;
    if (!vt_manifold)
        vt_manifold = so_symbol(&so_mod, "_ZTV16rglManifold_body") + 8;
    if (!part)
        return 0;
    if (*(uintptr_t *)part == vt_manifold)
        return (unsigned)(*(uint8_t **)(part + 96) - *(uint8_t **)(part + 92)) / 32;
    int t = (*(int (***)(void *))part)[2](part);
    return t == 2 ? 1 : t == 3 ? *(int *)(part + 72) : 0;
}
static unsigned flora_faces(void) {
    static uint8_t **tg, **kinds;
    static int *kinds_n;
    if (!tg) {
        tg = (uint8_t **)so_symbol(&so_mod, "terrain_gen");
        kinds = (uint8_t **)so_symbol(&so_mod, "flora_kinds");
        kinds_n = (int *)so_symbol(&so_mod, "num_flora_kinds");
    }
    if (!tg || !kinds || !kinds_n || !*kinds)
        return 0;
    static const uint32_t set_at[3] = { 0xF92C74, 0xF92454, 0xF92044 };
    unsigned sum = 0;
    for (int k = 0; k < 3; k++) {
        uint8_t *set = (uint8_t *)tg + set_at[k], *a = *(uint8_t **)(set + 8);
        int n = *(int *)set;
        for (int i = 0; a && i < n; i++, a += 164) {
            int kind = *(int *)a, v = *(int *)(a + 100);
            if (kind < 0 || kind >= *kinds_n)
                continue;
            uint8_t *fk = *kinds + kind * 168;
            int nv = *(int *)(fk + 152);
            uint8_t *va = *(uint8_t **)(fk + 164);
            if (nv <= 0 || v < 0 || !va)
                continue;
            uint8_t *body = *(uint8_t **)(va + (v % nv) * 188 + 148);
            if (body)
                sum += body_faces(*(uint8_t **)(body + 160));
        }
    }
    return sum;
}
static void mf_reserve_scene(uint8_t *mf) {
    unsigned faces = 0, corners = 0;
    mf_resv = NULL;
    if (!gov_mfgrow_on || port_module_is_native() || !g_scene[0])
        return;
    int hint = scene_hint(g_scene, &faces, &corners);
    unsigned flora = flora_faces();
    if (!hint && flora < 4000)
        return;
    if (!hint)
        faces = 8000, corners = 32000; /* no line: the tool leaves out scenes under 8000 */
    sceClibPrintf("[gov] manifold %s: props %u%s, trees %u faces\n", g_scene, faces, hint ? "" : " at most", flora);
    flora += 400 + flora / 8; /* props that plant trees (place_extra_flora) come later */
    mf_resv = mf;
    mf_reserve((uint8_t **)(mf + 0xc), faces + flora, 136, "faces");
    mf_reserve((uint8_t **)mf, corners + flora * 4, 36, "vertices");
}
static void face_app_hook(uint8_t **v, unsigned n) {
    mf_pregrow(v, n, 136);
    face_app_orig(v, n);
}
static void vert_app_hook(uint8_t **v, unsigned n) {
    mf_pregrow(v, n, 36);
    vert_app_orig(v, n);
}

/* ---- recompute: one small block instead of 128 bytes per vertex -----------------------------
 * rglManifold::recompute (0xe34fc) pairs the edges with a table: per vertex 32 edge numbers from
 * new[128], all live until its end. 208000 vertices (Gekokujo's scn_town_1_center) = 27 MB for two
 * seconds, on top of the finished scene: out of memory. A vertex's row gets at most one entry per
 * face corner on that vertex (0xe37dc, once per corner and face, index below 32), so rows of exactly
 * that length in one block hold the same data: 1 MB. The rows are filled at 0xe3574 and freed at
 * 0xe3ee4; the code between is the engine's own. Off: nogov_rows. */
static uint32_t *rows_block;
static SceUID rows_tid;
__attribute__((used)) uintptr_t rows_fill_ret_p, rows_free_ret_p;
static int rows_said;
__attribute__((used)) void rows_fill_c(uint8_t *mf, uint32_t **row, uint32_t *count, uint32_t nv) {
    uint8_t *fb = *(uint8_t **)(mf + 0xc), *fe = *(uint8_t **)(mf + 0x10);
    size_t corners = 0;
    int ok = !rows_block;
    for (uint8_t *f = fb; ok && f < fe; f += 136) {
        int n = *(int *)f;
        if (n > 4)
            ok = 0; /* never seen; the face has room for 4 */
        for (int i = 0; ok && i < n; i++)
            if (((uint32_t *)(f + 4))[i] >= nv)
                ok = 0;
        corners += n > 0 ? n : 0;
    }
    uint32_t *b = ok ? new_warband((unsigned)((nv + corners) * 4)) : NULL;
    if (ok && !b && memgov_squeeze((unsigned)((nv + corners) * 4), "edge rows"))
        b = new_warband((unsigned)((nv + corners) * 4));
    if (!b) {
        for (uint32_t i = 0; i < nv; i++) {
            row[i] = new_warband(128);
            count[i] = 0;
        }
        return;
    }
    rows_block = b;
    rows_tid = sceKernelGetThreadId();
    memset(count, 0, nv * 4);
    for (uint8_t *f = fb; f < fe; f += 136)
        for (int i = 0, n = *(int *)f; i < n; i++)
            count[((uint32_t *)(f + 4))[i]]++;
    for (uint32_t i = 0; i < nv; i++) {
        row[i] = b;
        b += count[i];
    }
    memset(count, 0, nv * 4);
    if (nv > 60000 && rows_said++ < 8)
        sceClibPrintf("[gov] recompute rows: %u vertices, %u KB instead of %u KB\n", (unsigned)nv,
                      (unsigned)(corners >> 8), (unsigned)(nv >> 3));
}
__attribute__((used)) void rows_free_c(uint8_t *mf, uint32_t **row) {
    if (rows_block && rows_tid == sceKernelGetThreadId()) {
        free_warband(rows_block);
        rows_block = NULL;
        return;
    }
    uint32_t nv = (uint32_t)(*(uint8_t **)(mf + 4) - *(uint8_t **)mf) / 36;
    for (uint32_t i = 0; i < nv; i++)
        if (row[i])
            free_warband(row[i]);
}
static __attribute__((naked, target("arm"))) void rows_fill_site(void) {
    __asm__ volatile("mov r0, r9\n mov r1, r5\n mov r2, r6\n mov r3, r4\n"
                     "bl rows_fill_c\n"
                     "ldr ip, =rows_fill_ret_p\n ldr ip, [ip]\n bx ip\n .ltorg\n");
}
static __attribute__((naked, target("arm"))) void rows_free_site(void) {
    __asm__ volatile("mov r4, r3\n mov r0, r9\n mov r1, r3\n"
                     "bl rows_free_c\n"
                     "mov r3, r4\n"
                     "ldr ip, =rows_free_ret_p\n ldr ip, [ip]\n bx ip\n .ltorg\n");
}
static void rows_patch(uintptr_t recompute) {
    uint32_t *a = (uint32_t *)(recompute + (0xe3574 - 0xe34fc)), *b = (uint32_t *)(recompute + (0xe3ee4 - 0xe34fc));
    if (!recompute || port_flag("nogov_rows") || a[0] != 0xE3A07000 || a[1] != 0xE3A08000 || b[0] != 0xE3A06000 ||
        b[1] != 0xE7930106) {
        sceClibPrintf("[gov] recompute rows: engine's own (nogov_rows or site mismatch)\n");
        return;
    }
    rows_fill_ret_p = recompute + (0xe3598 - 0xe34fc);
    rows_free_ret_p = recompute + (0xe3f1c - 0xe34fc);
    hook_addr((uintptr_t)a, (uintptr_t)&rows_fill_site);
    hook_addr((uintptr_t)b, (uintptr_t)&rows_free_site);
    sceClibPrintf("[gov] recompute rows: exact\n");
}

/* ---- setup done ------------------------------------------------------------------------------ */

#define SHADE_ROOM (8u << 20) /* graphics memory for the models' own buffers, the ground and the soldiers */
void lazymesh_shade_budget(uint32_t budget_kb); /* lazymesh.c */

void memgov_setup_done(void *mission) {
    scnsurf_done(g_scene);
    if (!gov_on)
        return;
#ifdef PERF_BUILD
    sl_end();
#endif
    warband_mpb_check("setup done");
    gov_head_t h;
    head_now(&h);
    warband_mpb_hot = 0;
    int stream = g_big && !port_module_is_native(); /* lazymesh_stream: everything setup loaded goes, drawn meshes come back in batches */
    if (stream)
        texswap_scene(mission ? *(const uint8_t *const *)mission : NULL); /* Mission + 0: its scene */
    else if (texswap_out)
        texswap_left();
    if (stream || h.nfree < SHADE_NFREE) { /* the shaded scene copies' bases go: drawn ones come back from the card */
        lazy_reevict_t o;
        unsigned waited = 0, before = KB(h.nfree);
        memset(&o, 0, sizeof(o));
        pg3_m2m_barrier();
        int closed = gl_gate_close(GATE_SETUP_MS, &waited);
        if (closed) {
            lazymesh_reevict(&o, stream ? LZ_REEVICT_ALL : LZ_REEVICT_SHADE);
            gl_gate_open();
        }
        head_now(&h);
        sceClibPrintf("[shadeout] setup done, nfree %u KB: %s %s %u (%u KB, %u changed), nfree %u KB\n", before,
                      stream ? "models" : "bases", closed ? "evicted" : "kept (GL thread busy)", o.n, o.kb, o.changed, KB(h.nfree));
    }
    size_t room = c87_vgl_free_soon(NULL, NULL);
    lazymesh_shade_budget(room > SHADE_ROOM ? KB(room - SHADE_ROOM) : 0);
    if (gov_head_bytes(&h) < (size_t)ROOM_KB << 10 && memgov_squeeze(0, "the first frames"))
        head_now(&h);
    void warband_lend_nfree(size_t nfree);
    warband_lend_nfree(h.nfree);
    if (gov_rec_on)
        rec_reserve(rec_want, rec_any);
    farcull_scene(stream ? 1u << 16 : scnsurf_props()); /* a very big scene: things of a few pixels are left out from the start */
    size_t head = gov_head_bytes(&h);
    if (!g_scene[0])
        scene_id(mission, g_scene, sizeof(g_scene));
    long actual = g_done_g1 ? (long)KB(g_head_g1) - (long)KB(head) : (long)KB(g_head_begin) - (long)KB(head);
    int spill_full = h.phy_free + h.cd_free < (1u << 20);
    int ok = h.nfree >= (8u << 20) && !spill_full;
    sceClibPrintf("[gov] done %s: need predicted %u KB, actual %ld KB (head after G1 %u -> %u KB; freed at G1: music %u, "
                  "lazy %u KB; manifold edges saved ~%u KB) | nfree %u KB, rsv %u, spill phy %u cdram %u KB free, mode %s, "
                  "vgl phy %u KB | %s%s | %u ms\n",
                  g_scene, (unsigned)(g_need_pred >> 10), actual, KB(g_head_g1), KB(head), g_music_kb, g_lazy_kb,
                  g_edges_kb_saved, KB(h.nfree), KB(h.rsv), KB(h.phy_free), KB(h.cd_free),
                  h.spill_mode ? "spill" : "newlib", KB(h.vgl_phy),
                  ok ? "OK" : h.nfree < (8u << 20) ? "LOW (newlib free < 8 MB)" : "LOW (spill full)",
                  g_big ? ", big scene" : "", (unsigned)((sceKernelGetProcessTimeWide() - g_t0) / 1000));
    lazymesh_stream(stream);
    if (mf_resv) {
        sceClibPrintf("[gov] manifold %s: %u of %u faces, %u of %u vertices used\n", g_scene,
                      (unsigned)(*(uint8_t **)(mf_resv + 0x10) - *(uint8_t **)(mf_resv + 0xc)) / 136,
                      (unsigned)(*(uint8_t **)(mf_resv + 0x14) - *(uint8_t **)(mf_resv + 0xc)) / 136,
                      (unsigned)(*(uint8_t **)(mf_resv + 4) - *(uint8_t **)mf_resv) / 36,
                      (unsigned)(*(uint8_t **)(mf_resv + 8) - *(uint8_t **)mf_resv) / 36);
        mf_resv = NULL;
    }
    unsigned mu, mc, mb, rn, rc, rw, rl;
    const char *ms;
    warband_ph_log("scene ready");
    warband_mpb_stats(&mu, &mc, &mb, &ms);
    warband_rescue_stats(&rn, &rc, &rw, &rl);
    tabpool_t tp;
    int tp_ok = tab_pool_stats(&tp); /* under directx_cs (0: busy, figures 0) */
    sceClibPrintf("[gov] done+ %s: mpbss %s %u/%u KB in %u blocks, %u KB free | tableau %s, pool %u RT (busy %u = %u KB, "
                  "idle %u = %u KB)%s | rescues %u (chunk %u, after relief %u, 1 MB keep %u)\n",
                  g_scene, ms, mu, mc, mb, KB(h.mpb_free), gov_tab_low ? "low-res" : "normal", tp.pooled, tp.busy,
                  tp.busy_kb, tp.idle, tp.idle_kb, tp_ok ? "" : " not read", rn, rc, rw, rl);
}

/* ---- relief: memgov_frame (game thread, end of every game frame) ------------------------------ */
static void relief(int level, int oom, const gov_head_t *h0) {
    uint32_t t0 = sceKernelGetProcessTimeLow();
    SceInt64 now = sceKernelGetProcessTimeWide();
    size_t head0 = gov_head_bytes(h0);
    char tb[112] = "-", lz[144] = "-", mu[64] = "-";
    if (gov_tablow_on && !gov_tab_low && memgov_in_mission) {
        gov_tab_low = 1;
        sceClibSnprintf(tb, sizeof(tb), "low-res on; ");
    } else
        tb[0] = 0;
    int want_lazy = gov_lazymis_on && memgov_in_mission && !g_mis_lazy_off;
    /* thrash guard: what came back since the last in-mission re-eviction */
    if (want_lazy && g_mis_evict_kb && now - g_mis_evict_t < 30ll * 1000 * 1000) {
        uint32_t res = lazymesh_resident_kb();
        if (res > g_mis_res_after && res - g_mis_res_after > g_mis_evict_kb / 2) {
            g_mis_lazy_off = 1;
            want_lazy = 0;
            sceClibPrintf("[gov] relief: in-mission lazy re-eviction off for this mission (%u of %u KB came back "
                          "within 30 s)\n", res - g_mis_res_after, g_mis_evict_kb);
        }
    }
    if (gov_tabfree_on) {
        /* Only a request; the GL thread deletes the idle tableau RTs at the start of
         * its next render_all (memgov_tab_free_gl). Deleting them here deadlocked (see above). */
        size_t l = strlen(tb);
        memgov_tab_req = 1;
        sceClibSnprintf(tb + l, sizeof(tb) - l, "idle RT delete asked of the GL thread (%u KB so far)",
                        tab_gl_freed_kb);
    }
    if (want_lazy) {
        unsigned waited = 0;
        pg3_m2m_barrier();
        if (gl_gate_close(200, &waited)) {
            lazy_reevict_t o;
            memset(&o, 0, sizeof(o));
            lazymesh_reevict(&o, 1);
            gl_gate_open();
            {
                sceClibSnprintf(lz, sizeof(lz),
                                "%u meshes %u KB (gamma %u) in %u ms; kept: %u seen, %u map, %u changed, %u not owners",
                                o.n, o.kb, o.gamma_n, o.hash_ms, o.visible, o.map_used, o.changed, o.not_owner);
                if (o.kb) {
                    g_mis_evict_kb = o.kb;
                    g_mis_evict_t = now;
                    g_mis_res_after = lazymesh_resident_kb();
                }
            }
        } else
            sceClibSnprintf(lz, sizeof(lz), "skipped (GL thread busy %u ms)", waited);
    }
    if (level >= 2 && gov_musichold_on && memgov_in_mission) {
        int tr = gov_music_hold ? -2 : port_music_drop();
        gov_head_t hm;
        head_now(&hm);
        if (tr >= 0)
            sceClibSnprintf(mu, sizeof(mu), "track %d dropped, fmod -%u KB, held", tr,
                            h0->fmod > hm.fmod ? KB(h0->fmod - hm.fmod) : 0);
        else
            sceClibSnprintf(mu, sizeof(mu), tr == -2 ? "held" : "none playing, held");
        gov_music_hold = 1;
        g_hold_t = now;
    }
    gov_head_t h1;
    head_now(&h1);
    size_t head1 = gov_head_bytes(&h1);
    uint32_t us = sceKernelGetProcessTimeLow() - t0;
    hz_us[HZ_GOV] += us;
    hz_n[HZ_GOV]++;
    g_relief_n++;
    sceClibPrintf("[gov] relief %u %s%s %s: head %u KB (nfree %u, rsv %u, spill phy %u cdram %u mpbss %u free, vgl phy %u) | "
                  "tableau: %s | lazy: %s | music: %s | head -> %u KB (%+d KB) in %u ms\n",
                  g_relief_n, level >= 2 ? "critical" : "low", oom ? " (failed request)" : "",
                  memgov_in_mission ? g_scene : "map", KB(head0), KB(h0->nfree), KB(h0->rsv), KB(h0->phy_free),
                  KB(h0->cd_free), KB(h0->mpb_free), KB(h0->vgl_phy), tb[0] ? tb : "-", lz, mu, KB(head1),
                  (int)((long)head1 - (long)head0) / 1024, us / 1000);
    g_relief_t = now;
}

/* A big town's buffers stay when the player walks on: at the lend's keep the new ones (name plates, the text of the
 * talk box, people) got the stand-in and were not seen. Under IDLE_LOW the longest idle ones go. */
#define IDLE_LOW    (5u << 20)
#define IDLE_WANT   (3u << 20)
#define IDLE_FRAMES 150
static void idle_release(void) {
    size_t warband_lend_left(size_t *live, int *again);
    int c87_glfree_mission(uint32_t keep_since, uint32_t want, char *out, unsigned cap);
    uint32_t lazymesh_shade_idle(uint32_t now, uint32_t frames, uint32_t want, unsigned *count);
    void c87_retry_soon(void);
    unsigned c87_waiting(void);
    unsigned c87_no_room(void);
    static SceInt64 last;
    static unsigned runs, all_kb, soon, poor;
    int again;
    size_t live, left = warband_lend_left(&live, &again);
    SceInt64 now = sceKernelGetProcessTimeWide();
    if (soon) { /* the storage is back two swaps after the release */
        soon = 0;
        c87_retry_soon();
    }
    unsigned missing = c87_waiting();
    /* A battle: only while something is not drawn for want of a buffer. Else what the player looks away from stays, a
     * turn of the camera would send it all again. */
    int low = left < IDLE_LOW && live >= (4u << 20);
    if (low || !missing)
        poor = 0;
    if ((!low && !(again && missing && live >= (2u << 20) && c87_no_room())) ||
        now - last < (poor ? 4ll : missing ? 1ll : 3ll) * 1000 * 1000)
        return;
    last = now;
    char b[640] = "";
    unsigned waited, n;
    pg3_m2m_barrier();
    if (!gl_gate_close(100, &waited))
        return;
    uint32_t frames = missing ? IDLE_FRAMES / 3 : IDLE_FRAMES;
    uint32_t sh = lazymesh_shade_idle(vgl_framecount, frames, IDLE_WANT, &n);
    int kb = c87_glfree_mission(vgl_framecount - frames, IDLE_WANT, b, sizeof(b));
    gl_gate_open();
    soon = missing != 0;
    poor = !low && (unsigned)kb + KB(sh) < 256;
    all_kb += (unsigned)kb + KB(sh);
    if (++runs <= 8 || runs % 32 == 0)
        sceClibPrintf("[gov] idle buffers, %u KB left, %u missing: copies %u KB in %u, models %d KB released (%u runs, %u KB), gate %u ms | %s\n",
                      KB(left), missing, KB(sh), n, kb, runs, all_kb, waited, b);
}

void memgov_frame(void) {
    if (!gov_on)
        return;
    static uint32_t fr;
    if (!gov_game_tid)
        gov_game_tid = sceKernelGetThreadId();
    fr++;
    if ((fr & 63) == 0)
        lazymesh_epoch_tick();
    if (fr % 600 == 0)
        warband_mpb_check("periodic");
    if ((fr & 15) == 0 && memgov_in_mission && !port_in_setup && c87_glfree_on)
        idle_release();
    int oom = gov_oom_flag;
    if ((!oom && (fr & 31)) || port_in_setup)
        return;
    SceInt64 now = sceKernelGetProcessTimeWide();
    gov_head_t h;
    head_now(&h);
    size_t head = gov_head_bytes(&h);
    /* newlib free outside missions for the icon deform cap; map relief on low newlib */
    if (!memgov_in_mission) {
        memgov_map_nfree_kb = KB(h.nfree) ? KB(h.nfree) : 1;
        if (gov_maprelief_on && !oom && h.nfree < MAPRELIEF_NFREE &&
            (!g_maprelief_t || now - g_maprelief_t >= 60ll * 1000 * 1000)) {
            g_maprelief_t = now;
            map_relief(&h);
            head_now(&h);
            head = gov_head_bytes(&h);
            memgov_map_nfree_kb = KB(h.nfree) ? KB(h.nfree) : 1;
        }
    } else
        memgov_map_nfree_kb = 0;
    int level = oom || head < (5u << 20) ? 2
                : head < (12u << 20) || (h.nfree < (3u << 20) && h.phy_free + h.cd_free < (2u << 20)) ? 1 : 0;
    if (!level) {
        if (gov_music_hold && now - g_hold_t > 20ll * 1000 * 1000) {
            gov_music_hold = 0;
            sceClibPrintf("[gov] music hold off: head %u KB for 20 s\n", KB(head));
        }
        if (gov_music_hold && head < (16u << 20))
            g_hold_t = now; /* not back yet: keep holding */
        if ((fr & 255) == 0)
            warband_rescue_rearm();
        return;
    }
    if (!gov_relief_on) {
        gov_oom_flag = 0;
        __sync_synchronize();
        gov_relief_seq++;
        return;
    }
    SceInt64 gap = now - g_relief_t;
    if (level >= 2 && gov_music_hold)
        g_hold_t = now;
    if (gap < (oom ? 2ll : 15ll) * 1000 * 1000) {
        if (oom) { /* too soon for another relief: let the waiting threads move on */
            gov_oom_flag = 0;
            __sync_synchronize();
            gov_relief_seq++;
        }
        return;
    }
    relief(level, oom, &h);
    gov_oom_flag = 0;
    __sync_synchronize();
    gov_relief_seq++;
}

/* ---- hooks ------------------------------------------------------------------------------------- */

void memgov_patch(void) {
    gov_rec_on = rec_patch();
    if (!gov_rec_on)
        sceClibPrintf("[gov] pages of render records: not patched as expected\n");
    gov_on = !port_flag("nogov");
    gov_music_on = gov_on && !port_flag("nogov_music");
    gov_lazy_on = gov_on && !port_flag("nogov_lazy");
    gov_g1keep_on = !port_flag("nog1keep");
    gov_edges_on = gov_on && !port_flag("nogov_edges");
    /* tableaus, relief, terrain prediction */
    gov_tablow_on = gov_on && !port_flag("nogov_tablow");
    gov_tabfree_on = gov_on && !port_flag("nogov_tabfree");
    gov_relief_on = gov_on && !port_flag("nogov_relief");
    gov_lazymis_on = gov_relief_on && !port_flag("nogov_lazymis");
    gov_musichold_on = gov_relief_on && !port_flag("nogov_musichold");
    gov_terrain_on = gov_on && !port_flag("nogov_terrain") && terrgrid_patch();
    gov_g2_on = gov_on && !port_flag("nogov_g2");
    gov_maprelief_on = gov_on && !port_flag("nogov_maprelief");
    if (gov_tabfree_on) {
        g_rm = (uint8_t *)so_symbol(&so_mod, "rgl_rm");
        uintptr_t d = so_symbol(&so_mod, "_ZN19rglResource_manager29delete_render_target_materialEP11rglMaterial");
        cs_dx = (uint8_t *)so_symbol(&so_mod, "directx_cs");          /* memgov_tab_free_gl */
        cs_buf = (uint8_t *)so_symbol(&so_mod, "directx_buffer_cs");
        /* push {r4-fp,lr}; sub sp,sp,#36 (0x1f6d6c) */
        if (g_rm && d && cs_dx && cs_buf && ((const uint32_t *)d)[0] == 0xE92D4FF0 &&
            ((const uint32_t *)d)[1] == 0xE24DD024) {
            static const uint32_t dx[2] = { 0xE92D4FF0, 0xE24DD024 };
            uintptr_t t = port_flag("nogov_tabhook") ? 0 : make_trampoline(d, (uintptr_t)&del_rt_hook, dx);
            del_rt_mat = (void *)(t ? t : d); /* no hook: the engine's own deletes are not seen, as before */
        } else
            gov_tabfree_on = 0;
    }
    if (!gov_on) {
        sceClibPrintf("[gov] off (nogov)\n");
        return;
    }
    static const uint32_t kx[2] = { 0xE92D4FF0, 0xE24DDF4F }; /* push {r4-fp,lr}; sub sp,sp,#316 (0xdc478) */
    static const uint32_t rx[2] = { 0xE92D4FF0, 0xED2D8B08 }; /* push {r4-fp,lr}; vpush {d8-d11} (0xe34fc) */
    uintptr_t k = so_symbol(&so_mod, "_ZN17Terrain_generator7set_keyERK9rglString");
    uintptr_t r = so_symbol(&so_mod, "_ZN11rglManifold9recomputeEv");
    set_key_orig = (void *)(k ? make_trampoline(k, (uintptr_t)&set_key_hook, kx) : 0);
    if (*(const uint32_t *)(so_mod.text_base + 0xddd2c) == poly_ldr[0])
        poly_max = 8;
    recompute_orig = (void *)(r ? make_trampoline(r, (uintptr_t)&recompute_hook, rx) : 0);
    if (!recompute_orig)
        gov_edges_on = 0;
    rows_patch(r);
    {
        static const uint32_t fx[2] = { 0xE92D4FF0, 0xE24DD004 }; /* push {r4-fp,lr}; sub sp,sp,#4 (0x1070c0) */
        static const uint32_t vx[2] = { 0xE92D47F0, 0xE1A0A001 }; /* push {r4-sl,lr}; mov sl,r1 (0x1072f8) */
        uintptr_t f = so_symbol(&so_mod, "_ZNSt6vectorI16rglManifold_faceSaIS0_EE17_M_default_appendEj");
        uintptr_t vv = so_symbol(&so_mod, "_ZNSt6vectorI18rglManifold_vertexSaIS0_EE17_M_default_appendEj");
        gov_mfgrow_on = gov_on && !port_flag("nogov_mfgrow");
        gov_squeeze_on = gov_on && !port_flag("nogov_squeeze");
        gov_squeeze_test = gov_squeeze_on && port_flag("gov_squeeze_test");
        if (gov_mfgrow_on) {
            face_app_orig = (void *)(f ? make_trampoline(f, (uintptr_t)&face_app_hook, fx) : 0);
            vert_app_orig = (void *)(vv ? make_trampoline(vv, (uintptr_t)&vert_app_hook, vx) : 0);
        }
        sceClibPrintf("[gov] manifold vector growth: faces %s, vertices %s\n",
                      face_app_orig ? "gentle" : "OFF", vert_app_orig ? "gentle" : "OFF");
    }
    sceClibPrintf("[gov] on: music release %s, lazy re-evict %s, manifold edge reserve %s, terrain key hook %s\n",
                  gov_music_on ? "on" : "off (nogov_music)", gov_lazy_on ? "on" : "off (nogov_lazy)",
                  gov_edges_on ? "on" : recompute_orig ? "off (nogov_edges)" : "OFF (prologue)",
                  set_key_orig ? "on" : "OFF (prologue)");
    sceClibPrintf("[gov] C38: tableau low-res %s, tableau RT free %s, relief %s (lazy in missions %s, music hold %s), "
                  "terrain cap %s\n",
                  gov_tablow_on ? "on" : "off (nogov_tablow)",
                  gov_tabfree_on ? "on" : port_flag("nogov_tabfree") ? "off (nogov_tabfree)" : "OFF (symbols)",
                  gov_relief_on ? "on" : "off (nogov_relief)", gov_lazymis_on ? "on" : "off",
                  gov_musichold_on ? "on" : "off", gov_terrain_on ? "on" : "log only (nogov_terrain)");
    sceClibPrintf("[gov] C79: G2 lazy re-evict on the map/menu after a mission %s, map relief under %u MB newlib %s\n",
                  gov_g2_on && gov_lazy_on ? "on" : "off (nogov_g2/nogov_lazy)", (unsigned)(MAPRELIEF_NFREE >> 20),
                  gov_maprelief_on ? "on" : "off (nogov_maprelief)");
}
