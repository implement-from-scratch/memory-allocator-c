# Memory Allocator Documentation

A step-by-step guide to building a thread-safe `malloc` and `free` in C. Each
chapter adds one idea; `src/allocator.c` is the complete implementation.

## Part 1: Foundations

1. [Memory Fundamentals and Architecture Design](./01_memory_fundamentals.md): the process address space, alignment, and the overall design.
2. [Block Structure and Alignment Mathematics](./02_block_structure.md): block headers, rounding sizes, and converting between headers and user pointers.
3. [Memory Sourcing Strategies](./03_memory_sourcing.md): getting memory from the kernel with `sbrk` and `mmap`.

## Part 2: The Core Allocator

4. [Basic malloc Implementation](./04_basic_malloc.md): first-fit search of the free list and block splitting.
5. [Advanced Free with Coalescing](./05_coalescing_free.md): boundary tags and merging with both neighbours.
6. [Allocation Strategies Analysis](./06_allocation_strategies.md): first fit, best fit, and other placement policies.
7. [Error Handling and Heap Integrity](./07_error_handling.md): magic numbers, double-free detection, and heap checks.
8. [Standard Compliance Implementation](./08_standard_compliance.md): `calloc`, `realloc`, `aligned_alloc`, and `malloc_usable_size`.

## Part 3: Concurrency and Performance

9. [Thread Safety with Global Mutex](./09_thread_safety_global_mutex.md): one lock, and `*_unsafe` helpers that assume it is held.
10. [Thread-Local Optimization](./10_thread_local_optimization.md): per-thread caches. This chapter is a design; it is not implemented in `src/`.
11. [Performance Analysis and Production Readiness](./11_performance_analysis.md): measuring the allocator and what production allocators do differently.

## How the code differs from the chapter listings

The listings in the chapters are simplified to focus on one idea at a time.
Where they differ from `src/allocator.c`, the source is authoritative:

- The footer is placed after the user area, not inside it, so it stays valid
  while a block is allocated. `malloc_usable_size()` is `size - 8`.
- Each arena starts with a prologue block and ends with an epilogue header,
  so coalescing never needs bounds checks against the heap start or end.
- Region tracking does not call `malloc`. Arena ranges are kept in a fixed
  table, and blocks with their own mapping are recognised by a separate
  magic number (`MMAP_MAGIC`).
- `allocator_stats()` copies the statistics under the lock and prints after
  releasing it, because `printf` may call `malloc`.

See the [README](../README.md) for the memory layout and build instructions.
