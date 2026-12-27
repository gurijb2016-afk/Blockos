/* BlockOS LinuxKPI: spinlocks with the Linux names. Interrupts are masked with the RFLAGS.IF
 * value saved in the "flags" argument, like spin_lock_irqsave(). */
#pragma once
#include "types.h"

typedef struct spinlock { volatile int locked; } spinlock_t;
#define DEFINE_SPINLOCK(x) spinlock_t x = { 0 }
#define spin_lock_init(l) do { (l)->locked = 0; } while (0)

static inline void spin_lock(spinlock_t* l)
{
    while (__sync_lock_test_and_set(&l->locked, 1)) __asm__ volatile("pause");
}
static inline void spin_unlock(spinlock_t* l) { __sync_lock_release(&l->locked); }
static inline int spin_trylock(spinlock_t* l) { return !__sync_lock_test_and_set(&l->locked, 1); }

static inline void spin_lock_irqsave(spinlock_t* l, unsigned long* flags)
{
    unsigned long f;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(f) : : "memory");
    *flags = f;
    spin_lock(l);
}
static inline void spin_unlock_irqrestore(spinlock_t* l, unsigned long flags)
{
    spin_unlock(l);
    __asm__ volatile("pushq %0; popfq" : : "r"(flags) : "memory", "cc");
}
#define spin_lock_irq(l) do { spin_lock(l); __asm__ volatile("cli" ::: "memory"); } while (0)
#define spin_unlock_irq(l) do { __asm__ volatile("sti" ::: "memory"); spin_unlock(l); } while (0)
