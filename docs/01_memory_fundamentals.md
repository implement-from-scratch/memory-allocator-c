# Chapter 01: Memory Fundamentals

Every C program asks for memory with `malloc` and gives it back with `free`. This guide builds both, plus `calloc`, `realloc`, and the aligned variants, as a library that can replace the C library's allocator in any program. The finished allocator is about a thousand lines in `src/allocator.c`; each chapter explains one part of it.

## Where heap memory comes from

A process sees its memory as one large range of addresses:

```text
high addresses
+----------------------+
| stack                |  grows down
|          |           |
|          v           |
|                      |
|  mmap region         |  shared libraries, mmap() mappings
|                      |
|          ^           |
|          |           |
| heap                 |  grows up, to the "program break"
+----------------------+
| .bss  .data  .text   |  globals and code
+----------------------+
low addresses
```

The kernel gives memory to a process in whole pages (usually 4096 bytes), through two system calls:

- **`sbrk(n)`** moves the end of the heap, the **program break**, up by `n` bytes and returns the old end. The new bytes sit directly after the old ones, so a heap grown with `sbrk` is one contiguous range.
- **`mmap`** maps a new region anywhere in the address space. Each call returns a separate region that can be unmapped on its own with `munmap`.

A system call costs far more than a function call, and the kernel deals only in pages. Programs want many small objects of arbitrary sizes. An allocator bridges the two: it gets large chunks from the kernel now and then, and carves them into the small pieces the program asks for.

## What malloc has to do

The interface is small, and its contract is strict:

- `malloc(n)` returns a pointer to at least `n` usable bytes, aligned for any type (16 bytes on x86-64 and arm64), or `NULL` with `errno` set to `ENOMEM`.
- `free(p)` takes back a pointer that `malloc` returned. It is given no size, so the allocator must find the size itself.
- Memory that is freed should be reused, so a program that allocates and frees in a loop does not grow forever.
- Blocks may be freed in any order, by any thread.

Those last points are what make an allocator hard. Free blocks of mixed sizes end up scattered through the heap (**fragmentation**), and the allocator must find a good one quickly and merge neighbours back together.

## The design of this allocator

```text
one arena (from one sbrk or mmap call)
+----------+---------+---------+-----+---------+----------+
| prologue | block 1 | block 2 | ... | block n | epilogue |
+----------+---------+---------+-----+---------+----------+

free list: head --> [block 2] <--> [block 7] <--> [block 4] --> NULL
```

- Memory comes in **arenas**. Small requests are served from arenas grown with `sbrk` (or `mmap` where `sbrk` is not available). Requests of 128 KiB or more get their own `mmap` mapping.
- An arena is a sequence of **blocks**. Each block starts with a 32-byte header holding its size, and ends with a copy of the size (a **footer**).
- Free blocks are linked into a doubly linked **free list**. `malloc` takes the first free block that is large enough (first fit) and splits off what it does not need.
- `free` merges the block with free neighbours on both sides in constant time, using the footers to find the block before it.
- One mutex protects all of it.

| Chapter | Topic | Code |
| :--- | :--- | :--- |
| 2 | block headers, footers, alignment | `include/allocator.h` |
| 3 | arenas, `sbrk`, `mmap` | `sbrk_memory`, `init_arena`, `extend_heap_unsafe` |
| 4 | `malloc`: first fit and splitting | `malloc_unsafe`, `find_free_block`, `split_block` |
| 5 | `free`: coalescing | `free_unsafe`, `coalesce_blocks` |
| 6 | placement policies | `find_free_block` and the alternatives |
| 7 | detecting bad frees and corruption | `checked_block_unsafe`, `heap_consistency_check` |
| 8 | `calloc`, `realloc`, `aligned_alloc` | the public functions |
| 9 | thread safety | the global mutex, `pthread_atfork` |
| 10 | per-thread caches | a design, not implemented here |
| 11 | testing and measuring | `tests/allocator.c` |

## Replacing the system allocator

The library defines functions named `malloc`, `free`, and the rest. A program linked against `build/libmemory-allocator.a`, or started with `LD_PRELOAD=build/libmemory-allocator.so`, calls these instead of the C library's. So does the C library itself: `printf`, `fopen`, and `strdup` all allocate. That has two consequences that come up again and again in this guide:

- The allocator must never call `malloc`, directly or through a library function such as `printf`, while it holds its lock. It would call itself and deadlock (chapter 9).
- It is compiled with `-fno-builtin`. Otherwise the compiler, which knows what `malloc` and `memset` mean, may "optimize" `malloc` followed by `memset` into a call to `calloc`, which in this library calls `malloc` and `memset`.
