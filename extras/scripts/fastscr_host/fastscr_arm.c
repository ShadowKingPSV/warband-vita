/* source/fastscr.c for the emulator (modes 3 and 4 of fastscr_test): the code the Vita runs, called from run_aux's entry */
#include "../../../source/fastscr.c"
int opwidth_on = 1;
int run_aux_orig(uint8_t *blk, int ctx, int depth, const int *np, const int64_t *params, int u);
int fs_hook(uint8_t *blk, int ctx, int depth, const int *np, const int64_t *params, int u) {
    int r;
    return fastscr_run(blk, ctx, depth, np, params, &r) ? r : run_aux_orig(blk, ctx, depth, np, params, u);
}
