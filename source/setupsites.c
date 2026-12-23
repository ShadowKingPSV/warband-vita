/* setupsites.c: who holds the memory a scene setup takes (ux0:data/warband/gov_sites, PERF builds).
 * Between G1 and "setup done" every engine allocation is kept in a table with its caller; what is still
 * live at the end is summed per caller. The table (1.3 MB) is taken from the heap at G1. */
#include <psp2/kernel/clib.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <so_util/so_util.h>
#include "utils/utils.h"
int port_flag(const char *name);
extern so_module so_mod;

/* call chains of the sites in ch_site: return addresses found on the stack (words that follow a
 * branch-and-link in the game library), bytes and count per chain; printed with the listing */
#define CH_N 96
#define CH_D 7
static const uint32_t ch_site[] = { 0xaa3c4, 0xaaf90, 0xad170 };
static struct { uint32_t k[CH_D]; int kb16, n; } ch_tab[CH_N];
static int ch_lost;
static void chain(uint32_t size, uintptr_t lr) {
    uint32_t t = so_mod.text_base, e = t + so_mod.text_size, off = (uint32_t)lr - t, k[CH_D] = { 0 };
    unsigned i, d = 1;
    for (i = 0; i < sizeof(ch_site) / 4 && ch_site[i] != off; i++)
        ;
    if (i == sizeof(ch_site) / 4)
        return;
    k[0] = off;
    const uint32_t *sp = __builtin_frame_address(0);
    for (i = 0; i < 700 && d < CH_D; i++) {
        uint32_t a = sp[i];
        if ((a & 3) || a <= t + 4 || a >= e || a - t == off || a - t == k[d - 1])
            continue;
        uint32_t in = *(const uint32_t *)(a - 4);
        if ((in & 0x0F000000) == 0x0B000000 || (in & 0x0FFFFFF0) == 0x012FFF30)
            k[d++] = a - t;
    }
    for (i = 0; i < CH_N; i++)
        if (!ch_tab[i].n || !memcmp(ch_tab[i].k, k, sizeof(k)))
            break;
    if (i == CH_N) {
        ch_lost++;
        return;
    }
    memcpy(ch_tab[i].k, k, sizeof(k));
    ch_tab[i].kb16 += (size + 63) >> 6;
    ch_tab[i].n++;
}

static unsigned sl_n = 262144u; /* a power of two; gov_sites_boot: 1 M */
#define SL_S 250
volatile int sl_on;
static uint32_t *sl_ptr;
static uint8_t *sl_site;
static uint32_t *sl_size;
static struct { uintptr_t lr; int live, n; } sl_tab[SL_S + 1];
static volatile int sl_lock;
static unsigned sl_full;

static void lock(void) {
    while (__sync_lock_test_and_set(&sl_lock, 1))
        ;
}
static void unlock(void) {
    __sync_lock_release(&sl_lock);
}
static unsigned h32(uint32_t p) {
    return ((p >> 3) * 2654435761u >> 12) & (sl_n - 1);
}
void sl_alloc(void *p, uint32_t size, uintptr_t lr) {
    if (!p)
        return;
    lock();
    chain(size, lr);
    unsigned s = ((uint32_t)lr >> 2) * 2654435761u >> 24, k;
    for (k = 0; k < SL_S; k++, s++) {
        s %= SL_S;
        if (sl_tab[s].lr == lr || !sl_tab[s].lr)
            break;
    }
    if (k == SL_S)
        s = SL_S;
    else
        sl_tab[s].lr = lr;
    unsigned i = h32((uint32_t)p);
    for (k = 0; k < 256; k++, i = (i + 1) & (sl_n - 1))
        if (sl_ptr[i] <= 1)
            break;
    if (k == 256) {
        sl_full++;
    } else {
        sl_ptr[i] = (uint32_t)p;
        sl_site[i] = (uint8_t)s;
        sl_size[i] = size + 8;
        sl_tab[s].live += (int)size + 8;
        sl_tab[s].n++;
    }
    unlock();
}
void sl_free(void *p) {
    if (!p)
        return;
    lock();
    unsigned i = h32((uint32_t)p);
    for (unsigned k = 0; k < 256 && sl_ptr[i]; k++, i = (i + 1) & (sl_n - 1))
        if (sl_ptr[i] == (uint32_t)p) {
            sl_ptr[i] = 1;
            sl_tab[sl_site[i]].live -= (int)sl_size[i];
            sl_tab[sl_site[i]].n--;
            break;
        }
    unlock();
}
void sl_begin(void) {
    if (sl_on || (!port_flag("gov_sites") && !port_flag("gov_sites_map")))
        return;
    sl_ptr = calloc(sl_n, 4);
    sl_size = calloc(sl_n, 4);
    sl_site = calloc(sl_n, 1);
    if (!sl_ptr || !sl_size || !sl_site) {
        free(sl_ptr), free(sl_size), free(sl_site);
        return;
    }
    memset(sl_tab, 0, sizeof(sl_tab));
    memset(ch_tab, 0, sizeof(ch_tab));
    ch_lost = 0;
    sl_full = 0;
    sl_on = 1;
}
static int sl_map, sl_boot;
static void sl_print(const char *what) {
    static uint8_t used[SL_S + 1];
    int total = 0;
    for (int i = 0; i <= SL_S; i++)
        total += sl_tab[i].live;
    sceClibPrintf("[sites] %s holds %d KB, table overflow %u\n", what, total / 1024, sl_full);
    memset(used, 0, sizeof(used));
    for (int r = 0; r < 40; r++) {
        int b = -1;
        for (int i = 0; i <= SL_S; i++)
            if (!used[i] && (b < 0 || sl_tab[i].live > sl_tab[b].live))
                b = i;
        if (sl_tab[b].live < (sl_map ? 40 : 100) << 10)
            break;
        sceClibPrintf("[sites] lr %06x: %d KB in %d\n", (unsigned)sl_tab[b].lr, sl_tab[b].live >> 10, sl_tab[b].n);
        used[b] = 1;
    }
    for (int r = 0; r < 24; r++) { /* allocated, not live */
        int b = 0;
        for (int i = 1; i < CH_N; i++)
            if (ch_tab[i].kb16 > ch_tab[b].kb16)
                b = i;
        if (ch_tab[b].kb16 < 100 * 16)
            break;
        const uint32_t *k = ch_tab[b].k;
        sceClibPrintf("[chain] %d KB in %d: %x < %x < %x < %x < %x < %x < %x\n", ch_tab[b].kb16 >> 4, ch_tab[b].n,
                      (unsigned)k[0], (unsigned)k[1], (unsigned)k[2], (unsigned)k[3], (unsigned)k[4], (unsigned)k[5],
                      (unsigned)k[6]);
        ch_tab[b].kb16 = -ch_tab[b].kb16;
    }
    for (int i = 0; i < CH_N; i++)
        if (ch_tab[i].kb16 < 0)
            ch_tab[i].kb16 = -ch_tab[i].kb16;
    if (ch_lost)
        sceClibPrintf("[chain] table full, %d not counted\n", ch_lost);
}
void sl_end(void) {
    if (!sl_on || sl_map)
        return;
    sl_on = 0;
    lock();
    sl_print("setup");
    unlock();
    free(sl_ptr), free(sl_size), free(sl_site);
}
/* gov_sites_map: the same from two minutes after the first [perf] line on, printed every five minutes. */
/* gov_sites_boot: everything the engine holds, from the start of the game on, printed every minute (the
 * table takes 9 MB). */
static int sl_start(void) {
    sl_ptr = calloc(sl_n, 4);
    sl_size = calloc(sl_n, 4);
    sl_site = calloc(sl_n, 1);
    if (!sl_ptr || !sl_size || !sl_site)
        return 0;
    sl_on = 1;
    return 1;
}
void sl_from_boot(void) {
    if (!port_flag("gov_sites_boot"))
        return;
    sl_n = 1u << 20;
    sl_boot = sl_map = sl_start();
    sceClibPrintf("[sites] listing from boot %s\n", sl_boot ? "on" : "FAILED");
}
void sl_minute(void) { /* once per [perf] line, 10 s */
    static int k = -1;
    if (sl_boot) {
        if (++k % 6 == 5) {
            lock();
            sl_print("game");
            unlock();
        }
        return;
    }
    if (k < 0 && !port_flag("gov_sites_map"))
        k = 1 << 20;
    if (k >= 1 << 20)
        return;
    k++;
    if (k == 12) {
        sl_begin();
        sl_map = sl_on;
    } else if (k > 12 && sl_map && k % 30 == 0) {
        lock();
        sl_print("map");
        unlock();
    }
}
