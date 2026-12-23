/*
 * prsnav.c - gamepad navigation on the screens of PC mods.
 *
 * Presentation_window::create_window (0x2806ac) links EVERY overlay of a presentation, also texts
 * and pictures, to the next one whose other coordinate matches within 0.01, and puts the focus on
 * the last overlay made (0x280a38). The Android game's own screens are laid out for that. On a PC
 * mod's screen (Floris: character creation) the focus sits on a text, nothing is highlighted and
 * the D-pad leads nowhere, so the screen worked by touch only.
 *
 * With a mod loaded, after create_window the links are made again: only widgets that can be used
 * (buttons, combos, sliders, check boxes, text boxes, lists), each to the nearest one above, below,
 * left and right by its centre. The focus starts at the top one; when the same presentation is
 * built again (a value change restarts it) it stays on the same widget. A screen without such
 * widgets keeps the engine's links. Native is not touched. Off: ux0:data/warband/noprsnav.
 *
 * Window: +4 presentation id, +0x140 controller, +0x1c0/+0x1c4 widget vector. Controller and widget
 * offsets: see cbnav.c. activate (0x27ff44) is the only caller of create_window (0x27ff68).
 */
#include <stdint.h>
#include <string.h>
#include <psp2/kernel/clib.h>
#include <so_util/so_util.h>

extern so_module so_mod;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);
int port_flag(const char *name);
const char *port_module(void);

#define MAXW 512
#define F(p, o) (*(float *)((uint8_t *)(p) + (o)))
#define P(p, o) (*(uint8_t **)((uint8_t *)(p) + (o)))

static void (*cw_orig)(uint8_t *w);
static void (*check_orig)(uint8_t *w, float dt);
static void (*ctl_clear)(uint8_t *ctl);
static uint8_t *(*map_emplace)(void *tree, void *hint, const void *pc, void *ktuple, void *empty);

static uint8_t *use[MAXW];
static int nuse;
static int last_id = -1, seen_idx = -1;
static uint8_t *seen_cur;
static int logged;

static int wtype(uint8_t *wd) {
    return ((int (*)(void *))(*(void ***)wd)[0xec / 4])(wd);
}

/* 0 text/container, 4 image/mesh, 8 scrollable area, 13: never focused. */
static int usable(uint8_t *wd) {
    int t = wtype(wd);
    return t > 0 && t < 16 && t != 4 && t != 8 && t != 13 && !(wd[0x1bc] & 3) && F(wd, 0x1ac) > 0 && F(wd, 0x1b0) > 0;
}

static float fabs_(float x) { return x < 0 ? -x : x; }
static float cx(uint8_t *wd) { return F(wd, 0x19c) + F(wd, 0x1ac) * 0.5f; }
static float cy(uint8_t *wd) { return F(wd, 0x1a0) + F(wd, 0x1b0) * 0.5f; }

static int vec(uint8_t *w, uint8_t ***b) {
    *b = *(uint8_t ***)(w + 0x1c0);
    uint8_t **e = *(uint8_t ***)(w + 0x1c4);
    return *b && e > *b && e - *b < 8192 ? (int)(e - *b) : 0;
}

static void link_all(uint8_t *ctl) {
    for (int i = 0; i < nuse; i++) {
        uint8_t *a = use[i], *best[4] = { 0 };          /* left, right, up, down */
        float score[4] = { 1e9f, 1e9f, 1e9f, 1e9f }, ax = cx(a), ay = cy(a);
        for (int j = 0; j < nuse; j++) {
            float dx = cx(use[j]) - ax, dy = cy(use[j]) - ay, adx = fabs_(dx), ady = fabs_(dy);
            if (j == i)
                continue;
            if (ady > 0.01f) {
                int k = dy > 0 ? 2 : 3;
                float s = ady + 2 * adx;
                if (s < score[k])
                    score[k] = s, best[k] = use[j];
            }
            if (adx > 0.01f && ady < adx) {
                int k = dx < 0 ? 0 : 1;
                float s = adx + 3 * ady;
                if (s < score[k])
                    score[k] = s, best[k] = use[j];
            }
        }
        void *key = a, *ktuple = &key;
        uint32_t dummy = 0;
        uint8_t *node = map_emplace(ctl + 4, ctl + 8, &dummy, &ktuple, &dummy);
        if (node && P(node, 16) == a)
            for (int k = 0; k < 4; k++)
                P(node, 20 + 4 * k) = best[k];
    }
}

static void cw_hook(uint8_t *w) {
    int id = *(int *)(w + 4), keep = id == last_id ? seen_idx : -1;
    uint8_t *ctl = w + 0x140, **b;
    ctl_clear(ctl);     /* the engine leaves the links of widgets that are gone */
    cw_orig(w);
    last_id = id;
    seen_cur = NULL;
    seen_idx = -1;
    id = *(int *)(w + 4);

    int n = vec(w, &b);
    uint8_t *top = NULL;
    nuse = 0;
    for (int i = 0; i < n && nuse < MAXW; i++) {
        if (!b[i])
            continue;
        if (logged < 3)
            sceClibPrintf("[prsnav] p%d w%d type %d at %d,%d size %d,%d flags %X\n", id, i, wtype(b[i]), (int)(F(b[i], 0x19c) * 1000),
                          (int)(F(b[i], 0x1a0) * 1000), (int)(F(b[i], 0x1ac) * 1000), (int)(F(b[i], 0x1b0) * 1000), b[i][0x1bc]);
        if (!usable(b[i]))
            continue;
        use[nuse++] = b[i];
        if (!top || cy(b[i]) > cy(top) + 0.01f || (cy(b[i]) > cy(top) - 0.01f && cx(b[i]) < cx(top)))
            top = b[i];
    }
    logged++;
    if (nuse) {
        ctl_clear(ctl);
        link_all(ctl);
        uint8_t *cur = keep >= 0 && keep < n && b[keep] && usable(b[keep]) ? b[keep] : top;
        P(ctl, 0) = cur;
        P(ctl, 0x4c) = cur;
        *(int *)(ctl + 0x58) = 0;
    }
    if (logged < 40)
        sceClibPrintf("[prsnav] presentation %d: %d widgets, %d usable, focus kept %d\n", id, n, nuse, keep);
}

/* The window is deactivated (controller cleared) before a restart: remember the focus by its index. */
static void check_hook(uint8_t *w, float dt) {
    uint8_t *cur = P(w, 0x140), **b;
    if (cur && cur != seen_cur) {
        int n = vec(w, &b);
        seen_cur = cur;
        seen_idx = -1;
        for (int i = 0; i < n; i++)
            if (b[i] == cur)
                seen_idx = i;
    }
    check_orig(w, dt);
}

void prsnav_patch(void) {
    const char *m = port_module();
    if (!m || !strcmp(m, "Native") || port_flag("noprsnav")) {
        sceClibPrintf("[prsnav] off\n");
        return;
    }
    uintptr_t cw = so_symbol(&so_mod, "_ZN19Presentation_window13create_windowEv");      /* 0x2806ac */
    uintptr_t ck = so_symbol(&so_mod, "_ZN19Presentation_window5checkEf");              /* 0x27ff78 */
    ctl_clear = (void *)so_symbol(&so_mod, "_ZN28rglWidget_gamepad_controller5clearEv"); /* 0x129ce4 */
    map_emplace = (void *)so_symbol(&so_mod,
        "_ZNSt8_Rb_treeIP14rglWidget_baseSt4pairIKS1_20rglWidget_neighboursESt10_Select1stIS5_ESt4lessIS1_ESaIS5_EE"
        "22_M_emplace_hint_uniqueIJRKSt21piecewise_construct_tSt5tupleIJRS3_EESG_IJEEEEESt17_Rb_tree_iteratorIS5_E"
        "St23_Rb_tree_const_iteratorIS5_EDpOT_");                                         /* 0x13e798 */
    static const uint32_t cwx[2] = { 0xE92D4FF0, 0xE24DD0B4 }; /* push {r4-fp,lr}; sub sp,sp,#0xb4 */
    static const uint32_t ckx[2] = { 0xE92D4010, 0xE24DD008 }; /* push {r4,lr}; sub sp,sp,#8 */
    if (!cw || !ck || !ctl_clear || !map_emplace ||
        ((uint32_t *)ctl_clear)[0] != 0xE92D4830 || ((uint32_t *)ctl_clear)[1] != 0xE1A04000 ||
        ((uint32_t *)map_emplace)[0] != 0xE92D48F0 || ((uint32_t *)map_emplace)[1] != 0xE24DD008) {
        sceClibPrintf("[prsnav] symbols do not match, off\n");
        return;
    }
    check_orig = (void *)make_trampoline(ck, (uintptr_t)&check_hook, ckx);
    if (check_orig)
        cw_orig = (void *)make_trampoline(cw, (uintptr_t)&cw_hook, cwx);
    sceClibPrintf("[prsnav] gamepad navigation on mod screens: %s\n", cw_orig ? "on" : "OFF (hook failed)");
}
