/* jitter: wake-up latency of 1 ms sleeps on BlockOS (black-box scheduling measurement).
 * Each sample is the extra time beyond the requested 1000 us. Prints min/mean/p50/p99/max. */
#include <stdio.h>
#include <time.h>

#define N 2000
static unsigned long long lat[N];

static unsigned long long now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (unsigned long long)t.tv_sec * 1000000ULL + (unsigned long long)t.tv_nsec / 1000ULL;
}

static void sort(unsigned long long* a, int n) {
    for (int i = 1; i < n; i++) {
        unsigned long long v = a[i];
        int j = i - 1;
        while (j >= 0 && a[j] > v) { a[j + 1] = a[j]; j--; }
        a[j + 1] = v;
    }
}

static void print_u(unsigned long long v) {
    char b[24]; int n = 0;
    do { b[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (n) putchar(b[--n]);
}

int main(void) {
    static unsigned long long sorted[N];
    unsigned long long sum = 0;
    for (int i = 0; i < N; i++) {
        struct timespec ts = { 0, 1000000L };
        unsigned long long t0 = now_us();
        nanosleep(&ts, 0);
        unsigned long long d = now_us() - t0;
        lat[i] = d > 1000ULL ? d - 1000ULL : 0;
        sum += lat[i];
    }
    for (int i = 0; i < N; i++) sorted[i] = lat[i];
    sort(sorted, N);
    printf("JITTER samples=%d min_us=", N); print_u(sorted[0]);
    printf(" mean_us="); print_u(sum / N);
    printf(" p50_us="); print_u(sorted[N / 2]);
    printf(" p99_us="); print_u(sorted[(N * 99) / 100]);
    printf(" max_us="); print_u(sorted[N - 1]);
    printf("\n");
    return 0;
}
