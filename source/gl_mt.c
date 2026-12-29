#include "texswap.h"
#include "gl_mt.h"
#include "devflag.h" /* release build: switch files */
#include "portlock.h"
#include <so_util/so_util.h>
#include <psp2/gxm.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/clib.h>
#include <psp2/io/stat.h>
#include <string.h>
#include <stdint.h>

#define MAX_THREADS 16
#define MAX_UNITS 16

enum { F_ARRAY = 1, F_ELEM = 2, F_ACTIVE = 4, F_PROGRAM = 8, F_FBO = 16, F_RBO = 32 };

typedef struct {
    SceUID tid;
    unsigned set;          // F_* fields this thread has bound itself
    unsigned tex_set;      // bit u: tex2d[u] set, bit 16+u: texcube[u] set
    GLuint array, elem, program, fbo, rbo;
    GLenum active;
    GLuint tex2d[MAX_UNITS], texcube[MAX_UNITS];
} gl_state;

static SceKernelLwMutexWork gl_mtx;
static gl_state threads[MAX_THREADS];
static int nthreads;
static gl_state cur;       // what vitaGL actually has bound
static SceUID last_tid = -1;
static gl_state *me;       // state of the thread holding the lock

volatile int gl_mt_fast_mode;
volatile uintptr_t gl_mt_owner_key;
#ifndef WARBAND_RELEASE
glt_cat_t glt[GLT_N];
#endif

/* Buffers of meshes destroyed on the game thread (~rglMesh). Each id belongs only to
 * that dead mesh (fill_buffers is the only creator; copies never hold ids), so the
 * engine just leaks them on Android. Here they are deleted on the owner thread one
 * frame after the swap that followed the drop: never while a frame may still bind them. */
#define PEND_MAX 16384
static SceKernelLwMutexWork pend_mtx;
static GLuint pend[PEND_MAX];   /* any thread, under pend_mtx */
static GLuint ripe[PEND_MAX];   /* owner thread only */
static unsigned npend, nripe, pend_overflow, drained_ids;

void gl_mt_init(void) {
    sceKernelCreateLwMutex(&gl_mtx, "gl_mt", 2, 0, NULL); // recursive
    sceKernelCreateLwMutex(&pend_mtx, "gl_pend", 0, 0, NULL);
    plk[PLK_GL].work = &gl_mtx;
    plk[PLK_PEND].work = &pend_mtx;
    memset(&cur, 0, sizeof(cur));
    cur.active = GL_TEXTURE0;
}

static gl_state *state_for(SceUID tid) {
    for (int i = 0; i < nthreads; i++)
        if (threads[i].tid == tid)
            return &threads[i];
    if (nthreads == MAX_THREADS) {
        sceClibPrintf("[gl_mt] too many GL threads, sharing slot 0\n");
        return &threads[0];
    }
    gl_state *s = &threads[nthreads++];
    memset(s, 0, sizeof(*s));
    s->tid = tid;
    s->active = GL_TEXTURE0;
    sceClibPrintf("[gl_mt] new GL thread 0x%08X (%d)\n", tid, nthreads);
    return s;
}

static void apply(gl_state *s) {
    if ((s->set & F_ARRAY) && s->array != cur.array) { glBindBuffer(GL_ARRAY_BUFFER, s->array); cur.array = s->array; }
    if ((s->set & F_ELEM) && s->elem != cur.elem) { glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s->elem); cur.elem = s->elem; }
    for (int u = 0; u < MAX_UNITS; u++) {
        int need2d = (s->tex_set & (1u << u)) && s->tex2d[u] != cur.tex2d[u];
        int needcube = (s->tex_set & (1u << (16 + u))) && s->texcube[u] != cur.texcube[u];
        if (!need2d && !needcube)
            continue;
        if (cur.active != GL_TEXTURE0 + u) { glActiveTexture(GL_TEXTURE0 + u); cur.active = GL_TEXTURE0 + u; }
        if (need2d) { glBindTexture(GL_TEXTURE_2D, s->tex2d[u]); cur.tex2d[u] = s->tex2d[u]; }
        if (needcube) { glBindTexture(GL_TEXTURE_CUBE_MAP, s->texcube[u]); cur.texcube[u] = s->texcube[u]; }
    }
    GLenum want_active = (s->set & F_ACTIVE) ? s->active : GL_TEXTURE0;
    if (cur.active != want_active) { glActiveTexture(want_active); cur.active = want_active; }
    if ((s->set & F_PROGRAM) && s->program != cur.program) { glUseProgram(s->program); cur.program = s->program; }
    if ((s->set & F_FBO) && s->fbo != cur.fbo) { glBindFramebuffer(GL_FRAMEBUFFER, s->fbo); cur.fbo = s->fbo; }
    if ((s->set & F_RBO) && s->rbo != cur.rbo) { glBindRenderbuffer(GL_RENDERBUFFER, s->rbo); cur.rbo = s->rbo; }
}

static volatile SceUID gl_owner = -1;
static unsigned dropped, owner_buf_deletes, owner_buf_gens, dropped_buf_ids;
#ifndef WARBAND_RELEASE
static unsigned slow_calls; /* owner/pre-owner calls that took the lock (since the last [glt] line) */
#endif


void gl_mt_count_gen(GLsizei n) { owner_buf_gens += n; }

void menutex_forget(GLuint id); /* menutex.c */

/* memgov.c: GL deletes from any other thread are dropped (gl_mt_enter_slow) */
int gl_mt_is_owner(void) { return gl_owner >= 0 && gl_owner == sceKernelGetThreadId(); }

void gl_mt_claim(void) {
    SceUID tid = sceKernelGetThreadId();
    if (gl_owner != tid) {
        if (gl_mt_fast_mode) {
            /* never seen: the fast path assumes one owner for the rest of the run */
            gl_mt_fast_mode = 0;
            __sync_synchronize();
            sceClibPrintf("[gl_mt] owner changed with the fast path on: fast path off\n");
        }
        sceClibPrintf("[gl_mt] GL owner 0x%08X (was 0x%08X)\n", tid, gl_owner);
        gl_owner = tid;
    }
}

/* first drop of each function is logged, then every 1000th drop */
#define DROP_NAMES 64
static const char *drop_seen[DROP_NAMES];

int gl_mt_enter_slow(const char *fn) {
    SceUID tid = sceKernelGetThreadId();
    if (gl_owner >= 0 && tid != gl_owner) {
        int known = 0;
        for (int i = 0; i < DROP_NAMES && drop_seen[i]; i++)
            if (drop_seen[i] == fn) { known = 1; break; }
        if (!known) {
            for (int i = 0; i < DROP_NAMES; i++)
                if (!drop_seen[i]) { drop_seen[i] = fn; break; }
        }
        dropped++;
        if (!known || dropped % 1000 == 0)
            sceClibPrintf("[gl_mt] drop %s from 0x%08X (owner 0x%08X, %u dropped, owner gen %u / deleted %u buffers, dropped live ids %u)\n", fn, tid, gl_owner, dropped, owner_buf_gens, owner_buf_deletes, dropped_buf_ids);
        return 0;
    }
    plk_lock(&gl_mtx, PLK_GL);
#ifndef WARBAND_RELEASE
    slow_calls++;
#endif
    if (tid != last_tid) {
        me = state_for(tid);
        apply(me);
        last_tid = tid;
    }
    return 1;
}

void gl_mt_leave_slow(void) {
    plk_unlock(&gl_mtx, PLK_GL);
}

/* Wrapper skeleton: fast_ is 1 on the owner once the fast path is on (no lock).
 * MT_SKIP_IF drops a call that would not change vitaGL state; only on the fast path,
 * because the caches are reset when it starts and only kept right from then on. */
#define MT_BEGIN() \
    const int fast_ = gl_mt_fast(); \
    if (!fast_ && !gl_mt_enter_slow(__func__)) \
        return
#define MT_END() \
    if (!fast_) \
        gl_mt_leave_slow()
static int filters_on; /* off with ux0:data/warband/noglfilter (A/B on the device) */
#define MT_SKIP_IF(cond, cat) \
    if (fast_ && filters_on && (cond)) { \
        GLT_SKIP(cat); \
        return; \
    }

static int unit_of(GLenum active) {
    int u = (int)active - GL_TEXTURE0;
    return (u >= 0 && u < MAX_UNITS) ? u : 0;
}

/* ---- filter caches ---------------------------------------------------------------- */

/* GL caps the engine toggles per draw. -1 = unknown. */
static int8_t cap_state[4];
static int cap_slot(GLenum cap) {
    switch (cap) {
    case GL_BLEND: return 0;
    case GL_DEPTH_TEST: return 1;
    case GL_CULL_FACE: return 2;
    case GL_STENCIL_TEST: return 3;
    default: return -1; /* scissor and the rest: passed through */
    }
}
#define UNKNOWN 0xFFFFFFFFu
static uint32_t sh_blend_sf, sh_blend_df, sh_blend_eq, sh_depth_func, sh_depth_mask, sh_cull;

/* glEnableVertexAttribArray: the engine never disables an attribute. */
static uint32_t va_enabled;

/* glVertexAttribPointer: last arguments per index (and the GL_ARRAY_BUFFER they were taken with). */
#define VA_MAX 16
typedef struct {
    GLuint buf;
    const void *ptr;
    GLint size;
    GLenum type;
    GLsizei stride;
    GLboolean norm;
} va_cache_t;
static va_cache_t vac[VA_MAX];
static uint32_t va_known;

/* Texture parameters per texture id (GL keeps them on the texture). Direct mapped;
 * vitaGL ids are small slot indices. 0 = unknown. */
#define TPC_N 1024
typedef struct {
    GLuint id;
    uint16_t v[4]; /* MAG, MIN, WRAP_S, WRAP_T (GL_TEXTURE_MAG_FILTER 0x2800 .. WRAP_T 0x2803) */
} tpc_t;
static tpc_t tpc[TPC_N];

void gl_mt_tex_forget(GLuint id) {
    tpc_t *e = &tpc[id & (TPC_N - 1)];
    if (e->id == id)
        e->id = 0;
}

static GLuint bound_tex(GLenum target) {
    int u = unit_of(cur.active);
    if (target == GL_TEXTURE_2D) return cur.tex2d[u];
    if (target == GL_TEXTURE_CUBE_MAP) return cur.texcube[u];
    return 0;
}

void gl_mt_tex_forget_bound(GLenum target) {
    GLuint id = bound_tex(target);
    if (id)
        gl_mt_tex_forget(id);
}

/* texture ids whose vitaGL mip chain already exists (a glGenerateMipmap ran since level 0
 * was last specified). vitaGL reallocs tex->data only while there is no chain (gpu_alloc_mipmaps,
 * count <= 0); later calls only queue downscale transfers into the same block. Owner thread only. */
#define MIPB_N 16384 /* vitaGL TEXTURES_NUM */
static uint32_t mip_bits[MIPB_N / 32];

void gl_mt_mip_forget(GLuint id) {
    if (id < MIPB_N)
        mip_bits[id >> 5] &= ~(1u << (id & 31));
}

void gl_mt_mip_forget_bound(GLenum target) {
    if (target == GL_TEXTURE_2D)
        gl_mt_mip_forget(bound_tex(target));
}

int gl_mt_mip_bound_has(GLenum target) {
    GLuint id = target == GL_TEXTURE_2D ? bound_tex(target) : 0;
    return id && id < MIPB_N && ((mip_bits[id >> 5] >> (id & 31)) & 1);
}

void gl_mt_mip_bound_mark(GLenum target) {
    GLuint id = target == GL_TEXTURE_2D ? bound_tex(target) : 0;
    if (id && id < MIPB_N)
        mip_bits[id >> 5] |= 1u << (id & 31);
}

/* 1: this GL_TEXTURE_2D parameter already has this value (skip); 0: record it and call. */
static int tpc_same(GLenum target, GLenum pname, GLint param) {
    unsigned k = pname - GL_TEXTURE_MAG_FILTER;
    if (target != GL_TEXTURE_2D || k > 3 || param <= 0 || param > 0xFFFF)
        return 0;
    GLuint id = cur.tex2d[unit_of(cur.active)];
    if (!id)
        return 0;
    tpc_t *e = &tpc[id & (TPC_N - 1)];
    if (e->id != id) {
        memset(e, 0, sizeof(*e));
        e->id = id;
    }
    if (e->v[k] == (uint16_t)param)
        return 1;
    e->v[k] = (uint16_t)param;
    return 0;
}

/* Uniform values. A vitaGL location is the negated address of that program's uniform entry,
 * unique while the program lives: the cache is cleared on glLinkProgram/glDeleteProgram.
 * Up to 4 words in the small table, up to 16 (one mat4, up to four vec4) in the big one;
 * longer arrays (matWorldArray[28]) always go through. Direct mapped, keyed by location
 * and by a tag (setter kind, word count), so a collision only costs a call. */
#define UCS_BITS 11
#define UCB_BITS 9
typedef struct { GLint loc; uint32_t tag; uint32_t v[4]; } ucs_t;
typedef struct { GLint loc; uint32_t tag; uint32_t v[16]; } ucb_t;
static ucs_t ucs[1 << UCS_BITS];
static ucb_t ucb[1 << UCB_BITS];
enum { UK_1I = 1, UK_1F, UK_1IV, UK_4FV, UK_M4, UK_M4T };

static void cu_forget(void);
static void uc_forget(void) {
    memset(ucs, 0, sizeof(ucs));
    memset(ucb, 0, sizeof(ucb));
}
void gl_mt_uniforms_forget(void) {
    cu_forget();
    uc_forget();
}

static inline unsigned uc_hash(GLint loc, int bits) {
    return ((uint32_t)loc * 2654435761u) >> (32 - bits);
}

/* 1: same value as last time at this location (skip); 0: recorded, call vitaGL. */
/* n == 0 or n > 16: not cached (no value, or a long array). Every call also drops the entry of
 * this location in the other table: a uniform array written with a different count (vec4 count 1
 * in the small table, count 3 in the big one, count 28 in neither) changes the words the other
 * entry holds, so that entry would skip a call that is needed. */
static inline int uc_same(GLint loc, unsigned kind, const void *val, unsigned n) {
    if (loc == 0 || loc == -1)
        return 0;
    ucs_t *es = &ucs[uc_hash(loc, UCS_BITS)];
    ucb_t *eb = &ucb[uc_hash(loc, UCB_BITS)];
    if (n == 0 || n > 16 || !val) {
        if (es->loc == loc) es->loc = 0;
        if (eb->loc == loc) eb->loc = 0;
        return 0;
    }
    const uint32_t *v = (const uint32_t *)val;
    uint32_t tag = (kind << 8) | n;
    uint32_t *d;
    if (n <= 4) {
        if (eb->loc == loc) eb->loc = 0;
        ucs_t *e = es;
        d = e->v;
        if (e->loc == loc && e->tag == tag) {
            unsigned i = 0;
            while (i < n && d[i] == v[i]) i++;
            if (i == n)
                return 1;
        }
        e->loc = loc;
        e->tag = tag;
    } else {
        if (es->loc == loc) es->loc = 0;
        ucb_t *e = eb;
        d = e->v;
        if (e->loc == loc && e->tag == tag) {
            unsigned i = 0;
            while (i < n && d[i] == v[i]) i++;
            if (i == n)
                return 1;
        }
        e->loc = loc;
        e->tag = tag;
    }
    for (unsigned i = 0; i < n; i++)
        d[i] = v[i];
    return 0;
}

/* Owner thread, before a draw that reaches vitaGL. Returns 1: skip it (gpu_noskin test).
 * fr_draws counts the draws of the frame in every build (gl_mt_skip_empty_swap). */
static uint32_t fr_draws; /* draws since the last swap (gl_mt_skip_empty_swap) */
#ifndef WARBAND_RELEASE
/* ---- GPU load attribution ([gpu] line, perfgpu.c) ---------------------------------- */
/* Shader flags from the GLSL text (glShaderSource), ORed into the program on glAttachShader.
 * vitaGL names are small slot indices; direct mapped with the id as the check. */
#define SHF_SKIN 1    /* vertex shader uses matWorldArray (GPU skinning) */
#define SHF_DISC 2    /* fragment shader has a discard (no hidden surface removal for it) */
#define PFT_N 1024
static struct { GLuint id; uint8_t f; const char *name; } shf[PFT_N], pgf[PFT_N];
static uint8_t cur_pf;                  /* flags of the bound program */
static int gpu_noskin, gpu_fragtest;    /* one-run tests: ux0:data/warband/gpu_noskin, gpu_fragtest */
static uint32_t st_tri, st_tri_skin, st_tri_disc, st_tri_blend, st_tri_fbo;
static uint32_t st_draws, st_draws_skin, st_draws_disc, st_draws_blend, st_fbo_binds, st_skipped_test;

static int text_has(const char *p, int len, const char *w) {
    int wl = (int)strlen(w);
    for (int i = 0; i + wl <= len; i++)
        if (p[i] == w[0] && !memcmp(p + i, w, wl))
            return 1;
    return 0;
}

void gl_mt_note_shader_source(GLuint sh, GLsizei count, const GLchar *const *str, const GLint *len) {
    uint8_t f = 0;
    for (int i = 0; str && i < count; i++) {
        if (!str[i])
            continue;
        int l = (len && len[i] >= 0) ? len[i] : (int)strlen(str[i]);
        if (text_has(str[i], l, "matWorldArray"))
            f |= SHF_SKIN;
        if (text_has(str[i], l, "discard"))
            f |= SHF_DISC;
    }
    shf[sh & (PFT_N - 1)].id = sh;
    shf[sh & (PFT_N - 1)].f = f;
    const char *glslpack_name_of(const char *text);
    const char *nm = str && count > 0 ? glslpack_name_of(str[count - 1]) : NULL;
    shf[sh & (PFT_N - 1)].name = nm && nm[0] == 'f' ? nm : NULL;
}

void gl_mt_note_program(GLuint prog) { /* glCreateProgram */
    pgf[prog & (PFT_N - 1)].id = prog;
    pgf[prog & (PFT_N - 1)].f = 0;
}

void gl_mt_note_attach(GLuint prog, GLuint sh) {
    uint8_t f = shf[sh & (PFT_N - 1)].id == sh ? shf[sh & (PFT_N - 1)].f : 0;
    if (pgf[prog & (PFT_N - 1)].id != prog) {
        pgf[prog & (PFT_N - 1)].id = prog;
        pgf[prog & (PFT_N - 1)].f = 0;
    }
    pgf[prog & (PFT_N - 1)].f |= f;
    if (shf[sh & (PFT_N - 1)].id == sh && shf[sh & (PFT_N - 1)].name)
        pgf[prog & (PFT_N - 1)].name = shf[sh & (PFT_N - 1)].name;
}

static inline uint8_t prog_flags(GLuint prog) {
    return pgf[prog & (PFT_N - 1)].id == prog ? pgf[prog & (PFT_N - 1)].f : 0;
}

/* ux0:data/warband/gpu_cycle (looked for every 256 frames): stand still and read what the frame time is without the
 * pixels, without the draws of one kind, and without each of the busiest pixel programs in turn. */
#define GCY_TOP 14
static int gcy_on, gcy_m; /* 0 all, 1 no pixels, 2 no discard, 3 no blend, 4 no skin, 5.. without gcy_top[m - 5] */
static struct { uint32_t tri, draws; } gcy_c[PFT_N][2];
static uint16_t gcy_top[GCY_TOP];
static int gcy_ntop, gcy_count;
static GLuint cur_pf_id;
static void gcy_pick(void) {
    gcy_ntop = 0;
    for (int k = 0; k < GCY_TOP; k++) {
        uint32_t best = 0;
        int at = -1;
        for (int i = 0; i < PFT_N * 2; i++) {
            uint32_t v = gcy_c[i >> 1][i & 1].tri + 100 * gcy_c[i >> 1][i & 1].draws;
            int used = 0;
            for (int j = 0; j < gcy_ntop; j++)
                used |= gcy_top[j] == i;
            if (!used && v > best)
                best = v, at = i;
        }
        if (at < 0)
            break;
        gcy_top[gcy_ntop++] = (uint16_t)at;
    }
}
static void gcy_frame(void) {
    static const char *const nm[5] = { "all", "no pixels", "no discard", "no blend", "no skin" };
    static uint32_t t0, n, us, fr;
    if (!(fr++ & 255))
        gcy_on = dev_file(DATA_PATH "gpu_cycle");
    if (!gcy_on) {
        gcy_m = 0;
        n = us = 0;
        return;
    }
    uint32_t t = sceKernelGetProcessTimeLow();
    if (n > 8) /* the frames in flight are still the old way */
        us += t - t0;
    t0 = t;
    gcy_count = !gcy_m;
    if (++n < 40)
        return;
    unsigned ms10 = us / 3100;
    if (gcy_m < 5)
        sceClibPrintf("[gcy] %-12s %u.%u ms/frame\n", nm[gcy_m], ms10 / 10, ms10 % 10);
    else {
        int i = gcy_top[gcy_m - 5];
        sceClibPrintf("[gcy] without %u.%u ms/frame: %s%s, %u draws %u triangles a frame\n", ms10 / 10, ms10 % 10,
                      pgf[i >> 1].name ? pgf[i >> 1].name : "?", i & 1 ? " blended" : "",
                      (unsigned)(gcy_c[i >> 1][i & 1].draws / 40), (unsigned)(gcy_c[i >> 1][i & 1].tri / 40));
    }
    if (!gcy_m)
        gcy_pick();
    us = n = 0;
    if (gcy_m == 1)
        glDisable(GL_SCISSOR_TEST);
    if (++gcy_m >= 5 + gcy_ntop) {
        gcy_m = 0;
        sceClibMemset(gcy_c, 0, sizeof(gcy_c));
    }
}
static inline int gcy_skip(uint32_t t) {
    int d = (cur_pf & SHF_DISC) != 0, b = cap_state[0] == 1, i = cur_pf_id & (PFT_N - 1);
    if (gcy_count) {
        gcy_c[i][b].tri += t;
        gcy_c[i][b].draws++;
    }
    return !gcy_m ? 0 : gcy_m == 2 ? d : gcy_m == 3 ? b : gcy_m == 4 ? cur_pf & SHF_SKIN : gcy_m >= 5 ? gcy_top[gcy_m - 5] == i * 2 + b : 0;
}
static inline int draw_stats(GLenum mode, GLsizei count) {
    uint32_t t = mode == GL_TRIANGLES ? (uint32_t)count / 3 :
                 (mode == GL_TRIANGLE_STRIP || mode == GL_TRIANGLE_FAN) && count > 2 ? (uint32_t)count - 2 : 0;
    if (!fr_draws)
        gcy_frame();
    st_draws++;
    fr_draws++;
    if (gcy_on && gcy_skip(t))
        return 1;
    st_tri += t;
    if (cur_pf & SHF_SKIN) {
        st_draws_skin++;
        st_tri_skin += t;
        if (gpu_noskin) {
            st_skipped_test++;
            return 1;
        }
    }
    if (cur_pf & SHF_DISC) {
        st_draws_disc++;
        st_tri_disc += t;
    }
    if (cap_state[0] == 1) {
        st_draws_blend++;
        st_tri_blend += t;
    }
    if (cur.fbo)
        st_tri_fbo += t;
    if (gpu_fragtest || gcy_m == 1) { /* fragment work ~0, vertex and tiling unchanged */
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, 0, 64, 64);
    }
    return 0;
}

typedef struct {
    uint32_t tri, tri_skin, tri_disc, tri_blend, tri_fbo;
    uint32_t draws, draws_skin, draws_disc, draws_blend, fbo_binds, skipped_test;
    int noskin, fragtest;
} gl_mt_tri_stats_t;
/* perfgpu.c, GL owner thread (perfthr_tick): totals since the last call */
void gl_mt_take_tri_stats(gl_mt_tri_stats_t *o) {
    o->tri = st_tri, o->tri_skin = st_tri_skin, o->tri_disc = st_tri_disc, o->tri_blend = st_tri_blend;
    o->tri_fbo = st_tri_fbo, o->draws = st_draws, o->draws_skin = st_draws_skin, o->draws_disc = st_draws_disc;
    o->draws_blend = st_draws_blend, o->fbo_binds = st_fbo_binds, o->skipped_test = st_skipped_test;
    o->noskin = gpu_noskin, o->fragtest = gpu_fragtest;
    st_tri = st_tri_skin = st_tri_disc = st_tri_blend = st_tri_fbo = 0;
    st_draws = st_draws_skin = st_draws_disc = st_draws_blend = st_fbo_binds = st_skipped_test = 0;
}
#else
/* release: no [gpu] line (perfgpu.c is not built): only the frame's draw count is kept */
static inline int draw_stats(GLenum mode, GLsizei count) {
    (void)mode;
    (void)count;
    fr_draws++;
    return 0;
}
#endif

static void filters_reset(void) {
    memset(cap_state, -1, sizeof(cap_state));
    sh_blend_sf = sh_blend_df = sh_blend_eq = sh_depth_func = sh_depth_mask = sh_cull = UNKNOWN;
    va_enabled = 0;
    va_known = 0;
    memset(tpc, 0, sizeof(tpc));
    gl_mt_uniforms_forget();
}

/* ---- bindings ------------------------------------------------------------------- */

void glActiveTexture_mt(GLenum texture) {
    MT_BEGIN();
    MT_SKIP_IF(cur.active == texture, GLT_STATE);
    GLT_CALL(GLT_STATE, GLT_MASK_STATE, glActiveTexture(texture));
    cur.active = me->active = texture;
    me->set |= F_ACTIVE;
    MT_END();
}

#ifndef WARBAND_RELEASE
static void bid_bind(uint32_t id, uintptr_t from);
#endif
void glBindBuffer_mt(GLenum target, GLuint buffer) {
#ifndef WARBAND_RELEASE
    const uintptr_t from = (uintptr_t)__builtin_return_address(0);
#endif
    MT_BEGIN();
    if (target == GL_ARRAY_BUFFER) {
        MT_SKIP_IF(cur.array == buffer, GLT_STATE);
    } else if (target == GL_ELEMENT_ARRAY_BUFFER) {
        MT_SKIP_IF(cur.elem == buffer, GLT_STATE);
    }
#ifndef WARBAND_RELEASE
    bid_bind(buffer, from);
#endif
    GLT_CALL(GLT_STATE, GLT_MASK_STATE, glBindBuffer(target, buffer));
    if (target == GL_ARRAY_BUFFER) { cur.array = me->array = buffer; me->set |= F_ARRAY; }
    else if (target == GL_ELEMENT_ARRAY_BUFFER) { cur.elem = me->elem = buffer; me->set |= F_ELEM; }
    MT_END();
}

void glBindTexture_mt(GLenum target, GLuint texture) {
    MT_BEGIN();
    int u = unit_of(cur.active);
    if (target == GL_TEXTURE_2D) {
        MT_SKIP_IF(cur.tex2d[u] == texture, GLT_STATE);
    } else if (target == GL_TEXTURE_CUBE_MAP) {
        MT_SKIP_IF(cur.texcube[u] == texture, GLT_STATE);
    }
    GLT_CALL(GLT_STATE, GLT_MASK_STATE, glBindTexture(target, texture));
    if (target == GL_TEXTURE_2D) { cur.tex2d[u] = me->tex2d[u] = texture; me->tex_set |= 1u << u; }
    else if (target == GL_TEXTURE_CUBE_MAP) { cur.texcube[u] = me->texcube[u] = texture; me->tex_set |= 1u << (16 + u); }
    MT_END();
}

void glUseProgram_mt(GLuint program) {
    MT_BEGIN();
    MT_SKIP_IF(cur.program == program, GLT_STATE);
    GLT_CALL(GLT_STATE, GLT_MASK_STATE, glUseProgram(program));
    cur.program = me->program = program;
#ifndef WARBAND_RELEASE
    cur_pf = prog_flags(program);
    cur_pf_id = program;
#endif
    me->set |= F_PROGRAM;
    MT_END();
}

void glBindFramebuffer_mt(GLenum target, GLuint fb) {
    MT_BEGIN();
    GLT_CALL(GLT_MISC, GLT_MASK_MISC, glBindFramebuffer(target, fb));
#ifndef WARBAND_RELEASE
    st_fbo_binds++;
#endif
    if (target == GL_FRAMEBUFFER) { cur.fbo = me->fbo = fb; me->set |= F_FBO; }
    MT_END();
}

/* ---- viewport clipping on the display ---------------------------------------------
 * On a GL driver nothing drawn outside the viewport reaches the screen. GXM only discards
 * pixels outside the region clip, which vitaGL sets from the scissor alone, so a smaller
 * viewport does not clip: scrolled lists (Notes, Game Log, Locations) drew over the panel
 * edges and the tab bar. The engine never uses the scissor (set_scissor_rect has no
 * caller), so on the display a smaller viewport now also sets the scissor to it. glClear
 * ignores the viewport on GL, so it clears with the scissor off. Off: noviewclip. */
static int vp_clip, vp_clip_off = -1;
void glEnable_mt(GLenum cap);
void glDisable_mt(GLenum cap);
void glViewport_mt(GLint x, GLint y, GLsizei w, GLsizei h);
void glScissor_mt(GLint x, GLint y, GLsizei w, GLsizei h);
void glClear_mt(GLbitfield mask);
void glBindFramebuffer_clip(GLenum target, GLuint fb) {
    if (vp_clip && target == GL_FRAMEBUFFER && fb) {
        glDisable_mt(GL_SCISSOR_TEST);
        vp_clip = 0;
    }
    glBindFramebuffer_mt(target, fb);
}
void glViewport_clip(GLint x, GLint y, GLsizei w, GLsizei h) {
    glViewport_mt(x, y, w, h);
    if (vp_clip_off < 0) {
        int port_flag(const char *name); /* bootcuts.c */
        vp_clip_off = port_flag("noviewclip");
    }
    int want = !vp_clip_off && !cur.fbo && (x > 0 || y > 0 || w < 960 || h < 544);
    if (want) {
        glScissor_mt(x, y, w, h);
        if (!vp_clip)
            glEnable_mt(GL_SCISSOR_TEST);
    } else if (vp_clip)
        glDisable_mt(GL_SCISSOR_TEST);
    vp_clip = want;
}
void glClear_clip(GLbitfield mask) {
    if (vp_clip)
        glDisable_mt(GL_SCISSOR_TEST);
    glClear_mt(mask);
    if (vp_clip)
        glEnable_mt(GL_SCISSOR_TEST);
}

void glBindRenderbuffer_mt(GLenum target, GLuint rb) {
    MT_BEGIN();
    GLT_CALL(GLT_MISC, GLT_MASK_MISC, glBindRenderbuffer(target, rb));
    cur.rbo = me->rbo = rb;
    me->set |= F_RBO;
    MT_END();
}

// vitaGL frees objects at once, so no thread may keep a deleted name bound.
#define FORGET(field, id) do { \
        for (int t = 0; t < nthreads; t++) if (threads[t].field == (id)) threads[t].field = 0; \
    } while (0)

#ifndef WARBAND_RELEASE
/* test builds: the living buffer ids. vitaGL's id is the address of a heap block: an id deleted twice breaks the heap,
 * and in between it belongs to another mesh. */
#define BID_N 32768
extern so_module so_mod;
static uint32_t bid[BID_N];
static unsigned bid_n, bid_said;
static uint32_t *bid_at(uint32_t id) {
    uint32_t i = (id >> 3) * 2654435761u >> 17;
    for (unsigned k = 0; k < BID_N; k++, i = (i + 1) & (BID_N - 1))
        if (bid[i] == id || !bid[i])
            return &bid[i];
    return NULL;
}
void gl_mt_bufid_new(int n, const uint32_t *ids) { /* on the owner */
    for (int i = 0; i < n; i++) {
        uint32_t *p = ids[i] && bid_n < BID_N / 4 * 3 ? bid_at(ids[i]) : NULL;
        if (p && !*p) {
            *p = ids[i];
            bid_n++;
        }
    }
}
static void bid_bind(uint32_t id, uintptr_t from) { /* switch file bufchk */
    static int on = -1;
    static unsigned said;
    if (on < 0)
        on = port_flag("bufchk");
    if (!on || !id || !bid_n || said >= 200)
        return;
    uint32_t *p = bid_at(id);
    if (!p || *p != id) {
        said++;
        sceClibPrintf("[bufid] buffer %08X is bound but not alive: from %08X (engine %06X)\n", (unsigned)id, (unsigned)from,
                      (unsigned)(from - so_mod.text_base));
    }
}
static int bid_del(uint32_t id) {
    uint32_t *p = bid_at(id);
    if (!p || *p != id)
        return 0;
    bid_n--;
    for (uint32_t i = (uint32_t)(p - bid), j = i;;) { /* closes the gap */
        bid[i] = 0;
        for (;;) {
            j = (j + 1) & (BID_N - 1);
            if (!bid[j])
                return 1;
            uint32_t h = (bid[j] >> 3) * 2654435761u >> 17;
            if (((j - h) & (BID_N - 1)) >= ((j - i) & (BID_N - 1)))
                break;
        }
        bid[i] = bid[j];
        i = j;
    }
}
#endif

void glDeleteBuffers_mt(GLsizei n, const GLuint *ids) {
#ifndef WARBAND_RELEASE
    const uintptr_t from = (uintptr_t)__builtin_return_address(0);
#endif
    if (!gl_mt_enter(__func__)) {
        plk_lock(&pend_mtx, PLK_PEND);
        for (int i = 0; i < n; i++) {
            if (!ids[i]) continue;
            dropped_buf_ids++;
            if (npend < PEND_MAX)
                pend[npend++] = ids[i];
            else
                pend_overflow++; /* leaked, as on Android */
        }
        plk_unlock(&pend_mtx, PLK_PEND);
        return;
    }
    for (int i = 0; i < n; i++) {
        if (!ids[i]) continue;
        if (cur.array == ids[i]) { glBindBuffer(GL_ARRAY_BUFFER, 0); cur.array = 0; }
        if (cur.elem == ids[i]) { glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0); cur.elem = 0; }
        FORGET(array, ids[i]);
        FORGET(elem, ids[i]);
        for (int a = 0; a < VA_MAX; a++)
            if ((va_known & (1u << a)) && vac[a].buf == ids[i])
                va_known &= ~(1u << a);
    }
    owner_buf_deletes += n;
#ifndef WARBAND_RELEASE
    for (int i = 0; i < n; i++) {
        if (!ids[i])
            continue;
        if (bid_del(ids[i]) || bid_n >= BID_N / 4 * 3)
            glDeleteBuffers(1, &ids[i]);
        else if (bid_said++ < 200)
            sceClibPrintf("[bufid] buffer %08X deleted twice: from %08X (engine %06X), not done\n", (unsigned)ids[i], (unsigned)from,
                          (unsigned)(from - so_mod.text_base));
    }
#else
    GLT_CALL(GLT_MISC, GLT_MASK_MISC, glDeleteBuffers(n, ids));
#endif
    gl_mt_leave();
}

void glDeleteTextures_mt(GLsizei n, const GLuint *ids) {
    if (!gl_mt_enter(__func__))
        return;
    /* cur.active stays what the engine set; vgl_active is the unit vitaGL is on while we unbind.
     * (Before a fix the restore compared cur.active with itself and never ran, so vitaGL stayed on
     * the unbound unit; the engine's next glActiveTexture fixed that, but the filter now skips it.) */
    GLenum active = cur.active, vgl_active = cur.active;
    for (int i = 0; i < n; i++) {
        if (!ids[i]) continue;
        for (int u = 0; u < MAX_UNITS; u++) {
            if (cur.tex2d[u] == ids[i] || cur.texcube[u] == ids[i]) {
                if (vgl_active != GL_TEXTURE0 + u) { glActiveTexture(GL_TEXTURE0 + u); vgl_active = GL_TEXTURE0 + u; }
                if (cur.tex2d[u] == ids[i]) { glBindTexture(GL_TEXTURE_2D, 0); cur.tex2d[u] = 0; }
                if (cur.texcube[u] == ids[i]) { glBindTexture(GL_TEXTURE_CUBE_MAP, 0); cur.texcube[u] = 0; }
            }
            FORGET(tex2d[u], ids[i]);
            FORGET(texcube[u], ids[i]);
        }
        gl_mt_tex_forget(ids[i]);
        gl_mt_mip_forget(ids[i]); /* a reused id starts without a mip chain */
        menutex_forget(ids[i]);   /* menutex.c */
        texswap_forget(ids[i]);
    }
    if (vgl_active != active) glActiveTexture(active);
    GLT_CALL(GLT_MISC, GLT_MASK_MISC, glDeleteTextures(n, ids));
    gl_mt_leave();
}

void glDeleteProgram_mt(GLuint program) {
    if (!gl_mt_enter(__func__))
        return;
    if (program && cur.program == program) {
        glUseProgram(0);
        cur.program = 0;
#ifndef WARBAND_RELEASE
        cur_pf = 0;
#endif
    }
    if (program) FORGET(program, program);
    GLT_CALL(GLT_MISC, GLT_MASK_MISC, glDeleteProgram(program));
    gl_mt_uniforms_forget();
    gl_mt_leave();
}

void glDeleteFramebuffers_mt(GLsizei n, const GLuint *ids) {
    if (!gl_mt_enter(__func__))
        return;
    for (int i = 0; i < n; i++) {
        if (!ids[i]) continue;
        if (cur.fbo == ids[i]) { glBindFramebuffer(GL_FRAMEBUFFER, 0); cur.fbo = 0; }
        FORGET(fbo, ids[i]);
    }
    GLT_CALL(GLT_MISC, GLT_MASK_MISC, glDeleteFramebuffers(n, ids));
    gl_mt_leave();
}

void glDeleteRenderbuffers_mt(GLsizei n, const GLuint *ids) {
    if (!gl_mt_enter(__func__))
        return;
    for (int i = 0; i < n; i++) {
        if (!ids[i]) continue;
        if (cur.rbo == ids[i]) { glBindRenderbuffer(GL_RENDERBUFFER, 0); cur.rbo = 0; }
        FORGET(rbo, ids[i]);
    }
    GLT_CALL(GLT_MISC, GLT_MASK_MISC, glDeleteRenderbuffers(n, ids));
    gl_mt_leave();
}

/* ---- per-draw state (filtered) -------------------------------------------------- */

void glEnable_mt(GLenum cap) {
    MT_BEGIN();
    int s = cap_slot(cap);
    if (s >= 0) {
        MT_SKIP_IF(cap_state[s] == 1, GLT_STATE);
        cap_state[s] = 1;
    }
    GLT_CALL(GLT_STATE, GLT_MASK_STATE, glEnable(cap));
    MT_END();
}

void glDisable_mt(GLenum cap) {
    MT_BEGIN();
    int s = cap_slot(cap);
    if (s >= 0) {
        MT_SKIP_IF(cap_state[s] == 0, GLT_STATE);
        cap_state[s] = 0;
    }
    GLT_CALL(GLT_STATE, GLT_MASK_STATE, glDisable(cap));
    MT_END();
}

void glBlendFunc_mt(GLenum sfactor, GLenum dfactor) {
    MT_BEGIN();
    MT_SKIP_IF(sh_blend_sf == sfactor && sh_blend_df == dfactor, GLT_STATE);
    sh_blend_sf = sfactor;
    sh_blend_df = dfactor;
    GLT_CALL(GLT_STATE, GLT_MASK_STATE, glBlendFunc(sfactor, dfactor));
    MT_END();
}

void glBlendEquation_mt(GLenum mode) {
    MT_BEGIN();
    MT_SKIP_IF(sh_blend_eq == mode, GLT_STATE);
    sh_blend_eq = mode;
    GLT_CALL(GLT_STATE, GLT_MASK_STATE, glBlendEquation(mode));
    MT_END();
}

void glDepthFunc_mt(GLenum func) {
    MT_BEGIN();
    MT_SKIP_IF(sh_depth_func == func, GLT_STATE);
    sh_depth_func = func;
    GLT_CALL(GLT_STATE, GLT_MASK_STATE, glDepthFunc(func));
    MT_END();
}

void glDepthMask_mt(GLboolean flag) {
    MT_BEGIN();
    MT_SKIP_IF(sh_depth_mask == flag, GLT_STATE);
    sh_depth_mask = flag;
    GLT_CALL(GLT_STATE, GLT_MASK_STATE, glDepthMask(flag));
    MT_END();
}

void glCullFace_mt(GLenum mode) {
    MT_BEGIN();
    MT_SKIP_IF(sh_cull == mode, GLT_STATE);
    sh_cull = mode;
    GLT_CALL(GLT_STATE, GLT_MASK_STATE, glCullFace(mode));
    MT_END();
}

void glEnableVertexAttribArray_mt(GLuint index) {
    MT_BEGIN();
    uint32_t bit = index < 32 ? 1u << index : 0;
    MT_SKIP_IF(va_enabled & bit, GLT_STATE);
    va_enabled |= bit;
    GLT_CALL(GLT_STATE, GLT_MASK_STATE, glEnableVertexAttribArray(index));
    MT_END();
}

void glTexParameteri_mt(GLenum target, GLenum pname, GLint param) {
    MT_BEGIN();
    if (tpc_same(target, pname, param)) {
        MT_SKIP_IF(1, GLT_STATE);
    }
    GLT_CALL(GLT_STATE, GLT_MASK_STATE, glTexParameteri(target, pname, param));
    MT_END();
}

void glTexParameterf_mt(GLenum target, GLenum pname, GLfloat param) {
    MT_BEGIN();
    /* GL_TEXTURE_MAX_ANISOTROPY_EXT on a 2D texture does nothing in vitaGL (an error check at most) */
    MT_SKIP_IF(target == GL_TEXTURE_2D && pname == 0x84FE, GLT_STATE);
    if (tpc_same(target, pname, (GLint)param)) {
        MT_SKIP_IF(1, GLT_STATE);
    }
    GLT_CALL(GLT_STATE, GLT_MASK_STATE, glTexParameterf(target, pname, param));
    MT_END();
}

/* ---- uniforms (filtered) -------------------------------------------------------- */

#ifndef WARBAND_RELEASE
/* test builds: the engine's CommitChanges runs after commit_c for one draw in 64 and only compares */
static int cu_checking;
static void cu_compare(GLint loc, unsigned kind, GLsizei count, const void *val);
#define CU_CHECK(loc, kind, count, val) \
    if (cu_checking) { \
        cu_compare(loc, kind, count, val); \
        return; \
    }
#else
#define CU_CHECK(loc, kind, count, val)
#endif

void glUniform1i_mt(GLint location, GLint v0) {
    CU_CHECK(location, 0, 1, &v0)
    MT_BEGIN();
    if (uc_same(location, UK_1I, &v0, 1)) {
        MT_SKIP_IF(1, GLT_UNIF);
    }
    GLT_CALL(GLT_UNIF, GLT_MASK_UNIF, glUniform1i(location, v0));
    MT_END();
}

void glUniform1f_mt(GLint location, GLfloat v0) {
    CU_CHECK(location, 1, 1, &v0)
    MT_BEGIN();
    if (uc_same(location, UK_1F, &v0, 1)) {
        MT_SKIP_IF(1, GLT_UNIF);
    }
    GLT_CALL(GLT_UNIF, GLT_MASK_UNIF, glUniform1f(location, v0));
    MT_END();
}

void glUniform1iv_mt(GLint location, GLsizei count, const GLint *value) {
    CU_CHECK(location, 2, count, value)
    MT_BEGIN();
    if (uc_same(location, UK_1IV, value, (count > 0 && count <= 16) ? (unsigned)count : (count > 0 ? 17u : 0u))) {
        MT_SKIP_IF(1, GLT_UNIF);
    }
    GLT_CALL(GLT_UNIF, GLT_MASK_UNIF, glUniform1iv(location, count, value));
    MT_END();
}

void glUniform4fv_mt(GLint location, GLsizei count, const GLfloat *value) {
    CU_CHECK(location, 3, count, value)
    MT_BEGIN();
    if (uc_same(location, UK_4FV, value, (count > 0 && count <= 4) ? (unsigned)count * 4 : (count > 0 ? 17u : 0u))) {
        MT_SKIP_IF(1, GLT_UNIF);
    }
    GLT_CALL(GLT_UNIF, GLT_MASK_UNIF, glUniform4fv(location, count, value));
    MT_END();
}

void glUniformMatrix4fv_mt(GLint location, GLsizei count, GLboolean transpose, const GLfloat *value) {
    CU_CHECK(location, 4, count, value)
    MT_BEGIN();
    if (uc_same(location, transpose ? UK_M4T : UK_M4, value, count == 1 ? 16u : (count > 0 ? 17u : 0u))) {
        MT_SKIP_IF(1, GLT_UNIF);
    }
    GLT_CALL(GLT_UNIF, GLT_MASK_UNIF, glUniformMatrix4fv(location, count, transpose, value));
    MT_END();
}

// Guard for draws whose vertex data would come from a NULL client pointer:
// an attribute set while no GL_ARRAY_BUFFER was bound, with a small "offset"
// as pointer. vitaGL would memcpy from it and crash; skip the draw and log.
static uint32_t va_bad, va_touched;
static unsigned skipped_draws;

void glVertexAttribPointer_mt(GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride, const void *pointer) {
    MT_BEGIN();
    if (index < VA_MAX) {
        uint32_t bit = 1u << index;
        va_touched |= bit;
        if (cur.array == 0 && (uintptr_t)pointer < 0x01000000)
            va_bad |= bit;
        else
            va_bad &= ~bit;
        va_cache_t *c = &vac[index];
        MT_SKIP_IF((va_known & bit) && c->buf == cur.array && c->ptr == pointer && c->size == size &&
                   c->type == type && c->stride == stride && c->norm == normalized, GLT_STATE);
        c->buf = cur.array;
        c->ptr = pointer;
        c->size = size;
        c->type = type;
        c->stride = stride;
        c->norm = normalized;
        va_known |= bit;
    }
    GLT_CALL(GLT_STATE, GLT_MASK_STATE, glVertexAttribPointer(index, size, type, normalized, stride, pointer));
    MT_END();
}

/* ---- the engine's per-draw calls in one go (off: nocommitfast, novdeclfast) ----------------------- */
static int cu_sent;                /* values have gone past the older table (ucs, ucb) */
static void (*commit_o)(uint8_t *eff);
static void cu_to_engine(uint32_t eff) { /* its values pass through uc_same: that table may not be older than vitaGL */
    if (cu_sent) {
        cu_sent = 0;
        uc_forget();
    }
    commit_o((uint8_t *)eff);
}
static inline void cu_send(unsigned kind, GLint loc, GLsizei c, const uint32_t *v) {
    float f;
    switch (kind) {
    case 0: GLT_CALL(GLT_UNIF, GLT_MASK_UNIF, glUniform1i(loc, (GLint)*v)); break;
    case 1: memcpy(&f, v, 4); GLT_CALL(GLT_UNIF, GLT_MASK_UNIF, glUniform1f(loc, f)); break;
    case 2: GLT_CALL(GLT_UNIF, GLT_MASK_UNIF, glUniform1iv(loc, c, (const GLint *)v)); break;
    case 3: GLT_CALL(GLT_UNIF, GLT_MASK_UNIF, glUniform4fv(loc, c, (const GLfloat *)v)); break;
    default: GLT_CALL(GLT_UNIF, GLT_MASK_UNIF, glUniformMatrix4fv(loc, c, GL_FALSE, (const GLfloat *)v)); break;
    }
}
#define R32(a) (*(const uint32_t *)(a))
#define PA(a) ((const void *)(a))
#define CU_FAST() (gl_mt_fast() && filters_on)
#define CU_ENGINE(eff) cu_to_engine(eff)
#define CU_SEND(kind, loc, count, words) cu_send(kind, loc, count, words)
#include "commitfast.h"
#undef R32
#undef PA
#ifndef WARBAND_RELEASE
static cu_prog *cu_chk;
static uint32_t cu_calls, cu_bad;
static void cu_compare(GLint loc, unsigned kind, GLsizei count, const void *val) {
    static const uint8_t to[5] = { CU_1I, CU_1F, CU_1IV, CU_4FV, CU_M4 };
    const cu_item *it = (const cu_item *)(cu_chk + 1);
    const uint32_t *known = (const uint32_t *)(it + cu_chk->n);
    cu_calls++;
    for (unsigned i = 0; i < cu_chk->n; i++, it++) {
        if (it->loc != loc)
            continue;
        if (it->kind == to[kind] && (!it->len || !memcmp(known + it->at, val, it->len * 4)))
            return;
        break;
    }
    if (cu_bad++ < 10)
        sceClibPrintf("[commit] value %d of kind %u, count %d: not as the engine sends it\n", (int)loc, kind, (int)count);
}
#endif
static void commit_c(uint8_t *eff) {
    if (!*(const uint32_t *)(eff + 0x50) || !cu_commit((uint32_t)eff))
        return;
    cu_sent = 1;
#ifndef WARBAND_RELEASE
    glt[GLT_UNIF].skips += cu_same;
    static uint32_t n;
    if (!(n++ & 63)) {
        unsigned want = 0;
        const cu_item *it = (const cu_item *)(cu_last + 1);
        for (unsigned i = 0; i < cu_last->n; i++, it++)
            want += it->kind < CU_1IV || *(const uint32_t *)(it->rec + (it->kind == CU_1IV ? 8 : 16));
        cu_chk = cu_last;
        cu_calls = 0;
        cu_checking = 1;
        commit_o(eff);
        cu_checking = 0;
        if (cu_calls != want && cu_bad++ < 10)
            sceClibPrintf("[commit] program %u: the engine sends %u values, %u in the list\n", (unsigned)cu_last->prog, (unsigned)cu_calls, want);
    }
    if (!(n & 0x1ffff))
        sceClibPrintf("[commit] %u commits and %u by the engine, list memory %u of %u words, wrong %u\n", (unsigned)n, (unsigned)cu_slow, (unsigned)cu_used, CU_MEM, (unsigned)cu_bad);
#endif
}

/* rglGraphics_context::set_vertex_declaration (0x1eb544): attribute, floats or bytes, stride and place for the engine's
 * four vertex layouts; the two rare ones stay with it. */
typedef struct { uint8_t attr, size, byte, off; } vd_row;
static const struct { uint8_t stride, n; vd_row r[8]; } vd_def[4] = {
    { 40, 5, { { 0, 3, 0, 0 }, { 1, 3, 0, 12 }, { 2, 4, 1, 24 }, { 3, 4, 1, 28 }, { 4, 2, 0, 32 } } },
    { 64, 7, { { 0, 3, 0, 0 }, { 1, 3, 0, 12 }, { 2, 4, 1, 24 }, { 3, 4, 1, 28 }, { 4, 2, 0, 32 }, { 5, 3, 0, 40 }, { 6, 3, 0, 52 } } },
    { 68, 6, { { 0, 3, 0, 0 }, { 1, 3, 0, 12 }, { 2, 4, 1, 24 }, { 4, 2, 0, 28 }, { 7, 4, 0, 36 }, { 8, 4, 0, 52 } } },
    { 92, 8, { { 0, 3, 0, 0 }, { 1, 3, 0, 12 }, { 2, 4, 1, 24 }, { 4, 2, 0, 28 }, { 5, 3, 0, 36 }, { 6, 3, 0, 48 }, { 7, 4, 0, 60 }, { 8, 4, 0, 76 } } },
};
static const uint8_t *const *vd_eff; /* the engine's current effect */
static void (*vdecl_o)(void *gc, uint32_t type, void *eff);
static void vdecl_c(void *gc, uint32_t type, void *eff) {
    const uint8_t *e = *vd_eff;
    if (type > 3 || !e || !cur.array || !filters_on || !gl_mt_fast()) {
        vdecl_o(gc, type, eff);
        return;
    }
    const int32_t *loc = (const int32_t *)(*(const uint8_t *const *)(e + 0x48) + 0xc0 + *(const uint32_t *)(e + 0x4c) * 36);
    unsigned n = vd_def[type].n;
    GLsizei stride = vd_def[type].stride;
    const vd_row *r = vd_def[type].r;
    for (unsigned i = 0; i < n; i++)
        if (loc[r[i].attr] < -1 || loc[r[i].attr] >= VA_MAX) { /* not looked up yet */
            vdecl_o(gc, type, eff);
            return;
        }
    for (unsigned i = 0; i < n; i++, r++) {
        int32_t l = loc[r->attr];
        if (l < 0)
            continue;
        uint32_t bit = 1u << l;
        if (!(va_enabled & bit)) {
            va_enabled |= bit;
            GLT_CALL(GLT_STATE, GLT_MASK_STATE, glEnableVertexAttribArray(l));
        }
        va_touched |= bit;
        va_bad &= ~bit;
        va_cache_t *c = &vac[l];
        const void *off = (const void *)(uintptr_t)r->off;
        GLenum t = r->byte ? GL_UNSIGNED_BYTE : GL_FLOAT;
        if ((va_known & bit) && c->buf == cur.array && c->ptr == off && c->stride == stride && c->type == t &&
            c->size == r->size && c->norm == r->byte)
            continue;
        c->buf = cur.array, c->ptr = off, c->size = r->size, c->type = t, c->stride = stride, c->norm = r->byte;
        va_known |= bit;
        GLT_CALL(GLT_STATE, GLT_MASK_STATE, glVertexAttribPointer(l, r->size, t, r->byte, stride, off));
    }
#ifndef WARBAND_RELEASE
    static uint32_t k, bad;
    if (!(k++ & 63)) { /* nothing may be left for the engine's own calls */
        uint32_t c = glt[GLT_STATE].calls;
        vdecl_o(gc, type, eff);
        if (glt[GLT_STATE].calls != c && bad++ < 10)
            sceClibPrintf("[commit] vertex layout %u: the engine sends %u more\n", (unsigned)type, (unsigned)(glt[GLT_STATE].calls - c));
    }
#endif
}

int ptick_patch_call(uint32_t site, uint32_t target, uintptr_t fn); /* ptick.c */
extern so_module so_mod;
int port_flag(const char *name); /* bootcuts.c */
void gl_mt_engine_patch(void) {
    uintptr_t t = so_mod.text_base;
    if (!port_flag("nocommitfast")) {
        cu_gc = so_symbol(&so_mod, "rgl_gc");
        commit_o = (void *)(t + 0x1e35a8);
        if (!cu_gc || !ptick_patch_call(0x1f0780, 0x1e35a8, (uintptr_t)&commit_c) ||
            !ptick_patch_call(0x1eb0e4, 0x1e35a8, (uintptr_t)&commit_c))
            sceClibPrintf("[glmt] the values of a draw: not patched as expected\n");
    }
    if (!port_flag("novdeclfast")) {
        vd_eff = (const uint8_t *const *)(t + 0x44f2c4);
        vdecl_o = (void *)(t + 0x1eb544);
        if (!ptick_patch_call(0x1f0770, 0x1eb544, (uintptr_t)&vdecl_c))
            sceClibPrintf("[glmt] the vertex layout of a draw: not patched as expected\n");
    }
}

/* First conversation flash: with on-demand textures a texture is uploaded in the frame that
 * first draws it, and vitaGL swizzles DXT/64bpp data with an asynchronous sceGxmTransferCopy that
 * nothing orders before the scene sampling it. After boot, the first draw after any texture upload
 * waits for the transfers (one finish per batch of uploads, not per upload). Owner thread only. */
extern volatile int port_boot_done; /* bootload.c */
static int xfer_pending;
static unsigned xfer_waits;
#ifndef WARBAND_RELEASE
static unsigned xfer_win, xfer_us;
#endif
void gl_mt_note_upload(void) {
    if (port_boot_done)
        xfer_pending = 1;
}
static inline void xfer_sync(void) {
    if (xfer_pending) {
        xfer_pending = 0;
#ifndef WARBAND_RELEASE
        uint32_t t0 = sceKernelGetProcessTimeLow();
        sceGxmTransferFinish();
        xfer_us += sceKernelGetProcessTimeLow() - t0;
        xfer_win++;
#else
        sceGxmTransferFinish();
#endif
        if (++xfer_waits == 1 || (xfer_waits % 1000) == 0)
            sceClibPrintf("[gl_mt] texture upload sync before draw (%u)\n", xfer_waits);
    }
}

#ifndef WARBAND_RELEASE
static unsigned draw_calls; /* since the last perfthr_tick (perfthr.c), owner thread */
unsigned gl_mt_take_draws(void) {
    unsigned n = draw_calls;
    draw_calls = 0;
    return n;
}
#else
unsigned gl_mt_take_draws(void) { return 0; } /* release: no [glt] line, not counted */
#endif

static int draw_is_bad(const char *what, GLsizei count, int bad_indices) {
#ifndef WARBAND_RELEASE
    draw_calls++;
#endif
    uint32_t bad = va_bad & va_touched;
    va_touched = 0;
    if (!bad && !bad_indices)
        return 0;
    skipped_draws++;
    if (skipped_draws <= 20 || (skipped_draws % 500) == 0)
        sceClibPrintf("[gl_mt] skip %s count=%d: attribs 0x%X without VBO, indices %s (thread 0x%08X, %u skipped)\n",
            what, count, bad, bad_indices ? "without IBO" : "ok", last_tid, skipped_draws);
    return 1;
}

/* a texture that has only its small levels now (texswap.c) is drawn into a picture that stays */
static void whole_textures(void) {
    for (int u = 0; u < MAX_UNITS; u++)
        if (cur.tex2d[u])
            texswap_now(cur.tex2d[u]);
}
#define WHOLE_IN_FBO() \
    if (cur.fbo && texswap_out) \
        whole_textures()

void glDrawElements_mt(GLenum mode, GLsizei count, GLenum type, const GLvoid *indices) {
    MT_BEGIN();
    WHOLE_IN_FBO();
    int bad_idx = cur.elem == 0 && (uintptr_t)indices < 0x01000000;
    xfer_sync();
    if (!draw_is_bad("glDrawElements", count, bad_idx) && !draw_stats(mode, count))
        GLT_CALL(GLT_DRAW, GLT_MASK_DRAW, glDrawElements(mode, count, type, indices));
    MT_END();
}

void glDrawArrays_mt(GLenum mode, GLint first, GLsizei count) {
    MT_BEGIN();
    WHOLE_IN_FBO();
    xfer_sync();
    if (!draw_is_bad("glDrawArrays", count, 0) && !draw_stats(mode, count))
        GLT_CALL(GLT_DRAW, GLT_MASK_DRAW, glDrawArrays(mode, first, count));
    MT_END();
}

/* c87.c: room left in the deferred delete list (a dropped id beyond it would leak) */
unsigned gl_mt_pend_room(void) {
    plk_lock(&pend_mtx, PLK_PEND);
    unsigned r = PEND_MAX - npend;
    plk_unlock(&pend_mtx, PLK_PEND);
    return r;
}

/* memgov.c G1/G2 decisions: vitaGL pool storage of the buffers waiting in the deferred
 * list (dead meshes' ids, e.g. the old scene's at clear_all), which come back only after the next swaps.
 * Under pend_mtx the ids are not deleted yet (only the owner deletes, from ripe[]), so their vbo can be
 * read: ptr, size and the port's acct byte (1/2 = storage in vitaGL's pools). */
uint32_t gl_mt_pend_bytes(void) {
    uint32_t b = 0;
    plk_lock(&pend_mtx, PLK_PEND);
    for (unsigned i = 0; i < npend; i++) {
        const struct { void *ptr; int32_t size; void *af; uint32_t lf; uint8_t mapped, oom, acct, pad; } *v =
            (const void *)(uintptr_t)pend[i];
        if (v && !((uintptr_t)v & 3) && v->ptr && v->size > 0 && (v->acct == 1 || v->acct == 2))
            b += (uint32_t)v->size;
    }
    plk_unlock(&pend_mtx, PLK_PEND);
    return b;
}

/* Owner thread, after the real swap with gl_mtx released (eglSwapBuffers_mt). */
void gl_mt_drain_deferred(void) {
    if (nripe) {
        glDeleteBuffers_mt(nripe, ripe); /* owner path: unbind, FORGET, delete */
        drained_ids += nripe;
        nripe = 0;
    }
    plk_lock(&pend_mtx, PLK_PEND);
    if (npend) {
        memcpy(ripe, pend, npend * sizeof(GLuint));
        nripe = npend;
        npend = 0;
    }
    plk_unlock(&pend_mtx, PLK_PEND);
    static unsigned last_log;
    if (drained_ids - last_log >= 1000) {
        last_log = drained_ids;
        sceClibPrintf("[gl_mt] deferred buffer deletes: dropped %u drained %u overflow %u\n",
                      dropped_buf_ids, drained_ids, pend_overflow);
    }
}

/* ---- fast path start ------------------------------------------------------------ */

int perfthr_tp_clash(uintptr_t tp, SceUID self, int *others); /* perfthr.c */
static unsigned timer_ns; /* cost of one sceKernelGetProcessTimeLow, subtracted per timed call */

static inline uintptr_t tp_volatile(void) {
    uintptr_t v;
    __asm__ volatile("mrc p15, 0, %0, c13, c0, 3" : "=r"(v));
    return v;
}

/* ns per iteration of a loop of n calls */
#define BENCH_NS(n, body) ({ \
        SceInt64 _b0 = sceKernelGetProcessTimeWide(); \
        for (int _i = 0; _i < (n); _i++) { body; } \
        (unsigned)((sceKernelGetProcessTimeWide() - _b0) * 1000 / (n)); \
    })

static void go_fast(SceUID tid) {
    /* the owner holds the per-thread state from now on; nobody else can take the lock path */
    plk_lock(&gl_mtx, PLK_GL);
    if (last_tid != tid) {
        me = state_for(tid);
        apply(me);
        last_tid = tid;
    }
    plk_unlock(&gl_mtx, PLK_GL);

    /* one-off costs at 444 MHz, so the [glt] numbers can be read against them */
    volatile uintptr_t sink = 0;
    const int n = 4000;
    unsigned ns_slow = BENCH_NS(n, if (gl_mt_enter_slow("bench")) gl_mt_leave_slow());
    unsigned ns_tid = BENCH_NS(n, sink += (uintptr_t)sceKernelGetThreadId());
    unsigned ns_tp = BENCH_NS(n, sink += tp_volatile());
    unsigned ns_timer = BENCH_NS(n, sink += sceKernelGetProcessTimeLow());
    unsigned ns_unif = BENCH_NS(n, glUniform1f(-1, 0.0f));
    timer_ns = ns_timer;
#ifndef WARBAND_RELEASE
    slow_calls = 0;
#endif

    filters_reset();
    filters_on = !dev_file(DATA_PATH "noglfilter");
#ifndef WARBAND_RELEASE
    /* one-run GPU tests (delete the file afterwards): skinned draws skipped / 64x64 scissor */
    gpu_noskin = dev_file(DATA_PATH "gpu_noskin");
    gpu_fragtest = dev_file(DATA_PATH "gpu_fragtest");
    if (gpu_noskin || gpu_fragtest)
        sceClibPrintf("[gl_mt] GPU TEST:%s%s\n", gpu_noskin ? " gpu_noskin (characters invisible)" : "",
                      gpu_fragtest ? " gpu_fragtest (only a 64x64 corner is drawn)" : "");
#endif
    uintptr_t tp = tp_volatile();
    int others = 0;
    int clash = perfthr_tp_clash(tp, tid, &others);
    if (tp && tp == tp_volatile() && others >= 1 && clash == 0) {
        gl_mt_owner_key = tp;
        __sync_synchronize();
        gl_mt_fast_mode = 2;
    } else {
        gl_mt_owner_key = (uintptr_t)tid;
        __sync_synchronize();
        gl_mt_fast_mode = 1;
    }
    __sync_synchronize();
    unsigned ns_fast = BENCH_NS(n, glUniform1f_mt(-1, 0.0f));
#ifndef WARBAND_RELEASE
    memset(glt, 0, sizeof(glt)); /* the bench calls are not engine calls */
#endif
    sceClibPrintf("[gl_mt] fast path on (owner by %s, tp %08X, %d other threads, %d same tp), redundant-call filter %s: "
                  "lock path %u ns, GetThreadId %u ns, tp %u ns, timer %u ns, glUniform1f(-1) %u ns direct / %u ns via wrapper\n",
                  gl_mt_fast_mode == 2 ? "tp" : "tid", (unsigned)tp, others, clash, filters_on ? "on" : "off (noglfilter)",
                  ns_slow, ns_tid, ns_tp, ns_timer, ns_unif, ns_fast);
    (void)sink;
}

#ifndef WARBAND_RELEASE
/* vitaGL counters (patches/vitagl.patch); weak so an unpatched vitaGL still links */
extern uint32_t vgl_stat_unif_bytes __attribute__((weak));
extern uint32_t vgl_stat_unif_lost __attribute__((weak)), vgl_stat_unif_chunks __attribute__((weak));
extern uint32_t vgl_stat_frag_rebuilds __attribute__((weak));
static uint32_t last_unif_bytes, last_rebuilds, unif_max_frame, unif_sum, rebuild_sum;
#endif

/* Owner thread, end of every eglSwapBuffers_mt (no lock held). */
/* Owner thread, eglSwapBuffers_mt, before the real swap. Returns 1: do not present this frame.
 * Custom Battle setup (character, faction or troop change): the engine submits one frame
 * with 0 draws (only the clear) while it rebuilds the screen, then a slow frame (165 ms) follows,
 * so the cleared frame stays on screen as a black flash for ~130 ms. Not presenting a frame with
 * no draws right after frames with draws keeps the last picture up instead; the next frame clears
 * the same buffer again, so nothing of the skipped frame shows. At most 3 in a row, and only after
 * a frame with draws, so a screen that is really meant to be empty still shows within ~0.1 s. */
static uint32_t sk_prev_draws, sk_in_row, sk_total, sk_settle;
int gl_mt_skip_empty_swap(void) {
    uint32_t d = fr_draws;
    fr_draws = 0;
    if (sk_in_row && d > 0 && !sk_settle) {
        /* the first frame after the empty one draws the rebuilt screen before it has settled
         * (Custom Battle: the Background text box scrolled down, no focus frame; 1.5-2.5x the
         * usual draws): keep the old picture for this one frame too */
        sk_settle = 1;
        return 1;
    }
    if (d == 0 && sk_prev_draws >= 8 && sk_in_row < 3) {
        sk_in_row++;
        if (++sk_total <= 20 || sk_total % 100 == 0)
            sceClibPrintf("[flash] empty frame not presented (after %u draws) #%u\n", (unsigned)sk_prev_draws, (unsigned)sk_total);
        return 1;
    }
    sk_in_row = 0;
    sk_settle = 0;
    sk_prev_draws = d;
    return 0;
}

void gl_mt_frame_draws_reset(void) {
    fr_draws = 0;
    sk_in_row = 0;
    sk_settle = 0;
}

void gl_mt_frame_end(void) {
#ifndef WARBAND_RELEASE
    if (&vgl_stat_unif_bytes) {
        uint32_t b = vgl_stat_unif_bytes, d = b - last_unif_bytes;
        last_unif_bytes = b;
        unif_sum += d;
        if (d > unif_max_frame)
            unif_max_frame = d;
    }
    if (&vgl_stat_frag_rebuilds) {
        uint32_t r = vgl_stat_frag_rebuilds;
        rebuild_sum += r - last_rebuilds;
        last_rebuilds = r;
    }
#endif
    static unsigned frames_after_boot;
    static int fast_blocked;
    if (!gl_mt_fast_mode && !fast_blocked && port_boot_done && ++frames_after_boot >= 4) {
        SceUID tid = sceKernelGetThreadId();
        if (dev_file(DATA_PATH "noglfast")) {
            fast_blocked = 1; /* A/B on the device: old locked path, no filters */
            sceClibPrintf("[gl_mt] fast path off (noglfast)\n");
        } else if (tid == gl_owner) {
            go_fast(tid);
        } else {
            frames_after_boot = 0;
        }
    }
}

#ifndef WARBAND_RELEASE /* release: no [glt] line (perfthr.c) */
/* scaled time of one category in us: timed share, minus the timer's own cost */
static unsigned cat_us(const glt_cat_t *c) {
    if (!c->timed)
        return 0;
    uint64_t raw = c->us, corr = (uint64_t)c->timed * timer_ns / 1000;
    raw = raw > corr ? raw - corr : 0;
    return (unsigned)(raw * c->calls / c->timed);
}

/* perfthr_tick, once per 10 s window: where the GL thread's time goes, per frame.
 * gl_cpu_us: CPU time of the GL thread in the window (runClocks, 0 if unknown). */
void gl_mt_perf_line(unsigned frames, unsigned gl_cpu_us) {
    if (!frames)
        frames = 1;
    unsigned t[GLT_N], sum = 0, calls = 0, skips = 0;
    for (int i = 0; i < GLT_N; i++) {
        t[i] = cat_us(&glt[i]);
        sum += t[i];
        calls += glt[i].calls;
        skips += glt[i].skips;
    }
    unsigned draws = glt[GLT_DRAW].calls;
    sum += xfer_us;
    unsigned out = gl_cpu_us > sum ? gl_cpu_us - sum : 0;
#define PF(x) ((x) / frames / 1000), (((x) / frames / 100) % 10) /* ms per frame, one decimal */
    sceClibPrintf("[glt] ms/frame: draw %u.%u (%u/fr, %u us each) unif %u.%u (%u sent %u skipped/fr) "
                  "state %u.%u (%u sent %u skipped/fr) misc %u.%u (%u/fr) xfer %u.%u (%u) | gl thread cpu %u.%u, outside GL %u.%u | "
                  "calls/draw %u sent %u skipped | vgl unif %u KB/fr max %u KB (%u more chunks, %u lost), fprog rebuild %u/fr | lock %u\n",
                  PF(t[GLT_DRAW]), draws / frames, draws ? t[GLT_DRAW] / draws : 0,
                  PF(t[GLT_UNIF]), glt[GLT_UNIF].calls / frames, glt[GLT_UNIF].skips / frames,
                  PF(t[GLT_STATE]), glt[GLT_STATE].calls / frames, glt[GLT_STATE].skips / frames,
                  PF(t[GLT_MISC]), glt[GLT_MISC].calls / frames,
                  PF(xfer_us), xfer_win,
                  PF(gl_cpu_us), PF(out),
                  draws ? calls / draws : 0, draws ? skips / draws : 0,
                  unif_sum / frames / 1024, unif_max_frame / 1024, &vgl_stat_unif_chunks ? vgl_stat_unif_chunks : 0,
                  &vgl_stat_unif_lost ? vgl_stat_unif_lost : 0, rebuild_sum / frames,
                  slow_calls);
#undef PF
    memset(glt, 0, sizeof(glt));
    xfer_us = xfer_win = 0;
    unif_sum = unif_max_frame = rebuild_sum = 0;
    slow_calls = 0;
}
#endif /* !WARBAND_RELEASE */
