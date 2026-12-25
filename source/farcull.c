/* Far small things in crowded battles.
 *
 * Every missile that sticks to a wall or the ground becomes a mission object with a draw of its own
 * (a siege collects 300-500 of them), and every weapon, shield and quiver on a soldier is one more.
 * In a big siege that is half of the 1500 draws of a frame, about 50 us each on the GL thread.
 * While a frame asks for many meta meshes, this leaves out
 *   - scene objects whose box is under 1.5 m and under FAR_PX pixels long on screen (THIN_PX for
 *     arrows and other thin things),
 *   - bone attachments farther than ATT_M metres (at the normal field of view).
 * With a whole town in view (HUGE_CALLS: 1257 AD's London, 2000 objects) houses and walls under FAR_PX go too.
 * Both limits follow the field of view, so zooming in brings them back. The decision uses the number
 * asked for, not the number drawn, so it cannot flip back and forth. Calm scenes are not touched.
 * Off: ux0:data/warband/nofarcull. */
#include <math.h>
#include <stdint.h>
#include <psp2/kernel/clib.h>
#include <so_util/so_util.h>

extern so_module so_mod;
int port_flag(const char *name); /* bootcuts.c */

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
#define ATT_M 60.0f
#define NORMAL_H 1.35f

static int state = -1, on, huge, hold; /* -1: flag not read yet */
static uint32_t n_all, n_att, n_ent, d_att, d_ent;
static float hx = 1.0f; /* half width of the view at distance 1 */
static uint32_t s_fr, s_on, s_att, s_ent;

#ifndef WARBAND_RELEASE
/* what is drawn: meshes per material in crowded frames, the 20 most used every 300 frames */
#define MATS 256
static struct { const uint8_t *mat; uint32_t att, ent; } mats[MATS];
static void count_mats(const uint8_t *mm, int att) {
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
    static const float lim[8] = { 8, 12, 16, 24, 32, 48, 64, 96 };
    int k = 0, lod = *(const int *)(mm + 0x74), n = *(const int *)(mm + 0x70);
    while (k < 8 && px2 >= lim[k] * lim[k])
        k++;
    sizes[k][0]++;
    if (lod >= 0 && lod < n && lod < 5)
        sizes[k][1] += (*(const uint32_t *)(mm + 0x38 + lod * 12) - *(const uint32_t *)(mm + 0x34 + lod * 12)) / 4;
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
    huge = state && props >= HUGE_PROPS;
    hold = huge ? 60 : 0;
    on = huge;
}
void farcull_frame(void) {
    if (state < 0)
        state = !port_flag("nofarcull");
    if (n_all >= HUGE_CALLS)
        huge = state;
    else if (hold)
        hold--;
    else if (n_all < HUGE_OFF)
        huge = 0;
    if (huge || (n_all >= ON_CALLS && n_att >= ON_ATT))
        on = state;
    else if (n_all < OFF_CALLS)
        on = 0;
    s_fr++;
    s_on += on;
    s_att += d_att;
    s_ent += d_ent;
#ifndef WARBAND_RELEASE
    if (s_fr >= 300) {
        if (s_on)
            sceClibPrintf("[farcull] on %u of %u frames, left out %u attachments %u objects /fr; last frame asked %u (att %u obj %u), half width %d/1000\n",
                          s_on, s_fr, s_att / s_on, s_ent / s_on, n_all, n_att, n_ent, (int)(hx * 1000.0f));
        if (s_on)
            log_mats();
        s_fr = s_on = s_att = s_ent = 0;
    }
#endif
    n_all = n_att = n_ent = d_att = d_ent = 0;
}

/* a mesh of the current level with a light or particle systems */
static int glows(const uint8_t *mm) {
    int lod = *(const int *)(mm + 0x74), n = *(const int *)(mm + 0x70);
    if (lod < 0 || lod >= n || lod >= 5)
        return 1;
    uint8_t *const *b = *(uint8_t *const *const *)(mm + 0x34 + lod * 12);
    uint8_t *const *e = *(uint8_t *const *const *)(mm + 0x38 + lod * 12);
    for (; b && b < e; b++)
        if (*(const uint32_t *)(*b + 0x1a4) || *(const uint32_t *)(*b + 0x198) != *(const uint32_t *)(*b + 0x19c))
            return 1;
    return 0;
}

#ifndef WARBAND_RELEASE
#define COUNT(mm, att) count_mats(mm, att)
#else
#define COUNT(mm, att)
#endif

/* 1 = do not draw this meta mesh */
int farcull_skip(const uint8_t *mm, const uint8_t *ctx, const float *m, uintptr_t lr) {
    lr -= so_mod.text_base;
    int att = lr == LR_ATT;
    n_all++;
    if (att)
        n_att++;
    else if (lr == LR_ENT)
        n_ent++;
    else
        return 0;
    if (!on)
        return 0;
    /* the context holds the camera: position at +0x170, view edges (left, right, top, bottom)
     * at +0x180 on the near plane at +0x190; a normal battle has right / near = 1.35 */
    const float *cam = (const float *)(ctx + 0x170);
    float right = *(const float *)(ctx + 0x184), near = *(const float *)(ctx + 0x190);
    float h = near > 1e-4f ? right / near : 0.0f;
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
    float g2 = ex * ex + ey * ey + ez * ez;
    float sc = m[0] * m[0] + m[1] * m[1] + m[2] * m[2];
    float s1 = m[4] * m[4] + m[5] * m[5] + m[6] * m[6], s2 = m[8] * m[8] + m[9] * m[9] + m[10] * m[10];
    sc = s1 > sc ? s1 : sc;
    g2 *= s2 > sc ? s2 : sc;
    /* arrows and bolts are a pixel wide long before they are short */
    float a = ex > ey ? ex : ey, b = ex > ey ? ey : ex; /* a >= b */
    float mid = ez > a ? a : ez > b ? ez : b;
    float px = mid < 0.15f ? THIN_PX : FAR_PX;
#ifndef WARBAND_RELEASE
    count_size(mm, d2 > 0.0f ? g2 * 480.0f * 480.0f / d2 : 1e9f);
#endif
    if (g2 < 1e-6f || (g2 > 1.5f * 1.5f && !huge) || g2 * 480.0f * 480.0f >= px * px * d2 || glows(mm)) {
        COUNT(mm, 0);
        return 0;
    }
    d_ent++;
    return 1;
}
