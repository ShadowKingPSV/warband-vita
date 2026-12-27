#ifndef WARBAND_MAPENTS_H
#define WARBAND_MAPENTS_H
/* mapents.c: the world map scene's rglScene::tick in C, with the next entities' memory fetched ahead. */
#include <stdint.h>
extern int mapents_on, mission_ents_on;
extern int mapents_rest; /* entities with nothing to do may rest (ptick.c: maps whose parties are updated in turns) */
void mapents_patch(void); /* perfgame2_patch: reads the switch, finds the entity class */
void mapents_setup(uint32_t vtable, uint32_t buf, int a, int b, int c);
void mapents_tick(uint32_t scene, uint32_t dt, uint64_t (*orig)(uint32_t, uint32_t));
void mission_ents_tick(uint32_t scene, uint32_t dt, uint64_t (*orig)(uint32_t, uint32_t)); /* the same for a mission's scene */
void mapents_forget(void); /* another scene may come to the same address */
void mapents_stats(uint32_t out[10]);

/* entdraw.c: what drawing an entity at rest needs, 64 bytes each, beside the table of the ticks */
typedef struct {
    float b[4], e[3][4]; /* its box in the world: one corner and the three edges; in the fourth numbers its x, y, z and size */
} me_row;
enum { ROW_NONE, ROW_OK, ROW_BOX, ROW_ENGINE }; /* not looked at yet; one model, may be used; only its box; the engine draws it as always */
typedef struct {
    uint32_t n, scene; /* entities of the last tick; 0: none */
    const uint32_t *who;
    const uint8_t *idle;
    uint8_t *state;
    uint32_t *key;
    me_row *row; /* 0: no memory for them */
    uint32_t cap;
} me_draw;
extern me_draw ments;
void entdraw_patch(void);
#endif
