/*
 * occlude.c - what stands behind walls is not drawn
 *
 * At the gate of 1257 AD's Antioch 1000 models are drawn each frame, 50 us each on the GL thread, and the city wall hides
 * most of them. Here a thread of its own draws the largest models of the last frame (their shapes come from meshlod.c)
 * into a small depth picture, 240 x 136, and farcull.c asks it for the box of every scene object of the next frame.
 * The picture is one or two frames old and the question is asked for the camera it was made with: an object that comes
 * round a corner is that much late. Whatever was outside the old view is drawn. Only in scenes with many objects.
 * Off: ux0:data/warband/noocclude.
 */
#include <arm_neon.h>
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include "occlude.h"

void *malloc_warband(size_t n);
int port_flag(const char *name);

#define W 240
#define H 136
#define T 8 /* tile */
#define NEAR 0.3f
#define MAXC 384
#define TRIS_MAX 8000
#define TRIS_MIN 1500
#define JOB_US 24000

typedef struct {
    float pos[4], ax[3][4]; /* right, up, forward; four floats each for NEON */
    float fx, det;
} view;
typedef struct {
    view v;
    int valid;
    float far_iz[(H / T) * (W / T)]; /* the farthest of each tile */
    float iz[W * H];
} picture;
typedef struct {
    occ_shape s; /* a copy: the model may be freed while the worker draws, its arrays stay (meshlod.c) */
    float score, f[16];
} cand;

static picture *front, *back;
static cand *cd;
static uint16_t *order;
static uint32_t cn;
static view cv;
static volatile int phase; /* 0 idle (GL thread fills), 1 worker, 2 finished: farcull_frame takes it */
static SceUID sema = -1;
static int state = -1;
static volatile int wanted; /* the scene has enough objects */
static uint32_t budget = 4000;
static int fwd = -1;
static float fwd_s = 1, up_s = 1;
#ifndef WARBAND_RELEASE
static uint32_t s_jobs, s_us, s_max, s_tris, s_occ, s_ask, s_hid, s_fr;
static uint32_t chk;
static uint32_t chk_n, chk_bad;
#endif

static void tri2(float *iz, const float *a, const float *b, const float *c, float side) { /* sx, sy, 1/z */
    float ar = (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]);
    if (ar * side < 0.5f) /* turned away, or too small */
        return;
    float x0 = fminf(a[0], fminf(b[0], c[0])), x1 = fmaxf(a[0], fmaxf(b[0], c[0]));
    float y0 = fminf(a[1], fminf(b[1], c[1])), y1 = fmaxf(a[1], fmaxf(b[1], c[1]));
    if (x1 < 0 || y1 < 0 || x0 >= W || y0 >= H)
        return;
    int ix0 = x0 < 0 ? 0 : (int)x0, ix1 = x1 >= W ? W - 1 : (int)x1, iy0 = y0 < 0 ? 0 : (int)y0, iy1 = y1 >= H ? H - 1 : (int)y1;
    float ia = 1.0f / ar;
    float dx = ((b[2] - a[2]) * (c[1] - a[1]) - (c[2] - a[2]) * (b[1] - a[1])) * ia;
    float dy = ((c[2] - a[2]) * (b[0] - a[0]) - (b[2] - a[2]) * (c[0] - a[0])) * ia;
    const float *v[3] = { a, b, c };
    float sl[3];
    int kind[3]; /* 1 right edge, -1 left edge, 0 level */
    for (int k = 0; k < 3; k++) {
        const float *p = v[k], *q = v[(k + 1) % 3];
        float ey = (q[1] - p[1]) * side;
        kind[k] = ey > 1e-6f ? 1 : ey < -1e-6f ? -1 : 0;
        sl[k] = kind[k] ? (q[0] - p[0]) / (q[1] - p[1]) : (q[0] - p[0]) * side;
    }
    for (int y = iy0; y <= iy1; y++) {
        float py = y + 0.5f, l = (float)ix0, r = ix1 + 1.0f;
        for (int k = 0; k < 3; k++) {
            if (!kind[k]) {
                if (sl[k] * (py - v[k][1]) < 0)
                    r = -1;
                continue;
            }
            float x = v[k][0] + sl[k] * (py - v[k][1]);
            if (kind[k] > 0)
                r = x < r ? x : r;
            else
                l = x > l ? x : l;
        }
        int xa = (int)(l + 0.5f), xb = (int)(r + 0.5f); /* centres in [l, r) */
        if (xb > W)
            xb = W;
        if (xa >= xb || r < 0)
            continue;
        float z = a[2] + dx * (xa + 0.5f - a[0]) + dy * (py - a[1]);
        float *o = iz + y * W + xa;
        int n = xb - xa;
        if (n >= 4) {
            const float st[4] = { z, z + dx, z + 2 * dx, z + 3 * dx };
            float32x4_t zz = vld1q_f32(st), d4 = vdupq_n_f32(4 * dx);
            for (; n >= 4; n -= 4, o += 4) {
                vst1q_f32(o, vmaxq_f32(vld1q_f32(o), zz));
                zz = vaddq_f32(zz, d4);
            }
            z = vgetq_lane_f32(zz, 0);
        }
        for (; n > 0; n--, o++, z += dx)
            if (z > *o)
                *o = z;
    }
}

static uint32_t draw(const cand *c) {
    static float cam[1024][3], scr[1024][3];
    const occ_shape *s = &c->s;
    const view *v = &back->v;
    float m[4][3]; /* model to camera */
    for (int r = 0; r < 4; r++)
        for (int k = 0; k < 3; k++) {
            float x = c->f[r * 4], y = c->f[r * 4 + 1], z = c->f[r * 4 + 2];
            if (r == 3)
                x -= v->pos[0], y -= v->pos[1], z -= v->pos[2];
            m[r][k] = x * v->ax[k][0] + y * v->ax[k][1] + z * v->ax[k][2];
        }
    const float *f = c->f;
    float det = f[0] * (f[5] * f[10] - f[6] * f[9]) - f[1] * (f[4] * f[10] - f[6] * f[8]) + f[2] * (f[4] * f[9] - f[5] * f[8]);
    float side = det * v->det < 0 ? -1.0f : 1.0f;
    for (uint32_t i = 0; i < s->nv; i++) {
        const float *p = s->v + i * 3;
        float x = p[0] * m[0][0] + p[1] * m[1][0] + p[2] * m[2][0] + m[3][0];
        float y = p[0] * m[0][1] + p[1] * m[1][1] + p[2] * m[2][1] + m[3][1];
        float z = p[0] * m[0][2] + p[1] * m[1][2] + p[2] * m[2][2] + m[3][2];
        cam[i][0] = x, cam[i][1] = y, cam[i][2] = z;
        if (z >= NEAR) {
            float iz = 1.0f / z;
            scr[i][0] = W * 0.5f + x * v->fx * iz;
            scr[i][1] = H * 0.5f - y * v->fx * iz;
            scr[i][2] = iz;
        }
    }
    for (uint32_t i = 0; i < s->nt; i++) {
        const uint16_t *t = s->t + i * 3;
        int in = (cam[t[0]][2] >= NEAR) + (cam[t[1]][2] >= NEAR) + (cam[t[2]][2] >= NEAR);
        if (in == 3) {
            tri2(back->iz, scr[t[0]], scr[t[1]], scr[t[2]], side);
        } else if (in) {
            float q[4][3];
            int n = 0;
            for (int k = 0; k < 3; k++) {
                const float *a = cam[t[k]], *b = cam[t[(k + 1) % 3]];
                float p[2][3];
                int np = 0;
                if (a[2] >= NEAR)
                    memcpy(p[np++], a, 12);
                if ((a[2] >= NEAR) != (b[2] >= NEAR)) {
                    float w = (NEAR - a[2]) / (b[2] - a[2]);
                    p[np][0] = a[0] + w * (b[0] - a[0]), p[np][1] = a[1] + w * (b[1] - a[1]), p[np++][2] = NEAR;
                }
                for (int j = 0; j < np; j++, n++) {
                    float iz = 1.0f / p[j][2];
                    q[n][0] = W * 0.5f + p[j][0] * v->fx * iz, q[n][1] = H * 0.5f - p[j][1] * v->fx * iz, q[n][2] = iz;
                }
            }
            tri2(back->iz, q[0], q[1], q[2], side);
            if (n == 4)
                tri2(back->iz, q[0], q[2], q[3], side);
        }
    }
    return s->nt;
}

static int worker(SceSize n, void *p) {
    (void)n, (void)p;
    for (;;) {
        sceKernelWaitSema(sema, 1, NULL);
        if (phase != 1)
            continue;
        uint32_t t0 = sceKernelGetProcessTimeLow(), nt = 0, no = 0;
        back->v = cv;
        memset(back->iz, 0, sizeof(back->iz));
        for (uint32_t i = 0; i < cn; i++) { /* the most screen for a triangle first: insertion into a short list */
            uint32_t j = i;
            for (; j > 0 && cd[order[j - 1]].score < cd[i].score; j--)
                order[j] = order[j - 1];
            order[j] = (uint16_t)i;
        }
        for (uint32_t i = 0; i < cn; i++)
            if (nt + cd[order[i]].s.nt <= budget)
                nt += draw(&cd[order[i]]), no++;
        for (int y = 0; y < H / T; y++)
            for (int x = 0; x < W / T; x++) {
                float32x4_t m = vdupq_n_f32(1e9f);
                for (int j = 0; j < T; j++) {
                    const float *r = back->iz + (y * T + j) * W + x * T;
                    m = vminq_f32(m, vminq_f32(vld1q_f32(r), vld1q_f32(r + 4)));
                }
                float32x2_t h = vpmin_f32(vget_low_f32(m), vget_high_f32(m));
                back->far_iz[y * (W / T) + x] = vget_lane_f32(vpmin_f32(h, h), 0);
            }
        back->valid = no != 0;
        uint32_t us = sceKernelGetProcessTimeLow() - t0;
        if (us > JOB_US && budget > TRIS_MIN)
            budget -= budget / 8;
        else if (us < JOB_US * 3 / 4 && budget < TRIS_MAX)
            budget += 250;
#ifndef WARBAND_RELEASE
        s_jobs++, s_us += us, s_tris += nt, s_occ += no;
        s_max = us > s_max ? us : s_max;
#endif
        __sync_synchronize();
        phase = 2;
    }
    return 0;
}

int occlude_on(void) { return state == 1; }
int occlude_start(void) { /* GL thread, meshlod.c start */
    if (state >= 0)
        return state;
    state = 0;
    if (port_flag("noocclude"))
        return 0;
    front = malloc_warband(sizeof(*front) * 2 + MAXC * (sizeof(*cd) + 2));
    if (!front)
        return 0;
    back = front + 1;
    cd = (cand *)(back + 1);
    order = (uint16_t *)(cd + MAXC);
    front->valid = back->valid = 0;
    sema = sceKernelCreateSema("occlude", 0, 0, 0x7FFFFFFF, NULL);
    SceUID th = sema >= 0 ? sceKernelCreateThread("occlude", worker, 160, 0x4000, 0, 0, NULL) : -1;
    state = th >= 0 && sceKernelStartThread(th, 0, NULL) >= 0;
    sceClibPrintf("[occl] %s\n", state ? "on" : "off");
    return state;
}
/* GL thread: the shapes go */
void occlude_reset(void) {
    if (state != 1)
        return;
    wanted = 0;
    for (int i = 0; phase == 1 && i < 200; i++)
        sceKernelDelayThread(1000);
    fwd = -1;
}

/* ---- GL thread, meshlod.c goes through the records of a view ---- */
static float cal[3], cen[3], h_now;
static int taking;
static const float *cx;
int occlude_view(const uint8_t *ctx, float h) {
    taking = state == 1 && wanted && phase == 0;
    if (!taking)
        return 0;
    cx = (const float *)(ctx + 0x140);
    h_now = h;
    memset(cal, 0, sizeof(cal));
    cn = 0;
    return 1;
}
void occlude_take(const occ_shape *s, const float *f, const float *mid, float r, float dist) {
    if (!taking)
        return;
    for (int k = 0; k < 3; k++)
        cen[k] = mid[k] - cx[12 + k];
    for (int k = 0; k < 3; k++)
        cal[k] += (cen[0] * cx[k * 4] + cen[1] * cx[k * 4 + 1] + cen[2] * cx[k * 4 + 2]) / (dist + r + 1.0f);
    if (cn < MAXC && s && s->nt) {
        cand *c = &cd[cn++];
        c->s = *s;
        float d = dist > 1.0f ? dist : 1.0f;
        c->score = r * r / (d * d) / (s->nt + 50);
        memcpy(c->f, f, 64);
    }
}
void occlude_go(void) {
    if (!taking)
        return;
    taking = 0;
    if (cn < 4)
        return;
    /* which row of the camera's frame looks forward: the one everything drawn lies along */
    int a = fabsf(cal[1]) > fabsf(cal[2]) ? 1 : 2;
    if (fabsf(cal[a]) < 2 * fabsf(cal[0]))
        return; /* not clear in this frame */
    if (a != fwd || cal[a] * fwd_s < 0) {
        fwd = a;
        fwd_s = cal[a] < 0 ? -1.0f : 1.0f;
        const float *u = cx + (3 - a) * 4;
        up_s = u[2] < 0 ? -1.0f : 1.0f;
        sceClibPrintf("[occl] the camera looks along row %d, sign %d, up sign %d\n", a, (int)fwd_s, (int)up_s);
    }
    for (int k = 0; k < 3; k++) {
        cv.pos[k] = cx[12 + k];
        cv.ax[0][k] = cx[k];
        cv.ax[1][k] = cx[(3 - fwd) * 4 + k] * up_s;
        cv.ax[2][k] = cx[fwd * 4 + k] * fwd_s;
    }
    const float (*x)[4] = cv.ax;
    cv.det = x[0][0] * (x[1][1] * x[2][2] - x[1][2] * x[2][1]) - x[0][1] * (x[1][0] * x[2][2] - x[1][2] * x[2][0]) +
             x[0][2] * (x[1][0] * x[2][1] - x[1][1] * x[2][0]);
    cv.fx = W * 0.5f / h_now;
    __sync_synchronize();
    phase = 1;
    sceKernelSignalSema(sema, 1);
}

/* ---- game thread, farcull.c ---- */
void occlude_frame(int many) {
    if (state != 1)
        return;
    wanted = many;
    if (phase == 2) {
        picture *p = front;
        front = back;
        back = p;
        __sync_synchronize();
        phase = 0;
    }
    if (!many)
        front->valid = 0;
#ifndef WARBAND_RELEASE
    if (++s_fr >= 200) {
        if (s_jobs)
            sceClibPrintf("[occl] /fr: %u objects asked, %u hidden | %u pictures in %u frames, %u us each (max %u), %u models %u triangles, budget %u\n",
                          (unsigned)(s_ask / s_fr), (unsigned)(s_hid / s_fr), (unsigned)s_jobs, (unsigned)s_fr, (unsigned)(s_us / s_jobs),
                          (unsigned)s_max, (unsigned)(s_occ / s_jobs), (unsigned)(s_tris / s_jobs), (unsigned)budget);
        if (chk_n)
            sceClibPrintf("[occl] compared with the first version: %u boxes, %u different\n", (unsigned)chk_n, (unsigned)chk_bad);
        chk_n = chk_bad = 0;
        s_ask = s_hid = s_jobs = s_us = s_max = s_occ = s_tris = s_fr = 0;
    }
#endif
}
/* 1: this camera stands about where the picture was made (not a portrait, not after a jump to another view) */
int occlude_from(const float *cam) {
    if (state != 1 || !front->valid)
        return 0;
    const float *p = front->v.pos;
    float x = cam[0] - p[0], y = cam[1] - p[1], z = cam[2] - p[2];
    return x * x + y * y + z * z < 1.5f * 1.5f;
}
#ifndef WARBAND_RELEASE
static int hidden_plain(const float *mn, const float *mx, const float *m);
#endif
static inline float hmin(float32x4_t a) {
    float32x2_t h = vpmin_f32(vget_low_f32(a), vget_high_f32(a));
    return vget_lane_f32(vpmin_f32(h, h), 0);
}
static inline float hmax(float32x4_t a) {
    float32x2_t h = vpmax_f32(vget_low_f32(a), vget_high_f32(a));
    return vget_lane_f32(vpmax_f32(h, h), 0);
}
static inline float32x4_t rcp(float32x4_t z) {
    float32x4_t r = vrecpeq_f32(z);
    r = vmulq_f32(r, vrecpsq_f32(z, r));
    return vmulq_f32(r, vrecpsq_f32(z, r));
}
/* d: a corner of the box, seen from the picture's camera; e0..e2: its edges */
static inline int box_core(const picture *pc, float32x4_t d, float32x4_t e0, float32x4_t e1, float32x4_t e2) {
    static const float M0[4] = { 0, 1, 0, 1 }, M1[4] = { 0, 0, 1, 1 }; /* corners 0..3; 4..7 the same plus the third edge */
    const view *v = &pc->v;
    float32x4_t m0 = vld1q_f32(M0), m1 = vld1q_f32(M1), lo[3], hi[3];
    for (int k = 0; k < 3; k++) {
        /* four dot products of three: the fourth lane of ax is 0 */
        float32x4_t a = vld1q_f32(v->ax[k]);
        float32x4_t p0 = vmulq_f32(d, a), p1 = vmulq_f32(e0, a), p2 = vmulq_f32(e1, a), p3 = vmulq_f32(e2, a);
        float32x2_t q0 = vpadd_f32(vget_low_f32(p0), vget_low_f32(p1)), q1 = vpadd_f32(vget_low_f32(p2), vget_low_f32(p3));
        q0 = vadd_f32(q0, vtrn_f32(vget_high_f32(p0), vget_high_f32(p1)).val[0]); /* (d.a, e0.a) */
        q1 = vadd_f32(q1, vtrn_f32(vget_high_f32(p2), vget_high_f32(p3)).val[0]); /* (e1.a, e2.a) */
        float32x4_t c = vdupq_lane_f32(q0, 0);
        c = vmlaq_lane_f32(c, m0, q0, 1);
        c = vmlaq_lane_f32(c, m1, q1, 0);
        lo[k] = c;
        hi[k] = vaddq_f32(c, vdupq_lane_f32(q1, 1));
    }
    if (!(hmin(vminq_f32(lo[2], hi[2])) >= NEAR))
        return 0;
    float32x4_t i0 = rcp(lo[2]), i1 = rcp(hi[2]);
    float32x4_t s0 = vmulq_n_f32(i0, v->fx), s1 = vmulq_n_f32(i1, v->fx);
    float32x4_t xl = vmulq_f32(lo[0], s0), xh = vmulq_f32(hi[0], s1), yl = vmulq_f32(lo[1], s0), yh = vmulq_f32(hi[1], s1);
    float x0 = W / 2 + hmin(vminq_f32(xl, xh)), x1 = W / 2 + hmax(vmaxq_f32(xl, xh));
    float y0 = H / 2 - hmax(vmaxq_f32(yl, yh)), y1 = H / 2 - hmin(vminq_f32(yl, yh));
    if (!(x0 >= 1 && y0 >= 1 && x1 < W - 1 && y1 < H - 1)) /* not all of it was in the old view */
        return 0;
    float zm = hmax(vmaxq_f32(i0, i1)) * 1.01f;
    int xa = (int)(x0 - 1), xb = (int)(x1 + 1), ya = (int)(y0 - 1), yb = (int)(y1 + 1);
    for (int ty = ya / T; ty <= yb / T; ty++)
        for (int tx = xa / T; tx <= xb / T; tx++) {
            if (pc->far_iz[ty * (W / T) + tx] > zm)
                continue;
            int j0 = ty * T < ya ? ya : ty * T, j1 = ty * T + T - 1 > yb ? yb : ty * T + T - 1;
            int i0 = tx * T < xa ? xa : tx * T, i1 = tx * T + T - 1 > xb ? xb : tx * T + T - 1;
            for (int j = j0; j <= j1; j++)
                for (int i = i0; i <= i1; i++)
                    if (pc->iz[j * W + i] <= zm)
                        return 0;
        }
    return 1;
}
static int box_hidden(const picture *pc, const float *mn, const float *mx, const float *m) {
    float32x4_t r0 = vld1q_f32(m), r1 = vld1q_f32(m + 4), r2 = vld1q_f32(m + 8);
    float32x4_t d = vsubq_f32(vld1q_f32(m + 12), vld1q_f32(pc->v.pos));
    d = vmlaq_n_f32(d, r0, mn[0]);
    d = vmlaq_n_f32(d, r1, mn[1]);
    d = vmlaq_n_f32(d, r2, mn[2]);
    return box_core(pc, d, vmulq_n_f32(r0, mx[0] - mn[0]), vmulq_n_f32(r1, mx[1] - mn[1]), vmulq_n_f32(r2, mx[2] - mn[2]));
}
/* the same for a box kept as one corner and three edges, four numbers each (the fourth is not read) */
int occlude_row(const float *r) {
    if (state != 1 || !front->valid)
        return 0;
    int h = box_core(front, vsubq_f32(vld1q_f32(r), vld1q_f32(front->v.pos)), vld1q_f32(r + 4), vld1q_f32(r + 8), vld1q_f32(r + 12));
#ifndef WARBAND_RELEASE
    s_ask++;
    s_hid += h;
#endif
    return h;
}
/* 1: the box mn..mx, placed by m, is behind what was drawn */
int occlude_hidden(const float *mn, const float *mx, const float *m) {
    if (state != 1 || !front->valid)
        return 0;
    int r = box_hidden(front, mn, mx, m);
#ifndef WARBAND_RELEASE
    s_ask++;
    s_hid += r;
    if ((++chk & 15) == 0) { /* one box of 16 by the first version too */
        chk_n++;
        chk_bad += r != hidden_plain(mn, mx, m);
    }
#endif
    return r;
}
#ifndef WARBAND_RELEASE
/* the first version, one corner after the other, to compare with */
static int hidden_plain(const float *mn, const float *mx, const float *m) {
    if (state != 1 || !front->valid)
        return 0;
    const view *v = &front->v;
    float b[3], e[3][3];
    for (int k = 0; k < 3; k++) {
        const float *a = v->ax[k];
        b[k] = (m[12] - v->pos[0]) * a[0] + (m[13] - v->pos[1]) * a[1] + (m[14] - v->pos[2]) * a[2];
        for (int r = 0; r < 3; r++) {
            float d = m[r * 4] * a[0] + m[r * 4 + 1] * a[1] + m[r * 4 + 2] * a[2];
            b[k] += d * mn[r];
            e[r][k] = d * (mx[r] - mn[r]);
        }
    }
    float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f, zm = 0;
    for (int i = 0; i < 8; i++) {
        float p[3];
        for (int k = 0; k < 3; k++)
            p[k] = b[k] + (i & 1 ? e[0][k] : 0) + (i & 2 ? e[1][k] : 0) + (i & 4 ? e[2][k] : 0);
        if (p[2] < NEAR)
            return 0;
        float iz = 1.0f / p[2], x = W * 0.5f + p[0] * v->fx * iz, y = H * 0.5f - p[1] * v->fx * iz;
        zm = iz > zm ? iz : zm;
        x0 = x < x0 ? x : x0, x1 = x > x1 ? x : x1;
        y0 = y < y0 ? y : y0, y1 = y > y1 ? y : y1;
    }
    if (x0 < 1 || y0 < 1 || x1 >= W - 1 || y1 >= H - 1) /* not all of it was in the old view */
        return 0;
    zm *= 1.01f;
    int xa = (int)(x0 - 1), xb = (int)(x1 + 1), ya = (int)(y0 - 1), yb = (int)(y1 + 1);
    for (int ty = ya / T; ty <= yb / T; ty++)
        for (int tx = xa / T; tx <= xb / T; tx++) {
            if (front->far_iz[ty * (W / T) + tx] > zm)
                continue;
            int j0 = ty * T < ya ? ya : ty * T, j1 = ty * T + T - 1 > yb ? yb : ty * T + T - 1;
            int i0 = tx * T < xa ? xa : tx * T, i1 = tx * T + T - 1 > xb ? xb : tx * T + T - 1;
            for (int j = j0; j <= j1; j++)
                for (int i = i0; i <= i1; i++)
                    if (front->iz[j * W + i] <= zm)
                        return 0;
        }
    return 1;
}
#endif
