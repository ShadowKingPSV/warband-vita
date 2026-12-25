/* Host test of source/drawsort.c: against a stable reference sort, random keys with many equal ones, sorted and
 * reversed input, all lengths up to 300 and some long ones. */
#include <stdio.h>
#include <stdlib.h>
#define DRAWSORT_HOST
#include "../../source/drawsort.c"
#define REC 0x838

static uint8_t *pool; /* KEY_PTR holds a host pointer here: 8 bytes, the last ones of a record */
static uint64_t key_of(const uint8_t *r) {
    return (uint64_t)*(const uint32_t *)(r + KEY_HI) << 32 | *(const uint32_t *)(r + KEY_LO);
}
static int cmp(const void *a, const void *b) { /* key, then address: records are taken in address order */
    const uint8_t *x = *(uint8_t *const *)a, *y = *(uint8_t *const *)b;
    uint64_t p = key_of(x), q = key_of(y);
    return p < q ? -1 : p > q ? 1 : x < y ? -1 : x > y;
}
int main(void) {
    unsigned bad = 0, runs = 0;
    pool = calloc(MAX_N + 1, REC);
    uint8_t **v = malloc((MAX_N + 1) * sizeof(*v)), **w = malloc((MAX_N + 1) * sizeof(*w));
    srand(7);
    for (unsigned t = 0; t < 4000; t++) {
        unsigned n = t < 900 ? t / 3 : t % 50 ? (unsigned)rand() % 2500 : MAX_N - (unsigned)rand() % 3, kinds = 1u << rand() % 14;
        for (unsigned i = 0; i < n; i++) {
            uint8_t *r = pool + (size_t)i * REC;
            uint32_t hi = (uint32_t)rand() % kinds, lo = rand() % 3 ? 5 : (uint32_t)rand() * 3u;
            if (t % 5 == 1) hi = i, lo = 0;
            if (t % 5 == 2) hi = n - i, lo = 0;
            if (t % 5 == 3) hi = 0x80000000u + (uint32_t)rand() % 4u * 0x3fffffffu;
            *(uint32_t *)(r + KEY_LO) = lo;
            *(uint32_t *)(r + KEY_HI) = hi;
            *(uint8_t **)(r + KEY_PTR) = r;
            v[i] = w[i] = r;
        }
        qsort(w, n, sizeof(*w), cmp);
        if (!sort_records(v, v + n) || memcmp(v, w, n * sizeof(*v)))
            bad++;
        runs++;
    }
    if (sort_records(v, v + MAX_N + 1))
        bad++; /* too many: the engine's own */
    printf("drawsort: %u runs, %u failures\n", runs, bad);
    return bad != 0;
}
