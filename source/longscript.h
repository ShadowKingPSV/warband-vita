#ifndef LONGSCRIPT_H
#define LONGSCRIPT_H
#include <stdint.h>
int longscript_enter(const uint8_t *blk);
void longscript_leave(int d);
void longscript_init(void);
#endif
