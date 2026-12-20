# slaballoc

A thread-caching **slab allocator** for Linux, written in C. It is a drop-in replacement for `malloc`, `free`, `calloc`, `realloc`, `posix_memalign`, `aligned_alloc`, `memalign`, `valloc` and `malloc_usable_size`, and can be injected into any unmodified program with `LD_PRELOAD`. It is hardened against common heap-exploitation primitives.

```bash
make
LD_PRELOAD=./build/libslaballoc.so python3 -c "print(sum(range(10**6)))"
SLABALLOC_STATS=1 LD_PRELOAD=./build/libslaballoc.so ls -R /usr/include > /dev/null
```

## Design

```
   malloc(n ≤ 1024)                                 malloc(n > 1024)
         │                                                │
  thread cache (per size class, ≤64 blocks) ──miss──►     │
         │ hit: no locks, no atomics          global class (mutex)
         ▼                                     partial-span list ─► new 64 KiB span (mmap)
       block                                                      │
                                                    dedicated mmap region, header in first span
```

- **Spans.** Memory comes from `mmap` in 64 KiB spans aligned to 64 KiB. The span header sits at the start, so the metadata for **any** pointer is found in O(1) with `ptr & ~0xFFFF`. Blocks carry no per-allocation size prefix.
- **Size classes.** There are 20 classes from 16 to 1024 bytes, spaced 16/32/64/128 apart, which keeps internal waste at or below roughly 25%. Spans are carved lazily with a bump pointer, so untouched pages are never faulted in.
- **Thread caches.** `malloc` and `free` touch only thread-local state in the common case. The cache refills and flushes in batches of 32 under a per-class mutex. Blocks freed on a different thread from the one that allocated them are handled correctly; a producer/consumer test covers this. A `pthread_key` destructor returns a dying thread's cache to the global pool.
- **Returning memory.** A span whose blocks are all free goes back to the OS with `munmap`. One empty span per class is kept to avoid mmap churn. Large allocations are dedicated mappings and are freed immediately.
- **Fork safety.** `pthread_atfork` handlers hold every class lock across `fork()`, so a child cannot inherit a lock held by another thread.

## Hardening

Use-after-free and double free are among the most exploited memory bugs, so the allocator defends against them directly:

| Defence | How |
|---|---|
| **Safe-linking** | Free-list pointers are stored XOR'ed with `(slot_address >> 12) ^ random_secret`, as in glibc 2.32+. A heap overflow cannot plant a usable `next` pointer without leaking both values. |
| **Double-free detection** | Freed blocks carry a 64-bit tag. Freeing a tagged block aborts with `slaballoc: free(): double free detected`. |
| **Invalid-free detection** | `free()` checks the span magic and that the pointer is exactly block-aligned and was actually carved. Interior pointers and pointers not from this allocator abort. |
| **Overflow-safe `calloc`** | `n * size` overflow returns `NULL`/`ENOMEM` instead of a small buffer. |

The tests check each defence by forking a child that commits the bug and asserting that it dies with `SIGABRT`.

## Tests

```bash
make test
```

**Unit and stress tests** (`tests/test_alloc.c`, 3,708 checks):
- every size from 0 to 5,000 bytes: alignment and `malloc_usable_size`
- `calloc` zeroing of recycled memory, and overflow
- `realloc` growing to 200 KB and shrinking while preserving contents
- `posix_memalign` for alignments from 8 B to 32 KiB across six sizes
- **8 threads × 300k random alloc/free operations with content verification**, which catches overlapping blocks or free-list corruption
- a cross-thread producer/consumer handoff of 200k blocks
- double free, interior-pointer free and foreign-pointer free

**Real programs under `LD_PRELOAD`** (`tests/preload.sh`): `ls -laR`, `sort` on 300k lines, Python dict churn plus 8 threads, Python `subprocess` (fork), a gzip round trip, recursive `grep -E`, and `git init/commit/log`.

## Benchmark

`make bench`: random 16–512 byte alloc/free churn with a live set of 1,024 blocks per thread, on a 2-vCPU cloud VM:

| threads | glibc malloc | slaballoc |
|---|---|---|
| 1 | 48.0 M ops/s | **62.8 M ops/s** |
| 2 | 90.6 M ops/s | **122.8 M ops/s** |
| 4 | 107.4 M ops/s | **108.0 M ops/s** (2 cores, oversubscribed) |

**Lesson from building it:** the first version kept global `atomic` counters for statistics, and multithreaded throughput dropped from 60M to **8M ops/s**. Every thread was bouncing the same cache line. Moving the counters into the thread cache and batching them into the globals every 4,096 operations fixed it. The 4,096 is a trade-off: stats from other live threads can lag by up to that many operations.

## Limitations

Alignment above 32 KiB returns `EINVAL`, because the masking trick needs the user pointer to sit inside the header's span. There are no per-CPU caches and no huge-page support, and the allocator is Linux-only (`mmap`, `getrandom`).

## License

MIT
