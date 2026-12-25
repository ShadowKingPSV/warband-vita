#ifndef WARBAND_MAPENTS_H
#define WARBAND_MAPENTS_H
/* mapents.c: the world map scene's rglScene::tick in C, with the next entities' memory fetched ahead. */
#include <stdint.h>
extern int mapents_on;
extern int mapents_rest; /* entities with nothing to do may rest (ptick.c: maps whose parties are updated in turns) */
void mapents_patch(void); /* perfgame2_patch: reads the switch, finds the entity class */
void mapents_setup(uint32_t vtable, uint32_t buf, int a, int b, int c);
void mapents_tick(uint32_t scene, uint32_t dt, uint64_t (*orig)(uint32_t, uint32_t));
void mapents_stats(uint32_t out[10]);
#endif
