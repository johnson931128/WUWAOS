#ifndef WUWAOS_HOST_CLOCK_H
#define WUWAOS_HOST_CLOCK_H
#include <stdint.h>
/* Synchronous WUFS tests must not enter the scheduler's timed write batch. */
static inline uint64_t clock_ticks(void) { return 0; }
static inline uint64_t clock_ms_ticks(unsigned long ms) { return ms * 10000UL; }
#endif
