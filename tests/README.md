# Tests

`allocator.c` is one test program linked against `build/libmemory-allocator.a`,
so its `malloc` and `free` calls (and those made by the C library) go to this
allocator. After every test it runs `heap_consistency_check()`.

It covers basic allocation, alignment, `calloc` overflow, `realloc` (moving,
growing and shrinking in place), splitting, coalescing, aligned allocation,
`malloc_usable_size`, dedicated mappings for large blocks, 8 threads making
mixed allocations with data verification, and error detection: a double free
and a free of a corrupted header must abort, which is checked in a forked
child process.

```bash
make test       # build and run
make sanitize   # under UBSan
make valgrind   # under valgrind (sets ALLOCATOR_TEST_NO_RLIMIT, see below)
```

The memory pressure test lowers `RLIMIT_AS` to 100 MB and expects a 200 MB
request to fail. Set `ALLOCATOR_TEST_NO_RLIMIT=1` to skip it when the process
needs more address space, as it does under valgrind.
