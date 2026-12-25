/* host build of source/mapents.c (mapents_test.c): guest memory is mapped below 4 GB, engine code runs in the emulator */
#ifndef MAPENTS_HOST_H
#define MAPENTS_HOST_H
#include <stdint.h>
#define PA(a) ((void *)(uintptr_t)(uint32_t)(a))
#define CALL(fn, a, b, c, d) me_call(fn, a, b, c, d)
#define PLD(a) me_pld(a)
#define NOW() 0u
#define BASE() 0x10000000u
uint32_t me_call(uint32_t fn, uint32_t a, uint32_t b, uint32_t c, uint32_t d);
void me_pld(uint32_t a);
#endif
