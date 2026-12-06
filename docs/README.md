# Memory Allocator Documentation

A step-by-step guide to building a thread-safe `malloc` and `free` in C. Each
chapter explains one part of `src/allocator.c`, and every code listing is
quoted from the source (`make docs-check` keeps it that way).

## Part 1: Foundations

1. [Memory Fundamentals](./01_memory_fundamentals.md): where heap memory comes from, what `malloc` must do, and the design of this allocator.
2. [Block Structure](./02_block_structure.md): the block header, the footer, alignment, and turning a request into a block size.
3. [Memory Sourcing](./03_memory_sourcing.md): `sbrk`, `mmap`, arenas with a prologue and epilogue, and growing the heap.

## Part 2: The Core Allocator

4. [malloc](./04_basic_malloc.md): first-fit search of the free list, splitting, and placing a block.
5. [free and Coalescing](./05_coalescing_free.md): boundary tags and merging with both neighbours.
6. [Allocation Strategies](./06_allocation_strategies.md): first fit, best fit, next fit, and segregated lists.
7. [Error Handling and Heap Integrity](./07_error_handling.md): validating every free, failing without allocating, and checking the whole heap.
8. [The Rest of the Standard Interface](./08_standard_compliance.md): `calloc`, `realloc` in place, `aligned_alloc`, and `malloc_usable_size`.

## Part 3: Concurrency and Performance

9. [Thread Safety with a Global Mutex](./09_thread_safety_global_mutex.md): one lock, `*_unsafe` helpers, never allocating while locked, and `fork`.
10. [Beyond One Lock](./10_thread_local_optimization.md): thread caches and per-thread arenas. A design; it is not implemented in `src/`.
11. [Testing and Measuring](./11_performance_analysis.md): the test suite, sanitizers and valgrind with a replacement allocator, and benchmarking.

See the [README](../README.md) for the memory layout and build instructions.
