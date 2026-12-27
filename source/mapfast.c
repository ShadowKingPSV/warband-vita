/*
 * mapfast.c - the world map's time runs faster while L + R are held (Ctrl + Space on PC).
 *
 * Map_window::check hands the frame's time to Game::tick, which moves the parties, the clock and the
 * triggers. That one call goes through map_tick: with L + R held (fndk_controls.cpp, only while the map
 * is the top window) it gets the time multiplied. Camera, menus and the rest of the frame keep the real
 * time, and a paused map stays paused. The call and the idea are from warband_nx (MIT, Kaays).
 *
 * How many times: ux0:data/warband/mapspeed.txt, one number (0 = off, 2-8), written by the settings
 * screen; 4 without the file.
 */
#include <stdint.h>
#include <stdlib.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/clib.h>
#include <so_util/so_util.h>
#include "ptick.h"
#include "mapfast.h"

extern so_module so_mod;
extern volatile int fndk_map_fast, fndk_map_fast_on; /* fndk_controls.cpp */

static void (*game_tick)(void *game, float dt);
static float times;

int mapfast_read(void) {
    char b[8] = { 0 };
    SceUID fd = sceIoOpen("ux0:data/warband/mapspeed.txt", SCE_O_RDONLY, 0);
    if (fd < 0)
        return MAPFAST_DEFAULT;
    int n = sceIoRead(fd, b, sizeof(b) - 1);
    sceIoClose(fd);
    if (n <= 0 || b[0] < '0' || b[0] > '9')
        return MAPFAST_DEFAULT;
    int v = atoi(b);
    return v < 2 ? 0 : v > 8 ? 8 : v;
}

static void map_tick(void *game, float dt) {
    static int was;
    int fast = fndk_map_fast;
    if (fast != was) {
        was = fast;
        sceClibPrintf("[mapfast] %s\n", fast ? "faster" : "normal");
    }
    game_tick(game, fast ? dt * times : dt);
}

void mapfast_patch(void) {
    int v = mapfast_read(), ok = 0;
    if (v) {
        times = (float)v;
        game_tick = (void (*)(void *, float))(so_mod.text_base + 0x32ac88);
        ok = ptick_patch_call(0x322d94, 0x32ac88, (uintptr_t)&map_tick);
        fndk_map_fast_on = ok;
    }
    sceClibPrintf("[mapfast] L+R on the world map: %s x%d\n", !v ? "off" : ok ? "on" : "NOT hooked", v);
}
