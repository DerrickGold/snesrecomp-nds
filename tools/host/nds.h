// Host stand-in for <nds.h>, for tests that compile ARM7 sources on the development machine.
#ifndef SNESDS_HOST_NDS_H
#define SNESDS_HOST_NDS_H
#include <stdint.h>
static volatile uint16_t g_host_timer[4];
#define TIMER_DATA(n) (g_host_timer[(n)])
static inline void swiWaitForVBlank(void) {}
static inline void swiDelay(uint32_t n) { (void)n; }
#endif
