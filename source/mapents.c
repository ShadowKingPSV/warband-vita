/*
 * mapents.c - rglScene::tick 0x201654 for the world map scene in C.
 *
 * The map scene holds one entity per party (Native about 700, Gekokujo 1000, 1257 AD 1950) and ticks them all in
 * three loops: pre_tick (attached entities), tick, and the grid re-plot. Measured while riding in 1257 AD: 20 of the
 * 47 ms of a frame, nearly all of it waiting for memory: an entity is 700 bytes with about 13 of its cache lines
 * read, then its body, its mesh list and each mesh, one miss after the other.
 *
 * Here the same loops call the same engine functions with the same arguments in the same order, but
 *  - the lines of the entities ahead are fetched while the current one is worked on (PLD: a hint, no fault, no change);
 *  - rglStrategic_entity::pre_tick 0x203aa4 and tick 0x20363c are written out in C for entities without skeleton,
 *    particle systems and render target (all others go to the engine's function);
 *  - the re-plot is left out when the entity still covers the cells it was last put in. Only loop 3 of this function
 *    fills an entity's cell list (rglScene_map::insert_entity 0x201944 has no other caller), with the cells its box
 *    covers, so the box of the last time says what the list holds. perfgame2.c's replot_h does the same by walking
 *    the list (more misses); the order inside a cell's list is not read by anything on the map.
 * Values equal to what memory already holds are not stored again.
 *
 * mapents_rest (ptick.c: maps with so many parties that they are updated in turns, only in mods): most entities have
 * nothing to do. One whose frame did not change, without particles and not attached to another, rests after its tick:
 * one line of it is looked at instead of about twenty, until its frame changes, its party has a tick (E_MARK) or 8
 * ticks have passed. What a tick would have done to it is clear a counter nobody reads (E_SEEN).
 *
 * Missions (mission_ents_tick; off: nomisents): the same loops for the 1900-2800 props of a town or a castle, nearly
 * all of them at rest from the second tick on. Differences:
 *  - entities with a skeleton are taken out of the grid and put in again in every tick, in the order of the list, as
 *    the engine and replot_h (perfgame2.c) do it: rglScene_map::get_entities_near_box reads the order inside a cell;
 *  - entities come and go all the time, also to an address that was in use a moment ago: a new one starts without
 *    what the table says about the old one;
 *  - one at rest has a full tick in every 32nd instead of every 8th;
 *  - the engine's functions that change an entity without its "frame changed" mark set E_MARK (hooks below).
 *
 * extras/scripts/mapents_test.sh runs it against the engine's function on random scenes.
 * Off: ux0:data/warband/nomapents (test builds; the release build always has it on).
 */
#include <stdint.h>
#include <string.h>
#ifdef MAPENTS_HOST
#include "mapents_host.h"
#else
#include <stdio.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <so_util/so_util.h>
#include "devflag.h"
#ifndef DATA_PATH
#define DATA_PATH "ux0:data/warband/"
#endif
extern so_module so_mod;
#define PA(a) ((void *)(uintptr_t)(a))
#define CALL(fn, a, b, c, d) ((uint32_t(*)(uint32_t, uint32_t, uint32_t, uint32_t))(uintptr_t)(fn))(a, b, c, d)
#define PLD(a) __builtin_prefetch(PA(a))
#define NOW() sceKernelGetProcessTimeLow()
#define BASE() ((uint32_t)so_mod.text_base)
#endif
#include "mapents.h"
#pragma GCC optimize("no-fast-math")

typedef uint32_t __attribute__((may_alias)) u32a;
typedef float __attribute__((may_alias)) f32a;
#define R32(a) (*(const u32a *)PA(a))
#define W32(a, v) (*(u32a *)PA(a) = (uint32_t)(v))
#define RF(a) (*(const f32a *)PA(a))
#define WF(a, v) (*(f32a *)PA(a) = (v))
#define R8(a) (*(const uint8_t *)PA(a))
#define W8(a, v) (*(uint8_t *)PA(a) = (uint8_t)(v))

/* rglScene */
#define S_ENTS   0x90 /* vector of entities: begin, end */
#define S_PEND   0x9c /* vector of new entities */
#define S_DIM    0x08 /* grid: cells x, y; origin +0x10, cell size +0x20, columns +0x28 */
#define S_FREEG  0x38 /* free grid nodes */
#define S_FREEL  0x48 /* free location nodes */
/* rglEntity / rglStrategic_entity */
#define E_NODES  0x14  /* its cells: location list */
#define E_LAST   0x18  /* frame of the last tick (64 bytes) */
#define E_FRAME  0x58
#define E_BODY   0x98
#define E_BMIN   0x9c
#define E_BMAX   0xac
#define E_METAS  0xf4  /* vector of rglMeta_mesh */
#define E_MESHES 0x100 /* vector of rglMesh */
#define E_PARTS  0x10c /* vector of loose bodies */
#define E_FLAGS  0x120
#define E_CHG    0x121 /* frame changed; +1: in the last tick */
#define E_MARK   0x123 /* free byte of the engine's record (padding): ptk_leave sets it after each tick of the party */
#define E_SCALE  0x12c
#define E_CHILD  0x13c
#define E_PARENT 0x14c
#define E_USED   0x178
#define E_RT     0x290 /* render target material */
#define E_LIGHT  0x2a4
#define E_PSYS   0x2a8 /* vector of particle systems */
#define E_SEEN   0x2b4
#define E_SKEL   0x2b8
#define M_PSYS   0x198 /* rglMesh: vector of particle systems */

#define F_INSERT 0x201944 /* rglScene_map::insert_entity */
#define F_MPSYS  0x1de9dc /* rglMesh::tick_particle_systems */
#define F_MMPSYS 0x1e2208 /* rglMeta_mesh::tick_particle_systems */
#define F_GROW   0xaf4b0  /* std::vector<rglEntity *>::_M_emplace_back_aux */
#define F_ORTHO  0x88afc   /* rglMat3::ortogonalize */
#define F_RELOC  0x122710  /* rglScene_map::relocate_body */
#define F_BMIN   0xae3ec  /* rglBody_part::box_min: this + 0x24 */
#define F_BMAX   0xae3f4  /* rglBody_part::box_max: this + 0x34 */
#define V_STRAT  "_ZTV19rglStrategic_entity"
#define GOT_G1   0x3d7dc4 /* read by rglStrategic_entity::tick 0x203680, 0x203694 */
#define GOT_G2   0x3d7748

#define TAB_MAX 4096
typedef struct { /* what an entity's cell list was made from */
    uint32_t e;
    uint32_t box[4]; /* x and y of box min, box max (bits) */
    uint16_t c[4];   /* first and last cell */
    uint32_t pad;
} me_ent;
static me_ent tab[TAB_MAX] __attribute__((aligned(32)));
static uint32_t tab_n, tab_scene; /* entries of the last pass, and its scene */
static uint32_t who[TAB_MAX];     /* the entities of the last pass */
static uint8_t idle[TAB_MAX];     /* it may rest */
static uint8_t rowst[TAB_MAX];    /* entdraw.c: what its row is worth */
me_draw ments = { .who = who, .idle = idle, .state = rowst };
static uint16_t run[TAB_MAX], todo[TAB_MAX]; /* those with a tick, those whose box changed */
static uint32_t strat, bmin_fn, bmax_fn, base, g1, g2;
static uint32_t me_buf[20] __attribute__((aligned(16)));
static uint32_t tmpf, dtp; /* guest addresses: a frame, the time step */
int mapents_on, mapents_rest, mission_ents_on;
static int rest, mis; /* of this call: entities may rest, a mission's scene */
static int d1 = 5, d2 = 3, d3 = 2; /* how far ahead: entity, its body and lists, its meshes */
static uint32_t st_n, st_full, st_todo, st_plot, st_us[3], st_fr, st_eng, st_rest, tick_no;

/* rglScene_map::insert_entity's cell index for one axis (0x201960..0x2019a8); -1: NaN */
static inline int cell_of(float v, float org, float size, int dim) {
    float s = (v - org) / size;
    if (s != s)
        return -1;
    if (s <= 0.0f)
        return 0;
    if (s < (float)(dim - 1))
        return (int)s + 1;
    return dim - 1;
}
/* the cells the entity's box covers; 0: not known (NaN, box turned over, a grid too large for the table) */
static int cells(uint32_t s, uint32_t e, uint16_t c[4]) {
    int nx = (int)R32(s + S_DIM), ny = (int)R32(s + S_DIM + 4);
    float ox = RF(s + 0x10), oy = RF(s + 0x14), sx = RF(s + 0x20), sy = RF(s + 0x24);
    int x0 = cell_of(RF(e + E_BMIN), ox, sx, nx), y0 = cell_of(RF(e + E_BMIN + 4), oy, sy, ny);
    int x1 = cell_of(RF(e + E_BMAX), ox, sx, nx), y1 = cell_of(RF(e + E_BMAX + 4), oy, sy, ny);
    if (x0 < 0 || y0 < 0 || x0 > x1 || y0 > y1 || x1 > 65535 || y1 > 65535)
        return 0;
    c[0] = (uint16_t)x0, c[1] = (uint16_t)y0, c[2] = (uint16_t)x1, c[3] = (uint16_t)y1;
    return 1;
}

/* rglStrategic_entity::tick 0x20363c; the caller has made sure there is no skeleton (+0x2b8), particle system
 * (+0x2a8) and render target (+0x290). 1: the next tick will find nothing to do either, if
 * nothing touches the entity before */
static int ent_tick(uint32_t e) {
    uint32_t b = R32(e + E_BODY);
    int chg = R8(e + E_CHG) || R8(e + E_CHG + 1); /* rglEntity::frame_changed 0x1d94c0 */
    int still = !chg;
    if (b) {
        uint32_t vt = R32(b), ty = CALL(R32(vt + 8), b, 0, 0, 0), fl = R32(b + 8);
        int skip = 0;
        if (ty == 3 && !R32(g1) && !R32(g2 + 0xb8) && !(fl & 0x8e0000u))
            skip = 1;
        else if ((fl & 0x800000u) && !chg)
            skip = 1;
        if (!skip) {
            float sx = RF(e + E_SCALE), sy = RF(e + E_SCALE + 4), sz = RF(e + E_SCALE + 8);
            uint32_t fr = e + E_FRAME;
            if (!(sx == 1.0f && sy == 1.0f && sz == 1.0f)) { /* the frame without the scale */
                float ix = 1.0f / sx, iy = 1.0f / sy, iz = 1.0f / sz;
                for (uint32_t i = 0; i < 64; i += 4)
                    W32(tmpf + i, R32(fr + i));
                for (uint32_t i = 0; i < 12; i += 4) {
                    WF(tmpf + i, ix * RF(tmpf + i));
                    WF(tmpf + 16 + i, iy * RF(tmpf + 16 + i));
                    WF(tmpf + 32 + i, iz * RF(tmpf + 32 + i));
                }
                fr = tmpf;
            }
            CALL(R32(vt + 36), b, fr, 0, 0);
        }
        for (int k = 0; k < 2; k++) { /* box max, then box min */
            uint32_t f = R32(vt + (k ? 44 : 48)), to = e + (k ? E_BMIN : E_BMAX), p;
            if (f == (k ? bmin_fn : bmax_fn))
                p = b + (k ? 0x24 : 0x34);
            else
                p = CALL(f, b, 0, 0, 0);
            for (uint32_t i = 0; i < 16; i += 4) {
                uint32_t v = R32(p + i);
                if (R32(to + i) != v)
                    W32(to + i, v);
            }
        }
    }
    for (uint32_t m = R32(e + E_MESHES); m < R32(e + E_MESHES + 4); m += 4) {
        uint32_t o = R32(m);
        if (R32(o + M_PSYS) != R32(o + M_PSYS + 4)) {
            CALL(base + F_MPSYS, o, e, dtp, e + E_FRAME);
            still = 0;
        }
    }
    for (uint32_t m = R32(e + E_METAS); m < R32(e + E_METAS + 4); m += 4) {
        uint32_t o = R32(m), l = o + R32(o + 0x74) * 12;
        for (uint32_t q = R32(l + 0x34), z = R32(l + 0x38); q != z; q += 4) {
            uint32_t h = R32(q);
            if (R32(h + M_PSYS) != R32(h + M_PSYS + 4)) { /* the meshes before it have none: nothing to do for them */
                CALL(base + F_MMPSYS, o, e, dtp, e + E_FRAME);
                still = 0;
                break;
            }
        }
    }
    chg = R8(e + E_CHG) || R8(e + E_CHG + 1); /* asked again: the calls above may set it */
    if (chg) {
        uint32_t l = R32(e + E_LIGHT), c;
        if (R32(e + E_PARTS) != R32(e + E_PARTS + 4)) { /* its loose bodies go with it (0x20392c..0x2039c0) */
            for (uint32_t i = 0; i < 64; i += 4)
                W32(tmpf + i, R32(e + E_FRAME + i));
            CALL(base + F_ORTHO, tmpf, 0, 0, 0);
            for (uint32_t i = 0; i < (R32(e + E_PARTS + 4) - R32(e + E_PARTS)) >> 2; i++) {
                uint32_t o = R32(R32(e + E_PARTS) + 4 * i);
                CALL(R32(R32(o) + 36), o, tmpf, 0, 0);
                CALL(base + F_RELOC, R32(e + 4), R32(R32(e + E_PARTS) + 4 * i), 0, 0);
            }
        }
        if (l)
            for (uint32_t i = 0; i < 16; i += 4)
                W32(l + 0x24 + i, R32(e + E_FRAME + 48 + i));
        if ((c = R32(e + E_CHILD)) != 0)
            CALL(R32(R32(c) + 0x60), c, e + E_FRAME, 0, 0);
    }
    /* this frame becomes the last one */
    uint32_t f = e + E_FRAME, t = e + E_LAST;
    for (uint32_t i = 0; i < 64; i += 16) {
        uint32_t a = R32(f + i), bb = R32(f + i + 4), c = R32(f + i + 8), d = R32(f + i + 12);
        if ((a ^ R32(t + i)) | (bb ^ R32(t + i + 4)) | (c ^ R32(t + i + 8)) | (d ^ R32(t + i + 12)))
            W32(t + i, a), W32(t + i + 4, bb), W32(t + i + 8, c), W32(t + i + 12, d);
    }
    if (chg) {
        W8(e + E_CHG + 1, R8(e + E_CHG));
        W8(e + E_CHG, 0);
        still = 0;
    }
    if (R32(e + E_SEEN))
        W32(e + E_SEEN, 0);
    if (R32(e + E_USED))
        W32(e + E_USED, 0);
    if (rest && R8(e + E_MARK))
        W8(e + E_MARK, 0);
    return still && !R32(e + E_PARENT);
}

/* the cache lines ent_tick and the re-plot read, by how many pointers away they are */
static inline void pf_ent(uint32_t e) {
    PLD(e);
    PLD(e + 0x20);
    PLD(e + 0x40);
    PLD(e + 0x60);
    PLD(e + 0x80);
    PLD(e + 0xa0);
    PLD(e + 0xb8);
    PLD(e + 0xf4);
    PLD(e + 0x110);
    PLD(e + 0x130);
    PLD(e + 0x178);
    PLD(e + 0x290);
    PLD(e + 0x2a8);
    PLD(e + 0x2b8);
}
static inline void pf_lists(uint32_t e) {
    uint32_t b = R32(e + E_BODY), m = R32(e + E_MESHES), q = R32(e + E_METAS);
    if (b) {
        PLD(b);
        PLD(b + 0x20);
        PLD(b + 0x40);
        PLD(b + 0x64);
    }
    if (m != R32(e + E_MESHES + 4))
        PLD(m);
    if (q != R32(e + E_METAS + 4))
        PLD(q);
}
static inline void pf_meshes(uint32_t e) {
    uint32_t z = R32(e + E_MESHES + 4);
    for (uint32_t m = R32(e + E_MESHES), k = 0; m < z && k < 6; m += 4, k++)
        PLD(R32(m) + M_PSYS);
    if (R32(e + E_METAS) != R32(e + E_METAS + 4)) {
        uint32_t o = R32(R32(e + E_METAS));
        PLD(o + 0x34);
        PLD(o + 0x74);
    }
}

/* takes the entity out of its cells (loop 3 of the engine's function, 0x201784..0x201854) */
static void unplot(uint32_t s, uint32_t e) {
    uint32_t first = R32(e + E_NODES), l;
    for (l = first; l; l = R32(l)) {
        uint32_t g = R32(l + 4), next = R32(g), prev = R32(g + 4);
        if (!prev)
            W32(R32(R32(s + 0x28) + 4 * R32(l + 8)) + 36 * R32(l + 12) + 0x20, next);
        else
            W32(prev, next);
        next = R32(g);
        if (next)
            W32(next + 4, R32(g + 4));
        W32(g, R32(s + S_FREEG));
        W32(s + S_FREEG, g);
    }
    W32(e + E_NODES, 0);
    if (first) {
        for (l = first; R32(l); l = R32(l))
            ;
        W32(l, R32(s + S_FREEL));
        W32(s + S_FREEL, first);
    }
}

/* Entities were taken out of the list since the last pass and the ones behind them moved up: so do their entries here.
 * New ones are at the end. */
static void follow(uint32_t vec, uint32_t n) {
    uint32_t i = 0, j;
    while (i < n && i < tab_n && who[i] == R32(vec + 4 * i))
        i++;
    if (i == tab_n)
        return; /* the same ones, and maybe new ones */
    for (j = i; i < n && i < TAB_MAX; i++) {
        uint32_t e = R32(vec + 4 * i), k = j;
        while (k < tab_n && who[k] != e)
            k++;
        if (k < tab_n) {
            tab[i] = tab[k];
            idle[i] = (uint8_t)(idle[k] && tab[i].e == e);
            rowst[i] = k < ments.cap ? rowst[k] : ROW_NONE;
            if (rowst[i])
                ments.row[i] = ments.row[k], ments.key[i] = ments.key[k];
            j = k + 1;
        } else
            tab[i].e = 0, idle[i] = 0, rowst[i] = ROW_NONE;
    }
    tab_n = i;
}

static inline int resting(uint32_t i) { return i < tab_n && idle[i] && ((i + tick_no) & (mis ? 31 : 7)); }

#if !defined(WARBAND_RELEASE) && !defined(MAPENTS_HOST)
/* test builds: what the full tick of every 8th pass finds changed on an entity at rest came too late */
uint32_t ments_late;
static uint32_t late_sum(uint32_t e) {
    uint32_t h = 0;
    for (uint32_t i = E_BMIN; i < E_BMAX + 12; i += 4)
        h = (h ^ R32(e + i)) * 16777619u;
    for (uint32_t i = 0; i < 64; i += 4)
        h = (h ^ R32(e + E_LAST + i)) * 16777619u;
    return h;
}
#endif

/* rglScene::tick(scene, dt); `orig` is the engine's function (its trampoline) */
static void ents_tick(uint32_t s, uint32_t dt, uint64_t (*orig)(uint32_t, uint32_t)) {
    uint32_t end, it, i, k, m = 0, nt = 0, n, vec;
    if (!strat || R32(s + S_ENTS + 4) - R32(s + S_ENTS) + R32(s + S_PEND + 4) - R32(s + S_PEND) > 4 * (TAB_MAX - 64)) {
        tab_n = ments.n = 0;
        st_eng++;
        orig(s, dt);
        return;
    }
    if (tab_scene != s)
        tab_scene = s, tab_n = ments.n = 0;
    W32(dtp, dt);
    tick_no++;
#ifndef WARBAND_RELEASE
    uint32_t t0 = NOW(), t1;
#endif
    for (it = R32(s + S_PEND); it < R32(s + S_PEND + 4); it += 4) { /* 0x201664: new ones start and join the list */
        uint32_t e = R32(it), at;
        CALL(R32(R32(e) + 16), e, 0, 0, 0);
        at = R32(s + S_ENTS + 4);
        if (at == R32(s + S_ENTS + 8))
            CALL(base + F_GROW, s + S_ENTS, it, 0, 0);
        else {
            W32(at, R32(it));
            W32(s + S_ENTS + 4, at + 4);
        }
        at = (R32(s + S_ENTS + 4) - R32(s + S_ENTS)) / 4 - 1;
        if (at < TAB_MAX)
            tab[at].e = who[at] = 0, idle[at] = 0, rowst[at] = ROW_NONE; /* the last one before it may have been at the same address */
    }
    if (R32(s + S_PEND + 4) != R32(s + S_PEND))
        W32(s + S_PEND + 4, R32(s + S_PEND));
    vec = R32(s + S_ENTS), end = R32(s + S_ENTS + 4);
    follow(vec, (end - vec) >> 2);
    if (!rest)
        memset(idle, 0, sizeof(idle));
    for (it = vec, i = 0; it < end; it += 4, i++) { /* 0x2016e0 */
        if (it + 32 < end) {
            uint32_t a = R32(it + 32);
            if (resting(i + 8))
                PLD(a + E_FLAGS);
            else {
                PLD(a);
                PLD(a + E_PARENT);
            }
        }
        uint32_t e = R32(it), vt;
        if (resting(i) && !(R32(e + E_FLAGS) >> 8)) /* E_CHG, E_CHG + 1, E_MARK */
            continue;
        if (m < TAB_MAX)
            run[m++] = (uint16_t)i;
        vt = R32(e);
        if (vt == strat && !R32(e + E_PARENT))
            continue;
        CALL(R32(vt + 36), e, dtp, 0, 0);
        end = R32(s + S_ENTS + 4);
    }
    vec = R32(s + S_ENTS), end = R32(s + S_ENTS + 4);
    uint32_t seen = i; /* those that came in during the loop below follow after run[] */
    st_rest += i - m;
#ifndef WARBAND_RELEASE
    t1 = NOW(), st_us[0] += t1 - t0, t0 = t1;
#endif
#define NTH(k) ((k) < m ? run[k] : seen + (k) - m)
    for (k = 0; (i = NTH(k)) < (end - vec) >> 2; k++) { /* 0x201714 */
        uint32_t a;
        n = (end - vec) >> 2;
        if ((a = NTH(k + (uint32_t)d1)) < n)
            pf_ent(R32(vec + 4 * a));
        if ((a = NTH(k + (uint32_t)d2)) < n)
            pf_lists(R32(vec + 4 * a));
        if ((a = NTH(k + (uint32_t)d3)) < n)
            pf_meshes(R32(vec + 4 * a));
        uint32_t e = R32(vec + 4 * i);
        int still = 0;
        if (i < TAB_MAX && R32(e + E_FLAGS) >> 8)
            rowst[i] = ROW_NONE;
        if (R32(e) == strat && !R32(e + E_SKEL) && R32(e + E_PSYS) == R32(e + E_PSYS + 4) && !R32(e + E_RT))
        {
#if !defined(WARBAND_RELEASE) && !defined(MAPENTS_HOST)
            int was = i < tab_n && idle[i] && !(R32(e + E_FLAGS) >> 8);
            uint32_t h = was ? late_sum(e) : 0;
#endif
            still = ent_tick(e);
#if !defined(WARBAND_RELEASE) && !defined(MAPENTS_HOST)
            if (was && h != late_sum(e) && ments_late++ < 20)
                sceClibPrintf("[mapents] entity %u changed without a mark\n", (unsigned)R32(e + 8));
#endif
        } else {
            st_full++;
            CALL(R32(R32(e) + 32), e, dt, 0, 0);
            end = R32(s + S_ENTS + 4);
        }
        /* its own tick is the last thing to change its box: what loop 3 will find */
        if (i < TAB_MAX) {
            me_ent *q = &tab[i];
            idle[i] = (uint8_t)(still && rest);
            if (!idle[i])
                rowst[i] = ROW_NONE;
            if (i < tab_n && q->e == e && R32(e + E_NODES) && q->box[0] == R32(e + E_BMIN) && q->box[1] == R32(e + E_BMIN + 4) &&
                q->box[2] == R32(e + E_BMAX) && q->box[3] == R32(e + E_BMAX + 4))
                continue;
            idle[i] = 0; /* not before it is in the grid as it should be */
            rowst[i] = ROW_NONE;
            todo[nt++] = (uint16_t)i;
        }
    }
#ifndef WARBAND_RELEASE
    t1 = NOW(), st_us[1] += t1 - t0, t0 = t1;
#endif
    vec = R32(s + S_ENTS), end = R32(s + S_ENTS + 4);
    n = (end - vec) >> 2;
    st_todo += nt;
    for (k = 0;; k++) { /* 0x201740 */
        i = k < nt ? todo[k] : k - nt + TAB_MAX; /* those without a place in the table every time */
        if (i >= n)
            break;
        uint32_t e = R32(vec + 4 * i), vt = R32(e);
        me_ent *q = i < TAB_MAX ? &tab[i] : 0;
        uint16_t c[4];
        int known = q && vt == strat && !(mis && R32(e + E_SKEL)) && cells(s, e, c), same = 0;
        if (known && i < tab_n && q->e == e && R32(e + E_NODES) && !memcmp(q->c, c, sizeof(c)))
            same = 1;
        if (!same && CALL(R32(vt + 52), e, 0, 0, 0) == 1) {
            st_plot++;
            unplot(s, e);
            CALL(base + F_INSERT, s, e, 0, 0);
        }
        if (!q)
            continue;
        q->e = known ? e : 0;
        q->box[0] = R32(e + E_BMIN), q->box[1] = R32(e + E_BMIN + 4);
        q->box[2] = R32(e + E_BMAX), q->box[3] = R32(e + E_BMAX + 4);
        memcpy(q->c, c, sizeof(c));
    }
    tab_n = n < TAB_MAX ? n : TAB_MAX;
    memcpy(who, PA(vec), 4 * tab_n);
    ments.n = rest ? tab_n : 0;
    ments.scene = s;
    st_n += n;
    st_fr++;
#ifndef WARBAND_RELEASE
    t1 = NOW(), st_us[2] += t1 - t0;
#endif
    /* the rest (particle systems of the scene) is the engine's: with no entities its loops above do nothing */
    end = R32(s + S_ENTS + 4);
    W32(s + S_ENTS + 4, vec);
    orig(s, dt);
    W32(s + S_ENTS + 4, end);
}

void mapents_tick(uint32_t s, uint32_t dt, uint64_t (*orig)(uint32_t, uint32_t)) {
    rest = mapents_rest;
    mis = 0;
    ents_tick(s, dt, orig);
}
void mission_ents_tick(uint32_t s, uint32_t dt, uint64_t (*orig)(uint32_t, uint32_t)) {
    rest = mis = 1;
    ents_tick(s, dt, orig);
}
void mapents_forget(void) {
    tab_n = tab_scene = ments.n = 0;
#if !defined(WARBAND_RELEASE) && !defined(MAPENTS_HOST)
    if (ments_late)
        sceClibPrintf("[mapents] %u found changed without a mark in the last scene\n", (unsigned)ments_late);
    ments_late = 0;
#endif
    memset(rowst, ROW_NONE, sizeof(rowst));
}

/* entities, given to the engine's tick, boxes looked at, put in the grid again, us of the 3 loops, frames, engine frames,
 * entities that rested */
void mapents_stats(uint32_t out[10]) {
    out[0] = st_n, out[1] = st_full, out[2] = st_todo, out[3] = st_plot;
    out[4] = st_us[0], out[5] = st_us[1], out[6] = st_us[2], out[7] = st_fr, out[8] = st_eng;
    out[9] = st_rest;
    st_n = st_full = st_todo = st_plot = st_us[0] = st_us[1] = st_us[2] = st_fr = st_eng = st_rest = 0;
}

void mapents_setup(uint32_t vtable, uint32_t buf, int a, int b, int c) {
    base = BASE();
    strat = vtable ? vtable + 8 : 0;
    bmin_fn = base + F_BMIN;
    bmax_fn = base + F_BMAX;
    g1 = R32(base + GOT_G1);
    g2 = R32(base + GOT_G2);
    if (!buf)
        buf = (uint32_t)(uintptr_t)me_buf;
    tmpf = buf;
    dtp = buf + 64;
    if (a)
        d1 = a, d2 = b, d3 = c;
}

#ifndef MAPENTS_HOST
int port_flag(const char *name); /* bootcuts.c */
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]); /* patch.c */
/* Functions that change an entity and leave its "frame changed" mark alone: set_initial_frame, .._and_scale,
 * add_/clear_/stop_particle_systems, add_mesh, add_meta_mesh, clear_meshes, add_static_body_part. They mark it first,
 * then the engine's function runs with every register and the stack as it was. */
#define W_N 9
static uintptr_t wake_o[W_N];
#define WAKE(n)                                                                                  \
    __attribute__((naked, target("arm"))) static void wake##n(void) {                            \
        __asm__ volatile("mov ip, #1\n strb ip, [r0, #0x123]\n"                                  \
                         "movw ip, #:lower16:%c0\n movt ip, #:upper16:%c0\n ldr pc, [ip, %1]"    \
                         :: "i"(wake_o), "i"(4 * n));                                            \
    }
WAKE(0) WAKE(1) WAKE(2) WAKE(3) WAKE(4) WAKE(5) WAKE(6) WAKE(7) WAKE(8)
void mapents_patch(void) {
    int a = 0, b = 0, c = 0;
    if (dev_file(DATA_PATH "nomapents"))
        return;
#ifndef WARBAND_RELEASE
    FILE *f = fopen(DATA_PATH "mapents_d", "r"); /* test builds: the three distances */
    if (f) {
        if (fscanf(f, "%d %d %d", &a, &b, &c) != 3 || a < 1 || b < 1 || c < 1 || a > 32 || b > 32 || c > 32)
            a = b = c = 0;
        fclose(f);
    }
#endif
    mapents_setup((uint32_t)so_symbol(&so_mod, V_STRAT), 0, a, b, c);
    mapents_on = strat != 0;
    if (strat && !port_flag("nomisents")) {
        static const uint32_t at[W_N] = { 0x1d9824, 0x1d98ac, 0x204194, 0x20427c, 0x2042e4, 0xdd3c4, 0xe8ef8, 0x1d9774, 0x20437c };
        static const uint32_t ex[W_N][2] = {
            { 0xe2812020, 0xe2813010 }, { 0xe92d41f0, 0xe1a08000 }, { 0xe92d47f0, 0xe1a0a000 }, { 0xe92d4070, 0xe1a04000 },
            { 0xe59032a8, 0xe59012ac }, { 0xe92d47f0, 0xe1a0a000 }, { 0xe92d47f0, 0xe1a0a000 }, { 0xe92d4070, 0xe1a04000 },
            { 0xe92d47f0, 0xe1a0a000 } };
        static const uintptr_t hook[W_N] = { (uintptr_t)&wake0, (uintptr_t)&wake1, (uintptr_t)&wake2, (uintptr_t)&wake3, (uintptr_t)&wake4,
                                             (uintptr_t)&wake5, (uintptr_t)&wake6, (uintptr_t)&wake7, (uintptr_t)&wake8 };
        int ok = 0;
        for (int i = 0; i < W_N; i++)
            ok += (wake_o[i] = make_trampoline(so_mod.text_base + at[i], hook[i], ex[i])) != 0;
        mission_ents_on = ok == W_N;
        if (!mission_ents_on)
            sceClibPrintf("[mapents] missions: %d of %d hooks\n", ok, W_N);
    }
    sceClibPrintf("[mapents] map entity loops in C: %s (%d %d %d)\n", mapents_on ? "on" : "no vtable", d1, d2, d3);
}
#endif
