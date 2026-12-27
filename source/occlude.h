#ifndef OCCLUDE_H
#define OCCLUDE_H
#include <stdint.h>
/* occlude.c: what stands behind walls is not drawn */
typedef struct {
    const float *v;    /* x y z */
    const uint16_t *t;
    uint16_t nv, nt;   /* nv at most 1024 */
} occ_shape;
int occlude_start(void);
int occlude_on(void);
void occlude_reset(void);
int occlude_view(const uint8_t *ctx, float h);
void occlude_take(const occ_shape *s, const float *frame, const float *mid, float r, float dist);
void occlude_go(void);
void occlude_frame(int many);
int occlude_from(const float *cam);
int occlude_hidden(const float *mn, const float *mx, const float *m);
int occlude_row(const float *r); /* the box as entdraw.c keeps it: a corner and three edges */
#endif
