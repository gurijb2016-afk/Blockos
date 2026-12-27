/* mmaptest: runtime check of the mmap/munmap overflow guards in kernel/user_syscall.cpp.
 * Prints PASS/FAIL per case. Hostile ranges must be refused (MAP_FAILED / -1), normal
 * mapping must still work. */
#include <stdio.h>
#include <stdint.h>
#include <sys/mman.h>
#include <unistd.h>
#ifndef MAP_FIXED
#define MAP_FIXED 0x10
#endif
#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS 0x20
#endif
#ifndef MAP_PRIVATE
#define MAP_PRIVATE 0x02
#endif

static int fails = 0;
static void check(const char* name, int ok) {
    printf("MMAPTEST %s: %s\n", name, ok ? "PASS" : "FAIL");
    if (!ok) fails++;
}

int main(void) {
    const int prot = PROT_READ | PROT_WRITE;
    const int fl = MAP_PRIVATE | MAP_ANONYMOUS;

    /* 1. baseline: an ordinary mapping works and is writable */
    unsigned char* p = mmap(0, 4096, prot, fl, -1, 0);
    int base_ok = p != MAP_FAILED;
    if (base_ok) { p[0] = 0x5a; base_ok = p[0] == 0x5a; }
    check("baseline mmap+write", base_ok);
    if (base_ok) check("baseline munmap", munmap(p, 4096) == 0);

    /* 2. MAP_FIXED that wraps past the top of the user range must be refused */
    void* r = mmap((void*)0x7ffffffff000ULL, 0x2000, prot, fl | MAP_FIXED, -1, 0);
    check("MAP_FIXED near top of user space refused", r == MAP_FAILED);
    if (r != MAP_FAILED) munmap(r, 0x2000);

    /* 3. huge length must be refused, not wrapped to a small one */
    r = mmap(0, (size_t)0x7fffffffffff0000ULL, prot, fl, -1, 0);
    check("huge mmap length refused", r == MAP_FAILED);
    if (r != MAP_FAILED) munmap(r, (size_t)0x7fffffffffff0000ULL);

    /* 4. munmap with a length that wraps when rounded must be refused */
    int um = munmap((void*)0x1000, (size_t)-1);
    check("munmap len=-1 refused", um != 0);
    um = munmap((void*)0x1000, (size_t)0xFFFFFFFFFFFFF000ULL);
    check("munmap len near 2^64 refused", um != 0);

    /* 5. munmap with a hostile address must be refused */
    um = munmap((void*)0xFFFFFFFFFFFFF000ULL, 4096);
    check("munmap addr near 2^64 refused", um != 0);

    printf("MMAPTEST summary: %d failure(s)\n", fails);
    return fails ? 1 : 0;
}
