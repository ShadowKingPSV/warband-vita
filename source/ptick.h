#ifndef WARBAND_PTICK_H
#define WARBAND_PTICK_H
/* ptick.c: exact Party::tick speedups on the world map (prefetch, set_factor and
 * get_quad_at_point in C, libm memo, fast l2f, label rebuild budget). */
#include <stdint.h>
void ptk_patch(int gtick_ok);      /* hitch_patch: install hooks and call-site patches (gtick_ok: Game::tick hooked) */
int ptk_party_hook_wanted(void);   /* Party::tick hook needed (prefetch, memo or label budget on) */
void ptk_gtick(uintptr_t game);    /* Game::tick start (outermost), game = this */
void ptk_enter(uintptr_t party);   /* before Party::tick */
int ptk_turn(uintptr_t party, uint32_t *dt); /* after ptk_enter; 1: skip this Party::tick */
int ptk_camera(float out[3]);
void ptk_turn_stats(unsigned *skip, unsigned *all);
void ptk_leave(void);              /* after Party::tick */
int ptick_patch_call(uint32_t site, uint32_t target, uintptr_t fn); /* a "bl target" of the engine goes to fn; 0: not as expected */
uintptr_t ptk_l2f_addr(void);      /* dynlib.c: the engine's __aeabi_l2f, 0 = keep libgcc's */
unsigned ptick_labels_release(unsigned *count); /* memgov_g1: the map's name labels go, made again on the map */
void ptick_map_gone(void);         /* main menu: no map, no parties */
extern volatile int ptk_labels_out;
void ptick_gqidx_release(void);    /* memgov_setup_begin: frees the get_quad sub-cell index (map only) */
#endif
