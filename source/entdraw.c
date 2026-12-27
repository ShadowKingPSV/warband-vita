/*
 * entdraw.c - the draw loop of rglScene::render (0x202304..0x202380) for entities at rest.
 *
 * The engine asks every entity of the scene: seen from here? then its distance for the level of detail, then its
 * drawing routine, whose meta mesh farcull.c may refuse. In the streets of 1257 AD's Jerusalem 1430 of 1900 props are
 * in the view and 1130 of them are left out as hidden or tiny: 20 ms of a frame, most of it memory not in the cache.
 *
 * What the answers depend on does not change for an entity at rest (mapents.c keeps that list): its box in the world
 * and its size go into 64 bytes beside the list, and the same questions are asked there. "No" ends it; for all others
 * the engine's calls run as always, in the same order. A row is made again after anything touched the entity (its
 * frame, the mark at +0x123) and at least every 64 frames.
 *
 * Test builds ask the engine's way too for one of 16 entities left out. Off: noentdraw.
 */
#include <arm_neon.h>
#include <stdint.h>
#include <string.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <kubridge.h>
#include <so_util/so_util.h>

#include "mapents.h"

extern so_module so_mod;
int port_flag(const char *name); /* bootcuts.c */
/* farcull.c */
int farcull_row_ok(const uint8_t *mm, const float *m, me_row *r, uint32_t *key);
int farcull_row(const me_row *r, uint32_t key, const uint8_t *ctx);
int farcull_would_skip(const uint8_t *mm, const uint8_t *ctx, const float *m);
extern const uint8_t *farcull_asked;

typedef uint32_t __attribute__((may_alias)) u32a;
typedef float __attribute__((may_alias)) f32a;
#define PA(a) ((void *)(uintptr_t)(a))
#define R32(a) (*(const u32a *)PA(a))
#define R8(a) (*(const uint8_t *)PA(a))
#define RF(a) (*(const f32a *)PA(a))
#define CALL(fn, a, b, c, d) ((uint32_t(*)(uint32_t, uint32_t, uint32_t, uint32_t))(uintptr_t)(fn))(a, b, c, d)
#define F_ENCLOSES 0x202588 /* rglFrustum::encloses_bounding_box */

#define ROWS 2048 /* Jerusalem has 1900 props, 1257 AD's map 1950 parties */
static me_row rows[ROWS] __attribute__((aligned(64)));
static uint32_t keys[ROWS];
static uint32_t strat, frame_no;
static float32x4_t fx[2], fy[2], fz[2], fd[2]; /* the view's planes, four and four */

static uint32_t st_fr, st_n, st_out, st_skip, st_eng, st_us, st_made, st_chk, st_bad, st_kind[3];

static int planes(uint32_t f) {
    int n = (int)R32(f);
    float v[4][8];
    if (n < 1 || n > 8)
        return 0;
    for (int i = 0; i < 8; i++) {
        v[0][i] = v[1][i] = v[2][i] = 0, v[3][i] = -1.0f; /* no plane: everything is inside */
        if (i < n) {
            uint32_t p = f + 4 + 32u * (uint32_t)i;
            float x = RF(p + 16), y = RF(p + 20), z = RF(p + 24);
            v[0][i] = x, v[1][i] = y, v[2][i] = z;
            v[3][i] = RF(p) * x + RF(p + 4) * y + RF(p + 8) * z;
        }
    }
    for (int k = 0; k < 2; k++) {
        fx[k] = vld1q_f32(v[0] + 4 * k), fy[k] = vld1q_f32(v[1] + 4 * k);
        fz[k] = vld1q_f32(v[2] + 4 * k), fd[k] = vld1q_f32(v[3] + 4 * k);
    }
    return 1;
}
/* 1: all of the box is outside one of the planes (5 cm to spare) */
static inline int outside(const me_row *r) {
    float32x4_t b = vld1q_f32(r->b), e0 = vld1q_f32(r->e[0]), e1 = vld1q_f32(r->e[1]), e2 = vld1q_f32(r->e[2]);
    float32x4_t z = vdupq_n_f32(0), lo = vdupq_n_f32(1);
#define DOT(v) vmlaq_lane_f32(vmlaq_lane_f32(vmulq_lane_f32(fx[k], vget_low_f32(v), 0), fy[k], vget_low_f32(v), 1), fz[k], vget_high_f32(v), 0)
    for (int k = 0; k < 2; k++) {
        float32x4_t t = vsubq_f32(DOT(b), fd[k]);
        t = vaddq_f32(t, vmaxq_f32(DOT(e0), z));
        t = vaddq_f32(t, vmaxq_f32(DOT(e1), z));
        t = vaddq_f32(t, vmaxq_f32(DOT(e2), z));
        lo = vminq_f32(lo, t);
    }
    float32x2_t h = vpmin_f32(vget_low_f32(lo), vget_high_f32(lo));
    return vget_lane_f32(vpmin_f32(h, h), 0) < -0.05f;
}

/* the entity's own box (+0xc0) in the world as encloses_bounding_box takes it: the frame's axes without the scale */
static int box_row(uint32_t e, me_row *r) {
    for (uint32_t i = 0; i < 3; i++)
        r->b[i] = RF(e + 0x88 + 4 * i);
    for (uint32_t k = 0; k < 3; k++) {
        float mn = RF(e + 0xc0 + 4 * k), mx = RF(e + 0xd0 + 4 * k), s = RF(e + 0x12c + 4 * k);
        if (!(mx >= mn) || !(s > 1e-3f) || !(mx - mn < 1e4f))
            return 0;
        for (uint32_t i = 0; i < 3; i++) {
            float a = RF(e + 0x58 + 16 * k + 4 * i) / s;
            r->b[i] += a * mn;
            r->e[k][i] = a * (mx - mn);
        }
    }
    r->b[3] = r->e[0][3] = r->e[1][3] = r->e[2][3] = 0;
    return 1;
}
static int make_row(uint32_t e, uint32_t i) {
    me_row *r = &rows[i], q;
    st_made++;
    if (R32(e) != strat || R32(e + 0x2b8) || !box_row(e, r))
        return ROW_ENGINE;
    uint32_t m = R32(e + 0xf4);
    if (R32(e + 0xf8) - m != 4 || !R32(m) || R32(e + 0x100) != R32(e + 0x104) || R32(e + 0x2a8) != R32(e + 0x2ac) || (R32(e + 0x128) & 3))
        return ROW_BOX; /* more than one model, a loose mesh, particles, a simple shadow: only whether it is in the view */
    if (!farcull_row_ok(PA(R32(m)), PA(e + 0x58), &q, &keys[i]))
        return ROW_BOX;
    for (int k = 0; k < 3; k++) { /* the model's box must be the entity's */
        if (!(__builtin_fabsf(q.b[k] - r->b[k]) < 0.05f))
            return ROW_BOX;
        for (int a = 0; a < 3; a++)
            if (!(__builtin_fabsf(q.e[a][k] - r->e[a][k]) < 0.05f))
                return ROW_BOX;
    }
    *r = q;
    return ROW_OK;
}

#ifndef WARBAND_RELEASE
static void check(uint32_t e, uint32_t ctx, int seen) { /* it was left out: what does the engine's way say? */
    if ((++st_chk & 15) || !CALL(so_mod.text_base + F_ENCLOSES, ctx + 0x7c, e + 0xc0, e + 0x58, e + 0x12c))
        return;
    if (seen && farcull_would_skip(PA(R32(R32(e + 0xf4))), PA(ctx), PA(e + 0x58)))
        return;
    if (st_bad++ < 20)
        sceClibPrintf("[entdraw] entity %u left out (%s), the engine draws it\n", (unsigned)R32(e + 8), seen ? "hidden or small" : "out of view");
}
#else
#define check(e, ctx, seen)
#endif

/* 1: the loop is done; 0: the engine's own one runs */
static uint32_t draw_c(uint32_t s, uint32_t ctx, uint32_t pre) {
    if (!ments.n || ments.scene != s || !planes(ctx + 0x7c))
        return 0;
#ifndef WARBAND_RELEASE
    uint32_t t0 = sceKernelGetProcessTimeLow();
#endif
    uint32_t it = R32(s + 0x90), n = ments.n < ROWS ? ments.n : ROWS, look = R32(s + 0x94) - 32;
    frame_no++;
    for (uint32_t i = 0; it < R32(s + 0x94); it += 4, i++) {
        uint32_t e = R32(it), ask = 0;
        if (it < look)
            __builtin_prefetch(PA(R32(it + 32) + 0x120));
        if (i < n && ments.idle[i] && ments.who[i] == e) {
            uint32_t w = R32(e + 0x120);
            __builtin_prefetch(&rows[i + 3]);
            __builtin_prefetch(rows[i + 3].e[1]);
            if (!(w & 0xff))
                continue;
            if (w == 1 && !(R8(e + 0x129) & 1)) { /* in sight, its frame did not change, no mark */
                uint8_t *k = &ments.state[i];
                if (*k == ROW_NONE || !((i + frame_no) & 63))
                    *k = (uint8_t)make_row(e, i);
                if (*k != ROW_ENGINE) {
                    st_kind[*k == ROW_OK]++;
                    if (outside(&rows[i])) {
                        st_out++;
                        check(e, ctx, 0);
                        continue;
                    }
                    if (*k == ROW_OK) {
                        if (farcull_row(&rows[i], keys[i], PA(ctx))) {
                            st_skip++;
                            check(e, ctx, 1);
                            continue;
                        }
                        ask = R32(R32(e + 0xf4));
                    }
                }
            }
        } else if (!R8(e + 0x120))
            continue;
        /* 0x202320 */
        st_eng++;
        if (!(R8(e + 0x129) & 1)) {
            if (!CALL(so_mod.text_base + F_ENCLOSES, ctx + 0x7c, e + 0xc0, e + 0x58, e + 0x12c))
                continue;
            CALL(R32(R32(e) + 0x30), e, s + 804, 0, 0);
        }
        farcull_asked = PA(ask);
        CALL(R32(R32(e) + 0x2c), e, ctx, pre, 0);
        farcull_asked = 0;
    }
#ifndef WARBAND_RELEASE
    st_us += sceKernelGetProcessTimeLow() - t0;
    st_n += (R32(s + 0x94) - R32(s + 0x90)) >> 2;
    if (++st_fr >= 300) {
        sceClibPrintf("[entdraw] per pass: %u entities, %u us; %u models and %u boxes looked up; out of view %u, hidden or small %u, to the engine %u; rows made %u; checked %u, wrong %u\n",
                      (unsigned)(st_n / st_fr), (unsigned)(st_us / st_fr), (unsigned)(st_kind[1] / st_fr), (unsigned)(st_kind[0] / st_fr),
                      (unsigned)(st_out / st_fr), (unsigned)(st_skip / st_fr), (unsigned)(st_eng / st_fr), (unsigned)(st_made / st_fr),
                      (unsigned)(st_chk >> 4), (unsigned)st_bad);
        st_fr = st_n = st_us = st_out = st_skip = st_eng = st_made = st_kind[0] = st_kind[1] = 0;
    }
#endif
    return 1;
}

static uintptr_t back[2]; /* the loop's head after the two instructions the jump replaced, and its end */
__attribute__((naked, target("arm"))) static void stub(void) {
    __asm__ volatile("mov r0, r11\n mov r1, r10\n add r2, sp, #64\n mov r3, #0\n"
                     "movw ip, #:lower16:%c0\n movt ip, #:upper16:%c0\n blx ip\n"
                     "movw ip, #:lower16:%c1\n movt ip, #:upper16:%c1\n"
                     "cmp r0, #0\n ldrne pc, [ip, #4]\n"
                     "add r9, r11, #804\n add r7, r10, #124\n ldr pc, [ip]"
                     :: "i"(draw_c), "i"(back));
}
void entdraw_patch(void) {
    uintptr_t b = so_mod.text_base;
    const uint32_t *at = (const uint32_t *)(b + 0x202304);
    if (!mission_ents_on || port_flag("noentdraw"))
        return;
    if (at[0] != 0xE28B9FC9 || at[1] != 0xE28A707C || *(const uint32_t *)(b + 0x202384) != 0xE59B409C) {
        sceClibPrintf("[entdraw] the draw loop is not as expected\n");
        return;
    }
    strat = (uint32_t)so_symbol(&so_mod, "_ZTV19rglStrategic_entity") + 8;
    back[0] = b + 0x20230c, back[1] = b + 0x202384;
    ments.row = rows, ments.key = keys, ments.cap = ROWS;
    __sync_synchronize();
    uint32_t jmp[2] = { 0xE51FF004, (uint32_t)(uintptr_t)&stub }; /* ldr pc, [pc, #-4] */
    kuKernelCpuUnrestrictedMemcpy((void *)at, jmp, sizeof(jmp));
    kuKernelFlushCaches((void *)at, sizeof(jmp));
}
