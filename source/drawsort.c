/*
 * drawsort.c -- the sort of a frame's draws (GL thread, rglRenderer::render_all).
 *
 * The engine sorts the record pointers of each queue with std::stable_sort, by the 64-bit key at record + 0x828:
 * every comparison reads two records, each at a place of its own in megabytes of memory. 1650 draws took 10 ms a
 * frame, crowded sieges of mods 5 to 9 ms. Here each key is read once and the keys are sorted next to each other: the
 * same order, equal keys as they came. Off: ux0:data/warband/nodrawsort.
 */
#include <stdint.h>
#include <string.h>

#define KEY_PTR 0x830 /* the record that holds the key: rglRenderer::fill_buffers sets it to the record itself */
#define KEY_LO  0x828
#define KEY_HI  0x82c
#define MAX_N   2560 /* the most seen are 2250; above it the engine sorts */
#define RUN     8

typedef struct {
    uint64_t key;
    uint8_t *rec;
} __attribute__((packed, aligned(4))) item;

#ifndef DRAWSORT_HOST
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <so_util/so_util.h>
#include "ptick.h"
int port_flag(const char *name); /* bootcuts.c */
void pg3_sort_note(uint32_t us); /* perfgame3.c: [gth6] sort */
extern so_module so_mod;
#endif

static item tmp[2][MAX_N]; /* 60 KB. In a big scene, where it counts most, there is no cached memory left to ask for */
static volatile int busy;

/* a: n items, b: room for as many. The sorted items are in the one returned. */
static item *sort_items(item *a, item *b, unsigned n) {
    for (unsigned s = 0; s < n; s += RUN) {
        unsigned e = s + RUN < n ? s + RUN : n;
        for (unsigned i = s + 1; i < e; i++) {
            item x = a[i];
            unsigned j = i;
            for (; j > s && x.key < a[j - 1].key; j--)
                a[j] = a[j - 1];
            a[j] = x;
        }
    }
    for (unsigned w = RUN; w < n; w *= 2) {
        for (unsigned s = 0; s < n; s += 2 * w) {
            const item *l = a + s, *le = a + (s + w < n ? s + w : n), *r = le, *re = a + (s + 2 * w < n ? s + 2 * w : n);
            item *o = b + s;
            if (r == re || le[-1].key <= r->key) { /* in order already */
                memcpy(o, l, (size_t)((const uint8_t *)re - (const uint8_t *)l));
                continue;
            }
            while (l < le && r < re)
                *o++ = r->key < l->key ? *r++ : *l++;
            memcpy(o, l, (size_t)((const uint8_t *)le - (const uint8_t *)l));
            o += le - l;
            memcpy(o, r, (size_t)((const uint8_t *)re - (const uint8_t *)r));
        }
        item *t = a;
        a = b;
        b = t;
    }
    return a;
}

/* 1: done; 0: the engine's own sort is to run */
static int sort_records(uint8_t **first, uint8_t **last) {
    unsigned n = (unsigned)(last - first);
    if (n < 2)
        return 1;
    if (n > MAX_N || __sync_lock_test_and_set(&busy, 1))
        return 0;
    for (unsigned i = 0; i < n; i++) {
        if (i + 4 < n)
            __builtin_prefetch(first[i + 4] + KEY_LO);
        const uint8_t *k = *(uint8_t *const *)(first[i] + KEY_PTR);
        tmp[0][i].key = (uint64_t)*(const uint32_t *)(k + KEY_HI) << 32 | *(const uint32_t *)(k + KEY_LO);
        tmp[0][i].rec = first[i];
    }
    const item *s = sort_items(tmp[0], tmp[1], n);
    for (unsigned i = 0; i < n; i++)
        first[i] = s[i].rec;
    __sync_lock_release(&busy);
    return 1;
}

#ifndef DRAWSORT_HOST
typedef void (*cmp_fn)(void);
static void (*in_place)(uint8_t **first, uint8_t **last, cmp_fn cmp);
static void (*adaptive)(uint8_t **first, uint8_t **last, void *buf, int n, cmp_fn cmp);

static void in_place_c(uint8_t **first, uint8_t **last, cmp_fn cmp) {
#ifndef WARBAND_RELEASE
    uint32_t t0 = sceKernelGetProcessTimeLow();
#endif
    if (!sort_records(first, last)) {
        in_place(first, last, cmp);
        return;
    }
#ifndef WARBAND_RELEASE
    pg3_sort_note(sceKernelGetProcessTimeLow() - t0);
#endif
}
static void adaptive_c(uint8_t **first, uint8_t **last, void *buf, int n, cmp_fn cmp) {
#ifndef WARBAND_RELEASE
    uint32_t t0 = sceKernelGetProcessTimeLow();
#endif
    if (!sort_records(first, last)) {
        adaptive(first, last, buf, n, cmp);
        return;
    }
#ifndef WARBAND_RELEASE
    pg3_sort_note(sceKernelGetProcessTimeLow() - t0);
#endif
}

/* rgl_compare_meshes_to_render must be the comparison known here */
void drawsort_patch(void) {
    static const uint32_t want[] = { 0xE5911830, 0xE5900830, 0xE5912828, 0xE591C82C, 0xE5901828, 0xE590382C, 0xE3A00000,
                                     0xE1510002, 0xE3A02000, 0x33A02001, 0xE153000C, 0x33A00001, 0x01A00002, 0xE12FFF1E };
    if (port_flag("nodrawsort")) {
        sceClibPrintf("[drawsort] off (nodrawsort)\n");
        return;
    }
    in_place = (void *)(so_mod.text_base + 0x1f1d84);
    adaptive = (void *)(so_mod.text_base + 0x1f1eb0);
    int same = !memcmp((const void *)(so_mod.text_base + 0x1edacc), want, sizeof(want));
    int a = same && ptick_patch_call(0x1ec908, 0x1f1eb0, (uintptr_t)&adaptive_c);
    int b = same && ptick_patch_call(0x1ec8e4, 0x1f1d84, (uintptr_t)&in_place_c);
    sceClibPrintf("[drawsort] keys sorted apart from the records: %s\n", a && b ? "on" : same ? "NOT complete" : "off, the "
                  "engine compares differently");
}
#endif
