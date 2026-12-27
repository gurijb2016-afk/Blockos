/* SYSCALL/SYSRET MSR setup. The entry stub is in syscall_msr.S. */
#include <stdint.h>

extern "C" void blockos_syscall_msr_entry();

/* Read by the entry stub: top of the kernel stack used for SYSCALL entries. */
extern "C" uint64_t blockos_syscall_kstack_top = 0;

static inline uint64_t rdmsr_(uint32_t msr) {
    uint32_t lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}
static inline void wrmsr_(uint32_t msr, uint64_t v) {
    __asm__ volatile("wrmsr" :: "c"(msr), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)));
}

/* kstack_top: the same stack the TSS uses for ring3 -> ring0 entries. */
extern "C" void blockos_syscall_msr_init(uint64_t kstack_top) {
    blockos_syscall_kstack_top = kstack_top;
    wrmsr_(0xC0000080u, rdmsr_(0xC0000080u) | 1ULL);          /* EFER.SCE */
    wrmsr_(0xC0000081u, (uint64_t)0x08 << 32);                 /* STAR: kernel CS = 0x08 */
    wrmsr_(0xC0000082u, (uint64_t)(uintptr_t)&blockos_syscall_msr_entry); /* LSTAR */
    wrmsr_(0xC0000084u, 0x700ULL);                             /* FMASK: clear IF, DF, TF on entry */
}
