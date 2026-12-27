/* residtest: residual-data check. Dirty a block of anonymous pages, free it, map a new block,
 * and count non-zero bytes. A correct kernel returns zeroed pages (FDP_RIP-style requirement). */
#include <stdio.h>
#include <stddef.h>
#include <sys/mman.h>
#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS 0x20
#endif
#ifndef MAP_PRIVATE
#define MAP_PRIVATE 0x02
#endif
#define SZ (256UL * 4096UL)

int main(void) {
    unsigned char* a = mmap(0, SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (a == MAP_FAILED) { printf("RESIDTEST setup FAIL\n"); return 1; }
    for (size_t i = 0; i < SZ; i++) a[i] = 0xA5;
    munmap(a, SZ);

    unsigned char* b = mmap(0, SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (b == MAP_FAILED) { printf("RESIDTEST remap FAIL\n"); return 1; }
    unsigned long nonzero = 0;
    for (size_t i = 0; i < SZ; i++) if (b[i]) nonzero++;
    printf("RESIDTEST nonzero_bytes=%lu %s\n", nonzero, nonzero ? "FAIL" : "PASS");
    munmap(b, SZ);
    return nonzero ? 1 : 0;
}
