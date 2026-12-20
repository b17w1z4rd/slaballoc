/* Functional + stress tests. Linked directly against libslaballoc.so, so
 * every malloc in this process (including libc's own) goes through it. */
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <malloc.h>
#include <fcntl.h>

void slaballoc_stats(int fd);

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static uint64_t rng(uint64_t *s) { *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17; return *s; }

static void test_basic(void) {
    for (size_t n = 0; n <= 5000; n += (n < 1100 ? 1 : 97)) {
        unsigned char *p = malloc(n);
        CHECK(p != NULL);
        CHECK(((uintptr_t)p & 15) == 0);
        CHECK(malloc_usable_size(p) >= n);
        memset(p, 0xAB, n);
        free(p);
    }
    int *z = calloc(1000, sizeof(int));
    int sum = 0;
    for (int i = 0; i < 1000; i++) sum |= z[i];
    CHECK(sum == 0);
    free(z);
    errno = 0;
    volatile size_t big = SIZE_MAX / 2;
    CHECK(calloc(big, 4) == NULL && errno == ENOMEM); /* overflow is caught */
    volatile size_t huge = SIZE_MAX - 10;
    CHECK(malloc(huge) == NULL);
}

static void test_calloc_after_reuse(void) {
    for (int i = 0; i < 100; i++) { char *p = malloc(64); memset(p, 0xFF, 64); free(p); }
    unsigned char *q = calloc(1, 64);
    for (int i = 0; i < 64; i++) CHECK(q[i] == 0);
    free(q);
}

static void test_realloc(void) {
    char *p = NULL;
    for (size_t n = 1; n < 200000; n = n * 3 / 2 + 1) {
        p = realloc(p, n);
        CHECK(p != NULL);
        p[n - 1] = (char)(n & 0x7F);
        if (n > 1) CHECK(p[0] == 'x');
        p[0] = 'x';
    }
    for (size_t n = 200000; n > 1; n /= 3) { p = realloc(p, n); CHECK(p[0] == 'x'); }
    free(p);
    CHECK(realloc(malloc(10), 0) == NULL);
}

static void test_alignment(void) {
    size_t aligns[] = {8, 16, 32, 64, 128, 256, 4096, 32768};
    size_t sizes[] = {1, 24, 100, 1000, 5000, 70000};
    for (size_t a = 0; a < sizeof aligns / sizeof *aligns; a++)
        for (size_t s = 0; s < sizeof sizes / sizeof *sizes; s++) {
            void *p = NULL;
            CHECK(posix_memalign(&p, aligns[a], sizes[s]) == 0);
            CHECK(((uintptr_t)p % aligns[a]) == 0);
            CHECK(malloc_usable_size(p) >= sizes[s]);
            memset(p, 1, sizes[s]);
            free(p);
        }
    void *p;
    CHECK(posix_memalign(&p, 24, 10) == EINVAL);
    CHECK(aligned_alloc(64, 128) != NULL);
}

/* Random alloc/free with content verification: catches overlapping blocks
 * and free-list corruption. */
static void *stress(void *arg) {
    uint64_t seed = (uint64_t)(uintptr_t)arg * 0x9E3779B97F4A7C15ULL + 1;
    enum { SLOTS = 2048 };
    unsigned char *ptrs[SLOTS] = {0};
    size_t sizes[SLOTS] = {0};
    long bad = 0;
    for (int it = 0; it < 300000; it++) {
        int i = (int)(rng(&seed) % SLOTS);
        if (ptrs[i]) {
            unsigned char tag = (unsigned char)i;
            for (size_t k = 0; k < sizes[i]; k += 7) bad += ptrs[i][k] != tag;
            free(ptrs[i]);
            ptrs[i] = NULL;
        } else {
            size_t n = rng(&seed) % 4 == 0 ? rng(&seed) % 8192 : rng(&seed) % 512;
            ptrs[i] = malloc(n);
            sizes[i] = n;
            memset(ptrs[i], (unsigned char)i, n);
        }
    }
    for (int i = 0; i < SLOTS; i++) free(ptrs[i]);
    return (void *)bad;
}

/* Producer/consumer: blocks allocated in one thread, freed in another. */
#define RING 4096
static void *ring[RING];
static volatile int head, tail;
static void *producer(void *a) {
    (void)a;
    for (int i = 0; i < 200000; i++) {
        while (((head + 1) % RING) == __atomic_load_n(&tail, __ATOMIC_ACQUIRE)) ;
        int *p = malloc(16 + (i % 200));
        *p = i;
        ring[head] = p;
        __atomic_store_n(&head, (head + 1) % RING, __ATOMIC_RELEASE);
    }
    return NULL;
}
static void *consumer(void *a) {
    long bad = 0;
    (void)a;
    for (int i = 0; i < 200000; i++) {
        while (__atomic_load_n(&head, __ATOMIC_ACQUIRE) == tail) ;
        int *p = ring[tail];
        bad += *p != i;
        free(p);
        __atomic_store_n(&tail, (tail + 1) % RING, __ATOMIC_RELEASE);
    }
    return (void *)bad;
}

static int dies_with_sigabrt(void (*fn)(void)) {
    pid_t pid = fork();
    if (pid == 0) {
        int devnull = open("/dev/null", 1);
        dup2(devnull, 2);
        fn();
        _exit(0);
    }
    int st;
    waitpid(pid, &st, 0);
    return WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT;
}

static void *volatile sink;
static void double_free(void) { sink = malloc(40); free(sink); free(sink); }
static void bad_pointer(void) { sink = malloc(64); free((char *)sink + 8); }
static void foreign_pointer(void) { static char x[100000]; free(x + 70000); }

int main(void) {
    test_basic();
    test_calloc_after_reuse();
    test_realloc();
    test_alignment();

    pthread_t th[8];
    for (long i = 0; i < 8; i++) pthread_create(&th[i], NULL, stress, (void *)(i + 1));
    long bad = 0;
    for (int i = 0; i < 8; i++) { void *r; pthread_join(th[i], &r); bad += (long)r; }
    CHECK(bad == 0);

    pthread_t p, c;
    void *r;
    pthread_create(&p, NULL, producer, NULL);
    pthread_create(&c, NULL, consumer, NULL);
    pthread_join(p, NULL);
    pthread_join(c, &r);
    CHECK((long)r == 0);

    CHECK(dies_with_sigabrt(double_free));
    CHECK(dies_with_sigabrt(bad_pointer));
    CHECK(dies_with_sigabrt(foreign_pointer));

    printf("%d/%d checks passed\n", checks - failures, checks);
    slaballoc_stats(1);
    return failures != 0;
}
