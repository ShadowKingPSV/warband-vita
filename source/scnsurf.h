#ifndef SCNSURF_H
#define SCNSURF_H
#include <stdint.h>
void scnsurf_patch(void);              /* so_patch */
void scnsurf_begin(void *mission, int whole); /* a scene's setup starts; whole: it keeps the engine's whole surface */
void scnsurf_choose(int whole);        /* the same, once the size of its terrain is known */
int scnsurf_thin(void);                /* 1: the scene's surface is thinned, no character shadows */
int scnsurf_terrain(uint8_t *mf);      /* build_manifold's recompute is done; 1: no prop faces will come */
int scnsurf_again(const uint8_t *mf);  /* setup_battle_scene's recompute: 1: nothing new in it */
unsigned scnsurf_props(void);          /* objects with a body in the scene now set up */
void scnsurf_done(const char *scene);  /* the setup is over: the terrain's points go, one log line */
#endif
