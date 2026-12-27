/* BlockOS LinuxKPI: time. jiffies counts HZ ticks since boot, derived from the HPET clock. */
#pragma once
#include "types.h"

#define HZ 1000u

#ifdef __cplusplus
extern "C" {
#endif
u64 blockos_kpi_monotonic_us(void);
void udelay(unsigned long usecs);
#ifdef __cplusplus
}
#endif

static inline unsigned long jiffies_now(void) { return (unsigned long)(blockos_kpi_monotonic_us() / (1000000u / HZ)); }
#define jiffies jiffies_now()
static inline void msleep(unsigned int ms) { udelay((unsigned long)ms * 1000u); }
static inline void usleep_range(unsigned long min, unsigned long max) { (void)max; udelay(min); }
#define msecs_to_jiffies(m) ((unsigned long)(m) * HZ / 1000u)
#define jiffies_to_msecs(j) ((unsigned long)(j) * 1000u / HZ)
