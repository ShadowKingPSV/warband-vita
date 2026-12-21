/* enginefix.c: fixes for bugs in the engine library itself, from the published sources of
 * MNBTool's built-in fixes (remixer-dec, github.com/remixer-dec/MNBTool, mods/builtin; the author
 * allows their use on other platforms). Same library, same addresses; every site is checked
 * against the expected instruction words first and left alone if they differ.
 *
 *  1. Random video memory refresh (shadow_restore.cpp). Tactical_window::activate (every return
 *     to the battle view: after a dialog, a menu, the inventory) calls refresh_video_memory with a
 *     5% chance (blmi at 0x2c0528). It deletes and re-creates every render target, which churns
 *     vitaGL's memory and leaks what 2. describes. Nothing on a GL driver needs it: the call is
 *     replaced by a NOP. Off: nofix_refresh.
 *  2. Render-target depth renderbuffer (gpu_resource_leak_fixes.cpp). rglTexture::_restore_Imp
 *     creates a second renderbuffer at +0xe0 for render targets (0x2129dc), but _delete_Imp
 *     (0x212cb4) only deletes the one at +0xd0. Restored (+0xa0) render targets (type +0xa8 == 1)
 *     now delete it first. Off: nofix_rtdepth.
 *  3. Bone index out of range (flaw_audit_fixes.cpp). rglSkeleton::reloc_meta_mesh_to_bone
 *     (0x72a6c) and add_meta_mesh_to_bone (0xe9eb8) index the bone array (0x214 bytes per bone)
 *     without a check; "no holster frame" is bone -1, which reads and writes the allocator's
 *     bookkeeping in front of the array (and frees a random word when the mesh vector grows).
 *     An index outside the array's new[] count (the word before the first bone) is ignored.
 *     Off: nofix_bones.
 *  4. Lost GL thread wakeup (flaw_audit_fixes.cpp, "Lost render-thread wakeups"). directx_thread
 *     (0x242b58) waits on hEvent_directx without a timeout (0x242be0), then resets it before it
 *     steps directx_calls: a call queued between the wake and the reset is lost, the GL thread
 *     sleeps with work queued and wait_directx_operations polls 100 x 100 ms (the 10 s freeze
 *     after a scene load). Untimed waits on that event now run in 20 ms slices and return as
 *     signalled when the queue holds calls. Off: nofix_dxwake.
 *  5. Notes window rebuild (memory_fixes.cpp). Notes_window::create_window (0x2816d0) frees
 *     the old widgets but the gamepad controller at window+0x140 still points at them; it is
 *     cleared first, as deactivate() does. Off: nofix_notes.
 *  6. Empty window stack (flaw_audit_fixes.cpp). Game_screen::pop_active_window (0x26bc44) on
 *     an empty stack (deque start.cur +0x8c == finish.cur +0x9c) reads outside the deque and
 *     calls through it; such a pop now does nothing. Off: nofix_winstack. */
#include <stdint.h>
#include <string.h>
#include <vitaGL.h>
#include <psp2/kernel/clib.h>
#include <so_util/so_util.h>

extern so_module so_mod;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);
int port_flag(const char *name);
void glDeleteRenderbuffers_mt(GLsizei n, const GLuint *ids); /* gl_mt.c */
#define kuKernelCpuUnrestrictedMemcpy(d, s, n) sceClibMemcpy((d), (s), (n))

/* ---- 2. render-target depth renderbuffer ---- */
static int (*tex_delete_orig)(uint8_t *tex);
static unsigned rtdepth_n;
static int tex_delete_hook(uint8_t *tex) {
    if (tex && tex[0xa0] && *(uint32_t *)(tex + 0xa8) == 1) {
        GLuint *rb = (GLuint *)(tex + 0xe0);
        if (*rb) {
            glDeleteRenderbuffers_mt(1, rb);
            *rb = 0;
            unsigned k = ++rtdepth_n;
            if (k <= 4 || (k & 255) == 0)
                sceClibPrintf("[fix] render target depth buffer deleted with its texture (%u times)\n", k);
        }
    }
    return tex_delete_orig(tex);
}

/* ---- 3. bone index ---- */
static void (*reloc_orig)(uint8_t *sk, const int *bone, void *mm, const void *frame);
static void (*addmm_orig)(uint8_t *sk, const int *bone, void *mm);
static unsigned bone_rej;
static int bone_ok(uint8_t *sk, const int *bone) {
    if (!sk || !bone)
        return 0;
    const uint8_t *bones = *(const uint8_t **)(sk + 4);
    if (!bones)
        return 0;
    uint32_t count;
    memcpy(&count, bones - 4, 4);
    if (*bone >= 0 && (uint32_t)*bone < count)
        return 1;
    unsigned k = ++bone_rej;
    if (k <= 4 || (k & 255) == 0)
        sceClibPrintf("[fix] mesh for bone %d ignored (skeleton has %u bones), %u times\n", *bone, count, k);
    return 0;
}
static void reloc_hook(uint8_t *sk, const int *bone, void *mm, const void *frame) {
    if (bone_ok(sk, bone))
        reloc_orig(sk, bone, mm, frame);
}
static void addmm_hook(uint8_t *sk, const int *bone, void *mm) {
    if (bone_ok(sk, bone))
        addmm_orig(sk, bone, mm);
}

/* ---- 4. lost GL thread wakeup ---- */
static void *const *dx_event;          /* hEvent_directx */
static volatile const uint32_t *dx_q;  /* directx_calls: begin, end */
static unsigned dxwake_n;
uint32_t enginefix_wait(uint32_t (*orig)(void *, uint64_t), void *ev, uint64_t ms) {
    if (!dx_event || ms != 0xFFFFFFFFull || ev != *dx_event)
        return orig(ev, ms);
    for (;;) {
        uint32_t r = orig(ev, 20);
        if (r != 110) /* bionic ETIMEDOUT (reimpl/pthr.c) */
            return r;
        if (dx_q[0] != dx_q[1]) {
            unsigned k = ++dxwake_n;
            if (k <= 4 || (k & 255) == 0)
                sceClibPrintf("[fix] GL thread woken for queued work (%u times)\n", k);
            return 0;
        }
    }
}
#ifdef WARBAND_RELEASE /* dev builds: perfgame.c's WaitForEvent hook calls enginefix_wait */
static uint32_t (*wait_orig)(void *, uint64_t);
static uint32_t wait_hook(void *ev, uint64_t ms) { return enginefix_wait(wait_orig, ev, ms); }
#endif

/* ---- 5. notes window ---- */
static int (*notes_orig)(uint8_t *w, int tab, int page);
static void (*notes_ctl_clear)(uint8_t *ctl);
static int notes_hook(uint8_t *w, int tab, int page) {
    if (w)
        notes_ctl_clear(w + 0x140);
    return notes_orig(w, tab, page);
}

/* ---- 6. empty window stack ---- */
static void (*pop_orig)(uint8_t *screen);
static unsigned pop_skip;
static void pop_hook(uint8_t *screen) {
    if (*(void **)(screen + 0x8c) == *(void **)(screen + 0x9c)) {
        if (++pop_skip <= 4)
            sceClibPrintf("[fix] pop of an empty window stack skipped\n");
        return;
    }
    pop_orig(screen);
}

static uintptr_t hook_at(uint32_t off, uintptr_t hook, uint32_t w0, uint32_t w1, const char *flag) {
    uintptr_t a = so_mod.text_base + off;
    const uint32_t *p = (const uint32_t *)a;
    if (port_flag(flag) || p[0] != w0 || p[1] != w1)
        return 0;
    const uint32_t ex[2] = { w0, w1 };
    return make_trampoline(a, hook, ex);
}

void enginefix_patch(void) {
    char r[32] = "off", d[32] = "off", b[32] = "off";
    /* 1 */
    uint32_t *call = (uint32_t *)(so_mod.text_base + 0x2c0528);
    if (*call == 0x4BFE47FE && !port_flag("nofix_refresh")) {
        static const uint32_t nop = 0xE320F000;
        kuKernelCpuUnrestrictedMemcpy(call, &nop, 4);
        strcpy(r, "on");
    } else if (*call != 0x4BFE47FE)
        strcpy(r, "site differs");
    /* 2: push {r4-r6,lr}; mov r4,r0 */
    uintptr_t t = hook_at(0x212cb4, (uintptr_t)&tex_delete_hook, 0xE92D4070, 0xE1A04000, "nofix_rtdepth");
    if (t) {
        tex_delete_orig = (void *)t;
        strcpy(d, "on");
    }
    /* 3: push {r4-fp,lr}; sub sp,sp,#4 */
    uintptr_t t1 = hook_at(0x72a6c, (uintptr_t)&reloc_hook, 0xE92D4FF0, 0xE24DD004, "nofix_bones");
    uintptr_t t2 = hook_at(0xe9eb8, (uintptr_t)&addmm_hook, 0xE92D4FF0, 0xE24DD004, "nofix_bones");
    if (t1)
        reloc_orig = (void *)t1;
    if (t2)
        addmm_orig = (void *)t2;
    if (t1 || t2)
        sceClibSnprintf(b, sizeof(b), "%s%s", t1 ? "reloc " : "", t2 ? "add" : "");
    sceClibPrintf("[fix] engine fixes (MNBTool): random video refresh %s, render target depth delete %s, bone check %s\n",
                  r, d, b);
    /* 4 */
    const char *w = "off";
    void *const *ev = (void *const *)so_symbol(&so_mod, "hEvent_directx");
    const uint32_t *q = (const uint32_t *)so_symbol(&so_mod, "directx_calls");
    const uint32_t *site = (const uint32_t *)(so_mod.text_base + 0x242be0);
    if (port_flag("nofix_dxwake"))
        ;
    else if (!ev || !q || site[-2] != 0xE3E02000 || site[0] != 0xEBFE30A1)
        w = "site differs";
    else {
#ifdef WARBAND_RELEASE
        uintptr_t t4 = hook_at(0x1cee6c, (uintptr_t)&wait_hook, 0xE92D41F0, 0xE1A07000, "nofix_dxwake");
        if (t4) {
            wait_orig = (void *)t4;
#endif
            dx_q = q;
            dx_event = ev;
            w = "on";
#ifdef WARBAND_RELEASE
        }
#endif
    }
    /* 5: push {r4-fp,lr}; vpush {d8-d15} */
    const char *n = "off";
    notes_ctl_clear = (void *)so_symbol(&so_mod, "_ZN28rglWidget_gamepad_controller5clearEv");
    if (notes_ctl_clear == (void *)(so_mod.text_base + 0x129ce4)) {
        uintptr_t t5 = hook_at(0x2816d0, (uintptr_t)&notes_hook, 0xE92D4FF0, 0xED2D8B10, "nofix_notes");
        if (t5) {
            notes_orig = (void *)t5;
            n = "on";
        }
    }
    /* 6: push {r4-r8,lr}; mov r4,r0 */
    const char *ws = "off";
    uintptr_t t6 = hook_at(0x26bc44, (uintptr_t)&pop_hook, 0xE92D41F0, 0xE1A04000, "nofix_winstack");
    if (t6) {
        pop_orig = (void *)t6;
        ws = "on";
    }
    sceClibPrintf("[fix] GL wakeup %s, notes window %s, window stack %s\n", w, n, ws);
}

/* Resource registry sizes (rglResource_manager rgl_rm; offsets from MNBTool's module_resources.cpp),
 * logged at every mission setup start: a registry that only grows over a long session points at the
 * heap growth of issue #5. */
void enginefix_counts(const char *where) {
    static const uint8_t *rm;
    static const struct { uint16_t off; const char *name; } reg[] = {
        { 0x24, "mesh" }, { 0x440, "texture" }, { 0x458, "shader" }, { 0x470, "material" },
        { 0x47c, "body" }, { 0x488, "skeleton" }, { 0x494, "animation" },
    };
    if (!rm)
        rm = (const uint8_t *)so_symbol(&so_mod, "rgl_rm");
    if (!rm)
        return;
    char out[200];
    unsigned n = 0;
    for (unsigned i = 0; i < sizeof(reg) / sizeof(reg[0]) && n < sizeof(out) - 24; i++) {
        uintptr_t b = *(const uintptr_t *)(rm + reg[i].off), e = *(const uintptr_t *)(rm + reg[i].off + 4);
        n += sceClibSnprintf(out + n, sizeof(out) - n, " %s %u", reg[i].name, e >= b ? (unsigned)((e - b) / 4) : 0);
    }
    sceClibPrintf("[res] %s:%s\n", where, out);
}
