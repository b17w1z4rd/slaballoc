/* Allocation-heavy microbenchmark: each thread does random-size alloc/free
 * churn with a live working set (like an object-heavy server). Run it under
 * glibc and with LD_PRELOAD=libslaballoc.so. */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define OPS 4000000
#define LIVE 1024

static void *work(void *arg) {
    uint64_t s = (uintptr_t)arg * 2654435761u + 1;
    void *slots[LIVE] = {0};
    for (int i = 0; i < OPS; i++) {
        s ^= s << 13; s ^= s >> 7; s ^= s << 17;
        int k = (int)(s % LIVE);
        free(slots[k]);
        slots[k] = malloc(16 + (s >> 32) % 496);
        *(volatile char *)slots[k] = 1;
    }
    for (int k = 0; k < LIVE; k++) free(slots[k]);
    return NULL;
}

static double run(int threads) {
    struct timespec a, b;
    pthread_t t[16];
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (long i = 0; i < threads; i++) pthread_create(&t[i], NULL, work, (void *)(i + 1));
    for (int i = 0; i < threads; i++) pthread_join(t[i], NULL);
    clock_gettime(CLOCK_MONOTONIC, &b);
    return (b.tv_sec - a.tv_sec) + (b.tv_nsec - a.tv_nsec) / 1e9;
}

int main(void) {
    for (int th = 1; th <= 4; th *= 2) {
        double s = run(th);
        printf("%d thread(s): %d malloc+free pairs in %.3fs = %.1f M ops/s\n", th, th * OPS, s, th * OPS / s / 1e6);
    }
    return 0;
}
