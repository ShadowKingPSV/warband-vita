#ifndef MESHLOD_H
#define MESHLOD_H
#include <stdint.h>
/* meshlod.c: shorter index lists for distant models */
const uint8_t *meshlod_want(void); /* a drawn mesh whose data is asked for, NULL: no more */
void *meshlod_room(const uint8_t *mesh, uint32_t cn, uint32_t vn, uint32_t fn, int raw);
void meshlod_note(const uint8_t *mesh, const uint8_t *corners, uint32_t cn, const uint8_t *vertices, uint32_t vn, const uint8_t *faces, uint32_t fn);
int meshlod_known(const uint8_t *m); /* has it been looked at? */
void meshlod_never(const uint8_t *mesh);
void meshlod_go(int more);
void meshlod_forget(const uint8_t *mesh);
void meshlod_left_mission(void);
void meshlod_begin(void);
void meshlod_choose(uint8_t *rend, unsigned count);
void meshlod_early(void);
#endif
