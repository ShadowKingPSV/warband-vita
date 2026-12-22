/*
 * modui.c - the Android UI data a PC module lacks (modsel.c, module other than Native).
 *
 * Module files are PC files; the Android engine needs two kinds of Android-only data from them.
 * Both are handled where the engine opens the file (fopen_impl in reimpl/io.c), read-only opens
 * only, and only while a module other than Native runs.
 *
 * 1) game_variables.txt. Application::load_game_variables (0x24feec) reads
 *    Modules/<module>/game_variables.txt first and then Modules/Native/game_variables.txt only
 *    for keys the module lacks (0x250018..0x250190, skipped for Native: rglString::ne "Native").
 *    So a module's own copy wins. Every PC module checked (Gekokujo, Nordlar, Diplomacy, Rigale,
 *    Floris, 1257AD) ships the PC Native copy, which differs from the Android one only in UI
 *    geometry (initial_*, char_*, note_*, face_*, conv_*, yes_no_*, save_*), and three sound keys
 *    the module lacks anyway. On the main menu the PC copy puts initial_multiplayer_button and
 *    initial_tutorial_button at (-1,-1): patch.c gives the Custom Battle button the
 *    multiplayer_button geometry (no multiplayer on Vita), so Custom Battle is drawn off screen,
 *    and the gamepad focus starts on the tutorial button (menufocus.c), also off screen.
 *    The open is sent to Modules/Native/game_variables.txt (same data root), so a module gets
 *    the same UI layout as Native. Off: ux0:data/warband/nomodgv.
 *
 * 2) presentations.txt, prsnt_game_custom_battle_designer. The Android Native copy has 19
 *    operations the PC copy has not, before the last operation of the load trigger:
 *    opcode 956 (layer, overlay, left, right, up, down; -1 = none) sets the gamepad neighbours of
 *    an overlay, 957 (layer, overlay) the first widget of a layer. Operation::run (jump table at
 *    0x155838, index opcode - 30: 956 -> 0x1640e0, 957 -> 0x1642a0) writes them into the gamepad
 *    controller of the open window (Game_windows 29 Quick_battle_window, also 27 and 10): the
 *    neighbour map at controller +4 + 24 * layer, the first widget at controller +0x4c + 4 * layer.
 *    Overlay ids outside the presentation's overlay list are ignored there. Without them the
 *    designer has no focus at all and Start cannot be reached with buttons.
 *    The module copy is rebuilt as DATA_PATH "modui/<module>/presentations.txt" with Native's
 *    gamepad operations added at the same place, only if the module's designer is Native's PC
 *    designer: same triggers and the same opcode/argument-count sequence as Native's without the
 *    19 (Gekokujo, Nordlar, Diplomacy, Rigale: yes; Floris, 1257AD: own designer, file left as
 *    it is). The overlay arguments are global variables ($g_presentation_obj_custom_battle_designer_*,
 *    tag 2 << 56); they are renamed by name through both variables.txt files (Nordlar and Rigale
 *    have them at other indexes). Any argument of another kind, a missing variable or a module
 *    designer that already has opcode 956/957 leaves the file as it is. Rebuilt only when a
 *    stamp of the inputs' sizes and mtimes changes. Off: ux0:data/warband/nomodprsnt.
 *
 * Presentation record (as the engine reads it): name flags mesh ntriggers, then per trigger
 * interval nops and nops times opcode argc arg..., all whitespace separated.
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>

#ifdef MODUI_HOST_TEST
#include <unistd.h>
#define mu_log(...) printf(__VA_ARGS__)
#define mu_mkdir(p) mkdir((p), 0777)
#define mu_sleep() usleep(1000)
#define mu_fopen fopen
#define mu_stat stat
#define mu_ms() 0u
const char *port_module(void);
int port_module_is_native(void);
int port_flag(const char *name);
#ifndef DATA_PATH
#define DATA_PATH "out/"
#endif
#else
#include <psp2/io/stat.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include "obbio.h"     /* Native's files may be in the OBB */
#include "bootcuts.h"
#define mu_log(...) sceClibPrintf(__VA_ARGS__)
#define mu_mkdir(p) sceIoMkdir((p), 0777)
#define mu_sleep() sceKernelDelayThread(1000)
#define mu_fopen vio_fopen
#define mu_stat vio_stat
#define mu_ms() ((unsigned)(sceKernelGetProcessTimeWide() / 1000))
#ifndef DATA_PATH
#define DATA_PATH "ux0:data/warband/"
#endif
const char *port_module(void);         /* modsel.c */
int port_module_is_native(void);
#endif

#define MU_FORMAT   1
#define MU_PATH     256
#define MU_DESIGNER "prsnt_game_custom_battle_designer"
#define MU_MAXTRIG  16
#define MU_MAXOPS   4096
#define MU_MAXARGC  16
#define MU_KEEPARG  8
#define MU_MAXGP    64      /* gamepad operations taken over (Native: 19) */
#define MU_MAXVARS  16384
#define OP_NEIGH    956
#define OP_FIRST    957
#define TAG_SHIFT   56
#define TAG_GLOBAL  2LL     /* global variable */

/* ------------------------------------------------------------------------- */

static volatile int mu_lock_word;
static void mu_lock(void) { while (__sync_lock_test_and_set(&mu_lock_word, 1)) mu_sleep(); }
static void mu_unlock(void) { __sync_lock_release(&mu_lock_word); }

static uint32_t fnv(uint32_t h, const void *p, size_t n) {
    const unsigned char *c = p;
    while (n--) { h ^= *c++; h *= 16777619u; }
    return h;
}

static int file_stat(const char *p, long *size, long *mtime) {
    struct stat st;
    if (mu_stat(p, &st) != 0 || !S_ISREG(st.st_mode))
        return 0;
    *size = (long)st.st_size;
    *mtime = (long)st.st_mtime;
    return 1;
}

/* Whole file, NUL terminated (malloc; caller frees). NULL if missing or unreadable. */
static char *read_all(const char *path, size_t *len) {
    FILE *f = mu_fopen(path, "rb");
    if (!f)
        return NULL;
    size_t cap = 256 * 1024, n = 0;
    char *b = malloc(cap + 1);
    while (b) {
        if (n == cap) {
            char *nb = cap < 16 * 1024 * 1024 ? realloc(b, cap * 2 + 1) : NULL;
            if (!nb) {
                free(b);
                b = NULL;
                break;
            }
            b = nb;
            cap *= 2;
        }
        size_t r = fread(b + n, 1, cap - n, f);
        if (r == 0)
            break;
        n += r;
    }
    fclose(f);
    if (b) {
        b[n] = 0;
        *len = n;
    }
    return b;
}

static int is_ws(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

/* Next whitespace separated token in [p, end): start in *ts, length in *tl. NULL at the end. */
static const char *tok(const char *p, const char *end, const char **ts, int *tl) {
    while (p < end && is_ws(*p))
        p++;
    if (p >= end)
        return NULL;
    *ts = p;
    while (p < end && !is_ws(*p))
        p++;
    *tl = (int)(p - *ts);
    return p;
}

static int tok_ll(const char *ts, int tl, long long *v) {
    char b[32];
    if (tl <= 0 || tl >= (int)sizeof(b))
        return 0;
    memcpy(b, ts, tl);
    b[tl] = 0;
    char *e;
    *v = strtoll(b, &e, 10);
    return *e == 0;
}

/* ------------------------------------------------------------------------- */
/* Presentation record                                                        */

struct mu_op {
    const char *at;     /* opcode token in the file buffer */
    long long code;
    int argc, trig, idx;
    long long a[MU_KEEPARG];
};

struct mu_rec {
    int ntrig;
    const char *nops_at[MU_MAXTRIG];
    int nops_len[MU_MAXTRIG], nops[MU_MAXTRIG];
    struct mu_op *op;
    int nop;
};

/* Start of the record line "<name> " (at the file start or after a line break), or NULL. */
static const char *find_rec(const char *buf, const char *name) {
    size_t nl = strlen(name);
    for (const char *p = strstr(buf, name); p; p = strstr(p + 1, name))
        if ((p == buf || p[-1] == '\n') && (p[nl] == ' ' || p[nl] == '\t'))
            return p;
    return NULL;
}

/* 1 if the record parsed completely. r->op must hold MU_MAXOPS entries. */
static int parse_rec(const char *at, const char *end, struct mu_rec *r) {
    const char *ts;
    int tl;
    long long v;
    const char *p = at;
    for (int i = 0; i < 3; i++) /* name flags mesh */
        if (!(p = tok(p, end, &ts, &tl)))
            return 0;
    if (!(p = tok(p, end, &ts, &tl)) || !tok_ll(ts, tl, &v) || v < 1 || v > MU_MAXTRIG)
        return 0;
    r->ntrig = (int)v;
    r->nop = 0;
    for (int t = 0; t < r->ntrig; t++) {
        if (!(p = tok(p, end, &ts, &tl))) /* interval */
            return 0;
        if (!(p = tok(p, end, &ts, &tl)) || !tok_ll(ts, tl, &v) || v < 0 || v > MU_MAXOPS)
            return 0;
        r->nops_at[t] = ts;
        r->nops_len[t] = tl;
        r->nops[t] = (int)v;
        for (int i = 0; i < r->nops[t]; i++) {
            if (r->nop >= MU_MAXOPS)
                return 0;
            struct mu_op *o = &r->op[r->nop++];
            if (!(p = tok(p, end, &ts, &tl)) || !tok_ll(ts, tl, &o->code))
                return 0;
            o->at = ts;
            o->trig = t;
            o->idx = i;
            if (!(p = tok(p, end, &ts, &tl)) || !tok_ll(ts, tl, &v) || v < 0 || v > MU_MAXARGC)
                return 0;
            o->argc = (int)v;
            for (int j = 0; j < o->argc; j++) {
                if (!(p = tok(p, end, &ts, &tl)) || !tok_ll(ts, tl, &v))
                    return 0;
                if (j < MU_KEEPARG)
                    o->a[j] = v;
            }
        }
    }
    return 1;
}

static int is_gp(long long code) { return code == OP_NEIGH || code == OP_FIRST; }

/* ------------------------------------------------------------------------- */
/* variables.txt: one name per token, index = token order                     */

struct mu_vars {
    char *buf;
    const char **name;
    int *len;
    int n;
};

static int vars_load(const char *path, struct mu_vars *v) {
    size_t len;
    memset(v, 0, sizeof(*v));
    v->buf = read_all(path, &len);
    if (!v->buf)
        return 0;
    v->name = malloc(MU_MAXVARS * sizeof(*v->name));
    v->len = malloc(MU_MAXVARS * sizeof(*v->len));
    if (!v->name || !v->len)
        return 0;
    const char *p = v->buf, *end = v->buf + len, *ts;
    int tl;
    while (v->n < MU_MAXVARS && (p = tok(p, end, &ts, &tl))) {
        v->name[v->n] = ts;
        v->len[v->n++] = tl;
    }
    return 1;
}

static void vars_free(struct mu_vars *v) {
    free(v->buf);
    free(v->name);
    free(v->len);
    memset(v, 0, sizeof(*v));
}

/* An argument of a gamepad operation in the module's numbering. 0 = cannot be translated. */
static int map_arg(long long a, const struct mu_vars *nv, const struct mu_vars *mv, long long *out, int *renamed) {
    long long tag = a >> TAG_SHIFT;
    if (tag == 0 || a == -1) { /* layer or "no neighbour" */
        *out = a;
        return 1;
    }
    if (tag != TAG_GLOBAL)
        return 0;
    long long i = a & ((1LL << TAG_SHIFT) - 1);
    if (i < 0 || i >= nv->n)
        return 0;
    for (int k = 0; k < mv->n; k++)
        if (mv->len[k] == nv->len[i] && !memcmp(mv->name[k], nv->name[i], nv->len[i])) {
            *out = (TAG_GLOBAL << TAG_SHIFT) | k;
            if (k != i)
                (*renamed)++;
            return 1;
        }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Building                                                                   */

static void mkdirs(const char *path) {
    char d[MU_PATH];
    snprintf(d, sizeof(d), "%s", path);
    char *c = strchr(d, ':');
    for (char *p = c ? c + 1 : d; *p; p++)
        if (*p == '/' && p > d && p[-1] != ':') {
            *p = 0;
            mu_mkdir(d);
            *p = '/';
        }
}

static int read_stamp(const char *sp, uint32_t *hash, long *size) {
    FILE *f = fopen(sp, "rb");
    if (!f)
        return 0;
    char b[64] = { 0 };
    size_t n = fread(b, 1, sizeof(b) - 1, f);
    fclose(f);
    b[n] = 0;
    unsigned long h;
    long sz;
    if (sscanf(b, "%lx %ld", &h, &sz) != 2)
        return 0;
    *hash = (uint32_t)h;
    *size = sz;
    return 1;
}

static void write_stamp(const char *sp, uint32_t h, long size) {
    FILE *f = fopen(sp, "wb");
    if (f) {
        fprintf(f, "%08lx %ld\n", (unsigned long)h, size);
        fclose(f);
    }
}

/* Writes out from the module file m (len ml), the module record mr and Native's gamepad
 * operations gp (already in the module's numbering) inserted before mod_at, the operation at
 * the same place. Returns the output size, -1 on failure. */
static long write_out(const char *tmp, const char *m, size_t ml, const struct mu_rec *mr, int trig,
                      const char *ins_at, const struct mu_op *gp, int ngp) {
    FILE *o = fopen(tmp, "wb");
    if (!o)
        return -1;
    const char *na = mr->nops_at[trig];
    int ok = fwrite(m, 1, na - m, o) == (size_t)(na - m);
    ok = ok && fprintf(o, "%d", mr->nops[trig] + ngp) > 0;
    const char *b = na + mr->nops_len[trig];
    ok = ok && fwrite(b, 1, ins_at - b, o) == (size_t)(ins_at - b);
    for (int i = 0; ok && i < ngp; i++) {
        ok = fprintf(o, "%lld %d", gp[i].code, gp[i].argc) > 0;
        for (int j = 0; ok && j < gp[i].argc; j++)
            ok = fprintf(o, " %lld", gp[i].a[j]) > 0;
        ok = ok && fputc(' ', o) != EOF;
    }
    ok = ok && fwrite(ins_at, 1, m + ml - ins_at, o) == (size_t)(m + ml - ins_at);
    long sz = ok ? ftell(o) : -1;
    if (fclose(o) != 0)
        sz = -1;
    return sz;
}

/* 1: out holds the patched copy; 0: use the original (reason logged). */
static int prs_make(const char *mod_path, const char *nat_path, const char *mod_vars, const char *nat_vars,
                    const char *out) {
    unsigned t0 = mu_ms();
    long sz[4] = { 0 }, mt[4] = { 0 };
    const char *in[4] = { mod_path, nat_path, mod_vars, nat_vars };
    uint32_t h = fnv(2166136261u, "modui", 5);
    h = fnv(h, &(int){ MU_FORMAT }, sizeof(int));
    for (int i = 0; i < 4; i++) {
        if (!file_stat(in[i], &sz[i], &mt[i])) {
            mu_log("[modui] presentations: %s missing, original used\n", in[i]);
            return 0;
        }
        h = fnv(h, &sz[i], sizeof(sz[i]));
        h = fnv(h, &mt[i], sizeof(mt[i]));
    }
    char sp[MU_PATH + 8], tmp[MU_PATH + 8];
    snprintf(sp, sizeof(sp), "%s.stamp", out);
    snprintf(tmp, sizeof(tmp), "%s.tmp", out);
    uint32_t oh;
    long osz, s, m;
    if (read_stamp(sp, &oh, &osz) && oh == h) {
        if (osz == 0) { /* checked before: nothing to add */
            mu_log("[modui] presentations: nothing to add (stamp), original used\n");
            return 0;
        }
        if (file_stat(out, &s, &m) && s == osz) {
            mu_log("[modui] presentations: copy with Native's gamepad operations (stamp) -> %s\n", out);
            return 1;
        }
    }

    int ret = 0, renamed = 0, ngp = 0, settled = 0; /* settled: the answer follows from the files */
    const char *why = "out of memory";
    size_t nl = 0, ml = 0;
    char *nb = NULL, *mb = NULL;
    struct mu_rec nr = { 0 }, mr = { 0 };
    struct mu_vars nv = { 0 }, mv = { 0 };
    static struct mu_op gp[MU_MAXGP];
    nr.op = malloc(MU_MAXOPS * sizeof(struct mu_op));
    mr.op = malloc(MU_MAXOPS * sizeof(struct mu_op));
    if (!nr.op || !mr.op)
        goto done;
    why = "cannot read Native's or the module's presentations.txt";
    if (!(nb = read_all(nat_path, &nl)) || !(mb = read_all(mod_path, &ml)))
        goto done;
    const char *na = find_rec(nb, MU_DESIGNER), *ma = find_rec(mb, MU_DESIGNER);
    settled = 1;
    why = "no " MU_DESIGNER " record";
    if (!na || !ma)
        goto done;
    why = "designer record does not parse";
    if (!parse_rec(na, nb + nl, &nr) || !parse_rec(ma, mb + ml, &mr))
        goto done;

    /* Native's gamepad operations: one run inside one trigger. */
    int gtrig = -1, gidx = -1, last = -1;
    why = "Native's gamepad operations are not one run";
    for (int i = 0; i < nr.nop; i++) {
        if (!is_gp(nr.op[i].code))
            continue;
        if (gtrig < 0) {
            gtrig = nr.op[i].trig;
            gidx = nr.op[i].idx;
        } else if (nr.op[i].trig != gtrig || i != last + 1)
            goto done;
        if (ngp >= MU_MAXGP || nr.op[i].argc > MU_KEEPARG)
            goto done;
        gp[ngp++] = nr.op[i];
        last = i;
    }
    why = "Native's designer has no gamepad operations";
    if (!ngp)
        goto done;
    for (int i = 0; i < mr.nop; i++)
        if (is_gp(mr.op[i].code)) {
            why = "module designer has its own gamepad operations";
            goto done;
        }
    /* The module's designer must be Native's PC designer: same triggers, same operations. */
    why = "module designer differs from Native's";
    if (mr.ntrig != nr.ntrig || mr.nop != nr.nop - ngp)
        goto done;
    for (int t = 0; t < nr.ntrig; t++)
        if (mr.nops[t] != nr.nops[t] - (t == gtrig ? ngp : 0))
            goto done;
    for (int i = 0, j = 0; i < nr.nop; i++) {
        if (is_gp(nr.op[i].code))
            continue;
        const struct mu_op *a = &nr.op[i], *b = &mr.op[j++];
        if (a->code != b->code || a->argc != b->argc || a->trig != b->trig)
            goto done;
    }
    const char *ins_at = NULL;
    for (int i = 0; i < mr.nop && !ins_at; i++)
        if (mr.op[i].trig == gtrig && mr.op[i].idx == gidx)
            ins_at = mr.op[i].at;
    why = "Native's gamepad operations end their trigger";
    if (!ins_at)
        goto done;

    settled = 0;
    why = "cannot read variables.txt";
    if (!vars_load(nat_vars, &nv) || !vars_load(mod_vars, &mv))
        goto done;
    settled = 1;
    why = "a gamepad operation names something the module lacks";
    for (int i = 0; i < ngp; i++)
        for (int j = 0; j < gp[i].argc; j++)
            if (!map_arg(gp[i].a[j], &nv, &mv, &gp[i].a[j], &renamed))
                goto done;

    settled = 0;
    mkdirs(out);
    remove(tmp);
    long osize = write_out(tmp, mb, ml, &mr, gtrig, ins_at, gp, ngp);
    why = "cannot write the copy";
    if (osize <= 0)
        goto done;
    remove(out);
    if (rename(tmp, out) != 0)
        goto done;
    write_stamp(sp, h, osize);
    mu_log("[modui] presentations: designer + %d gamepad operations from Native (%d arguments renumbered), "
           "%u ms -> %s\n", ngp, renamed, mu_ms() - t0, out);
    ret = 1;
done:
    if (!ret) {
        mu_log("[modui] presentations: %s, original used\n", why);
        /* Remember a "nothing to add" that follows from the files, so the next boot skips the parse. */
        if (settled) {
            mkdirs(out);
            write_stamp(sp, h, 0);
        }
    }
    free(nb);
    free(mb);
    free(nr.op);
    free(mr.op);
    vars_free(&nv);
    vars_free(&mv);
    return ret;
}

/* ------------------------------------------------------------------------- */

/* Offset of "Modules/<module>/" in path (the module folder name ends there), -1 if absent. */
static int module_dir(const char *path, const char *mod, const char **file) {
    size_t l = strlen(mod);
    for (const char *p = strstr(path, "Modules/"); p; p = strstr(p + 1, "Modules/"))
        if (!strncmp(p + 8, mod, l) && p[8 + l] == '/') {
            *file = p + 9 + l;
            return (int)(p + 8 - path);
        }
    return -1;
}

static int prs_state; /* 0 not tried, 1 use out, -1 original */
static char prs_out[MU_PATH];

/* Called for read-only opens after the port's other path redirects. */
const char *modui_redirect(const char *path, char *buf, size_t n) {
    if (!path || port_module_is_native())
        return path;
    const char *mod = port_module(), *file;
    int at = module_dir(path, mod, &file);
    if (at < 0)
        return path;
    if (!strcmp(file, "game_variables.txt")) {
        static int said;
        if (port_flag("nomodgv"))
            return path;
        int l = snprintf(buf, n, "%.*sNative/game_variables.txt", at, path);
        if (l < 0 || (size_t)l >= n)
            return path;
        if (!said++)
            mu_log("[modui] game_variables.txt: Native's (Android UI layout) instead of %s's\n", mod);
        return buf;
    }
    if (strcmp(file, "presentations.txt") || port_flag("nomodprsnt"))
        return path;
    mu_lock();
    if (!prs_state) {
        char np[MU_PATH], mvp[MU_PATH], nvp[MU_PATH];
        snprintf(np, sizeof(np), "%.*sNative/presentations.txt", at, path);
        snprintf(nvp, sizeof(nvp), "%.*sNative/variables.txt", at, path);
        snprintf(mvp, sizeof(mvp), "%.*s%s/variables.txt", at, path, mod);
        snprintf(prs_out, sizeof(prs_out), DATA_PATH "modui/%s/presentations.txt", mod);
        prs_state = prs_make(path, np, mvp, nvp, prs_out) ? 1 : -1;
    }
    int st = prs_state;
    mu_unlock();
    if (st != 1 || strlen(prs_out) >= n)
        return path;
    strcpy(buf, prs_out);
    return buf;
}
