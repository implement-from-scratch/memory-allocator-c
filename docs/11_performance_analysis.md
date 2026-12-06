# Chapter 11: Testing and Measuring

An allocator is shared by everything in a process, so a bug in it shows up as a bug anywhere. This chapter covers how this one is tested, and what it would take to know whether it is fast.

## The test program

`tests/allocator.c` is one program with 21 tests, linked against the static library, so its `malloc` and `free`, and those the C library makes on its behalf, all go through this allocator. After every test it runs `heap_consistency_check` (chapter 7), so a bookkeeping error is caught by the test that caused it, not by a later one.

| Area | Tests |
| :--- | :--- |
| the basics | allocation, `malloc(0)`, large allocations, alignment of every returned pointer |
| the standard interface | `calloc` zeroing and overflow, `realloc` moving, growing in place, and shrinking, `aligned_alloc`, `malloc_usable_size` |
| heap structure | free list management, splitting, coalescing of both neighbours, which source (arena or own mapping) serves which size |
| errors | double free and a corrupted header must abort (checked in a child process), `free(NULL)` |
| stress | eight threads with mixed sizes and per-thread byte patterns, a fragmentation pattern, extreme sizes such as `SIZE_MAX`, memory pressure |

```bash
make test        # build the library and run the tests
make sanitize    # the same under UndefinedBehaviorSanitizer
make valgrind    # the same under valgrind
```

## Tools that need care

**AddressSanitizer cannot be used.** ASan works by replacing `malloc` and `free` with its own versions that track every allocation. This project's whole point is to replace them, so the two would fight over the same symbols. `make sanitize` uses only UBSan, which checks for undefined behavior such as integer overflow and misaligned access without touching allocation.

**valgrind needs a flag.** valgrind also replaces `malloc` by default, which would test valgrind's allocator instead of this one. `make valgrind` passes `--soname-synonyms=somalloc=nouserintercepts`, which tells valgrind to leave the program's own `malloc` alone. valgrind still checks every memory access, including the allocator's own reads and writes of headers.

**The memory pressure test** lowers the process's address-space limit with `setrlimit(RLIMIT_AS)` to 100 MB and checks that a 200 MB request fails cleanly with `NULL`. valgrind needs more address space than that for itself, so the test is skipped when `ALLOCATOR_TEST_NO_RLIMIT` is set, which `make valgrind` does.

## Measuring speed

The suite includes a timing test that allocates and frees a thousand blocks and prints the rate. It runs in a few milliseconds and is a smoke test, not a benchmark: one run, one size pattern, one thread.

A real comparison needs more care:

- **Realistic workloads.** Allocators behave very differently on different patterns. Common benchmarks include `larson` (server-like, cross-thread frees), `cache-scratch` (false sharing), and replaying the allocation trace of a real program.
- **Several threads.** The global lock (chapter 9) is invisible with one thread and dominant with eight.
- **Memory, not only time.** Peak resident memory shows fragmentation; `allocator_stats` reports the free share of the heap from the inside (chapter 6).
- **Against a baseline.** Run the same program with `LD_PRELOAD=build/libmemory-allocator.so` and without it, and compare with glibc, jemalloc, and mimalloc.

Expect this allocator to be competitive on single-threaded workloads with moderate numbers of free blocks, and to fall behind as threads are added or as the free list grows long, because of the single lock and the linear first-fit search. Chapters 6 and 10 describe the standard fixes for each.

## What production allocators add

- **Size classes and segregated lists** for constant-time small allocations (chapter 6).
- **Thread caches and per-thread arenas** to avoid lock contention (chapter 10).
- **Returning memory** to the kernel with `madvise(MADV_DONTNEED)` or `munmap` when free space at the top of a heap, or a whole free page in the middle, stays unused (chapter 3).
- **Hardening** against heap exploits: encrypted free-list pointers, randomized placement, guard pages, and checks such as glibc's tcache double-free key.
- **Debugging modes** that fill freed memory with a pattern and put guard bytes after every block, as [slab-allocator-c](https://github.com/implement-from-scratch/slab-allocator-c) shows.
