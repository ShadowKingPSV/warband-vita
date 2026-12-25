/* host build of source/mappath.c (mappath_test.c): guest memory is mapped below 4 GB */
#ifndef MAPPATH_HOST_H
#define MAPPATH_HOST_H
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#define PA(a) ((void *)(uintptr_t)(uint32_t)(a))
#define PLD(a) ((void)(a))
#endif
