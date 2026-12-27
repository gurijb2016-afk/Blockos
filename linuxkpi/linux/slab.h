/* BlockOS LinuxKPI: memory allocation (kmalloc family) on top of the BlockOS heap allocator. */
#pragma once
#include "types.h"
#include "errno.h"

#define GFP_KERNEL 0u
#define GFP_ATOMIC 1u
#define GFP_DMA    2u
#define __GFP_ZERO 0x100u

#ifdef __cplusplus
extern "C" {
#endif
void* kmalloc(size_t size, gfp_t flags);
void* kzalloc(size_t size, gfp_t flags);
void* kcalloc(size_t n, size_t size, gfp_t flags);
void  kfree(const void* p);
#ifdef __cplusplus
}
#endif

static inline void* kmalloc_array(size_t n, size_t size, gfp_t flags)
{
    if (size && n > ((size_t)-1) / size) return 0;
    return kmalloc(n * size, flags);
}
#define kvmalloc(size, flags) kmalloc((size), (flags))
#define kvfree(p) kfree((p))
