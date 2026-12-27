/*
 * texswap.c - room for a very large scene: its textures, not everybody else's.
 *
 * The engine loads every texture of the module at start (1257 AD: 2469 of them, 44 MB of the 108 MB vitaGL has). In a
 * town like Jerusalem the buffers of the houses find no room next to the armour, the map and the other towns' walls,
 * and houses are missing. In a streamed scene (memgov.c: mods, very many objects) the textures that no mesh of the
 * scene names give their storage back after the setup and keep their levels of 16 pixels and less, so nothing is ever
 * without a picture. One that is drawn all the same (a person who comes later, the inventory) is read again from
 * texpack.bin by a thread of its own and is whole some frames later. When the mission is over all of them come back.
 *
 * Only textures that came from texpack.bin (or the module's) are taken: the same bytes are turned upside down as the
 * engine's loader does (load_from_file_in_memory 0x1d7370) and put in the block order of the GPU. Test builds with ux0:data/warband/texchk compare all of them with what is in memory.
 * UI pictures, fonts, the hires ones and render targets are left alone. A texture that is drawn into another one (the
 * arms on a shield) is read at once: that picture is kept.
 * Off: ux0:data/warband/notexswap.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/io/fcntl.h>
#include <so_util/so_util.h>
#include "bootcuts.h"
#include "devflag.h"
#include "stallwd.h"
#include "texswap.h"
#include "menutex_dxt.h"

extern so_module so_mod;
extern uint32_t vgl_framecount;
void *new_warband(size_t size);
void free_warband(void *p);
void SwizzleTexData64Bpp(uint8_t *dst, uint8_t *src, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t stride, uint32_t tile);
void SwizzleTexData128Bpp(uint8_t *dst, uint8_t *src, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t stride, uint32_t tile);
int port_module_is_native(void); /* modsel.c */
int gl_mt_is_owner(void);
/* vitaGL (the port's patch, textures.c) */
int vglPortTexGet(unsigned id, void **data, uint32_t *w, uint32_t *h, uint32_t *mips, uint32_t *bpb, uint32_t *last);
uint32_t vglPortTexLast(unsigned id);
void *vglPortTexSet(unsigned id, void *data, uint32_t w, uint32_t h, uint32_t mips);
void *vglPortTexAlloc(uint32_t size);
void vglPortTexFree(void *p);

#define IDS 16384
#define SMALL 16              /* the side of the largest level that stays */
#define FILE_MAX_ (200 * 1024) /* what is stored of a file, at most */
#define STAGE (384 * 1024)
#define NOT_DRAWN 0xffffffffu
enum { S_IN, S_OUT, S_WANT, S_BAD }; /* bad: the pack no longer gives it, it keeps the small levels */
typedef struct {
    int fd;
    uint32_t off, len, tail;
    uint16_t id, w, h; /* id 0: free */
    uint8_t dxt3, mips, st, gen;
} rec;
static rec *recs; /* made at start in the order of the pack; only the drawing thread changes them */
static uint32_t n_rec, cap_rec;
static uint16_t rec_of[IDS]; /* + 1 */
static uint8_t used[IDS / 8];
volatile int texswap_out;
static int on = -1;
static struct { int fd; uint32_t off, len, tail; } src = { -1, 0, 0, 0 };

/* requests: evict (setup done), all back (mission over) */
static volatile int req_scene, req_back;
static uint32_t cur_evict, cur_back, cur_scan;
static int evicting, coming_back;
/* Where the small levels go. vitaGL has no free byte left when this starts, so a few of the largest textures give their
 * place for it: they stay where they are, show the small levels at its end, and once the GPU has let go of the large
 * ones the others' small levels are written over these. All of it is given back when every texture is whole. */
#define CHUNKS 24
static struct { uint8_t *p; uint32_t used, size; } chunk[CHUNKS];
static int n_chunk;
static uint32_t chunk_frame, hold;

/* drawing thread -> reader: record numbers; reader -> drawing thread: finished pictures */
#define WQ 1024
static uint16_t wq[WQ];
static volatile uint32_t wq_put, wq_get;
typedef struct { uint16_t r; uint8_t gen, no; uint32_t at, size; } done_t;
#define DQ 128
static done_t dq[DQ];
static volatile uint32_t dq_put, dq_get;
static uint8_t *stage;
static volatile uint32_t st_put, st_get; /* bytes, running; a picture never wraps */
static SceUID sema = -1;
static uint32_t c_out, c_kb, c_back, c_fail, c_now, c_nomem;

static uint32_t chain(uint32_t w, uint32_t h, uint32_t bpb, uint32_t levels) { /* gpu_get_compressed_mipchain_size */
    uint32_t s = 0;
    for (; levels; levels--) {
        s += ((w + 3) / 4) * ((h + 3) / 4) * bpb;
        w = w > 1 ? w / 2 : 1, h = h > 1 ? h / 2 : 1;
    }
    return s;
}

/* ---- the picture as it lies in the GPU's memory, from the pack ---- */
/* 1: made; 0: no memory or the card did not answer, again later; -1: the pack has something else there */
static int build(uint8_t **file, const rec *r, uint8_t *out, uint32_t size) {
    if (!*file && !(*file = new_warband(FILE_MAX_)))
        return 0;
    if (r->len > FILE_MAX_)
        return -1;
    if (sceIoPread(r->fd, *file, r->len, r->off) != (int)r->len)
        return 0;
    uint32_t h[32];
    memcpy(h, *file, sizeof(h));
    uint32_t bpb = h[21] == 0x31545844 ? 8 : h[21] == 0x33545844 || h[21] == 0x35545844 ? 16 : 0, off = 128, k = 0;
    if (h[0] != 0x20534444 || !bpb || h[7] > 15)
        return -1;
    while (k < h[7] && ((h[4] >> k) > r->w || (h[3] >> k) > r->h)) {
        off += (((h[4] >> k) + 3) / 4) * (((h[3] >> k) + 3) / 4) * bpb;
        k++;
    }
    if ((h[4] >> k) != r->w || (h[3] >> k) != r->h || off < r->tail || off - r->tail + 128 + size > r->len || size != chain(r->w, r->h, bpb, r->mips))
        return -1;
    int kind = bpb == 8 ? MT_DXT1 : r->dxt3 ? MT_DXT3 : MT_DXT5;
    uint8_t *lv = *file + 128 + (off - r->tail); /* the levels lie one behind the other, in the file and in the GPU's memory */
    uint32_t w = r->w, hh = r->h;
    for (uint32_t i = 0; i < r->mips; i++) {
        uint32_t bw = (w + 3) / 4, bh = (hh + 3) / 4, sz = bw * bh * bpb;
        mt_flip_level(lv, (int)w, (int)hh, kind); /* as the engine's loader 0x1d7370 (and dxt3_flip_fix) */
        (bpb == 8 ? SwizzleTexData64Bpp : SwizzleTexData128Bpp)(out, lv, 0, 0, bw, bh, bw, bw < bh ? bw : bh);
        lv += sz, out += sz;
        w = w > 1 ? w / 2 : 1, hh = hh > 1 ? hh / 2 : 1;
    }
    return 1;
}

static int reader(SceSize args, void *argp) {
    static uint8_t *file;
    (void)args;
    (void)argp;
    wd_register("texswap");
    for (;;) {
        sceKernelWaitSema(sema, 1, NULL);
        while (wq_get != wq_put) {
            __sync_synchronize();
            uint16_t ri = wq[wq_get % WQ];
            rec r = recs[ri]; /* a copy: the drawing thread may forget it */
            uint32_t bpb = r.dxt3 & 2 ? 16 : 8;
            uint32_t size = chain(r.w, r.h, bpb, r.mips), at = st_put;
            r.dxt3 &= 1;
            if (r.id && size <= STAGE / 2) {
                if (at % STAGE + size > STAGE)
                    at += STAGE - at % STAGE;
                while (at + size - st_get > STAGE || dq_put - dq_get >= DQ)
                    sceKernelDelayThread(2000);
                int ok = build(&file, &r, stage + at % STAGE, size);
                done_t *d = &dq[dq_put % DQ];
                d->r = ri, d->gen = r.gen, d->at = at, d->size = ok > 0 ? size : 0, d->no = ok < 0;
                st_put = at + size;
                __sync_synchronize();
                dq_put++;
            }
            __sync_synchronize();
            wq_get++;
        }
    }
    return 0;
}
static void ask(uint32_t i);
static int start(void) {
    if (sema >= 0)
        return stage != NULL;
    stage = new_warband(STAGE); /* the engine's operator new: newlib is in pieces in such a scene, the spill is not */
    if (!stage)
        return 0;
    sema = sceKernelCreateSema("texswap", 0, 0, 1, NULL);
    SceUID th = sema >= 0 ? sceKernelCreateThread("texswap", reader, 160, 0x4000, 0, 0, NULL) : -1;
    if (th < 0) {
        free_warband(stage);
        stage = NULL;
        return 0;
    }
    sceKernelStartThread(th, 0, NULL);
    return 1;
}

/* ---- at start: where each texture comes from ---- */
void texswap_source(int fd, uint32_t pack_off, uint32_t stored_len, uint32_t tail_off) {
    src.fd = fd, src.off = pack_off, src.len = stored_len, src.tail = tail_off;
}
static void drop(unsigned id) {
    unsigned i = rec_of[id];
    if (!i)
        return;
    rec *r = &recs[i - 1];
    if (r->st != S_IN) { /* what vitaGL has is a piece of a chunk: not for it to free */
        vglPortTexSet(id, NULL, 0, 0, 0);
        texswap_out--;
    }
    r->id = 0;
    r->gen++;
    r->st = S_IN;
    rec_of[id] = 0;
}
void texswap_forget(unsigned id) {
    if (id < IDS && rec_of[id])
        drop(id);
}
void texswap_upload(unsigned id, int level, unsigned fmt, int w, int h) {
    if (id >= IDS)
        return;
    if (level) {
        if (rec_of[id] && recs[rec_of[id] - 1].st == S_IN && recs[rec_of[id] - 1].mips == level)
            recs[rec_of[id] - 1].mips++;
        return;
    }
    texswap_forget(id);
    if (on < 0)
        on = !port_module_is_native() && !port_flag("notexswap");
    int dxt1 = fmt == 0x83F0 || fmt == 0x83F1, dxt3 = fmt == 0x83F2, dxt5 = fmt == 0x83F3;
    if (!on || src.fd < 0 || src.len > FILE_MAX_ || !(dxt1 || dxt3 || dxt5) || w < 4 || h < 4 || (w & (w - 1)) || (h & (h - 1)) ||
        (w <= 2 * SMALL && h <= 2 * SMALL) || n_rec >= 65000) /* the little ones are not worth it */
        return;
    if (n_rec == cap_rec) {
        uint32_t c = cap_rec ? cap_rec * 2 : 1024;
        rec *n = sema < 0 ? realloc(recs, c * sizeof(rec)) : NULL; /* textures are made at start, before the reader reads them */
        if (!n)
            return;
        recs = n, cap_rec = c;
    }
    recs[n_rec] = (rec){ src.fd, src.off, src.len, src.tail, (uint16_t)id, (uint16_t)w, (uint16_t)h, (uint8_t)((dxt1 ? 0 : 2) | dxt3), 1, S_IN, 0 };
    rec_of[id] = (uint16_t)++n_rec;
    src.fd = -1; /* one texture for each file */
}

/* ---- the scene ---- */
static void mark_mesh(const uint8_t *mesh) {
    const uint8_t *mat = mesh ? *(const uint8_t *const *)(mesh + 0x134) : NULL;
    if (!mat)
        return;
    for (int o = 0x150; o <= 0x160; o += 4) {
        const uint8_t *t = *(const uint8_t *const *)(mat + o);
        if (!t)
            continue;
        const uint32_t *v = *(const uint32_t *const *)(t + 0xcc); /* its pictures (rglTexture::init_Imp), +0xb0 how many */
        for (int n = *(const int *)(t + 0xb0); v && n > 0 && n <= 256; n--, v++)
            if (*v < IDS)
                used[*v >> 3] |= (uint8_t)(1u << (*v & 7));
    }
}
void texswap_scene(const uint8_t *scene) {
    if (on <= 0 || !scene || !n_rec || req_scene)
        return;
    uint32_t t0 = sceKernelGetProcessTimeLow(), meshes = 0;
    memset(used, 0, sizeof(used));
    for (uint8_t *const *it = *(uint8_t *const *const *)(scene + 0x90), *const *end = *(uint8_t *const *const *)(scene + 0x94); it && it < end; it++) {
        const uint8_t *e = *it;
        if (!e)
            continue;
        for (uint8_t *const *m = *(uint8_t *const *const *)(e + 0xf4), *const *me = *(uint8_t *const *const *)(e + 0xf8); m && m < me; m++)
            for (int k = 0; *m && k < *(const int *)(*m + 0x70) && k < 5; k++)
                for (uint8_t *const *b = *(uint8_t *const *const *)(*m + 0x34 + 12 * k), *const *be = *(uint8_t *const *const *)(*m + 0x38 + 12 * k); b && b < be; b++)
                    mark_mesh(*b), meshes++;
        for (uint8_t *const *b = *(uint8_t *const *const *)(e + 0x100), *const *be = *(uint8_t *const *const *)(e + 0x104); b && b < be; b++)
            mark_mesh(*b), meshes++;
    }
    uint32_t n = 0;
    for (unsigned i = 0; i < sizeof(used); i++)
        n += (uint32_t)__builtin_popcount(used[i]);
    sceClibPrintf("[texswap] the scene's %u meshes name %u textures of %u from the pack, %u us\n", (unsigned)meshes, (unsigned)n,
                  (unsigned)n_rec, (unsigned)(sceKernelGetProcessTimeLow() - t0));
    if (!meshes || !n)
        return;
    __sync_synchronize();
    req_scene = 1;
}
void texswap_left(void) { req_back = 1; }

/* ---- drawing thread ---- */
static void ask(uint32_t i) {
    if (recs[i].st != S_OUT || wq_put - wq_get >= WQ - 1 || (int32_t)(vgl_framecount - hold) < 0)
        return;
    recs[i].st = S_WANT;
    wq[wq_put % WQ] = (uint16_t)i;
    __sync_synchronize();
    wq_put++;
    sceKernelSignalSema(sema, 1);
}
static int put_whole(uint32_t i, const uint8_t *pic, uint32_t size) {
    rec *r = &recs[i];
    void *mem = vglPortTexAlloc(size);
    if (!mem) {
        c_nomem++;
        return 0;
    }
    memcpy(mem, pic, size);
    vglPortTexSet(r->id, mem, r->w, r->h, r->mips); /* the small levels lie in a chunk */
    r->st = S_IN;
    texswap_out--;
    c_back++;
    return 1;
}
/* may it go? *k: the first level that stays, *at: where it begins, *left: the bytes from there */
static uint8_t *goes(const rec *r, uint32_t *k, uint32_t *at, uint32_t *left) {
    void *data;
    uint32_t w, h, mips, bpb, last;
    if (!r->id || r->st != S_IN || (used[r->id >> 3] >> (r->id & 7) & 1) || !vglPortTexGet(r->id, &data, &w, &h, &mips, &bpb, &last) ||
        w != r->w || h != r->h || mips != r->mips || bpb != (r->dxt3 & 2 ? 16u : 8u) || (last != NOT_DRAWN && vgl_framecount - last < 3))
        return NULL;
    for (*k = 0; *k < mips && ((w >> *k) > SMALL || (h >> *k) > SMALL); ++*k)
        ;
    if (!*k || *k >= mips)
        return NULL;
    *at = chain(w, h, bpb, *k);
    *left = chain(w, h, bpb, mips) - *at;
    return data;
}
static void *shrink(rec *r, uint8_t *to, uint32_t k) {
    void *old = vglPortTexSet(r->id, to, r->w >> k ? r->w >> k : 1, r->h >> k ? r->h >> k : 1, r->mips - k);
    r->st = S_OUT;
    texswap_out++;
    c_out++;
    return old;
}
/* the places for the small levels: the fewest of the largest textures, beside those still in use. 0: nothing to win */
static int make_chunks(void) {
    uint32_t need = 0, best[CHUNKS], size[CHUNKS], n = 0, k, at, left, sum = 0, all = 0;
    for (uint32_t i = 0; i < n_rec; i++) {
        if (!goes(&recs[i], &k, &at, &left))
            continue;
        need += (left + 63) & ~63u;
        all += at;
        if (n == CHUNKS && size[n - 1] >= at)
            continue;
        uint32_t j = n < CHUNKS ? n++ : CHUNKS - 1;
        for (; j > 0 && size[j - 1] < at; j--)
            size[j] = size[j - 1], best[j] = best[j - 1];
        size[j] = at, best[j] = i;
    }
    if (all < 2u << 20)
        return 0;
    int had = n_chunk;
    for (uint32_t j = 0; j < n && sum < need && n_chunk < CHUNKS; j++) {
        uint8_t *d = goes(&recs[best[j]], &k, &at, &left);
        if (!d)
            continue;
        shrink(&recs[best[j]], d + at, k);
        chunk[n_chunk].p = d, chunk[n_chunk].used = 0, chunk[n_chunk].size = at;
        n_chunk++;
        sum += at;
    }
    chunk_frame = vgl_framecount;
    return n_chunk - had;
}
static int evict(uint32_t i) { /* 0: no place left for small levels */
    uint32_t k, at, left;
    uint8_t *d = goes(&recs[i], &k, &at, &left);
    if (!d)
        return 1;
    int c = 0;
    while (c < n_chunk && chunk[c].used + left > chunk[c].size)
        c++;
    if (c == n_chunk)
        return 0;
    uint8_t *to = chunk[c].p + chunk[c].used;
    memcpy(to, d + at, left);
    vglPortTexFree(shrink(&recs[i], to, k));
    chunk[c].used += (left + 63) & ~63u;
    c_kb += at >> 10;
    return 1;
}
void texswap_frame(void) {
    if (on <= 0 || (!req_scene && !req_back && !evicting && !texswap_out && !n_chunk))
        return;
    if (!gl_mt_is_owner())
        return;
    uint32_t t0 = sceKernelGetProcessTimeLow();
    /* what the reader has finished */
    while (dq_get != dq_put && sceKernelGetProcessTimeLow() - t0 < 3000) {
        __sync_synchronize();
        const done_t *d = &dq[dq_get % DQ];
        rec *r = &recs[d->r];
        if (r->id && r->gen == d->gen && r->st == S_WANT && !(d->size && put_whole(d->r, stage + d->at % STAGE, d->size))) {
            r->st = d->no ? S_BAD : S_OUT;
            hold = vgl_framecount + 30; /* no memory for it now: the card is not read again at once */
            c_fail += !d->size;
        }
        st_get = d->at + d->size > st_get ? d->at + d->size : st_get;
        __sync_synchronize();
        dq_get++;
    }
    if (wq_get == wq_put) { /* the reader rests: what it still had to say is in dq */
        __sync_synchronize();
        if (dq_get == dq_put)
            st_get = st_put; /* a picture that failed leaves no gap */
    }
    if (req_back) {
        req_back = 0;
        evicting = 0;
        coming_back = 1;
        cur_back = 0;
        for (uint32_t i = 0; i < n_rec; i++) /* one more try */
            if (recs[i].st == S_BAD)
                recs[i].st = S_OUT;
    }
    if (req_scene) {
        req_scene = 0;
        coming_back = 0;
        int ready = start();
        if (!ready)
            sceClibPrintf("[texswap] not started: no memory for the pictures on their way\n");
        if (ready) { /* right after another scene some may still be out: they stay so, but for those this one names */
            evicting = make_chunks() != 0;
            cur_evict = 0;
            if (!evicting)
                sceClibPrintf("[texswap] nothing more to win here, %d are out\n", texswap_out);
            for (uint32_t i = 0; texswap_out && i < n_rec; i++)
                if (recs[i].id && (used[recs[i].id >> 3] >> (recs[i].id & 7) & 1))
                    ask(i);
        }
    }
    /* six frames on, the GPU no longer reads the large levels whose place is taken */
    for (; evicting && vgl_framecount - chunk_frame >= 6 && sceKernelGetProcessTimeLow() - t0 < 4000; cur_evict++)
        if (cur_evict >= n_rec || !evict(cur_evict)) {
            evicting = 0;
            sceClibPrintf("[texswap] %d textures left their large levels: %u KB given back, the small ones in the place of %d\n", texswap_out,
                          (unsigned)c_kb, n_chunk);
            break;
        }
    /* drawn with its small levels: the whole one, please */
    for (uint32_t n = n_rec < 800 ? n_rec : 800; n && texswap_out; n--) {
        if (++cur_scan >= n_rec)
            cur_scan = 0;
        if (recs[cur_scan].id && recs[cur_scan].st == S_OUT && vglPortTexLast(recs[cur_scan].id) != NOT_DRAWN)
            ask(cur_scan);
    }
    for (int n = 0; coming_back && n < 64 && wq_put - wq_get < 96; n++, cur_back++) {
        if (cur_back >= n_rec) {
            coming_back = texswap_out != 0 && c_nomem < 4000;
            cur_back = 0;
            break;
        }
        ask(cur_back);
    }
    if (!texswap_out && n_chunk && !evicting) {
        while (n_chunk)
            vglPortTexFree(chunk[--n_chunk].p);
        coming_back = 0;
        sceClibPrintf("[texswap] all textures are whole again: %u back, %u at once, %u without memory, %u failed\n", (unsigned)c_back,
                      (unsigned)c_now, (unsigned)c_nomem, (unsigned)c_fail);
        c_out = c_kb = c_back = c_now = c_nomem = c_fail = 0;
    }
}
void texswap_now(unsigned id) {
    static uint8_t *file;
    static uint32_t now_hold;
    unsigned i = id < IDS ? rec_of[id] : 0;
    if (!i || recs[i - 1].st == S_IN || (int32_t)(vgl_framecount - now_hold) < 0)
        return;
    rec r = recs[i - 1];
    uint32_t size = chain(r.w, r.h, r.dxt3 & 2 ? 16 : 8, r.mips);
    uint8_t *b = new_warband(size);
    r.dxt3 &= 1;
    if (b && build(&file, &r, b, size) > 0 && put_whole(i - 1, b, size)) {
        recs[i - 1].gen++; /* what the reader may still bring is dropped */
        c_now++;
    } else
        now_hold = vgl_framecount + 30;
    if (b)
        free_warband(b);
}

#ifndef WARBAND_RELEASE
/* ux0:data/warband/texchk: every texture as build() makes it against what the GPU has; drawing thread, some a frame */
void texswap_check_frame(void) {
    static int st = -1;
    static uint32_t i, same, diff, bad;
    static uint8_t *file;
    if (st < 0)
        st = port_flag("texchk");
    extern volatile int port_boot_done; /* bootload.c */
    if (!st || !port_boot_done || texswap_out || evicting || !gl_mt_is_owner())
        return;
    for (int n = 0; n < 4 && i < n_rec; i++) {
        rec r = recs[i];
        void *data;
        uint32_t w, h, mips, bpb, last;
        if (!r.id || !vglPortTexGet(r.id, &data, &w, &h, &mips, &bpb, &last))
            continue;
        n++;
        uint32_t size = chain(w, h, bpb, mips);
        uint8_t *b = new_warband(size);
        r.dxt3 &= 1;
        int ok = w == r.w && h == r.h && mips == r.mips && b && build(&file, &r, b, size) > 0;
        if (!ok)
            bad++;
        else if (memcmp(b, data, size))
            diff++;
        else
            same++;
        if ((!ok && bad <= 8) || (ok && diff && diff <= 8 && memcmp(b, data, size)))
            sceClibPrintf("[texswap] check: texture %u (%ux%u, %u levels, %s): %s\n", (unsigned)r.id, (unsigned)w, (unsigned)h, (unsigned)mips,
                          bpb == 8 ? "DXT1" : r.dxt3 ? "DXT3" : "DXT5", ok ? "DIFFERENT" : "not built");
        if (b)
            free_warband(b);
    }
    if (i >= n_rec) {
        st = 0;
        sceClibPrintf("[texswap] check: %u of %u textures the same, %u different, %u not built\n", (unsigned)same, (unsigned)n_rec, (unsigned)diff,
                      (unsigned)bad);
    }
}
#endif
