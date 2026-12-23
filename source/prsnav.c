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
 * Left/right on a combo (type 5) or number box (type 11) changes its value, as the engine itself
 * does for its own combo labels and sliders (0x128618..0x128908): Cross only opens the combo's list,
 * and the D-pad cannot enter it. The controller does not tell the direction afterwards, so these
 * widgets get two marker widgets as left/right neighbours: prsnav_step, called right after update()
 * (focusscroll.c), sees which one the focus went to, puts it back and changes the value.
 *
 * Custom Battle (Quick_battle_window, cbnav.c): a mod with its own designer (Floris, 1257AD) has none
 * of the Android gamepad operations modui.c copies for the others, so the screen has no links at all.
 * prsnav_qb, called around that window's check(), links it when the controller is empty (first build
 * and after every restart) in the three layers of the Android screen: middle, right (R), left (L).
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
static uint8_t *mark[MAXW][2];     /* combo / number box: its left and right markers */
static int nuse;
static uint8_t *nav_ctl;
static void (*combo_set)(void *w, int v), (*num_set)(void *w, int v);
static int (*num_get)(void *w);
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

/* After rglWidget_gamepad_controller::update: the focus was on `was`. */
void prsnav_step(uint8_t *ctl, uint8_t *was) {
    uint8_t *cur = P(ctl, 0);
    if (!cw_orig || !was || cur == was || ctl != nav_ctl)
        return;
    int i = 0;
    while (i < nuse && use[i] != was)
        i++;
    if (i == nuse || !mark[i][0] || (cur != mark[i][0] && cur != mark[i][1]))
        return;
    int d = cur == mark[i][1] ? 1 : -1;
    P(ctl, 0) = was;
    if (wtype(was) == 5) {
        int n = (int)(P(was, 0x2e0) - P(was, 0x2dc)) / 144, v = *(int *)(was + 0x2b0);
        if (n < 2)
            return;
        combo_set(was, (v + d + n) % n);
    } else {
        int v = num_get(was);
        num_set(was, v + d);
        if (num_get(was) == v)
            return;
        was = P(was, 0x36c); /* the box's events are its inner text box's (get_event 0x1d2414) */
    }
    ((void (*)(void *, int))(*(void ***)was)[0x60 / 4])(was, 0x10000); /* value changed */
}

/* Links use[from..nuse) in the given layer. */
static void link_all(uint8_t *ctl, uint8_t **all, int n, int layer, int from) {
    nav_ctl = ctl;
    for (int i = from; i < nuse; i++) {
        uint8_t *a = use[i], *best[4] = { 0 };          /* left, right, up, down */
        float score[4] = { 1e9f, 1e9f, 1e9f, 1e9f }, ax = cx(a), ay = cy(a);
        for (int j = from; j < nuse; j++) {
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
        mark[i][0] = mark[i][1] = NULL;
        int t = wtype(a);
        if ((t == 5 && combo_set) || (t == 11 && num_set && num_get)) {
            uint8_t *m[2] = { 0 };
            for (int j = 0, k = 0; j < n && k < 2; j++)
                if (all[j] && all[j] != a && all[j] != best[2] && all[j] != best[3] && !(all[j][0x1bc] & 3))
                    m[k++] = all[j];
            if (m[1]) {
                best[0] = mark[i][0] = m[0];
                best[1] = mark[i][1] = m[1];
            }
        }
        void *key = a, *ktuple = &key;
        uint32_t dummy = 0;
        uint8_t *node = map_emplace(ctl + 4 + 24 * layer, ctl + 8 + 24 * layer, &dummy, &ktuple, &dummy);
        if (node && P(node, 16) == a)
            for (int k = 0; k < 4; k++)
                P(node, 20 + 4 * k) = best[k];
    }
}

static void cw_hook(uint8_t *w) {
    int id = *(int *)(w + 4), keep = id == last_id ? seen_idx : -1;
    uint8_t *ctl = w + 0x140, **b;
    nav_ctl = NULL;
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
        link_all(ctl, b, n, 0, 0);
        uint8_t *cur = keep >= 0 && keep < n && b[keep] && usable(b[keep]) ? b[keep] : top;
        P(ctl, 0) = cur;
        P(ctl, 0x4c) = cur;
        *(int *)(ctl + 0x58) = 0;
    }
    if (logged < 40)
        sceClibPrintf("[prsnav] presentation %d: %d widgets, %d usable, focus kept %d\n", id, n, nuse, keep);
}

void prsnav_qb(uint8_t *w, int after) {
    static int idx = -1, lay;
    uint8_t *ctl = w + 0x140, **b;
    if (!cw_orig)
        return;
    int n = vec(w, &b);
    if (!after) {
        uint8_t *cur = P(ctl, 0);
        idx = -1;
        lay = *(int *)(ctl + 0x58);
        for (int i = 0; cur && i < n; i++)
            if (b[i] == cur)
                idx = i;
        return;
    }
    if (!n || n > MAXW || *(int *)(ctl + 24) || *(int *)(ctl + 48) || *(int *)(ctl + 72)) /* map sizes */
        return;
    nuse = 0;
    for (int l = 0; l < 3; l++) {
        int from = nuse;
        uint8_t *top = NULL;
        for (int i = 0; i < n; i++) {
            if (!b[i] || !usable(b[i]) || (cx(b[i]) < 0.33f ? 2 : cx(b[i]) > 0.67f ? 1 : 0) != l)
                continue;
            use[nuse++] = b[i];
            if (!top || cy(b[i]) > cy(top) + 0.01f)
                top = b[i];
        }
        if (!top)
            continue;
        link_all(ctl, b, n, l, from);
        P(ctl, 0x4c + 4 * l) = top;
        if (l == 0)
            P(ctl, 0) = top, *(int *)(ctl + 0x58) = 0;
    }
    if (idx >= 0 && idx < n && lay >= 0 && lay < 3 && b[idx] && usable(b[idx]) &&
        (cx(b[idx]) < 0.33f ? 2 : cx(b[idx]) > 0.67f ? 1 : 0) == lay)
        P(ctl, 0) = b[idx], *(int *)(ctl + 0x58) = lay;
    static int said;
    if (said < 4) {
        said++;
        sceClibPrintf("[prsnav] custom battle: %d widgets, %d linked, focus kept %d in layer %d\n", n, nuse, idx, lay);
    }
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
    combo_set = (void *)so_symbol(&so_mod, "_ZN15rglCombo_button11set_value_iEi");       /* 0x1b9844 */
    num_set = (void *)so_symbol(&so_mod, "_ZN13rglNumber_box11set_value_iEi");           /* 0x1d23e4 */
    num_get = (void *)so_symbol(&so_mod, "_ZN13rglNumber_box11get_value_iEv");           /* 0x1d23fc */
    check_orig = (void *)make_trampoline(ck, (uintptr_t)&check_hook, ckx);
    if (check_orig)
        cw_orig = (void *)make_trampoline(cw, (uintptr_t)&cw_hook, cwx);
    sceClibPrintf("[prsnav] gamepad navigation on mod screens: %s\n", cw_orig ? "on" : "OFF (hook failed)");
}
