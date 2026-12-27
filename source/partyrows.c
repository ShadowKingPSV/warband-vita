/*
 * partyrows.c - the party screen forgets the rows of the last exchange screen.
 *
 * Party_window keeps its row buttons in two boards of 2 x 512 pointers (troops, prisoners): the own
 * party at +0x250, the other side (loot, garrison) at +0x1250. build_party_board clears the lists of the
 * board it builds; the own party screen (window type 0 or 5) does not build the second one, so its
 * lists still name the deleted buttons of the exchange before it. activate (0x2eb0dc..0x2eb10c) then
 * takes the first of them (+0x1250, else the first prisoner, +0x1a50) as the first widget of gamepad
 * layer 0, and L/R to that layer reads freed memory: a crash in set_active_widget_to_highlight
 * (0x214fb8), seen after a battle where only prisoners were offered.
 *
 * activate deletes all widgets first (0x2e81cc), so the lists of the other side are emptied before it.
 */
#include <stdint.h>
#include <string.h>
#include <psp2/kernel/clib.h>
#include <so_util/so_util.h>

extern so_module so_mod;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);

#define ROWS_OTHER 0x1250
#define ROWS_BYTES 0x1000 /* 512 troops, 512 prisoners */

static void (*activate_orig)(uint8_t *w);

static void activate_hook(uint8_t *w) {
    if (*(void **)(w + ROWS_OTHER) || *(void **)(w + ROWS_OTHER + ROWS_BYTES / 2))
        sceClibPrintf("[party] rows of the last exchange dropped (screen type %d)\n", *(int *)(w + 4));
    memset(w + ROWS_OTHER, 0, ROWS_BYTES);
    activate_orig(w);
}

void partyrows_patch(void) {
    static const uint32_t ex[2] = { 0xE92D4FF0, 0xED2D8B06 }; /* push {r4-fp,lr}; vpush {d8-d10} */
    uintptr_t fn = so_symbol(&so_mod, "_ZN12Party_window8activateEv"); /* 0x2e8180 */
    if (fn)
        activate_orig = (void *)make_trampoline(fn, (uintptr_t)&activate_hook, ex);
    sceClibPrintf("[party] old rows dropped: %s\n", activate_orig ? "on" : "OFF (hook failed)");
}
