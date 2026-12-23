/* host test of source/holeheap.h: random use against a shadow copy, structure walked after every step
 * gcc -O1 -g -fsanitize=address,undefined -I../../../source test.c -o t && ./t */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "holeheap.h"
static struct { uint8_t *p; size_t n; uint8_t v; } live[2000];
static int nl;
static void die(const char *w, int step) { printf("FAIL %s at step %d\n", w, step); exit(1); }
static void walk(uint8_t *s, unsigned units, unsigned head, unsigned big, unsigned id, int step) {
    unsigned u = 0, prev = 0, nfree = 0, used = 0, wasfree = 0, most = 0;
    while (u < units) {
        uint32_t *b = hh_at(s, u);
        unsigned len = b[3] >> 12, k = b[2] >> 16;
        if (!len || u + len > units || (b[3] & 0xFFF) != id) die("length", step);
        if ((b[2] & 0xFFFF) != prev) die("length before", step);
        if (k == HH_FREE) { if (wasfree) die("two free neighbours", step); nfree++; wasfree = 1; if (len > most) most = len; }
        else if (k == HH_USED) { used++; wasfree = 0; }
        else die("tag", step);
        prev = len; u += len;
    }
    if (u != units || (int)used != nl) die("count", step);
    if (most > big) die("big too small", step);
    unsigned n = 0, back = 0;
    for (unsigned h = head; h; h = hh_at(s, h - 1)[0]) {
        if (hh_at(s, h - 1)[1] != back || hh_at(s, h - 1)[2] >> 16 != HH_FREE) die("list", step);
        back = h;
        if (++n > nfree) die("list loop", step);
    }
    if (n != nfree) die("list count", step);
}
int main(void) {
    static const unsigned span[2] = { 0x5318 - 0xD20, 15872 };
    unsigned long long asked = 0, got = 0;
    for (int seed = 0; seed < 400; seed++) {
        srand((unsigned)seed);
        unsigned bytes = span[seed & 1], shift = (seed >> 1 & 1) * 8, id = (unsigned)rand() % 3072, maxsz = seed % 3 ? 900 : 17000;
        uint8_t *raw = aligned_alloc(16, 32768);
        memset(raw, 0xEE, 32768);
        uint8_t *reg = raw + 64 + shift, *s = hh_start(reg);
        unsigned units = hh_units(reg, bytes);
        uint16_t head, big;
        nl = 0;
        hh_init(s, units, &head, &big, id);
        for (int step = 0; step < 6000; step++) {
            int grow = (step / 700) & 1 ? 35 : 65;
            if (rand() % 100 < grow && nl < 2000) {
                size_t n = (size_t)rand() % maxsz;
                int fits = 0;
                for (unsigned h = head; h; h = hh_at(s, h - 1)[0]) fits |= hh_at(s, h - 1)[3] >> 12 >= hh_need(n);
                asked++;
                uint8_t *p = hh_alloc(s, units, &head, &big, id, n);
                if (!!p != fits) die("fit", step);
                if (p) {
                    got++;
                    if ((uintptr_t)p & 15 || p < reg + 16 || p + n > reg + bytes) die("place", step);
                    ((uint32_t *)p)[-3] = 0xABCD0000u | (unsigned)step;
                    live[nl].p = p; live[nl].n = n; live[nl].v = (uint8_t)rand();
                    memset(p, live[nl].v, n); nl++;
                }
            } else if (nl) {
                int i = rand() % nl;
                for (size_t k = 0; k < live[i].n; k++) if (live[i].p[k] != live[i].v) die("data", step);
                if (((uint32_t *)live[i].p)[-4] != live[i].n) die("size word", step);
                if (!hh_free(s, units, &head, &big, id, live[i].p)) die("free refused", step);
                if (hh_free(s, units, &head, &big, id, live[i].p)) die("double free taken", step);
                live[i] = live[--nl];
            }
            walk(s, units, head, big, id, step);
        }
        while (nl) { nl--; if (!hh_free(s, units, &head, &big, id, live[nl].p)) die("last free", nl); }
        walk(s, units, head, big, id, -1);
        if (hh_at(s, 0)[3] >> 12 != units) die("not whole again", -1);
        for (int k = 0; k < 64 + (int)shift; k++) if (raw[k] != 0xEE) die("before region", k);
        for (uint8_t *k = reg + bytes; k < raw + 32768; k++) if (*k != 0xEE) die("after region", (int)(k - raw));
        free(raw);
    }
    printf("ok: 400 regions, %llu of %llu requests served\n", got, asked);
    return 0;
}
