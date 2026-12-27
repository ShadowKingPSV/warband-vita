/* Far small things in crowded battles.
 *
 * Every missile that sticks to a wall or the ground becomes a mission object with a draw of its own
 * (a siege collects 300-500 of them), and every weapon, shield and quiver on a soldier is one more.
 * In a big siege that is half of the 1500 draws of a frame, about 50 us each on the GL thread.
 * While a frame asks for many meta meshes, this leaves out
 *   - scene objects whose box is under 1.5 m and under FAR_PX pixels long on screen (THIN_PX for
 *     arrows and other thin things),
 *   - bone attachments farther than ATT_M metres (at the normal field of view).
 * With a whole town in view (HUGE_CALLS: 1257 AD's London, 2000 objects) houses and walls under FAR_PX go too, and
 * always in the scenes lazymesh.c streams (Antioch).
 * Both limits follow the field of view, so zooming in brings them back. The decision uses the number
 * asked for, not the number drawn, so it cannot flip back and forth. Calm scenes are not touched.
 * Off: ux0:data/warband/nofarcull. */
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <psp2/kernel/clib.h>
#include <so_util/so_util.h>

#include "occlude.h"
#include "mapents.h"

extern so_module so_mod;
int port_flag(const char *name); /* bootcuts.c */
int farcull_skip(const uint8_t *mm, const uint8_t *ctx, const float *m, uintptr_t lr);

#define LR_ATT 0x1d87ac /* rglSkeleton::render, bone attachments */
#define LR_ENT 0x1d8b98 /* rglEntity::render */
#define ON_CALLS 1000 /* Native: 700-800 in a battle of 50, which runs at 30 fps */
#define OFF_CALLS 800
#define HUGE_CALLS 1500
#define HUGE_OFF 1200
#define HUGE_PROPS 1000
#define ON_ATT 60
#define FAR_PX 8.0f
#define THIN_PX 16.0f
#define ALL_PX 14.0f /* streamed scenes (all): 450K triangles a frame at Antioch's gate, the GPU's limit */
#define ALL_THIN_PX 24.0f
#define ATT_M 60.0f
#define NORMAL_H 1.35f

static int state = -1, on, huge, hold, all; /* -1: flag not read yet */
static uint32_t n_all, n_att, n_ent, d_att, d_ent, d_sk;
#define OCC_ON 500 /* scene objects a frame */
#define OCC_OFF 350
static int occ;
static uint32_t fr_now = 1000;
static float hx = 1.0f; /* half width of the view at distance 1 */
static uint32_t s_fr, s_on, s_att, s_ent, s_sk;

#ifndef WARBAND_RELEASE
/* what is drawn: meshes per material in crowded frames, the 20 most used every 300 frames */
#define MATS 256
static int stat_on = -1; /* farstat: they cost some ms a frame */
static struct { const uint8_t *mat; uint32_t att, ent; } mats[MATS];
static void count_mats(const uint8_t *mm, int att) {
    if (stat_on <= 0)
        return;
    int lod = *(const int *)(mm + 0x74), n = *(const int *)(mm + 0x70);
    if (lod < 0 || lod >= n || lod >= 5)
        return;
    uint8_t *const *b = *(uint8_t *const *const *)(mm + 0x34 + lod * 12);
    uint8_t *const *e = *(uint8_t *const *const *)(mm + 0x38 + lod * 12);
    for (; b && b < e; b++) {
        const uint8_t *mat = *(const uint8_t *const *)(*b + 0x134);
        for (uint32_t i = ((uintptr_t)mat >> 4) % MATS, k = 0; mat && k < MATS; k++, i = (i + 1) % MATS) {
            if (!mats[i].mat)
                mats[i].mat = mat;
            if (mats[i].mat == mat) {
                *(att ? &mats[i].att : &mats[i].ent) += 1;
                break;
            }
        }
    }
}
/* how long the scene objects are on screen: under 8, 12, 16, 24, 32, 48, 64, 96 pixels and more */
static uint32_t sizes[9][2];
static void count_size(const uint8_t *mm, float px2) {
    if (stat_on <= 0)
        return;
    static const float lim[8] = { 8, 12, 16, 24, 32, 48, 64, 96 };
    int k = 0, lod = *(const int *)(mm + 0x74), n = *(const int *)(mm + 0x70);
    while (k < 8 && px2 >= lim[k] * lim[k])
        k++;
    sizes[k][0]++;
    if (lod >= 0 && lod < n && lod < 5)
        sizes[k][1] += (*(const uint32_t *)(mm + 0x38 + lod * 12) - *(const uint32_t *)(mm + 0x34 + lod * 12)) / 4;
}
/* triangles: by size on screen and level drawn, and the models with the most of them */
#define TRM 1024
static struct { const uint8_t *m; uint32_t n, t; float px, d; } trm[TRM];
static uint32_t trs[9][2], tr_lv[6];
static uint32_t mesh_tris(const uint8_t *m) {
    for (int d = 0; m && !m[0x190] && d < 8; d++)
        m = *(const uint8_t *const *)(m + 0xa0);
    return m ? (*(const uint32_t *)(m + 0x188) - *(const uint32_t *)(m + 0x184)) / 6 : 0;
}
static void count_tris(const uint8_t *mm, float px2, float d2, int nl) {
    if (stat_on <= 0)
        return;
    static const float lim[8] = { 12, 16, 24, 32, 48, 64, 96, 192 };
    int k = 0, lod = *(const int *)(mm + 0x74), n = *(const int *)(mm + 0x70);
    while (k < 8 && px2 >= lim[k] * lim[k])
        k++;
    if (lod < 0 || lod >= n || lod >= 5)
        return;
    uint8_t *const *b = *(uint8_t *const *const *)(mm + 0x34 + lod * 12);
    uint8_t *const *e = *(uint8_t *const *const *)(mm + 0x38 + lod * 12);
    (void)nl;
    for (; b && b < e; b++) {
        const uint8_t *m = *(const uint8_t *const *)(*b + 0xa0);
        uint32_t t = mesh_tris(*b);
        trs[k][0]++;
        trs[k][1] += t;
        tr_lv[lod] += t;
        m = m ? m : *b;
        for (uint32_t i = ((uintptr_t)m >> 4) * 2654435761u >> 22, c = 0; c < TRM; c++, i = (i + 1) % TRM) {
            if (!trm[i].m)
                trm[i].m = m;
            if (trm[i].m == m) {
                trm[i].n++;
                trm[i].t += t;
                trm[i].px += __builtin_sqrtf(px2);
                trm[i].d += __builtin_sqrtf(d2);
                break;
            }
        }
    }
}
static void log_tris(void) {
    static const char *const nm[9] = { "<12", "<16", "<24", "<32", "<48", "<64", "<96", "<192", "more" };
    for (int i = 0; i < 9; i++)
        sceClibPrintf("[tris] %s px: %u meshes %u tris /fr\n", nm[i], trs[i][0] / s_on, trs[i][1] / s_on);
    sceClibPrintf("[tris] by level: %u %u %u %u %u\n", tr_lv[0] / s_on, tr_lv[1] / s_on, tr_lv[2] / s_on, tr_lv[3] / s_on, tr_lv[4] / s_on);
    for (int r = 0; r < 70; r++) {
        int best = -1;
        for (int i = 0; i < TRM; i++)
            if (trm[i].m && (best < 0 || trm[i].t > trm[best].t))
                best = i;
        if (best < 0 || trm[best].t < 300 * s_on)
            break;
        const char *s = *(const char *const *)(trm[best].m + 8);
        sceClibPrintf("[tris]  %-36s %u.%u /fr, %u tris each, %u /fr, ~%d px, ~%d m\n", s ? s : "?", trm[best].n / s_on,
                      trm[best].n * 10 / s_on % 10, trm[best].t / trm[best].n, trm[best].t / s_on,
                      (int)(trm[best].px / trm[best].n), (int)(trm[best].d / trm[best].n));
        trm[best].m = NULL;
    }
    sceClibMemset(trm, 0, sizeof(trm));
    sceClibMemset(trs, 0, sizeof(trs));
    sceClibMemset(tr_lv, 0, sizeof(tr_lv));
}
static void log_mats(void) {
    sceClibPrintf("[farcull] objects(meshes)/fr by length on screen: <8 %u(%u) <12 %u(%u) <16 %u(%u) <24 %u(%u) <32 %u(%u) <48 %u(%u) <64 %u(%u) <96 %u(%u) more %u(%u)\n",
                  sizes[0][0] / s_on, sizes[0][1] / s_on, sizes[1][0] / s_on, sizes[1][1] / s_on, sizes[2][0] / s_on, sizes[2][1] / s_on,
                  sizes[3][0] / s_on, sizes[3][1] / s_on, sizes[4][0] / s_on, sizes[4][1] / s_on, sizes[5][0] / s_on, sizes[5][1] / s_on,
                  sizes[6][0] / s_on, sizes[6][1] / s_on, sizes[7][0] / s_on, sizes[7][1] / s_on, sizes[8][0] / s_on, sizes[8][1] / s_on);
    sceClibMemset(sizes, 0, sizeof(sizes));
    for (int r = 0; r < 20; r++) {
        int best = -1;
        for (int i = 0; i < MATS; i++)
            if (mats[i].mat && (best < 0 || mats[i].att + mats[i].ent > mats[best].att + mats[best].ent))
                best = i;
        if (best < 0 || mats[best].att + mats[best].ent < s_on)
            break;
        const uint8_t *m = mats[best].mat;
        const char *nm = "?";
        for (int o = 0; o <= 12; o += 4) /* rglString: +4 -> the inline buffer at +16 */
            if (*(const uint8_t *const *)(m + o + 4) == m + o + 16) {
                nm = (const char *)(m + o + 16);
                break;
            }
        const uint8_t *sh = *(const uint8_t *const *)(m + 0x14c);
        sceClibPrintf("[farcull]   %-32.32s att %u obj %u /fr, flags %08x shader %08x\n", nm, mats[best].att / s_on,
                      mats[best].ent / s_on, *(const uint32_t *)(m + 0x94), sh ? *(const uint32_t *)(sh + 0xa0) : 0);
        mats[best].mat = NULL;
    }
    sceClibMemset(mats, 0, sizeof(mats));
}
#endif

/* game thread, start of rglWindow_manager::display */
/* memgov.c, a scene is ready: a town of this size starts with the far objects left out, so the models of its first
 * frames need less memory */
void farcull_scene(unsigned props) {
    if (state < 0)
        state = !port_flag("nofarcull");
    all = state && props >= 1u << 16;
    huge = state && props >= HUGE_PROPS;
    hold = huge ? 60 : 0;
    on = huge;
}
void farcull_frame(void) {
    if (state < 0)
        state = !port_flag("nofarcull");
    if (all || n_all >= HUGE_CALLS)
        huge = state;
    else if (hold)
        hold--;
    else if (n_all < HUGE_OFF)
        huge = 0;
    if (huge || (n_all >= ON_CALLS && n_att >= ON_ATT))
        on = state;
    else if (n_all < OFF_CALLS)
        on = 0;
    occ = all || n_ent >= OCC_ON || (occ && n_ent >= OCC_OFF);
    occlude_frame(occ);
    fr_now++;
    s_fr++;
    s_on += on;
    s_att += d_att;
    s_ent += d_ent;
    s_sk += d_sk;
#ifndef WARBAND_RELEASE
    if (s_fr >= 300) {
        if (s_on)
            sceClibPrintf("[farcull] on %u of %u frames, left out %u attachments %u objects %u people /fr; last frame asked %u (att %u obj %u), half width %d/1000\n",
                          s_on, s_fr, s_att / s_on, s_ent / s_on, s_sk / s_on, n_all, n_att, n_ent, (int)(hx * 1000.0f));
        if (stat_on < 0)
            stat_on = port_flag("farstat");
        if (s_on && stat_on > 0)
            log_mats();
        if (s_on && all && stat_on > 0)
            log_tris();
        s_fr = s_on = s_att = s_ent = s_sk = 0;
    }
#endif
    n_all = n_att = n_ent = d_att = d_ent = d_sk = 0;
}

/* a mesh of this level with a light or particle systems */
static int glows_at(const uint8_t *mm, int lod) {
    int n = *(const int *)(mm + 0x70);
    if (lod < 0 || lod >= n || lod >= 5)
        return 1;
    uint8_t *const *b = *(uint8_t *const *const *)(mm + 0x34 + lod * 12);
    uint8_t *const *e = *(uint8_t *const *const *)(mm + 0x38 + lod * 12);
    for (; b && b < e; b++)
        if (*(const uint32_t *)(*b + 0x1a4) || *(const uint32_t *)(*b + 0x198) != *(const uint32_t *)(*b + 0x19c))
            return 1;
    return 0;
}
static int glows(const uint8_t *mm) { return glows_at(mm, *(const int *)(mm + 0x74)); }

#ifndef WARBAND_RELEASE
#define COUNT(mm, att) count_mats(mm, att)
#else
#define COUNT(mm, att)
#endif

/* Hidden only after 12 frames in which it was not seen: the picture is coarse and a few frames old, and what stands at
 * the edge of a wall came and went. */
#define SEEN_N 4096
#define SEEN_FR 12
static struct { uint32_t key, fr; } seen[SEEN_N];
/* the view of the draws that follow each other: its width, and whether the picture was made from there */
static struct { const uint8_t *ctx; uint32_t fr; float x, y, h; int from; } vw;
static float view_h(const uint8_t *ctx) {
    const float *cam = (const float *)(ctx + 0x170);
    if (vw.ctx != ctx || vw.fr != fr_now || vw.x != cam[0] || vw.y != cam[1]) {
        float right = *(const float *)(ctx + 0x184), near = *(const float *)(ctx + 0x190);
        vw.ctx = ctx;
        vw.fr = fr_now;
        vw.x = cam[0];
        vw.y = cam[1];
        vw.h = near > 1e-4f ? right / near : 0.0f;
        vw.from = occ && occlude_from(cam);
    }
    return vw.h;
}
static uint32_t seen_key(const void *what, const float *at) {
    uint32_t p[3];
    memcpy(p, at, 12);
    uint32_t k = ((uint32_t)(uintptr_t)what >> 3) * 2654435761u ^ p[0] * 73856093u ^ p[1] * 19349663u ^ p[2] * 83492791u;
    return k ^ k >> 15;
}
static int hidden(const void *what, int moves, const float *mn, const float *mx, const float *m) {
    static const float none[3];
    uint32_t k = seen_key(what, moves ? none : m + 12);
    uint32_t i = k & (SEEN_N - 1);
    if (!occlude_hidden(mn, mx, m)) {
        seen[i].key = k;
        seen[i].fr = fr_now;
        return 0;
    }
    return seen[i].key != k || fr_now - seen[i].fr >= SEEN_FR;
}

/* The same decision for entdraw.c, from a row it keeps: the box in the world, its place and its size on screen.
 * 0: this one has to be asked with farcull_skip. */
int farcull_row_ok(const uint8_t *mm, const float *m, me_row *r, uint32_t *key) {
    const float *mn = (const float *)mm, *mx = (const float *)(mm + 0x10);
    float ex = mx[0] - mn[0], ey = mx[1] - mn[1], ez = mx[2] - mn[2], g2 = ex * ex + ey * ey + ez * ez, sc = 0;
    if (!(ex >= 0.0f && ey >= 0.0f && ez >= 0.0f) || glows_at(mm, 0))
        return 0;
    for (int i = 1; i < *(const int *)(mm + 0x70); i++)
        if (glows_at(mm, i))
            return 0;
    for (int i = 0; i < 3; i++)
        r->b[i] = m[12 + i];
    for (int k = 0; k < 3; k++) {
        const float *a = m + 4 * k;
        float s = a[0] * a[0] + a[1] * a[1] + a[2] * a[2];
        sc = s > sc ? s : sc;
        for (int i = 0; i < 3; i++) {
            r->b[i] += a[i] * mn[k];
            r->e[k][i] = a[i] * (mx[k] - mn[k]);
        }
    }
    g2 *= sc;
    float a = ex > ey ? ex : ey, b = ex > ey ? ey : ex; /* as in farcull_skip */
    float mid = ez > a ? a : ez > b ? ez : b;
    float px = mid < 0.15f ? (all ? ALL_THIN_PX : THIN_PX) : all ? ALL_PX : FAR_PX;
    float q = g2 < 1e-6f ? 1e30f : g2 * 480.0f * 480.0f / (px * px);
    r->b[3] = m[12];
    r->e[0][3] = m[13];
    r->e[1][3] = m[14];
    r->e[2][3] = g2 > 1.5f * 1.5f ? -q : q; /* below 0: drawn at any distance unless the scene is huge */
    *key = seen_key(mm, m + 12);
    return 1;
}
const uint8_t *farcull_asked; /* entdraw.c has asked for this one */
int farcull_row(const me_row *r, uint32_t k, const uint8_t *ctx) {
    n_all++;
    n_ent++;
    if (!on && !occ)
        return 0;
    const float *cam = (const float *)(ctx + 0x170);
    float h = view_h(ctx);
    if (!(h > 0.02f && h < 3.0f))
        return 0;
    hx = h;
    float dx = r->b[3] - cam[0], dy = r->e[0][3] - cam[1], dz = r->e[1][3] - cam[2], q = r->e[2][3];
    float d2 = (dx * dx + dy * dy + dz * dz) * h * h;
    if (on && (q >= 0.0f ? q < d2 : huge && -q < d2)) { /* the cheaper question first */
        d_ent++;
        return 1;
    }
    if (occ && d2 > 9.0f && vw.from) {
        uint32_t i = k & (SEEN_N - 1);
        if (!occlude_row(r->b)) {
            seen[i].key = k;
            seen[i].fr = fr_now;
        } else if (seen[i].key != k || fr_now - seen[i].fr >= SEEN_FR) {
            d_ent++;
            return 1;
        }
    }
    return 0;
}
int farcull_would_skip(const uint8_t *mm, const uint8_t *ctx, const float *m) {
    uint32_t a = n_all, b = n_ent, c = d_ent;
    int r = farcull_skip(mm, ctx, m, so_mod.text_base + LR_ENT);
    n_all = a, n_ent = b, d_ent = c;
    return r;
}

/* 1 = do not draw this meta mesh */
int farcull_skip(const uint8_t *mm, const uint8_t *ctx, const float *m, uintptr_t lr) {
    lr -= so_mod.text_base;
    int att = lr == LR_ATT;
    if (mm == farcull_asked && !att)
        return 0;
    n_all++;
    if (att)
        n_att++;
    else if (lr == LR_ENT)
        n_ent++;
    else
        return 0;
    if (!on && !(occ && !att))
        return 0;
    /* the context holds the camera: position at +0x170, view edges (left, right, top, bottom)
     * at +0x180 on the near plane at +0x190; a normal battle has right / near = 1.35 */
    const float *cam = (const float *)(ctx + 0x170);
    float h = view_h(ctx);
    if (!(h > 0.02f && h < 3.0f))
        return 0; /* not a perspective view */
    hx = h;
    float dx = m[12] - cam[0], dy = m[13] - cam[1], dz = m[14] - cam[2];
    float d2 = (dx * dx + dy * dy + dz * dz) * h * h; /* squared distance as seen at half width 1 */
    if (att) {
        if (d2 < ATT_M * ATT_M * NORMAL_H * NORMAL_H || glows(mm)) {
            COUNT(mm, 1);
            return 0;
        }
        d_att++;
        return 1;
    }
    const float *mn = (const float *)mm, *mx = (const float *)(mm + 0x10);
    float ex = mx[0] - mn[0], ey = mx[1] - mn[1], ez = mx[2] - mn[2];
    if (!(ex >= 0.0f && ey >= 0.0f && ez >= 0.0f))
        return 0;
    if (occ && d2 > 9.0f && vw.from && hidden(mm, 0, mn, mx, m) && !glows(mm)) {
        d_ent++;
        return 1;
    }
    if (!on)
        return 0;
    float g2 = ex * ex + ey * ey + ez * ez;
    float sc = m[0] * m[0] + m[1] * m[1] + m[2] * m[2];
    float s1 = m[4] * m[4] + m[5] * m[5] + m[6] * m[6], s2 = m[8] * m[8] + m[9] * m[9] + m[10] * m[10];
    sc = s1 > sc ? s1 : sc;
    g2 *= s2 > sc ? s2 : sc;
    /* arrows and bolts are a pixel wide long before they are short */
    float a = ex > ey ? ex : ey, b = ex > ey ? ey : ex; /* a >= b */
    float mid = ez > a ? a : ez > b ? ez : b;
    float px = mid < 0.15f ? (all ? ALL_THIN_PX : THIN_PX) : all ? ALL_PX : FAR_PX;
#ifndef WARBAND_RELEASE
    count_size(mm, d2 > 0.0f ? g2 * 480.0f * 480.0f / d2 : 1e9f);
#endif
    if (g2 < 1e-6f || (g2 > 1.5f * 1.5f && !huge) || g2 * 480.0f * 480.0f >= px * px * d2 || glows(mm)) {
        COUNT(mm, 0);
#ifndef WARBAND_RELEASE
        if (all)
            count_tris(mm, d2 > 0.0f ? g2 * 480.0f * 480.0f / d2 : 1e9f, d2 / (h * h), 0);
#endif
        return 0;
    }
    d_ent++;
    return 1;
}

void pg2_skel_seen(uint8_t *s); /* perfgame2.c */
/* a torch in the hand: its light is on the walls in sight even when the person is not (bones: 0x214 bytes each) */
static int carries_light(const uint8_t *s) {
    int n = *(const int *)s;
    const uint8_t *b = *(const uint8_t *const *)(s + 4);
    for (int i = 0; b && i < n && i < 64; i++, b += 0x214) {
        uint8_t *const *m = *(uint8_t *const *const *)(b + 0x1ec), *const *e = *(uint8_t *const *const *)(b + 0x1f0);
        for (; m && m < e; m++)
            if (*m && glows(*m))
                return 1;
    }
    return 0;
}
/* rglStrategic_entity::render's call of rglSkeleton::render: a person or horse behind the walls is not drawn */
static void (*sk_render)(uint8_t *s, uint8_t *ctx, const float *m, const float *q);
static void sk_render_seen(uint8_t *s, uint8_t *ctx, const float *m, const float *q) {
    static const float mn[3] = { -1.5f, -1.5f, -0.3f }, mx[3] = { 1.5f, 1.5f, 3.0f };
    if (occ) {
        const float *cam = (const float *)(ctx + 0x170);
        float h = view_h(ctx), dx = m[12] - cam[0], dy = m[13] - cam[1], dz = m[14] - cam[2];
        if (h > 0.02f && h < 3.0f && dx * dx + dy * dy + dz * dz > 36.0f && vw.from && hidden(s, 1, mn, mx, m) && !carries_light(s)) {
            d_sk++;
            return;
        }
    }
    pg2_skel_seen(s);
    sk_render(s, ctx, m, q);
}
int ptick_patch_call(uint32_t site, uint32_t target, uintptr_t fn);
void farcull_init(void) {
    sk_render = (void *)(so_mod.text_base + 0x1d85f0);
    if (!ptick_patch_call(0x203dec, 0x1d85f0, (uintptr_t)&sk_render_seen))
        sceClibPrintf("[farcull] the call of the people's drawing is not as expected\n");
}
