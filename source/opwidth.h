#ifndef OPWIDTH_H
#define OPWIDTH_H
#include <stdint.h>
/* opwidth.c: bytes from one operation of this Statement_block to the next */
extern int opwidth_on;
static inline int port_op_size(const uint8_t *blk) {
    return opwidth_on ? blk[9] : 152;
}
#endif
