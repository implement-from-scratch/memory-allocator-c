# Memory Allocator in C

A thread-safe replacement for `malloc`, `free`, `calloc`, and `realloc`, built from scratch to show how a general-purpose allocator manages memory. It is an educational implementation, not meant for production use.

## Architecture Overview

All code is in `src/allocator.c`; the data structures and public API are in `include/allocator.h`.

- **Memory sourcing**: small blocks come from *arenas*, regions grown with `sbrk()` in chunks of at least 64 KiB (`mmap()` on macOS, or when `sbrk()` fails). Requests of 128 KiB (`MMAP_THRESHOLD`) or more get their own `mmap()` and are returned with `munmap()` on free.
- **Block manager**: every block starts with a 32-byte header and ends with an 8-byte footer (a boundary tag). Every pointer returned is 16-byte aligned.
- **Allocation**: first-fit search of an explicit, doubly linked free list, splitting off the unused tail of a block.
- **Coalescing**: `free()` merges a block with its free neighbours on both sides in constant time, using the footer to find the previous block.
- **Thread safety**: one global mutex. Each public function takes it once; internal helpers assume it is held and never allocate.
- **Integrity checks**: magic numbers and footers detect double frees, overwritten headers, and pointers that did not come from `malloc`. These abort the program.

Chapter 10 describes thread-local caches as a further optimization. They are not implemented in `src/`.

## Memory Layout

One arena, as obtained from a single `sbrk` or `mmap` call:

```
+----------+----------------+----------------+-----+----------+
| prologue |    block 1     |    block 2     | ... | epilogue |
| (used)   |    (used)      |    (free)      |     | (used,   |
|          |                |                |     |  size 0) |
+----------+----------------+----------------+-----+----------+
```

The prologue and epilogue are permanently allocated, so a block at either end of the arena never tries to merge with memory outside it. When `sbrk` grows the heap contiguously, the old epilogue becomes the header of a new free block and a new epilogue is written at the new end.

One block (offsets for 64-bit systems):

```
block_t *                                    user pointer
|                                            |  (16-byte aligned)
v                                            v
+------+---------+-------+-----------+-----------+--------------------+--------+
| size | is_free | magic | prev_free | next_free |     user data      | footer |
|  8   |    4    |   4   |     8     |     8     |                    |   8    |
+------+---------+-------+-----------+-----------+--------------------+--------+
0      8         12      16          24          32                   32+size-8
|<---------------- header: 32 bytes ------------>|<------ size ------------->|
```

- `size` counts everything after the header, including the footer, and is a multiple of 16. `malloc_usable_size()` returns `size - 8`.
- The footer repeats `size`. The 8 bytes in front of any header are therefore the previous block's size, which is how `free()` finds the previous block without a back pointer.
- `prev_free` and `next_free` link free blocks into the free list and are unused while the block is allocated.
- `magic` is `0xDEADBEEF` for arena blocks and `0xFEEDFACE` for blocks with their own mapping (which have no footer).

## How it Works

### Allocation (`malloc`)
1. Lock the heap mutex.
2. Compute the block size: room for the request plus the footer, rounded up to 16, at least 32.
3. If that is 128 KiB or more, `mmap` a dedicated region and return it.
4. Otherwise take the first free block that is large enough. If there is none, grow the heap.
5. Mark the block allocated before splitting, split off the unused tail as a new free block, merge that tail with a free neighbour, and put it on the free list.
6. Unlock and return the address just after the header.

### Deallocation (`free`)
1. Lock the heap mutex.
2. Validate the pointer: aligned, inside an arena (or a page-aligned dedicated mapping), correct magic number, not already free, footer intact. Abort on any failure.
3. Dedicated mappings are returned with `munmap`.
4. Arena blocks are marked free and merged with free neighbours on both sides: the next block is found from `size`, the previous one from its footer.
5. The merged block goes to the head of the free list.

### Other functions
- `calloc` checks `nmemb * size` for overflow, then zeroes the memory.
- `realloc` shrinks in place, grows in place by absorbing a free block that follows, and otherwise allocates, copies, and frees.
- `aligned_alloc`, `posix_memalign`, `memalign`, `valloc`, and `pvalloc` allocate extra space, place the block at an aligned address, and return the space in front of it to the free list.
- `heap_consistency_check()` walks every arena and the free list and checks the invariants above. The tests call it after every test.

## Building and Testing

Linux, with a C11 compiler and `make`. CI runs on Ubuntu. The code has a macOS path (arenas come from `mmap`), but it is not tested: on macOS the C library's own allocations do not go through a `malloc` defined in the program, so pointers from functions like `strdup` would reach this `free` and be rejected.

```bash
make build                  # build/libmemory-allocator.a and the shared library
make test                   # build and run tests/allocator.c
make test-one T=allocator   # run one test program
make check                  # format-check, cppcheck, and tests
make sanitize               # tests under UBSan
make valgrind               # tests under valgrind (Linux)
make docker-check           # check and sanitize inside the Dockerfile's image (Linux, CI tools)
make coverage               # build with --coverage and write .gcov files
make DEBUG=1 test           # build with -O0 -g3
```

Notes:
- AddressSanitizer and ThreadSanitizer cannot be used: they replace `malloc` and `free`, which is what this project does.
- `make valgrind` passes `--soname-synonyms=somalloc=nouserintercepts`. Without it, valgrind replaces this allocator with its own and tests nothing.
- The code is built with `-fno-builtin`, so the compiler does not assume our `malloc` behaves like the C library's (it could otherwise turn `malloc` plus `memset` inside `calloc` into a recursive call to `calloc`).
- Formatting uses `clang-format` 18.1.8 (`pipx install clang-format==18.1.8`), the version CI pins.

To use the allocator in another program, link the static library so that its `malloc` and `free` replace the C library's:

```bash
cc -Iinclude program.c build/libmemory-allocator.a -lpthread
```

## Documentation

The chapters in `docs/` build the allocator up step by step. Start with [docs/README.md](docs/README.md).

1. [Memory Fundamentals](docs/01_memory_fundamentals.md)
2. [Block Structure and Alignment](docs/02_block_structure.md)
3. [Memory Sourcing: sbrk and mmap](docs/03_memory_sourcing.md)
4. [Basic malloc](docs/04_basic_malloc.md)
5. [Free with Coalescing](docs/05_coalescing_free.md)
6. [Allocation Strategies](docs/06_allocation_strategies.md)
7. [Error Handling and Heap Integrity](docs/07_error_handling.md)
8. [Standard Compliance: calloc, realloc, aligned_alloc](docs/08_standard_compliance.md)
9. [Thread Safety with a Global Mutex](docs/09_thread_safety_global_mutex.md)
10. [Thread-Local Caches (design, not implemented)](docs/10_thread_local_optimization.md)
11. [Performance Analysis](docs/11_performance_analysis.md)

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md). Run `make check` before opening a pull request.

## License

MIT. See [LICENSE](LICENSE).
