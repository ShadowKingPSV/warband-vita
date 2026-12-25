/*
 * scnsurf.c - a scene's surface (rglManifold) without the faces of its props.
 *
 * The world map finds ways over its rglManifold: points, faces with their neighbours, edges. A mission scene gets one
 * too: Terrain_generator::build_manifold 0x11ce40 makes it from the terrain, then rglScene::add_body 0x1017cc appends
 * every collision face of every prop, tree and interior, and a second rglManifold::recompute 0xe34fc pairs the edges of
 * all of them. That is 136 bytes per face, 36 per corner and 36 per edge, about 400 for a prop's face: 5 MB in a castle
 * siege, 22 MB in 1257 AD's London.
 *
 * Nothing in a mission reads them. Every load of rglScene + 0xb8 in the engine, map code left out:
 *   0xd0808 Missile::missile_collides_world: the normal of a terrain face, by the number rglTerrain_map gives;
 *   0xdb8ac setup_battle_scene: all points, for the bounds of the shadow map;
 *   0x1129a4, 0x1160a8, 0x11da10 Terrain_generator: points of the terrain;
 *   0x1013cc insert_manifold, 0x202c18 clear_all: delete it; the rest only ask whether there is one;
 *   0x242360 update_shadow_map: not called from anywhere;
 *   0x204cc8 get_shadow_quads and 0x20539c build_shadow_mesh: character shadows, see below.
 * Collisions use the bodies in the grid (rglScene_map::insert_body 0x1069b0), whose quads have their own points.
 *
 * So the four calls of add_body put a body of the mission's scene into the grid and do nothing else, in the setup and
 * for props that a script spawns later. A quad still gets the number its face would have had: get_ground_height_at
 * 0x57fc0 skips quads without one. The bounds of the shadow map get the props' points from the grid, the second
 * recompute is left out, and the terrain's edges are freed after the first. The world map's scene keeps the engine's
 * add_body (0x204474 serves both: rglStrategic_entity::add_static_body_part).
 *
 * insert_manifold is the last to read the terrain's faces, but for the missiles: 12 of 136 bytes. The faces shrink to
 * those normals there and missile_collides_world counts in twelves. The points go when the setup is over. With the
 * edges that is 9 MB less for a grid of 153 x 153, 23 MB for 251 x 251.
 *
 * Character shadows lie on faces they look up by the numbers of the quads around, so a scene where they can come on
 * keeps the engine's whole surface: fields, villages and training grounds (shadowauto.c), any scene when the player has
 * them on in rgl_config.txt. Without the memory for that (memgov.c) the scene is thinned all the same and has none:
 * nothing asks for shadows on a surface without faces.
 * Off in test builds: ux0:data/warband/noscnsurf (all of it), noscnfree (the second part).
 */
#include <stdint.h>
#include <string.h>
#include <kubridge.h>
#include <psp2/kernel/clib.h>
#include <so_util/so_util.h>
#include "bootcuts.h"
#include "ptick.h"
#include "scnsurf.h"

extern so_module so_mod;
void *new_warband(unsigned n);
void free_warband(void *p);

#define SC_BODIES 76 /* rglScene_map: all bodies put into the grid, begin and end */
#define SC_MANIFOLD 0xb8
#define ENT_SCENE 4 /* rglStrategic_entity */
#define MF_FACES 0xc
#define MF_EDGES 0x18
#define FACE_SZ 136
#define FACE_NORMAL 84
#define BODY_NO 4
#define QUAD_PTS 68 /* the points in the scene, 16 bytes each */
#define QUAD_N 276
#define COMP_PARTS 68
#define COMP_N 72
enum { T_QUAD = 2, T_COMPOSITE = 3 };

static int on, free_on;
static int thin; /* the mission's scene: what is said above applies to it */
static void (*insert_body)(uint8_t *scene, uint8_t *body); /* 0x1069b0 */
static void (*add_body)(uint8_t *scene, uint8_t *body);    /* 0x1017cc */
static void (*insert_manifold)(uint8_t *scene, uint8_t *mf); /* 0x1013cc */
static void (*shadow_init)(uint8_t *sm, uint8_t *scene);     /* 0xe5ee4 */
static void (*simple_shadow)(uint8_t *ent, uint8_t *ctx, int a, int b); /* 0x20489c */
static uint8_t **mission; /* Mission + 0: its scene */
static uint8_t *terrain_mf;
static uint32_t next_no; /* face number of the next quad; the terrain's faces come first */
static unsigned bodies, quads, corners, freed_kb;

static inline int type_of(const uint8_t *body) {
    return ((int (*)(const void *))(*(uintptr_t *const *)body)[2])(body);
}

static void number(uint8_t *q) {
    *(uint32_t *)(q + BODY_NO) = next_no++;
    quads++;
    corners += *(int *)(q + QUAD_N);
}

static void add_body_c(uint8_t *scene, uint8_t *body) {
    if (!mission || scene != *mission) {
        add_body(scene, body);
        return;
    }
    bodies++;
    if (!thin) {
        add_body(scene, body);
        return;
    }
    int t = type_of(body);
    if (t == T_QUAD)
        number(body);
    else if (t == T_COMPOSITE) {
        uint8_t **part = *(uint8_t ***)(body + COMP_PARTS);
        for (int i = 0, n = *(int *)(body + COMP_N); i < n; i++)
            if (type_of(part[i]) == T_QUAD)
                number(part[i]);
    }
    insert_body(scene, body);
}

/* the loop at 0xdb8d4 on one quad: smallest and largest x, y, z as the sun sees them */
static void bounds(uint8_t *sc, const uint8_t *q) {
    const float *m = (const float *)(sc + 644), *o = (const float *)(sc + 692), *p = (const float *)(q + QUAD_PTS);
    float *lo = (float *)(sc + 564), *hi = (float *)(sc + 580);
    for (int i = 0, n = *(const int *)(q + QUAD_N); i < n; i++, p += 4) {
        float x = p[0] - o[0], y = p[1] - o[1], z = p[2] - o[2];
        for (int k = 0; k < 3; k++) {
            float v = x * m[4 * k] + y * m[4 * k + 1] + z * m[4 * k + 2];
            if (!(lo[k] < v))
                lo[k] = v;
            if (!(hi[k] > v))
                hi[k] = v;
        }
    }
}

/* rglShadowmap::init sets the empty bounds; the engine's loop over the terrain's points comes right after it */
static void shadow_init_c(uint8_t *sm, uint8_t *scene) {
    shadow_init(sm, scene);
    if (!thin)
        return;
    uint8_t *sc = *(uint8_t **)(sm + 696), **b = *(uint8_t ***)(scene + SC_BODIES), **e = *(uint8_t ***)(scene + SC_BODIES + 4);
    for (; b < e; b++) {
        int t = type_of(*b);
        if (t == T_QUAD)
            bounds(sc, *b);
        else if (t == T_COMPOSITE) {
            uint8_t **part = *(uint8_t ***)(*b + COMP_PARTS);
            for (int i = 0, n = *(int *)(*b + COMP_N); i < n; i++)
                if (type_of(part[i]) == T_QUAD)
                    bounds(sc, part[i]);
        }
    }
}

/* rglStrategic_entity::render, character shadows on */
static void simple_shadow_c(uint8_t *ent, uint8_t *ctx, int a, int b) {
    uint8_t *scene = *(uint8_t **)(ent + ENT_SCENE), *mf = *(uint8_t **)(scene + SC_MANIFOLD);
    if (mf && *(uint8_t **)(mf + MF_FACES) != *(uint8_t **)(mf + MF_FACES + 4) && !(thin && mission && scene == *mission))
        simple_shadow(ent, ctx, a, b);
}

void scnsurf_begin(void *m, int whole) {
    thin = on && !whole;
    mission = m;
    terrain_mf = NULL;
    next_no = 0;
    bodies = quads = corners = freed_kb = 0;
}

void scnsurf_choose(int whole) {
    thin = on && !whole;
}

int scnsurf_thin(void) {
    return thin;
}

unsigned scnsurf_props(void) {
    return bodies;
}

int scnsurf_terrain(uint8_t *mf) {
    if (!thin)
        return 0;
    uint8_t **e = (uint8_t **)(mf + MF_EDGES);
    uint8_t *old = e[0];
    freed_kb += (unsigned)(e[2] - old) >> 10;
    e[0] = e[1] = e[2] = NULL;
    if (old)
        free_warband(old);
    terrain_mf = mf;
    return 1;
}

int scnsurf_again(const uint8_t *mf) {
    return thin && (mf == terrain_mf || *(uint8_t **)(mf + MF_FACES) == *(uint8_t **)(mf + MF_FACES + 4));
}

/* missile_collides_world: face number * 136 becomes * 12, or back. 0: not the code known here */
static int stride12(int want) {
    static const struct {
        uint32_t at, w[2];
    } c[] = {
        { 0xd07e4, { 0xE0800200, 0xE0800080 } }, /* add r0, r0, r0, lsl #4 -> #1 */
        { 0xd0810, { 0xE0810180, 0xE0810100 } }, /* add r0, r1, r0, lsl #3 -> #2; then vldr [r0, #84], #88, #92 */
    };
    static int now;
    for (int i = 0; i < 2; i++)
        if (*(const uint32_t *)(so_mod.text_base + c[i].at) != c[i].w[now])
            return 0;
    for (int i = 0; i < 2 && want != now; i++) {
        kuKernelCpuUnrestrictedMemcpy((void *)(so_mod.text_base + c[i].at), &c[i].w[want], 4);
        kuKernelFlushCaches((void *)(so_mod.text_base + c[i].at), 4);
    }
    now = want;
    return 1;
}

/* The terrain's faces shrink to their normals. The surface keeps the block as its face vector's, with no faces in it,
 * so both are freed together. */
static void insert_manifold_c(uint8_t *scene, uint8_t *mf) {
    insert_manifold(scene, mf);
    uint8_t **f = (uint8_t **)(mf + MF_FACES), *from = f[0];
    unsigned n = (unsigned)(f[1] - from) / FACE_SZ;
    next_no = n;
    if (free_on)
        stride12(thin);
    if (!free_on || !thin || !n)
        return;
    uint8_t *to = new_warband(FACE_NORMAL + n * 12);
    if (to)
        freed_kb += ((unsigned)(f[2] - from) - n * 12) >> 10;
    else
        to = from; /* no room: packed inside the old block */
    for (unsigned i = 0; i < n; i++)
        memmove(to + FACE_NORMAL + 12 * i, from + FACE_NORMAL + FACE_SZ * i, 12);
    f[0] = f[1] = f[2] = to;
    if (to != from)
        free_warband(from);
}

void scnsurf_done(const char *scene) {
    if (!thin) {
        if (on)
            sceClibPrintf("[scnsurf] %s: %u bodies, the whole surface (character shadows)\n", scene, bodies);
        return;
    }
    uint8_t **p = (uint8_t **)terrain_mf;
    if (free_on && p && p[0]) {
        freed_kb += (unsigned)(p[2] - p[0]) >> 10;
        free_warband(p[0]);
        p[0] = p[1] = p[2] = NULL;
    }
    sceClibPrintf("[scnsurf] %s: %u bodies, %u faces of %u corners stay out of the surface, ~%u KB; %u KB of the terrain's freed\n",
                  scene, bodies, quads, corners, (unsigned)(((uint64_t)quads * FACE_SZ + (uint64_t)corners * 72) >> 10), freed_kb);
}

static int is_call(uint32_t at, uint32_t to) {
    uint32_t w = *(const uint32_t *)(so_mod.text_base + at);
    return w >> 24 == 0xEB && at + 8 + (uint32_t)((int32_t)(w << 8) >> 6) == to;
}

void scnsurf_patch(void) {
    const struct {
        uint32_t at, to;
        uintptr_t fn;
    } call[] = {
        { 0x11d980, 0x1013cc, (uintptr_t)&insert_manifold_c }, /* Terrain_generator::build_manifold */
        { 0xdb8a4, 0xe5ee4, (uintptr_t)&shadow_init_c },       /* setup_battle_scene */
        { 0xdcb90, 0x1017cc, (uintptr_t)&add_body_c },         /* setup_scene_manifold */
        { 0xe25d8, 0x1017cc, (uintptr_t)&add_body_c },         /* add_mob_entity_to_scene */
        { 0x11283c, 0x1017cc, (uintptr_t)&add_body_c },        /* add_flora_bodies */
        { 0x204474, 0x1017cc, (uintptr_t)&add_body_c },        /* add_static_body_part */
        { 0x203f28, 0x20489c, (uintptr_t)&simple_shadow_c },   /* rglStrategic_entity::render */
    };
    enum { N = sizeof(call) / sizeof(call[0]) };
    if (port_flag("noscnsurf")) {
        sceClibPrintf("[scnsurf] off (noscnsurf)\n");
        return;
    }
    insert_body = (void *)(so_mod.text_base + 0x1069b0);
    add_body = (void *)(so_mod.text_base + 0x1017cc);
    insert_manifold = (void *)(so_mod.text_base + 0x1013cc);
    shadow_init = (void *)(so_mod.text_base + 0xe5ee4);
    simple_shadow = (void *)(so_mod.text_base + 0x20489c);
    unsigned ok = 0, done = 0;
    for (unsigned i = 0; i < N; i++)
        ok += is_call(call[i].at, call[i].to);
    for (unsigned i = 0; ok == N && i < N; i++) /* all or none */
        done += ptick_patch_call(call[i].at, call[i].to, call[i].fn);
    on = done == N;
    free_on = on && !port_flag("noscnfree") && stride12(0);
    sceClibPrintf("[scnsurf] props stay out of a scene's surface: %s (%u and %u of %u calls), of the terrain's faces %s\n",
                  on ? "on" : "NOT complete", ok, done, N, free_on ? "only the normals" : "all");
}
