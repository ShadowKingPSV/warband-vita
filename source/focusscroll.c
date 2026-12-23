/*
 * focusscroll.c - a scrolling list follows the gamepad focus.
 *
 * The D-pad moves the focus through every row of a list, also the rows outside its visible part,
 * and the list stays where it is: in a game menu longer than the screen (camp menus of PC mods such
 * as Rigale) the selection disappeared below the last visible row and could not be used.
 *
 * After rglWidget_gamepad_controller::update (0x127690), when the focused widget has changed: if one
 * of its parents is the board of a rglScrollable_widget and the widget is not fully inside the
 * visible part, the scrollbar value is set so that it is, as the engine's own stick scroll does it
 * (Menu_window::check 0x292014..0x29225c: value at +0x2bc, then the changed event 0x10000). The
 * stick scroll itself is unchanged: nothing is done while the focus stays on the same widget.
 *
 * rglScrollable_widget (type 8): +0x73c vertical scrollbar, +0x744 it is in use, +0x748 board,
 * +0x1b0 visible height. tick (0x1bc7a8): bottom of the visible part, in board coordinates (y grows
 * up) = b0 + f * (board height - b0 - visible height), f = scrollbar value 0..1 between +0x2c0 and
 * +0x2c4, b0 = board +0x1b8. Widget: +0x1a8 y in the parent, +0x1b0 height, +0x2a8 parent.
 * Off: ux0:data/warband/nofocusscroll.
 */
#include <stdint.h>
#include <psp2/kernel/clib.h>
#include <so_util/so_util.h>

extern so_module so_mod;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);
int port_flag(const char *name);

#define F(p, o) (*(float *)((uint8_t *)(p) + (o)))
#define P(p, o) (*(uint8_t **)((uint8_t *)(p) + (o)))

void prsnav_step(uint8_t *ctl, uint8_t *was);    /* prsnav.c */

static int (*update_orig)(uint8_t *ctl, int window); /* rows moved: Options and the tactical window scroll by it */
static uint8_t *last_cur, *last_ctl;
static int logged;

static int wtype(uint8_t *w) {
    return ((int (*)(void *))(*(void ***)w)[0xec / 4])(w);
}

static void follow(uint8_t *cur) {
    float y = 0, h = F(cur, 0x1b0);
    uint8_t *w = cur;
    for (int depth = 0; depth < 8; depth++) {
        uint8_t *up = P(w, 0x2a8);
        if (!up)
            return;
        y += F(w, 0x1a8);
        if (P(up, 0x2a8) && wtype(P(up, 0x2a8)) == 8 && P(P(up, 0x2a8), 0x748) == up) {
            uint8_t *sw = P(up, 0x2a8), *sb = P(sw, 0x73c);
            if (!sb || !*(int *)(sw + 0x744))
                return;
            float view = F(sw, 0x1b0), b0 = F(up, 0x1b8), room = F(up, 0x1b0) - b0 - view;
            float lo = F(sb, 0x2c0), hi = F(sb, 0x2c4);
            if (!(room > 0) || !(hi > lo) || !(view > 0))
                return;
            float at = b0 + (F(sb, 0x2bc) - lo) / (hi - lo) * room, to = at;
            if (y < at)
                to = y;
            else if (y + h > at + view)
                to = y + h - view;
            if (to == at)
                return;
            float f = (to - b0) / room;
            f = f < 0 ? 0 : f > 1 ? 1 : f;
            F(sb, 0x2bc) = lo + f * (hi - lo);
            ((void (*)(void *, int))(*(void ***)sb)[0x60 / 4])(sb, 0x10000);
            if (logged < 6) {
                logged++;
                sceClibPrintf("[fscroll] row y %d h %d of %d, view %d: %d -> %d (x1000)\n", (int)(y * 1000), (int)(h * 1000),
                              (int)(F(up, 0x1b0) * 1000), (int)(view * 1000), (int)(at * 1000), (int)(to * 1000));
            }
            return;
        }
        w = up;
    }
}

static int update_hook(uint8_t *ctl, int window) {
    uint8_t *was = *(uint8_t **)ctl;
    int rows = update_orig(ctl, window);
    prsnav_step(ctl, was);
    uint8_t *cur = *(uint8_t **)ctl;
    if (cur == last_cur && ctl == last_ctl)
        return rows;
    last_cur = cur;
    last_ctl = ctl;
    if (cur)
        follow(cur);
    return rows;
}

void focusscroll_patch(void) {
    if (port_flag("nofocusscroll")) {
        sceClibPrintf("[fscroll] off\n");
        return;
    }
    static const uint32_t ex[2] = { 0xE92D4FF0, 0xE24DD024 };
    uintptr_t fn = so_symbol(&so_mod, "_ZN28rglWidget_gamepad_controller6updateE12Game_windows");
    if (fn)
        update_orig = (void *)make_trampoline(fn, (uintptr_t)&update_hook, ex);
    sceClibPrintf("[fscroll] lists follow the focus: %s\n", update_orig ? "on" : "OFF (hook failed)");
}
