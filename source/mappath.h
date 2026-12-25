#ifndef MAPPATH_H
#define MAPPATH_H
#include <stdint.h>
#define HEAP_N 16384 /* faces waiting to be looked at; more: the engine searches */
#define WAY_N 8192   /* the engine's buffer for the way */
void mappath_forget(void); /* a map was built: copy it again */
void mappath_drop(void);   /* give the copy's memory back */
int mappath_made(void);    /* 0: not since then */
int mappath_ready(uint32_t mf);
int mappath_reaches(int a, int b);
int mappath_find(uint32_t mf, int a, int b, int player, int *face, float *point, int *len, int *steps);
#endif
