#ifndef FASTSCR_H
#define FASTSCR_H
/* fastscr.c: script operations of any module run by a C interpreter instead of the engine's.
 * Off: ux0:data/warband/nofastscr. */
#include <stdint.h>
/* perfgame2.c h_P_RUNAUX, in place of the engine's run_aux: 1 = this block ran in C, *res is run_aux's
 * result; 0 = not ours, run the engine's */
int fastscr_run(uint8_t *blk, int ctx, int depth, const int *np, const int64_t *params, int *res);
/* verify mode, nativescr.c stays out of both: 1 = the engine's run of a checked block (all of it stays engine),
 * 2 = the logged run here */
extern int fastscr_busy;
void fastscr_init(int hooked);
/* strigspread.c: a call_script it put off, now (0: script operations run in the engine, nothing may be put off) */
int fastscr_late(uint8_t *blk, int ctx, int depth, int np, const int64_t *params);
int fastscr_plain(void); /* 1: on, no verify mode */
#endif
