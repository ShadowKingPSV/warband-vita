/*
 * longscript.c -- dev builds only: where a very long script run (game_start of a big mod) spends its
 * time. perfgame2.c's run_aux hook keeps the stack of running scripts; a thread looks at it every 5 ms.
 * Once a run is 10 s old, "[long]" lines every 30 s and at its end: scripts by own time, the outermost
 * script's direct calls by time under them, and which direct call runs now.
 */
#ifndef WARBAND_RELEASE
#include <stdint.h>
#include <string.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include "longscript.h"

#define STK 64
#define TAB 512
#define PERIOD 5000u

typedef struct {
    const uint8_t *blk;
    uint32_t n;
} ent;

static const uint8_t *volatile stk[STK];
static volatile int dep;
static volatile uint32_t gen, t_start;
static ent own[TAB], top[TAB]; /* sampling thread only */

int longscript_enter(const uint8_t *blk) {
    int d = dep;
    if (d == 0) {
        gen++;
        t_start = sceKernelGetProcessTimeLow();
    }
    if (d < STK)
        stk[d] = blk;
    __sync_synchronize();
    dep = d + 1;
    return d;
}

void longscript_leave(int d) {
    dep = d;
}

static void add(ent *t, const uint8_t *blk) {
    uint32_t h = ((uintptr_t)blk >> 3) * 2654435761u >> 23;
    for (int i = 0; i < TAB; i++, h = (h + 1) % TAB) {
        if (t[h].blk == blk) {
            t[h].n++;
            return;
        }
        if (!t[h].blk) {
            t[h].blk = blk;
            t[h].n = 1;
            return;
        }
    }
}

static void name(const uint8_t *blk, char *o, unsigned cap) {
    const char *p = blk ? *(const char *const *)(blk + 16) : NULL;
    if (!p || !*p) {
        sceClibSnprintf(o, cap, "block %p", (const void *)blk);
        return;
    }
    if (!strncmp(p, "script: ", 8))
        p += 8;
    unsigned k = 0;
    for (; p[k] && k + 1 < cap; k++)
        o[k] = p[k];
    o[k] = 0;
}

static void line(const char *what, const ent *t, uint32_t total) {
    char b[700], nm[48];
    uint8_t used[TAB];
    memset(used, 0, sizeof(used));
    int len = sceClibSnprintf(b, sizeof(b), "[long]   %s:", what);
    for (int k = 0; k < 12; k++) {
        int best = -1;
        for (int i = 0; i < TAB; i++)
            if (t[i].blk && !used[i] && (best < 0 || t[i].n > t[best].n))
                best = i;
        if (best < 0 || t[best].n * 200 < total)
            break;
        used[best] = 1;
        name(t[best].blk, nm, sizeof(nm));
        len += sceClibSnprintf(b + len, sizeof(b) - len, " %s %u.%u%%;", nm, t[best].n * 100 / total,
                               t[best].n * 1000 / total % 10);
    }
    sceClibPrintf("%s\n", b);
}

static int thread(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    uint32_t g = 0, total = 0, last = 0;
    int said = 0;
    const uint8_t *root = NULL, *cur = NULL;
    for (;;) {
        sceKernelDelayThread(PERIOD);
        int d = dep;
        uint32_t now = sceKernelGetProcessTimeLow();
        if (d <= 0 || gen != g) {
            if (said) {
                char nm[48];
                name(root, nm, sizeof(nm));
                sceClibPrintf("[long] %s ended, %u samples\n", nm, total);
                line("own time", own, total ? total : 1);
                line("under its calls", top, total ? total : 1);
            }
            said = 0;
            if (total) {
                memset(own, 0, sizeof(own));
                memset(top, 0, sizeof(top));
            }
            total = 0;
            g = gen;
            last = t_start;
            if (d <= 0)
                continue;
        }
        const uint8_t *in = stk[d > STK ? STK - 1 : d - 1];
        root = stk[0];
        cur = d > 1 ? stk[1] : root;
        add(own, in);
        add(top, cur);
        total++;
        if (now - t_start > 10000000u && now - last > (said ? 30000000u : 10000000u)) {
            char a[48], b[48];
            name(root, a, sizeof(a));
            name(cur, b, sizeof(b));
            sceClibPrintf("[long] %s runs for %u s, now in %s, %u samples\n", a, (now - t_start) / 1000000u, b, total);
            line("own time", own, total);
            line("under its calls", top, total);
            last = now;
            said = 1;
        }
    }
    return 0;
}

void longscript_init(void) {
    SceUID th = sceKernelCreateThread("long_script", thread, 64, 0x2000, 0, 0, NULL);
    if (th >= 0)
        sceKernelStartThread(th, 0, NULL);
}
#endif
