/* host build of source/fastscr.c (extras/scripts/fastscr_test.sh) */
#include <stdio.h>
#include <stdint.h>
#define LOG fh_log
#ifdef FS_ARM
#define SNPRINTF(...) 0
#define NOW() 0u
#else
#define SNPRINTF snprintf
#define NOW() (fh_now++)
#endif
#define SQRTF sqrtf
#define EP(v) ((uint8_t *)(uintptr_t)(uint32_t)(v))
#ifdef FS_NOTRACE
#define FS_TRACE(blk, k)
#else
#define FS_TRACE(blk, k) fh_trace((uint32_t)(uintptr_t)(blk), k)
#endif
extern uint32_t fh_now;
extern int opwidth_on, fh_ncheck;
int fh_log(const char *f, ...) __attribute__((format(printf, 1, 2)));
void fh_trace(uint32_t blk, int k);
void opwidth_parse(uint8_t *blk);
static inline int port_op_size(const uint8_t *blk) {
    return opwidth_on ? blk[9] : 152;
}
#define sp_on 0
#define sp_enter(b, r) 0
#define sp_leave(t) ((void)(t))
#define longscript_enter(b) 0
#define longscript_leave(d) ((void)(d))
#define nscr_has(id) 0
#define nscr_checking() 0
#define nscr_pre(...) 0
#define nscr_post(r) ((void)(r))
#define nscr_leave() ((void)0)
