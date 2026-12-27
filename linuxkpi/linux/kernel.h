/* BlockOS LinuxKPI: umbrella header for drivers (the Linux <linux/kernel.h> subset). */
#pragma once
#include "types.h"
#include "errno.h"
#include "printk.h"
#include "slab.h"
#include "spinlock.h"
#include "mutex.h"
#include "list.h"
#include "jiffies.h"

#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define max(a, b) ((a) > (b) ? (a) : (b))
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define max_t(t, a, b) ((t)(a) > (t)(b) ? (t)(a) : (t)(b))
#define BIT(n) (1UL << (n))
#define GENMASK(h, l) (((~0UL) << (l)) & (~0UL >> (63 - (h))))
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#define ALIGN(x, a) (((x) + ((a) - 1)) & ~((a) - 1))
#define IS_ENABLED(x) 0

#define BUG() do { printk(KERN_EMERG "BUG at %s:%d\n", __FILE__, __LINE__); for (;;) __asm__ volatile("hlt"); } while (0)
#define BUG_ON(c) do { if (unlikely(c)) BUG(); } while (0)
#define WARN_ON(c) ({ int _w = !!(c); if (unlikely(_w)) printk(KERN_WARNING "WARN at %s:%d\n", __FILE__, __LINE__); _w; })
