/* BlockOS LinuxKPI: mutex. The kernel has no sleeping scheduler path for drivers yet, so a
 * mutex is a spinning lock: lock() busy-waits until the owner calls unlock(). */
#pragma once
#include "spinlock.h"

struct mutex { spinlock_t lock_; };
#define DEFINE_MUTEX(x) struct mutex x = { { 0 } }
static inline void mutex_init(struct mutex* m) { m->lock_.locked = 0; }
static inline void mutex_lock(struct mutex* m) { spin_lock(&m->lock_); }
static inline void mutex_unlock(struct mutex* m) { spin_unlock(&m->lock_); }
static inline int mutex_trylock(struct mutex* m) { return spin_trylock(&m->lock_); }
static inline int mutex_is_locked(struct mutex* m) { return m->lock_.locked != 0; }
