/*
 * commitfast.h - rglOpenGL_effect::CommitChanges (0x1e35a8) from a list; part of gl_mt.c, and of its test on the PC
 * (extras/scripts/commit_test.c, against the engine's own code).
 *
 * The engine goes through 48 values for each draw, 25 instructions and one call apart, though a program has about 15 of
 * them, and nearly all are as they were: 10 us a draw, 7-10 ms of the drawing core in a town. It is the only sender of
 * uniforms. Here each program keeps the list of those it has with the values vitaGL was given last, side by side in
 * memory. The engine's own code still does every commit that has a location to look up.
 *
 * Effect: +0x48 its table, +0x4c the variant, +0x50 the program. Table: locations of 9 attributes at 0xc0 + 36 * variant
 * and of the 48 values at 0x198 + 192 * variant, -2 not looked up yet, -1 not in the program. Values: records of 28
 * bytes in rgl_gc, in the order of the locations: +0 the name, +4 an int, +8 ints, +12 a float, +16 floats, +20 how many
 * of the ints or floats. An array without an address is neither looked up nor sent.
 *
 * The includer has: R32(a) (a word of the engine), PA(a) (its address), CU_FAST() (this thread may use the list),
 * CU_ENGINE(eff) (the engine's own commit), CU_SEND(kind, loc, count, words).
 */
enum { CU_1I, CU_1F, CU_1IV, CU_4FV, CU_M4 };
#define CU_N 48
static const struct { uint16_t rec; uint8_t kind; } cu_def[CU_N] = {
    { 520, CU_4FV }, { 548, CU_4FV }, { 576, CU_1F }, { 604, CU_4FV }, { 632, CU_4FV }, { 660, CU_4FV },
    { 688, CU_1F }, { 716, CU_1F }, { 744, CU_4FV }, { 772, CU_1F }, { 800, CU_1I }, { 828, CU_1I },
    { 856, CU_1I }, { 884, CU_1I }, { 912, CU_1I }, { 940, CU_1I }, { 968, CU_1I }, { 996, CU_1I },
    { 1024, CU_1I }, { 1052, CU_1I }, { 1080, CU_1F }, { 1108, CU_4FV }, { 1136, CU_1F }, { 1164, CU_1IV },
    { 1192, CU_4FV }, { 1220, CU_4FV }, { 1248, CU_4FV }, { 1276, CU_4FV }, { 1304, CU_4FV }, { 1332, CU_4FV },
    { 1360, CU_4FV }, { 1388, CU_1F }, { 1416, CU_1F }, { 1444, CU_1F }, { 1472, CU_1I }, { 1500, CU_M4 },
    { 1528, CU_M4 }, { 1556, CU_M4 }, { 1584, CU_M4 }, { 1612, CU_M4 }, { 1640, CU_M4 }, { 1668, CU_M4 },
    { 1696, CU_M4 }, { 1724, CU_M4 }, { 1752, CU_4FV }, { 1780, CU_4FV }, { 1808, CU_1F }, { 1836, CU_4FV },
};
typedef struct { int32_t loc; uint32_t rec; uint8_t kind, idx, len, cap; uint32_t at; } cu_item; /* len: words known */
typedef struct { uint32_t tab, prog; uint32_t n, pad; } cu_prog; /* then n items and the words */
#ifndef CU_MEM
#define CU_MEM   24576 /* words: about 150 programs; full = all are forgotten */
#endif
#define CU_SLOTS 512
#define CU_MAXW  64 /* longer arrays (the bones of a person) are always sent */
static uint32_t cu_mem[CU_MEM] __attribute__((aligned(8)));
static uint16_t cu_slot[CU_SLOTS]; /* index in cu_mem / 4 + 1 */
static uint32_t cu_used;
static cu_prog *cu_last;
static uint32_t cu_gc; /* rgl_gc */
static unsigned cu_same, cu_slow; /* values left out in this commit; commits the engine did */

static inline uint32_t cu_val(uint32_t rec, unsigned kind) { return R32(rec + (kind == CU_1IV ? 8 : 16)); }
static inline unsigned cu_unit(unsigned kind) { return kind == CU_M4 ? 16 : kind == CU_4FV ? 4 : 1; }

static void cu_forget(void) {
    memset(cu_slot, 0, sizeof(cu_slot));
    cu_used = 0;
    cu_last = NULL;
}
static unsigned cu_hash(uint32_t prog) { return (prog * 2654435761u) >> 23; }
/* the list of a program, NULL: a location has to be looked up first */
static cu_prog *cu_make(uint32_t tab, uint32_t prog) {
    unsigned n = 0, words = 0;
    cu_item tmp[CU_N];
    for (unsigned i = 0; i < CU_N; i++) {
        int32_t loc = (int32_t)R32(tab + 4 * i);
        uint32_t r = cu_gc + cu_def[i].rec;
        unsigned k = cu_def[i].kind, w = 1;
        if (loc < -1 && (k < CU_1IV || cu_val(r, k)))
            return NULL;
        if (loc == -1)
            continue;
        if (k >= CU_1IV) { /* loc below -1: an array without an address so far */
            uint32_t c = R32(r + 20);
            w = c > CU_MAXW ? 0 : (c ? c : 1) * cu_unit(k);
            if (w > CU_MAXW)
                w = 0;
        }
        tmp[n++] = (cu_item){ loc, r, (uint8_t)k, (uint8_t)i, 0, (uint8_t)w, words };
        words += w;
    }
    uint32_t need = ((uint32_t)(sizeof(cu_prog) + n * sizeof(cu_item)) / 4 + words + 3) & ~3u;
    if (cu_used + need > CU_MEM)
        cu_forget();
    unsigned h = cu_hash(prog), probes = 0;
    while (cu_slot[h] && ++probes < CU_SLOTS)
        h = (h + 1) & (CU_SLOTS - 1);
    if (probes >= CU_SLOTS / 2) {
        cu_forget();
        h = cu_hash(prog);
    }
    cu_prog *p = (cu_prog *)(void *)&cu_mem[cu_used];
    cu_slot[h] = (uint16_t)(cu_used / 4 + 1);
    cu_used += need;
    p->tab = tab, p->prog = prog, p->n = n;
    memcpy(p + 1, tmp, n * sizeof(cu_item));
    return p;
}
static cu_prog *cu_find(uint32_t prog) {
    for (unsigned h = cu_hash(prog), i = 0; cu_slot[h] && i < CU_SLOTS; h = (h + 1) & (CU_SLOTS - 1), i++) {
        cu_prog *p = (cu_prog *)(void *)&cu_mem[(cu_slot[h] - 1u) * 4];
        if (p->prog == prog)
            return p;
    }
    return NULL;
}
static void cu_engine(uint32_t eff) {
    cu_slow++;
    cu_forget(); /* what the engine sends is not in the lists */
    CU_ENGINE(eff);
}
/* 1: done from the list, 0: the engine did it */
static int cu_commit(uint32_t eff) {
    uint32_t prog = R32(eff + 0x50);
    if (!prog)
        return 1;
    uint32_t tab = R32(eff + 0x48) + 0x198 + R32(eff + 0x4c) * 192;
    cu_prog *p = cu_last && cu_last->prog == prog ? cu_last : cu_find(prog);
    if (!CU_FAST() || (p && p->tab != tab) || (!p && !(p = cu_make(tab, prog)))) {
        cu_engine(eff);
        return 0;
    }
    cu_last = p;
    cu_item *it = (cu_item *)(p + 1);
    uint32_t *known = (uint32_t *)(it + p->n);
    const uint32_t *t = PA(tab);
    /* nothing may be sent before it is certain that the engine is not needed for a later value */
    for (unsigned i = 0; i < p->n; i++)
        if ((int32_t)t[it[i].idx] != it[i].loc || (it[i].loc < -1 && cu_val(it[i].rec, it[i].kind))) {
            cu_engine(eff);
            return 0;
        }
    cu_same = 0;
    for (unsigned i = 0; i < p->n; i++, it++) {
        uint32_t *k = known + it->at;
        const uint32_t *v;
        uint32_t c = 1;
        unsigned w = 1;
        if (it->kind <= CU_1F)
            v = PA(it->rec + (it->kind == CU_1I ? 4 : 12));
        else {
            uint32_t a = cu_val(it->rec, it->kind);
            if (!a)
                continue;
            v = PA(a);
            c = R32(it->rec + 20);
            w = c <= CU_MAXW ? c * cu_unit(it->kind) : 0;
            if (!w || w > it->cap)
                w = 0;
        }
        if (w && w == it->len) {
            unsigned q = 0;
            while (q < w && k[q] == v[q])
                q++;
            if (q == w) {
                cu_same++;
                continue;
            }
            for (; q < w; q++)
                k[q] = v[q];
        } else if (w) {
            memcpy(k, v, w * 4);
            it->len = (uint8_t)w;
        } else
            it->len = 0;
        CU_SEND(it->kind, it->loc, (int32_t)c, v);
    }
    return 1;
}
