/* holeheap.h -- first-fit heap for one small region (at most 32 KB), all state inside the region except
 * two uint16_t kept by the caller. Written for the free parts of the party and site records
 * (warband.c): sceClibMspaceCreate refuses to make more than about 1600 heaps, a mod can need 2500.
 *
 * Units of 16 bytes. Block header, 16 bytes in front of the data:
 *   used  w0 size asked for, w1 free for the caller, w2 HH_USED << 16 | units of the block before, w3 id | units << 12
 *   free  w0 next, w1 previous free block (unit + 1, 0: none),  w2 HH_FREE << 16 | same, w3 same
 * head: first free block (unit + 1). big: no free block is larger than this many units (upper bound, set
 * exactly by a search that finds nothing). The caller locks. */
#ifndef HOLEHEAP_H
#define HOLEHEAP_H
#include <stddef.h>
#include <stdint.h>

#define HH_USED 0x5041u
#define HH_FREE 0x4650u

static inline uint32_t *hh_at(uint8_t *s, unsigned u) {
    return (uint32_t *)(s + u * 16u);
}
/* first usable address and units of a region */
static inline uint8_t *hh_start(uint8_t *region) {
    return (uint8_t *)(((uintptr_t)region + 15u) & ~(uintptr_t)15u);
}
static inline unsigned hh_units(uint8_t *region, unsigned bytes) {
    return (unsigned)((region + bytes - hh_start(region)) / 16);
}
static inline unsigned hh_need(size_t size) {
    return 1u + (unsigned)((size + 15u) / 16u);
}
static inline void hh_link(uint8_t *s, uint16_t *head, unsigned u) {
    uint32_t *b = hh_at(s, u);
    b[0] = *head;
    b[1] = 0;
    if (*head)
        hh_at(s, *head - 1u)[1] = u + 1;
    *head = (uint16_t)(u + 1);
}
static inline void hh_unlink(uint8_t *s, uint16_t *head, const uint32_t *b) {
    if (b[1])
        hh_at(s, b[1] - 1)[0] = b[0];
    else
        *head = (uint16_t)b[0];
    if (b[0])
        hh_at(s, b[0] - 1)[1] = b[1];
}
static inline void hh_init(uint8_t *s, unsigned units, uint16_t *head, uint16_t *big, unsigned id) {
    uint32_t *b = hh_at(s, 0);
    *head = 0;
    b[2] = HH_FREE << 16;
    b[3] = id | units << 12;
    hh_link(s, head, 0);
    *big = (uint16_t)units;
}
static inline void *hh_alloc(uint8_t *s, unsigned units, uint16_t *head, uint16_t *big, unsigned id, size_t size) {
    unsigned need = hh_need(size), most = 0;
    for (unsigned n = *head; n; n = hh_at(s, n - 1)[0]) {
        uint32_t *b = hh_at(s, n - 1);
        unsigned len = b[3] >> 12;
        if (len < need) {
            if (len > most)
                most = len;
            continue;
        }
        hh_unlink(s, head, b);
        if (len > need) { /* the rest stays free */
            unsigned r = n - 1 + need, after = n - 1 + len;
            uint32_t *f = hh_at(s, r);
            f[2] = HH_FREE << 16 | need;
            f[3] = id | (len - need) << 12;
            hh_link(s, head, r);
            if (after < units) {
                uint32_t *a = hh_at(s, after);
                a[2] = (a[2] & 0xFFFF0000u) | (len - need);
            }
        }
        b[0] = (uint32_t)size;
        b[2] = HH_USED << 16 | (b[2] & 0xFFFFu);
        b[3] = id | need << 12;
        return b + 4;
    }
    *big = (uint16_t)most;
    return NULL;
}
/* 0: not a used block of this region, or its header is damaged; nothing is changed then */
static inline int hh_free(uint8_t *s, unsigned units, uint16_t *head, uint16_t *big, unsigned id, void *p) {
    uint32_t *b = (uint32_t *)p - 4;
    uintptr_t off = (uintptr_t)b - (uintptr_t)s;
    unsigned u = (unsigned)(off / 16), len = b[3] >> 12, before = b[2] & 0xFFFFu;
    if ((off & 15) || u >= units || b[2] >> 16 != HH_USED || (b[3] & 0xFFFu) != id || !len || u + len > units || before > u)
        return 0;
    if (u + len < units) {
        uint32_t *a = hh_at(s, u + len);
        if (a[2] >> 16 == HH_FREE && (a[3] & 0xFFFu) == id) {
            hh_unlink(s, head, a);
            len += a[3] >> 12;
            a[2] = 0;
        }
    }
    if (before) {
        uint32_t *q = hh_at(s, u - before);
        if (q[2] >> 16 == HH_FREE && (q[3] & 0xFFFu) == id && q[3] >> 12 == before) {
            hh_unlink(s, head, q);
            b[2] = 0;
            len += before;
            u -= before;
            b = q;
        }
    }
    b[2] = HH_FREE << 16 | (b[2] & 0xFFFFu);
    b[3] = id | len << 12;
    hh_link(s, head, u);
    if (u + len < units) {
        uint32_t *a = hh_at(s, u + len);
        a[2] = (a[2] & 0xFFFF0000u) | len;
    }
    if (len > *big)
        *big = (uint16_t)len;
    return 1;
}
#endif
