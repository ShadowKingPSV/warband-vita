/*
 * scenefast.c - work the engine repeats in every frame of a scene although its result cannot change much.
 *
 *  1. Sun flare (off: nosunray). prepare_render_contexts casts a ray of 500 m from the camera to the sun through the
 *     terrain and the collision bodies, while the game thread waits: 2.7 ms at the entrance of 1257 AD's Jerusalem, 7 ms
 *     in its streets. The answer only moves the flare's strength by 3.5 a second, and the flare is drawn with
 *     clamp((d - 0.3) / 0.7)^2, d = how far the camera looks towards the sun: with the sun out of view nobody can see
 *     it. The answer is kept for 3 frames, 10 with d under 0.15; a new scene, 3 m of camera movement or another sun ask at once.
 *  2. Mission objects at rest (off: nomobjfast). Mission_object::tick runs for each of 2500-2900 props and leaves at
 *     once for those that are not animated, have no moving entity and play no sound: the same three tests here, with the
 *     next objects asked for ahead (the time was cache misses in steps of 664 bytes).
 *  3. The same in scenes of more than MO_BIG objects, the giant towns of 1257 AD (off: nomobjturn). The engine goes
 *     through all of them twice in a frame, for the tick and for those to be removed (dropped things). Here every page
 *     of 16 is looked at in one frame of 4; what is animated, moves or sounds is remembered and ticked in every frame.
 *     So a door starts to move, and a dropped thing disappears, 3 frames late at most. Scripts, creation and the
 *     object's own tick are the only writers of those fields.
 *  4. Has anybody raised the alarm? (off: noalarmfast) Agent::check_alarm runs in every thinking step of a person who is
 *     not alarmed yet and tests all others twice, each time with up to three searches for how the two stand to each
 *     other: 0.35 ms a person, 6.6 ms of a frame in Jerusalem. Here the cheap questions come first: only somebody
 *     alarmed can pass an alarm on, and only an enemy can be sighted. Who is left goes through the engine's own test.
 *  5. The product of two matrices (off: nomatneon), up to four for each draw: the same sums in the same order with
 *     vector instructions.
 */
#include <stdint.h>
#include <string.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <kubridge.h>
#include <so_util/so_util.h>

extern so_module so_mod;
int port_flag(const char *name);                                     /* bootcuts.c */
int ptick_patch_call(uint32_t site, uint32_t target, uintptr_t fn); /* ptick.c */
const uint8_t *memgov_mission(void);                                 /* memgov.c */

/* ---- 1. the ray to the sun (GL thread, serial part) ---- */
volatile uint32_t sunray_us, sunray_n; /* perfgame2.c prints them */
typedef struct {
    const uint8_t *ctx;
    const void *scene;
    float cam[3], to[3];
    int age, ans;
} sun_t;
static sun_t suns[4];
static unsigned sun_next;
static const uint8_t *sun_ctx;
static void (*sunvis)(uint8_t *ctx);
static int (*can_see)(const void *scene, const float *a, const float *b, uint32_t max, void **parts);

static void sunvis_c(uint8_t *ctx) {
    sun_ctx = ctx;
    sunvis(ctx);
    sun_ctx = NULL;
}
static float dist2(const float *a, const float *b) {
    float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
    return x * x + y * y + z * z;
}
static int ray_c(const void *scene, const float *cam, const float *far, uint32_t max, void **parts) {
    sun_t *s = NULL;
    for (int i = 0; i < 4 && sun_ctx; i++)
        if (suns[i].ctx == sun_ctx)
            s = &suns[i];
    if (sun_ctx && !s) {
        s = &suns[sun_next++ & 3];
        s->ctx = sun_ctx;
        s->scene = NULL;
    }
    float to[3] = { far[0] - cam[0], far[1] - cam[1], far[2] - cam[2] };
    if (s && s->scene == scene) {
        const float *look = (const float *)(sun_ctx + 0x160);
        float d = -(look[0] * to[0] + look[1] * to[1] + look[2] * to[2]) * (1.0f / 500.0f);
        if (++s->age < (d < 0.15f ? 10 : 3) && dist2(cam, s->cam) < 9.0f && dist2(to, s->to) < 25.0f)
            return s->ans;
    }
    uint32_t t0 = sceKernelGetProcessTimeLow();
    int r = can_see(scene, cam, far, max, parts);
    sunray_us += sceKernelGetProcessTimeLow() - t0;
    sunray_n++;
    if (s) {
        s->scene = scene;
        memcpy(s->cam, cam, 12);
        memcpy(s->to, to, 12);
        s->age = 0;
        s->ans = r;
    }
    return r;
}

/* ---- 2. props at rest (game thread) ---- */
#define MO_SIZE 664
static void (*mobj_tick)(uint8_t *o, uint32_t dt);
static const uint8_t *mo_page;
static int mo_pageno;
static void mobj_c(uint8_t *o, uint32_t dt) {
    if ((uintptr_t)o - (uintptr_t)mo_page >= 16 * MO_SIZE) { /* the next page of 16 */
        const uint8_t *m = memgov_mission(), *const *pages = m ? *(const uint8_t *const *const *)(m + 0xc338) : NULL;
        int n = pages ? (*(const int *)(m + 0xc324) + 15) >> 4 : 0;
        mo_page = NULL;
        for (int k = 0; k < n; k++) {
            if (++mo_pageno >= n)
                mo_pageno = 0;
            if ((uintptr_t)o - (uintptr_t)pages[mo_pageno] < 16 * MO_SIZE) {
                mo_page = pages[mo_pageno];
                break;
            }
        }
    }
    if (mo_page) {
        __builtin_prefetch(o + 4 * MO_SIZE);
        __builtin_prefetch(o + 4 * MO_SIZE + 0x168);
        __builtin_prefetch(o + 4 * MO_SIZE + 0x258);
        __builtin_prefetch(o + 4 * MO_SIZE + 0x294);
        if (o + 2 * MO_SIZE < mo_page + 16 * MO_SIZE) {
            const uint8_t *e = *(const uint8_t *const *)(o + 2 * MO_SIZE + 0x258);
            if (e)
                __builtin_prefetch(e + 0x14c);
        }
    }
    if (*(const int *)(o + 0x168) < 0) {
        const uint8_t *e = *(const uint8_t *const *)(o + 0x258);
        if (!e || (!*(const uint32_t *)(e + 0x14c) && *(const int *)(o + 0x294) < 0))
            return;
    }
    mobj_tick(o, dt);
}

/* ---- 3. big scenes: a page's turn comes every 4th frame ---- */
#define MO_BIG   1200
#define MO_PAGES 512
static uint16_t mo_live[MO_PAGES], mo_gone[MO_PAGES]; /* by page: objects to tick, objects waiting to be removed */
static uint32_t mo_frame;
static int mo_big; /* the tick loop of this frame ran here */

/* Mission::tick's loop 0xe5464..0xe54c4; returns the number of objects, as the engine reads it again after each tick.
 * Bits of an earlier mission do no harm: the object is looked at before its tick, and a missing one is found in time. */
static uint32_t mobj_all(uint8_t *m, uint32_t first, uint32_t dt) {
    const int *n = (const int *)(m + 0xc324);
    uint8_t *const *const *pages = (uint8_t *const *const *)(m + 0xc338);
    mo_big = *n > MO_BIG && *n <= MO_PAGES * 16;
    if (!mo_big) {
        for (int i = (int)first; i < *n; i++) {
            uint8_t *o = (*pages)[i >> 4] + (i & 15) * MO_SIZE;
            if (*(const uint32_t *)(o + 4))
                mobj_c(o, dt);
        }
        return *n;
    }
    mo_frame++;
    for (int p = 0; p < (*n + 15) >> 4; p++) {
        if ((p + mo_frame) & 3) { /* only what is known to be at work */
            for (uint32_t b = mo_live[p]; b; b &= b - 1) {
                int i = p * 16 + __builtin_ctz(b);
                uint8_t *o = i < *n ? (*pages)[p] + (i & 15) * MO_SIZE : NULL;
                if (o && *(const uint32_t *)(o + 4))
                    mobj_tick(o, dt);
            }
            continue;
        }
        uint32_t live = 0, gone = 0;
        for (int k = 0; k < 16 && p * 16 + k < *n; k++) {
            uint8_t *o = (*pages)[p] + k * MO_SIZE;
            if (k < 13) {
                __builtin_prefetch(o + 3 * MO_SIZE);
                __builtin_prefetch(o + 3 * MO_SIZE + 0x168);
                __builtin_prefetch(o + 3 * MO_SIZE + 0x258);
                __builtin_prefetch(o + 3 * MO_SIZE + 0x270);
                __builtin_prefetch(o + 3 * MO_SIZE + 0x294);
            }
            if (!*(const uint32_t *)(o + 4))
                continue;
            if (o[0x270])
                gone |= 1u << k;
            const uint8_t *e = *(const uint8_t *const *)(o + 0x258);
            if (*(const int *)(o + 0x168) < 0 && (!e || (!*(const uint32_t *)(e + 0x14c) && *(const int *)(o + 0x294) < 0)))
                continue;
            live |= 1u << k;
            mobj_tick(o, dt);
        }
        mo_live[p] = live, mo_gone[p] = gone;
    }
    return *n;
}
/* before the loop over the objects to be removed (0xe5540..0xe5668): 1 = nothing for it in this frame */
static uint32_t mobj_none_gone(const uint8_t *m) {
    if (!mo_big)
        return 0;
    uint32_t n = 0;
    for (int p = (*(const int *)(m + 0xc324) + 15) >> 4; p-- > 0;)
        n += p < MO_PAGES ? (uint32_t)__builtin_popcount(mo_gone[p]) : 501;
    return n <= 500 && ((mo_frame & 3) || !n); /* over 500 things on the ground the engine takes one away in each frame */
}
/* ---- 4. the alarm among people ---- */
#define AG_SIZE 24240
#define AR32(p, o) (*(const uint32_t *)((const uint8_t *)(p) + (o)))
static const uint8_t *const *cur_mission; /* as the engine reads it */
static void (*alarm_o)(uint8_t *a);
static int (*test_agent)(uint8_t *a, int j, uint32_t flags, uint32_t dist, float *out);
static int (*is_visible)(uint8_t *a, int j, void *part);
#define AGENT(m, j) ((uint8_t *)AR32(AR32(m, 0x18), ((j) >> 4) * 4) + ((j) & 15) * AG_SIZE)

/* Agent::is_enemy (0x559d8) for two people on their own feet: a's own list first, then the two teams */
static int enemy(const uint8_t *m, const uint8_t *al, const uint8_t *a, const uint8_t *b) {
    if (al[0x15c]) {
        const uint32_t *v = (const uint32_t *)AR32(al, 0x160), n = (AR32(al, 0x164) - AR32(al, 0x160)) >> 2;
        for (uint32_t i = 0; i < n; i++)
            if (v[i] == AR32(b, 8))
                return AR32(AR32(al, 0x16c), i * 4) == 0xffffffffu;
    }
    uint32_t ta = AR32(a, 0x440), tb = AR32(b, 0x440);
    return (ta | tb) <= 7 && AR32(m, 0xb244 + ta * 48 + tb * 4) == 0xffffffffu;
}
static int alarmed_now(uint8_t *a, const uint8_t *m) {
    float d;
    for (int j = 0; j < (int)AR32(m, 4); j++) {
        const uint8_t *b = AGENT(m, j);
        __builtin_prefetch(b + 0x440);
        /* a friend on foot within 10 m who is alarmed */
        if (AR32(b, 4) && (b[0x578] & 1) && test_agent(a, j, 37, 0x41200000u, &d) == 1)
            return 1;
    }
    const uint8_t *al = AGENT(m, AR32(a, 8));
    for (int j = 0; j < (int)AR32(m, 4); j++) {
        const uint8_t *b = AGENT(m, j);
        /* Agent::enemies_sighted (0x5b2dc): an enemy on foot within 300 m who can be seen */
        if (AR32(b, 4) && AR32(b, 0x30) == 1 && AR32(b, 0x28) != 1 && enemy(m, al, a, b) &&
            test_agent(a, j, 38, 0x43960000u, &d) == 1 && is_visible(a, j, NULL))
            return 1;
    }
    return 0;
}
static void alarm_c(uint8_t *a) {
    const uint8_t *m = *cur_mission;
    if (a[0x578] & 1)
        return;
    if (!m || AR32(a, 0x28) == 1) { /* a horse asks for its rider */
        alarm_o(a);
        return;
    }
    int r = alarmed_now(a, m);
#ifndef WARBAND_RELEASE
    static uint32_t n, bad, yes;
    yes += r;
    if (!(n++ & 15)) {
        alarm_o(a);
        if ((a[0x578] & 1) != r && bad++ < 20)
            sceClibPrintf("[alarm] person %u: %d here, the engine says %d\n", (unsigned)AR32(a, 8), r, a[0x578] & 1);
    }
    if (!(n & 8191))
        sceClibPrintf("[alarm] %u asked, %u alarmed, %u compared, wrong %u\n", (unsigned)n, (unsigned)yes, (unsigned)(n >> 4), (unsigned)bad);
#endif
    if (r) {
        *(uint32_t *)(a + 0x578) |= 1;
        *(uint32_t *)(a + 0x570) = 0;
    }
}

static uintptr_t mo_back[3];
__attribute__((naked, target("arm"))) static void mobj_loop_stub(void) { /* sl mission, r5 first, r8 dt; r9 = count */
    __asm__ volatile("mov r0, r10\n mov r1, r5\n mov r2, r8\n"
                     "movw ip, #:lower16:%c0\n movt ip, #:upper16:%c0\n blx ip\n"
                     "mov r9, r0\n movw ip, #:lower16:%c1\n movt ip, #:upper16:%c1\n ldr pc, [ip]"
                     :: "i"(mobj_all), "i"(mo_back));
}
__attribute__((naked, target("arm"))) static void mobj_gone_stub(void) {
    __asm__ volatile("mov r0, r10\n movw ip, #:lower16:%c0\n movt ip, #:upper16:%c0\n blx ip\n"
                     "movw ip, #:lower16:%c1\n movt ip, #:upper16:%c1\n cmp r0, #0\n ldrne pc, [ip, #8]\n"
                     "movw r0, #49976\n add r8, r10, r0\n ldr pc, [ip, #4]" /* the two instructions under the jump */
                     :: "i"(mobj_none_gone), "i"(mo_back));
}
static void jump(uint32_t *at, void (*to)(void)) {
    uint32_t j[2] = { 0xE51FF004, (uint32_t)(uintptr_t)to }; /* ldr pc, [pc, #-4] */
    kuKernelCpuUnrestrictedMemcpy(at, j, sizeof(j));
    kuKernelFlushCaches(at, sizeof(j));
}

/* ---- 5. rglMatrix_frame::operator* (0x1ef5a0): r0 = r1 * r2, rows of 4; r0 may be one of the others ---- */
__attribute__((naked, target("arm"))) static void mat_mul(void) {
    __asm__ volatile(".fpu neon\n vldmia r1, {d0-d7}\n vldmia r2, {d16-d23}\n"
                     "vmul.f32 q12, q8, d0[0]\n vmul.f32 q13, q8, d2[0]\n vmul.f32 q14, q8, d4[0]\n vmul.f32 q15, q8, d6[0]\n"
                     "vmla.f32 q12, q9, d0[1]\n vmla.f32 q13, q9, d2[1]\n vmla.f32 q14, q9, d4[1]\n vmla.f32 q15, q9, d6[1]\n"
                     "vmla.f32 q12, q10, d1[0]\n vmla.f32 q13, q10, d3[0]\n vmla.f32 q14, q10, d5[0]\n vmla.f32 q15, q10, d7[0]\n"
                     "vmla.f32 q12, q11, d1[1]\n vmla.f32 q13, q11, d3[1]\n vmla.f32 q14, q11, d5[1]\n vmla.f32 q15, q11, d7[1]\n"
                     "vstmia r0, {d24-d31}\n bx lr");
}

void scenefast_patch(void) {
    uintptr_t t = so_mod.text_base;
    if (!port_flag("nomatneon")) {
        uint32_t *m = (uint32_t *)(t + 0x1ef5a0);
        if (m[0] == 0xED2D8B10 && m[1] == 0xE24DD020)
            jump(m, mat_mul);
    }
    if (!port_flag("nosunray")) {
        sunvis = (void *)(t + 0x1f0d60);
        can_see = (void *)(t + 0x5adac);
        /* the inner call first: without the outer one it only finds no context and casts */
        if (!ptick_patch_call(0x1f0e3c, 0x5adac, (uintptr_t)&ray_c) ||
            !ptick_patch_call(0x1ed3cc, 0x1f0d60, (uintptr_t)&sunvis_c))
            sceClibPrintf("[scene] the sun's ray: not patched as expected\n");
    }
    if (!port_flag("noalarmfast")) {
        cur_mission = (void *)so_symbol(&so_mod, "cur_mission");
        alarm_o = (void *)(t + 0x5b400);
        test_agent = (void *)(t + 0x5a1f4);
        is_visible = (void *)(t + 0x5a688);
        if (!cur_mission || !ptick_patch_call(0x6c514, 0x5b400, (uintptr_t)&alarm_c))
            sceClibPrintf("[scene] the alarm check: not patched as expected\n");
    }
    if (!port_flag("nomobjfast")) {
        mobj_tick = (void *)(t + 0x121890);
        if (!ptick_patch_call(0xe548c, 0x121890, (uintptr_t)&mobj_c))
            sceClibPrintf("[scene] props at rest: not patched as expected\n");
        uint32_t *a = (uint32_t *)(t + 0xe5464), *b = (uint32_t *)(t + 0xe5540);
        if (port_flag("nomobjturn"))
            return;
        if (a[0] != 0xE30C0338 || a[1] != 0xE08A6000 || b[0] != 0xE30C0338 || b[1] != 0xE08A8000 ||
            *(uint32_t *)(t + 0xe54c8) != 0xE59F0844 || *(uint32_t *)(t + 0xe566c) != 0xE1A0000A) {
            sceClibPrintf("[scene] the loops over the props are not as expected\n");
            return;
        }
        mo_back[0] = t + 0xe54c8, mo_back[1] = t + 0xe5548, mo_back[2] = t + 0xe566c;
        __sync_synchronize();
        jump(a, mobj_loop_stub);
        jump(b, mobj_gone_stub);
    }
}
