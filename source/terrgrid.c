/* A coarser terrain grid that keeps the scene's shape.
 *
 * memgov.c gives an oversized scene the next polygon size (2 -> 3 m). A scene file's painted ground
 * (Ground_paint: up to 13 layers of 420x420 floats: materials, height, colour) is stored per grid
 * cell and the engine applies cell i,j to cell i,j, so with another polygon size every painted hill
 * and road would move. The painted height is also only a difference to the generated height, and the
 * generator gives other heights on another grid.
 *
 * So the terrain is built twice: the first pass uses the scene's own grid and stops before the
 * plants and meshes (nothing is allocated up to there); its final heights are kept. Then the paint
 * layers are resampled to the new grid and the second pass runs, with the kept heights put in
 * before the normals are computed. Scenes without painted ground take the new size as it is. */
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <setjmp.h>
#include <so_util/so_util.h>
#include <stdint.h>
#include <stdlib.h>
#include "devflag.h"

extern so_module so_mod;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);
void *new_warband(size_t n);
void free_warband(void *p);
const uint8_t *memgov_mission(void); /* memgov.c */
int port_flag(const char *name);     /* bootcuts.c */

#define GRID_X(t) (*(int *)((t) + 2552))
#define GRID_Y(t) (*(int *)((t) + 2556))
#define CELL(t, x, y) ((t) + 2576 + (x) * 37148 + (y) * 148) /* +0 height, +124 generated, +128 painted */
#define PAINT_N 420

int terrgrid_from, terrgrid_to; /* polygon sizes in m, set by memgov.c for the next build */

static void (*build_orig)(uint8_t *t, void *scene, uint8_t *paint, int made);
static void (*normals_orig)(uint8_t *t);
static void (*grass_orig)(uint8_t *t);
static jmp_buf out;
static int pass, normals_n, hx, hy, p_from, p_to;
static float *heights;

/* v(x, y) of a w*h field at a target cell, bilinear */
static float sample(const float *v, int stride, int w, int h, int x, int y) {
    int px = x * p_to, py = y * p_to, ix = px / p_from, iy = py / p_from;
    float fx = (float)(px % p_from) / p_from, fy = (float)(py % p_from) / p_from;
    if (ix >= w - 1) ix = w - 1, fx = 0;
    if (iy >= h - 1) iy = h - 1, fy = 0;
    const float *a = v + ix * stride + iy, *b = fx > 0 ? a + stride : a;
    int n = fy > 0;
    return (a[0] * (1 - fy) + a[n] * fy) * (1 - fx) + (b[0] * (1 - fy) + b[n] * fy) * fx;
}

/* In place: a target cell only reads source cells at or after itself. The whole painted area is done, a cell past the
 * source takes its last one: how many rows the coarse grid has does not follow from the paint's size (a side of 255 m
 * is 127 cells of 2 m, 85 of 3 m; the paint of some scenes is smaller than their grid). */
static int resample_paint(uint8_t *paint, int w, int h) {
    int n = *(int *)paint, done = 0;
    for (int k = 0; k < n && k < 13; k++) {
        uint8_t *l = paint + 12 + k * 152;
        int id = *(int *)(l + 144);
        float *v = *(float **)(l + 148);
        if (!v)
            continue;
        for (int x = 0; x < w; x++)
            for (int y = 0; y < h; y++)
                if (id == -12565) { /* colour: nearest */
                    int fx = x * p_to / p_from, fy = y * p_to / p_from;
                    ((uint32_t *)v)[x * PAINT_N + y] =
                        ((uint32_t *)v)[(fx < w ? fx : w - 1) * PAINT_N + (fy < h ? fy : h - 1)];
                } else
                    v[x * PAINT_N + y] = sample(v, PAINT_N, w, h, x, y);
        done++;
    }
    return done;
}

static void grass_hook(uint8_t *t) {
    if (pass == 1) {
        hx = GRID_X(t) + 1;
        hy = GRID_Y(t) + 1;
        heights = hx > 1 && hy > 1 && hx <= 251 && hy <= 251 ? new_warband((size_t)hx * hy * 4) : NULL;
        for (int x = 0; heights && x < hx; x++)
            for (int y = 0; y < hy; y++)
                heights[x * hy + y] = *(float *)CELL(t, x, y);
        longjmp(out, 1);
    }
    grass_orig(t);
}

static void normals_hook(uint8_t *t) {
    if (pass == 2 && ++normals_n == 2 && heights) {
        float worst = 0;
        for (int x = 0; x <= GRID_X(t); x++)
            for (int y = 0; y <= GRID_Y(t); y++) {
                float *c = (float *)CELL(t, x, y), v = sample(heights, hy, hx, hy, x, y);
                float d = v > c[0] ? v - c[0] : c[0] - v;
                if (d > worst)
                    worst = d;
                c[0] = v;
                c[32] = v - c[31];
            }
        sceClibPrintf("[terrgrid] heights kept: %dx%d -> %dx%d, up to %d cm put right\n", hx, hy,
                      GRID_X(t) + 1, GRID_Y(t) + 1, (int)(worst * 100));
    }
    normals_orig(t);
}

static void build_hook(uint8_t *t, void *scene, uint8_t *paint, int made) {
    /* The longjmp out of the first pass skips build_terrain's vpop, and newlib's setjmp does not keep the
     * VFP registers: this makes the compiler save d8-d15 here and give the caller its own back. */
    __asm__ volatile("" ::: "d8", "d9", "d10", "d11", "d12", "d13", "d14", "d15");
    p_from = terrgrid_from;
    p_to = terrgrid_to;
    terrgrid_from = terrgrid_to = 0;
    uint32_t *key = (uint32_t *)t;
    if (p_from && p_to > p_from && paint && !made && *(int *)paint > 0) {
        uint32_t t0 = sceKernelGetProcessTimeLow(), coarse = key[5];
        key[5] = coarse - (p_to - p_from);
        pass = 1;
        if (!setjmp(out))
            build_orig(t, scene, paint, made);
        pass = 0;
        if (heights) {
            int n = resample_paint(paint, *(int *)(paint + 1988), *(int *)(paint + 1992));
            key[5] = coarse;
            sceClibPrintf("[terrgrid] %d -> %d m: %d paint layers resampled, %u ms\n", p_from, p_to, n,
                          (unsigned)(sceKernelGetProcessTimeLow() - t0) / 1000);
            pass = 2;
            normals_n = 0;
        } else
            sceClibPrintf("[terrgrid] no room for the heights: the scene keeps %d m\n", p_from);
    }
    build_orig(t, scene, paint, made);
    pass = 0;
    free_warband(heights);
    heights = NULL;
    /* The painted layers (690 KB each, 10 of them in 1257 AD's Jerusalem) stay until the next scene, but only the
     * editor reads them after this: given back here as Mission::clear_all does (off: nopaintfree). */
    static int keep = -1;
    if (keep < 0)
        keep = port_flag("nopaintfree");
    const uint8_t *mis = memgov_mission();
    if (!keep && !made && paint && mis && paint == mis + 0xb9b4) {
        int n = 0;
        for (int k = 0; k < 13; k++) {
            uint8_t *l = paint + 12 + 152 * k;
            if (*(void **)(l + 148)) {
                free_warband(*(void **)(l + 148));
                n++;
            }
            *(void **)(l + 148) = NULL;
            *(int *)(l + 144) = -1;
        }
        *(int *)paint = 0;
        if (n)
            sceClibPrintf("[terrgrid] %d painted layers given back\n", n);
    }
}

/* 1: the hooks are in, memgov.c may change the polygon size */
int terrgrid_patch(void) {
    static const uint32_t bx[2] = { 0xE92D4FF0, 0xED2D8B04 }, nx[2] = { 0xE92D4FF0, 0xED2D8B08 },
                          gx[2] = { 0xE92D4FF0, 0xE24DD014 };
    uintptr_t b = so_symbol(&so_mod, "_ZN17Terrain_generator13build_terrainEP8rglSceneP12Ground_paintb"),
              n = so_symbol(&so_mod, "_ZN17Terrain_generator15compute_normalsEv"),
              g = so_symbol(&so_mod, "_ZN17Terrain_generator15mark_grassinessEv");
    if (!b || !n || !g)
        return 0;
    normals_orig = (void *)make_trampoline(n, (uintptr_t)&normals_hook, nx);
    grass_orig = (void *)make_trampoline(g, (uintptr_t)&grass_hook, gx);
    if (normals_orig && grass_orig)
        build_orig = (void *)make_trampoline(b, (uintptr_t)&build_hook, bx);
    return build_orig != NULL;
}
