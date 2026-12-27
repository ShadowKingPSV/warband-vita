/*
 * options_patch.c - one row of the engine's Options window becomes a port setting, and the
 * window saves what it changes.
 *
 * The Options window is hardcoded C++ (Options_window::activate builds every row and
 * Options_window::check stores each changed value straight into the rglConfig object
 * `rgl_config`). Adding a row would mean new engine UI code, so a low-value checkbox is reused:
 *
 *   "Report Casualties" (rgl_config+0x60)       -> "Cheats" / "Hileler"
 *       now loads/stores +0xC4 (cheat_mode: parsed by rglConfig::process_item 0x33486c,
 *       read live every frame, saved by rglConfig::write; shipped rgl_config.txt has 0).
 *       cheat.c puts the engine's Ctrl cheats on SELECT + a button while it is on.
 *       Not patched with ux0:data/warband/nocheat.
 *
 * The old field keeps its saved value (casualty messages stay on). The label comes from
 * vtext_table.h (ui_report_casualties).
 *
 * Up to v2.0 three more rows were reused: damage (High Quality Textures, +0xd8 use_pixel_shaders),
 * shot difficulty (Front Touch Screen, +0x150 enable_gamepad_vibration) and experience (Türkçe). They
 * are the game's own again; the settings screen (launcher.c) has those settings and writes the same
 * two keys to rgl_config.txt before the engine reads it.
 *
 * Options_window::deactivate also saves rgl_config.txt: the engine itself only writes it
 * on a clean exit, so Options changes were lost when the game was closed from LiveArea.
 *
 * Addresses and words come from a static analysis of the engine; every
 * patch checks the original words first and is skipped on a mismatch.
 */
#include <stdint.h>
#include <stdio.h>
#include <psp2/kernel/clib.h>
#include <so_util/so_util.h>
#include <kubridge.h>
#include "bootcuts.h"

/* Vita3K has no kubridge (see patch.c): the .so text is still writable here. */
#ifdef VITA3K_BUILD
#define kuKernelCpuUnrestrictedMemcpy(d, s, n) sceClibMemcpy((d), (s), (n))
#endif

extern so_module so_mod;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);
int fclose_soloader(FILE *f);

static uintptr_t cfg;                                   /* rgl_config object */
static void *(*open_pcf)(void *bg, const char *name, const char *mode);
static void (*cfg_write)(void *cfg, FILE *f);
static void *basic_game;

static void (*opt_deact_orig)(void *w);
static int cheat_row;                                   /* 1 when the cheats row patch is in */

static void opt_deact_hook(void *w) {
    opt_deact_orig(w);
    if (open_pcf && cfg_write && basic_game) {
        FILE *f = open_pcf(basic_game, "rgl_config.txt", "w");
        if (f) {
            cfg_write((void *)cfg, f);
            fclose_soloader(f);
        }
    }
    if (cheat_row)
        sceClibPrintf("[opts] cheats %s\n", *(volatile int *)(cfg + 0xC4) ? "on" : "off");
}

static int patch_pair(uintptr_t a, uint32_t a_old, uint32_t a_new, uintptr_t b, uint32_t b_old, uint32_t b_new) {
    if (*(uint32_t *)a != a_old || *(uint32_t *)b != b_old)
        return 0;
    kuKernelCpuUnrestrictedMemcpy((void *)a, &a_new, 4);
    kuKernelCpuUnrestrictedMemcpy((void *)b, &b_new, 4);
    return 1;
}

void options_patch(void) {
    cfg = so_symbol(&so_mod, "rgl_config");
    uintptr_t act = so_symbol(&so_mod, "_ZN14Options_window8activateEv");   /* 0x2a9a18 */
    uintptr_t chk = so_symbol(&so_mod, "_ZN14Options_window5checkEf");      /* 0x2aeaf0 */
    uintptr_t de = so_symbol(&so_mod, "_ZN14Options_window10deactivateEv"); /* 0x2a99e4 */
    open_pcf = (void *)so_symbol(&so_mod, "_ZN10Basic_game25open_personal_common_fileEPcS0_");
    cfg_write = (void *)so_symbol(&so_mod, "_ZN9rglConfig5writeEP7__sFILE");
    basic_game = (void *)so_symbol(&so_mod, "basic_game");
    if (!cfg || !act || !chk || !de) {
        sceClibPrintf("[opts] symbols missing, Options rows unchanged\n");
        return;
    }

    static const uint32_t dx[2] = { 0xE92D4800, 0xE3A01001 }; /* push {fp,lr}; mov r1,#1 */
    opt_deact_orig = (void *)make_trampoline(de, (uintptr_t)&opt_deact_hook, dx);
    if (!opt_deact_orig) {
        sceClibPrintf("[opts] deactivate hook failed, Options rows unchanged\n");
        return;
    }
    /* Cheats: ldr r1,[sl,#0x60] -> #0xc4 ; str r0,[r1,#0x60] -> #0xc4 (rows at 0x2ad578 / 0x2af2c8) */
    if (!port_flag("nocheat"))
        cheat_row = patch_pair(act + 0x3B60, 0xE59A1060, 0xE59A10C4, chk + 0x7D8, 0xE5810060, 0xE58100C4);
    sceClibPrintf("[opts] cheats row %s, config save on close\n",
                  cheat_row ? "on" : port_flag("nocheat") ? "off (nocheat)" : "OFF");
}
