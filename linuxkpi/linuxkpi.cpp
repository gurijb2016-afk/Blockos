// BlockOS LinuxKPI: implementation of the Linux kernel API subset declared in linuxkpi/linux/*.h.
// Maps Linux allocation, logging and timing calls onto BlockOS services.

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "allocator.hpp"
#include "serial.hpp"
#include "hpet_timer.hpp"
#include "linux/slab.h"
#include "linux/printk.h"
#include "linux/jiffies.h"
#include "linux/kernel.h"

// ------------------------------------------------------------
// Memory
// ------------------------------------------------------------

extern "C" void* kmalloc(size_t size, gfp_t flags)
{
    (void)flags; // BlockOS has one heap; GFP flags carry no meaning yet.
    if (size == 0) return nullptr;
    return allocator::alloc(size, 16);
}

extern "C" void* kzalloc(size_t size, gfp_t flags)
{
    void* p = kmalloc(size, flags);
    if (p) memset(p, 0, size);
    return p;
}

extern "C" void* kcalloc(size_t n, size_t size, gfp_t flags)
{
    if (size && n > ((size_t)-1) / size) return nullptr;
    return kzalloc(n * size, flags);
}

// krealloc is intentionally not provided: allocator::alloc does not expose block sizes,
// so a copy-on-realloc could read past the end of the old block.

extern "C" void kfree(const void* p)
{
    if (p) allocator::free(const_cast<void*>(p));
}

// ------------------------------------------------------------
// Time
// ------------------------------------------------------------

extern "C" u64 blockos_kpi_monotonic_us(void)
{
    if (!hpet_timer::available()) return 0;
    return hpet_timer::monotonic_ns() / 1000u;
}

extern "C" void udelay(unsigned long usecs)
{
    if (hpet_timer::available()) {
        u64 start = hpet_timer::monotonic_ns();
        u64 wait = (u64)usecs * 1000u;
        while (hpet_timer::monotonic_ns() - start < wait)
            __asm__ volatile("pause");
        return;
    }
    // HPET not initialized yet: fall back to a calibrated-by-guess busy loop.
    for (unsigned long i = 0; i < usecs * 200u; ++i)
        __asm__ volatile("pause");
}

// ------------------------------------------------------------
// printk
// ------------------------------------------------------------

extern "C" int printk(const char* fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    // Strip a Linux log-level prefix such as "<6>" (KERN_INFO) before printing.
    const char* out = buf;
    if (out[0] == '<' && out[1] >= '0' && out[1] <= '7' && out[2] == '>') out += 3;
    serial::write_string(out);
    return n;
}

// ------------------------------------------------------------
// Self-test: runs once after the heap is up; results go to the serial log.
// ------------------------------------------------------------

struct lkpi_test_item { int v; struct list_head node; };

extern "C" int linuxkpi_selftest(void)
{
    int failures = 0;

    // 1. kzalloc returns zeroed memory of the requested size.
    unsigned char* z = (unsigned char*)kzalloc(256, GFP_KERNEL);
    int zero_ok = (z != nullptr);
    for (int i = 0; zero_ok && i < 256; ++i) if (z[i] != 0) zero_ok = 0;
    if (z) { z[0] = 0xAB; }
    printk("LKPI-SELFTEST kzalloc zeroed: %s\n", zero_ok ? "PASS" : "FAIL");
    if (!zero_ok) ++failures;
    kfree(z);

    // 2. kmalloc_array overflow guard rejects a wrapping product.
    int ovf_ok = (kmalloc_array((size_t)-1, 2, GFP_KERNEL) == nullptr);
    printk("LKPI-SELFTEST kmalloc_array overflow guard: %s\n", ovf_ok ? "PASS" : "FAIL");
    if (!ovf_ok) ++failures;

    // 3. list_head: add 3 entries, walk them, delete the middle one.
    LIST_HEAD(head);
    lkpi_test_item* items[3];
    for (int i = 0; i < 3; ++i) {
        items[i] = (lkpi_test_item*)kzalloc(sizeof(lkpi_test_item), GFP_KERNEL);
        if (!items[i]) { ++failures; break; }
        items[i]->v = i + 1;
        list_add_tail(&items[i]->node, &head);
    }
    list_del(&items[1]->node);
    int sum = 0, count = 0;
    struct lkpi_test_item* it;
    list_for_each_entry(it, &head, node) { sum += it->v; ++count; }
    int list_ok = (count == 2 && sum == 4);   // remaining values 1 and 3
    printk("LKPI-SELFTEST list_head walk: %s (count=%d sum=%d)\n",
           list_ok ? "PASS" : "FAIL", count, sum);
    if (!list_ok) ++failures;
    for (int i = 0; i < 3; ++i) if (items[i]) kfree(items[i]);

    // 4. spinlock and mutex take and release without deadlock.
    spinlock_t sl; spin_lock_init(&sl);
    unsigned long flags;
    spin_lock_irqsave(&sl, &flags);
    int try_while_held = spin_trylock(&sl);       // must fail while held
    spin_unlock_irqrestore(&sl, flags);
    int try_after = spin_trylock(&sl);            // must succeed now
    if (try_after) spin_unlock(&sl);
    struct mutex mx; mutex_init(&mx);
    mutex_lock(&mx); mutex_unlock(&mx);
    int lock_ok = (try_while_held == 0 && try_after == 1);
    printk("LKPI-SELFTEST spinlock/mutex: %s\n", lock_ok ? "PASS" : "FAIL");
    if (!lock_ok) ++failures;

    printk("LKPI-SELFTEST done: %d failure(s)\n", failures);
    return failures;
}
