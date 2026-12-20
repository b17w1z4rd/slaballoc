/*
 * slaballoc: a drop-in malloc replacement built on size-class slabs.
 *
 * Layout
 *   Memory comes from the OS in 64 KiB "spans", mmap'ed at 64 KiB alignment.
 *   Every span starts with a header, so the header of ANY pointer we handed
 *   out is found in O(1) with `ptr & ~(SPAN_SIZE-1)`: no size prefix per
 *   block, and invalid frees are detected by checking the header magic.
 *
 *   small (<= 1024 B): a span is carved into equal blocks of one size class
 *   large (>  1024 B): a dedicated mmap region whose first span holds the
 *                      header; the user pointer sits right after it
 *
 * Concurrency
 *   Each thread keeps a small cache of free blocks per size class (tcache).
 *   malloc/free hit only thread-local state in the common case; the cache
 *   is refilled from / flushed to the global per-class lists in batches,
 *   under a per-class mutex.
 *
 * Hardening
 *   - free-list pointers are "safe-linked" (XOR'ed with a per-process secret
 *     and the slot address), so a heap overflow cannot plant a usable pointer
 *   - freed blocks carry a tag word; freeing a tagged block aborts
 *     (double-free detection)
 *   - freeing a pointer that isn't block-aligned inside a valid span aborts
 */
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <unistd.h>

#define SPAN_SIZE ((size_t)64 * 1024)
#define SPAN_MASK (~(uintptr_t)(SPAN_SIZE - 1))
#define HEADER_SIZE 128 /* keeps block data 16-byte aligned (and up to 128) */
#define MAX_SMALL 1024
#define NUM_CLASSES 24
#define TCACHE_MAX 64
#define TCACHE_BATCH 32
#define MAGIC_SMALL 0x5AB5AB5AB5AB5AB5ULL
#define MAGIC_LARGE 0x1A26E1A26E1A26E1ULL
#define FREE_TAG 0xF4EEF4EEF4EEF4EEULL
#define EXPORT __attribute__((visibility("default")))

static const uint32_t class_size[NUM_CLASSES] = {
    16, 32, 48, 64, 80, 96, 112, 128,  /* 16-byte steps */
    160, 192, 224, 256,                /* 32-byte steps */
    320, 384, 448, 512,                /* 64-byte steps */
    640, 768, 896, 1024,               /* 128-byte steps */
    1024, 1024, 1024, 1024,            /* padding (unused) */
};
#define USED_CLASSES 20

typedef struct span {
    uint64_t magic;
    uint32_t cls;       /* size class (small) */
    uint32_t block;     /* block size in bytes (small) */
    size_t length;      /* mapping length (large) */
    size_t usable;      /* usable bytes (large) */
    void *free;         /* safe-linked free list inside this span */
    uint32_t used;      /* blocks handed out (incl. those in tcaches) */
    uint32_t capacity;
    uint32_t carved;    /* bump pointer: blocks carved so far */
    struct span *next, *prev; /* partial-span list of the class */
    bool in_list;
} span;

_Static_assert(sizeof(span) <= HEADER_SIZE, "span header too large");

typedef struct {
    pthread_mutex_t lock;
    span *partial;      /* spans with at least one free block */
    span *empty_cache;  /* one fully-free span kept to avoid mmap churn */
} size_class;

static size_class classes[USED_CLASSES];
static uintptr_t secret;
static pthread_once_t init_once = PTHREAD_ONCE_INIT;
static pthread_key_t tcache_key;

static atomic_size_t st_mapped, st_spans, st_large, st_mallocs, st_frees;

typedef struct {
    void *slots[USED_CLASSES][TCACHE_MAX];
    uint32_t count[USED_CLASSES];
    bool registered;
    uint64_t mallocs, frees; /* per-thread: a shared atomic counter would bounce
                                one cache line between cores on every call */
} tcache_t;

static __thread tcache_t tcache __attribute__((tls_model("initial-exec")));
static __thread bool tcache_dead __attribute__((tls_model("initial-exec")));

/* ------------------------------------------------------------- utilities */
static void die(const char *msg) {
    (void)!write(2, "slaballoc: ", 11);
    (void)!write(2, msg, strlen(msg));
    (void)!write(2, "\n", 1);
    abort();
}

static void tcache_flush_all(void *unused);

static void global_init(void) {
    uintptr_t s = 0;
    if (getrandom(&s, sizeof s, GRND_NONBLOCK) != sizeof s) s = (uintptr_t)&s ^ (uintptr_t)getpid() * 0x9E3779B97F4A7C15ULL;
    secret = s | 1;
    for (int i = 0; i < USED_CLASSES; i++) pthread_mutex_init(&classes[i].lock, NULL);
    pthread_key_create(&tcache_key, tcache_flush_all);
}

static inline void ensure_init(void) { pthread_once(&init_once, global_init); }

/* Safe-linking: the stored pointer is mangled with the slot's own address
 * and a random secret, so overwriting it without knowing both is useless. */
static inline void *protect(void *slot, void *next) {
    return (void *)(((uintptr_t)slot >> 12) ^ secret ^ (uintptr_t)next);
}
static inline void *reveal(void *slot, void *stored) { return protect(slot, stored); }

static inline int size_to_class(size_t n) {
    if (n <= 128) return n == 0 ? 0 : (int)((n - 1) >> 4);
    if (n <= 256) return 8 + (int)((n - 129) >> 5);
    if (n <= 512) return 12 + (int)((n - 257) >> 6);
    return 16 + (int)((n - 513) >> 7);
}

static void *map_aligned(size_t len) {
    /* over-map then trim to get SPAN_SIZE alignment */
    size_t total = len + SPAN_SIZE;
    char *p = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return NULL;
    uintptr_t aligned = ((uintptr_t)p + SPAN_SIZE - 1) & SPAN_MASK;
    size_t head = aligned - (uintptr_t)p, tail = total - head - len;
    if (head) munmap(p, head);
    if (tail) munmap((char *)aligned + len, tail);
    atomic_fetch_add(&st_mapped, len);
    return (void *)aligned;
}

static void unmap(void *p, size_t len) {
    munmap(p, len);
    atomic_fetch_sub(&st_mapped, len);
}

/* ----------------------------------------------------- global (locked) */
static void list_push(size_class *c, span *s) {
    s->prev = NULL;
    s->next = c->partial;
    if (c->partial) c->partial->prev = s;
    c->partial = s;
    s->in_list = true;
}

static void list_remove(size_class *c, span *s) {
    if (s->prev) s->prev->next = s->next; else c->partial = s->next;
    if (s->next) s->next->prev = s->prev;
    s->next = s->prev = NULL;
    s->in_list = false;
}

static span *new_span(int cls) {
    span *s = map_aligned(SPAN_SIZE);
    if (!s) return NULL;
    s->magic = MAGIC_SMALL;
    s->cls = (uint32_t)cls;
    s->block = class_size[cls];
    s->capacity = (uint32_t)((SPAN_SIZE - HEADER_SIZE) / s->block);
    s->carved = s->used = 0;
    s->free = NULL;
    atomic_fetch_add(&st_spans, 1);
    return s;
}

/* Pops one block from span s (caller holds the class lock). */
static void *span_pop(span *s) {
    void *b;
    if (s->free) {
        b = s->free;
        s->free = reveal(b, *(void **)b);
        ((uint64_t *)b)[1] = 0; /* clear free tag (blocks are >= 16 bytes) */
    } else if (s->carved < s->capacity) {
        b = (char *)s + HEADER_SIZE + (size_t)s->carved++ * s->block;
    } else {
        return NULL;
    }
    s->used++;
    return b;
}

/* Moves up to `want` blocks of class `cls` into out[]. Returns how many. */
static int global_take(int cls, void **out, int want) {
    size_class *c = &classes[cls];
    pthread_mutex_lock(&c->lock);
    int got = 0;
    while (got < want) {
        span *s = c->partial;
        if (!s) {
            s = c->empty_cache;
            if (s) c->empty_cache = NULL;
            else if (!(s = new_span(cls))) break;
            list_push(c, s);
        }
        void *b = span_pop(s);
        if (!b) {
            list_remove(c, s); /* full */
            continue;
        }
        out[got++] = b;
    }
    pthread_mutex_unlock(&c->lock);
    return got;
}

static void global_give(int cls, void *b) {
    span *s = (span *)((uintptr_t)b & SPAN_MASK);
    size_class *c = &classes[cls];
    pthread_mutex_lock(&c->lock);
    *(void **)b = protect(b, s->free);
    ((uint64_t *)b)[1] = FREE_TAG;
    s->free = b;
    s->used--;
    if (!s->in_list) list_push(c, s);
    if (s->used == 0) { /* span completely free: cache one, return the rest */
        list_remove(c, s);
        if (!c->empty_cache) {
            c->empty_cache = s;
        } else {
            s->magic = 0;
            unmap(s, SPAN_SIZE);
            atomic_fetch_sub(&st_spans, 1);
        }
    }
    pthread_mutex_unlock(&c->lock);
}

static void stats_flush(tcache_t *t) {
    atomic_fetch_add_explicit(&st_mallocs, t->mallocs, memory_order_relaxed);
    atomic_fetch_add_explicit(&st_frees, t->frees, memory_order_relaxed);
    t->mallocs = t->frees = 0;
}

static void tcache_flush_all(void *unused) {
    (void)unused;
    stats_flush(&tcache);
    tcache_dead = true; /* thread is exiting: bypass the cache from now on */
    for (int c = 0; c < USED_CLASSES; c++) {
        while (tcache.count[c]) global_give(c, tcache.slots[c][--tcache.count[c]]);
    }
}

/* ------------------------------------------------------------- large */
static void *large_alloc(size_t n, size_t align) {
    if (align < 16) align = 16;
    size_t offset = HEADER_SIZE > align ? HEADER_SIZE : align;
    if (n > SIZE_MAX - offset - SPAN_SIZE) return NULL;
    size_t len = (offset + n + SPAN_SIZE - 1) & ~(SPAN_SIZE - 1);
    span *s = map_aligned(len);
    if (!s) return NULL;
    s->magic = MAGIC_LARGE;
    s->length = len;
    s->usable = len - offset;
    atomic_fetch_add(&st_large, 1);
    return (char *)s + offset;
}

/* -------------------------------------------------------------- public */
static inline void tcache_register(tcache_t *t) {
    if (!t->registered) {
        t->registered = true;
        pthread_setspecific(tcache_key, t); /* destructor flushes on thread exit */
    }
}

static void *alloc_small(size_t n) {
    int cls = size_to_class(n);
    tcache_t *t = &tcache;
    if (tcache_dead) {
        void *b;
        return global_take(cls, &b, 1) ? b : NULL;
    }
    if (t->count[cls] == 0) {
        tcache_register(t);
        t->count[cls] = (uint32_t)global_take(cls, t->slots[cls], TCACHE_BATCH);
        if (t->count[cls] == 0) return NULL;
    }
    void *b = t->slots[cls][--t->count[cls]];
    ((uint64_t *)b)[1] = 0;
    return b;
}

EXPORT void *malloc(size_t n) {
    ensure_init();
    if (++tcache.mallocs == 4096) stats_flush(&tcache);
    void *p = n <= MAX_SMALL ? alloc_small(n) : large_alloc(n, 16);
    if (!p) errno = ENOMEM;
    return p;
}

static span *span_of(void *p) {
    span *s = (span *)((uintptr_t)p & SPAN_MASK);
    if (s->magic != MAGIC_SMALL && s->magic != MAGIC_LARGE) die("free(): invalid pointer (not from this allocator)");
    return s;
}

EXPORT void free(void *p) {
    if (!p) return;
    if (++tcache.frees == 4096) stats_flush(&tcache);
    span *s = span_of(p);
    if (s->magic == MAGIC_LARGE) {
        s->magic = 0;
        atomic_fetch_sub(&st_large, 1);
        unmap(s, s->length);
        return;
    }
    uintptr_t off = (uintptr_t)p - (uintptr_t)s - HEADER_SIZE;
    if ((uintptr_t)p < (uintptr_t)s + HEADER_SIZE || off % s->block != 0 || off / s->block >= s->carved)
        die("free(): invalid pointer (misaligned or never allocated)");
    if (((uint64_t *)p)[1] == FREE_TAG) die("free(): double free detected");
    int cls = (int)s->cls;
    tcache_t *t = &tcache;
    ((uint64_t *)p)[1] = FREE_TAG;
    if (tcache_dead) {
        ((uint64_t *)p)[1] = 0;
        global_give(cls, p);
        return;
    }
    tcache_register(t);
    if (t->count[cls] == TCACHE_MAX) { /* overflow: return half to the global pool */
        for (int i = 0; i < TCACHE_BATCH; i++) {
            void *b = t->slots[cls][--t->count[cls]];
            ((uint64_t *)b)[1] = 0;
            global_give(cls, b);
        }
    }
    t->slots[cls][t->count[cls]++] = p;
}

EXPORT size_t malloc_usable_size(void *p) {
    if (!p) return 0;
    span *s = span_of(p);
    return s->magic == MAGIC_LARGE ? (size_t)((char *)s + s->length - (char *)p) : s->block;
}

EXPORT void *calloc(size_t n, size_t sz) {
    size_t total;
    if (__builtin_mul_overflow(n, sz, &total)) {
        errno = ENOMEM;
        return NULL;
    }
    void *p = malloc(total);
    if (p && total <= MAX_SMALL) memset(p, 0, total); /* large mappings are fresh, already zero */
    return p;
}

EXPORT void *realloc(void *p, size_t n) {
    if (!p) return malloc(n);
    if (n == 0) {
        free(p);
        return NULL;
    }
    size_t have = malloc_usable_size(p);
    if (n <= have && (n > have / 2 || have <= 16)) return p; /* fits without wasting > half */
    void *q = malloc(n);
    if (!q) return NULL;
    memcpy(q, p, n < have ? n : have);
    free(p);
    return q;
}

EXPORT int posix_memalign(void **out, size_t align, size_t n) {
    if (align < sizeof(void *) || (align & (align - 1))) return EINVAL;
    if (align > SPAN_SIZE / 2) return EINVAL; /* documented limit: 32 KiB */
    ensure_init();
    void *p = NULL;
    if (align <= HEADER_SIZE && n <= MAX_SMALL) {
        /* Blocks start at span + HEADER_SIZE + k*block, so any class whose
         * size is a multiple of `align` (<= 128) yields aligned blocks. */
        size_t want = n < align ? align : n;
        for (int c = size_to_class(want); c < USED_CLASSES; c++) {
            if (class_size[c] % align == 0) {
                p = malloc(class_size[c]);
                break;
            }
        }
    }
    if (!p) {
        tcache.mallocs++;
        p = large_alloc(n, align);
    }
    if (!p) return ENOMEM;
    *out = p;
    return 0;
}

EXPORT void *aligned_alloc(size_t align, size_t n) {
    void *p;
    int r = posix_memalign(&p, align, n);
    if (r) {
        errno = r;
        return NULL;
    }
    return p;
}

EXPORT void *memalign(size_t align, size_t n) { return aligned_alloc(align, n); }
EXPORT void *valloc(size_t n) { return aligned_alloc(4096, n); }
EXPORT void *pvalloc(size_t n) { return aligned_alloc(4096, (n + 4095) & ~(size_t)4095); }

/* ---------------------------------------------------------- fork safety */
/* A fork while another thread holds a class lock would leave the child's
 * copy locked forever, so hold every lock across fork(). */
static void fork_prepare(void) {
    for (int i = 0; i < USED_CLASSES; i++) pthread_mutex_lock(&classes[i].lock);
}
static void fork_parent(void) {
    for (int i = USED_CLASSES - 1; i >= 0; i--) pthread_mutex_unlock(&classes[i].lock);
}
static void fork_child(void) {
    for (int i = 0; i < USED_CLASSES; i++) pthread_mutex_init(&classes[i].lock, NULL);
}

__attribute__((constructor)) static void at_load(void) {
    ensure_init();
    pthread_atfork(fork_prepare, fork_parent, fork_child);
}

/* ------------------------------------------------------------- stats */
static void put_num(char **o, const char *label, size_t v) {
    char tmp[32];
    int n = 0;
    do tmp[n++] = (char)('0' + v % 10); while ((v /= 10));
    size_t l = strlen(label);
    memcpy(*o, label, l);
    *o += l;
    while (n) *(*o)++ = tmp[--n];
    *(*o)++ = '\n';
}

/* Counts from other still-running threads may lag by < 4096 each. */
EXPORT void slaballoc_stats(int fd) {
    char buf[512], *o = buf;
    stats_flush(&tcache);
    put_num(&o, "slaballoc: mallocs        ", atomic_load(&st_mallocs));
    put_num(&o, "slaballoc: frees          ", atomic_load(&st_frees));
    put_num(&o, "slaballoc: small spans    ", atomic_load(&st_spans));
    put_num(&o, "slaballoc: large mappings ", atomic_load(&st_large));
    put_num(&o, "slaballoc: bytes mapped   ", atomic_load(&st_mapped));
    (void)!write(fd, buf, (size_t)(o - buf));
}

__attribute__((destructor)) static void at_exit_stats(void) {
    const char *e = getenv("SLABALLOC_STATS");
    if (e && *e == '1') slaballoc_stats(2);
}
