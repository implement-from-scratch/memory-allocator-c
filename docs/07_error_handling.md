# Chapter 07: Error Handling and Heap Integrity

Most memory bugs in a program show up first in the allocator. A double free, a write past the end of a buffer, or a `free` of a pointer that never came from `malloc` damages the allocator's own data, and the crash comes later, somewhere unrelated. This chapter is about catching those bugs at the `free` that causes them.

## What free checks

```c
static block_t *checked_block_unsafe(void *ptr)
{
    if (!IS_ALIGNED(ptr)) {
        fatal_error(ALLOC_ERROR_MISALIGNED, "free of misaligned pointer", ptr);
    }
    block_t *block = get_block_from_ptr(ptr);
    const arena_t *arena = find_arena(block);

    if (arena) {
        block_status_t status = verify_block_integrity(block);
        if (status != BLOCK_VALID || block->magic != MAGIC_NUMBER) {
            fatal_error(ALLOC_ERROR_CORRUPTION, "heap corruption (bad block header)", ptr);
        }
        if (block->is_free) {
            fatal_error(ALLOC_ERROR_DOUBLE_FREE, "double free", ptr);
        }
        if (get_footer(block) != block->size) {
            fatal_error(ALLOC_ERROR_CORRUPTION, "heap corruption (bad footer)", ptr);
        }
        return block;
    }
    ...
}
```

In order:

1. **Alignment.** Every pointer `malloc` returns is 16-byte aligned. A misaligned pointer was never returned by it, for example a pointer into the middle of an array.
2. **Which arena.** `find_arena` checks the address against the arena table. A pointer inside an arena gets the arena checks; anything else must be a block with its own mapping.
3. **The header.** The magic number must be `MAGIC_NUMBER`, the size a multiple of 16, the free flag 0 or 1. A buffer overflow from the block in front usually destroys at least one of these.
4. **Double free.** A block already marked free is being freed again. Without this check, the block would go onto the free list twice, and two later `malloc` calls would return the same memory.
5. **The footer.** It must still equal the size in the header. A write past the end of the user's data hits the footer first, so this catches overflows of the block itself.

`verify_block_integrity` gathers the header checks:

```c
block_status_t verify_block_integrity(block_t *block)
{
    if (!block) {
        return BLOCK_OUT_OF_BOUNDS;
    }
    if (!IS_ALIGNED(block)) {
        return BLOCK_MISALIGNED;
    }
    if (block->magic != MAGIC_NUMBER && block->magic != MMAP_MAGIC) {
        return BLOCK_CORRUPT_MAGIC;
    }
    if (block->size % ALIGNMENT != 0) {
        return BLOCK_INVALID_SIZE;
    }
    if (block->is_free != 0 && block->is_free != 1) {
        return BLOCK_INVALID_FREE_STATE;
    }
    return BLOCK_VALID;
}
```

## Pointers outside the arenas

A pointer that is not inside any arena should be a large block with its own mapping. Such a block starts on a page boundary, so that is checked **before** reading its header: reading the header of an arbitrary pointer could itself crash.

```c
    if ((uintptr_t)block % page_size() != 0) {
        fatal_error(ALLOC_ERROR_INVALID_POINTER, "free of pointer not from malloc", ptr);
    }
```

A double free of such a block is the one case this allocator does not report clearly. `free` clears the magic number before unmapping, but after the `munmap` the header is gone, so a second `free` of the same pointer reads unmapped memory and dies with a segmentation fault. (If something else has been mapped at that address in the meantime, the magic check catches it instead.)

## Failing safely

```c
static void fatal_error(alloc_error_t error, const char *what, const void *ptr)
{
    last_error = error;
    char message[160];
    int len = snprintf(message, sizeof(message), "allocator: %s at %p\n", what, ptr);
    if (error_handler) {
        error_handler(error, message);
    }
    if (len > 0) {
        size_t to_write = (size_t)len < sizeof(message) ? (size_t)len : sizeof(message) - 1;
        ssize_t written = write(STDERR_FILENO, message, to_write);
        (void)written;
    }
    abort();
}
```

Once the heap is known to be damaged, nothing the allocator does next can be trusted, so it aborts. That is what glibc does too (`free(): double free detected in tcache 2`). Two details matter:

- **It must not allocate.** The heap lock is held and the heap is damaged. `fprintf` may call `malloc`; `snprintf` into a stack buffer followed by `write(2)` does not.
- **`abort` raises `SIGABRT`.** A debugger stops right at the bad `free`, and a core dump shows its stack.

`set_error_handler` lets a program log the error its own way before the abort. The handler runs with the lock held, so it must not allocate either.

## Testing that errors are caught

A test cannot call `free` twice and then check that it aborted: the test would abort too. So the tests run each bug in a child process and check how it died:

```c
static bool child_aborts(void (*fn)(void))
{
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) {
        return false;
    }
    if (pid == 0) {
        /* Silence the allocator's diagnostic in the child. */
        if (freopen("/dev/null", "w", stderr) == NULL) {
            _exit(2);
        }
        fn();
        _exit(0); /* Reaching here means the error was not detected. */
    }
    int status = 0;
    if (waitpid(pid, &status, 0) != pid) {
        return false;
    }
    return WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
}
```

`tests/allocator.c` uses it for a double free and for a `free` after the header's magic number was overwritten.

## Checking the whole heap

`heap_consistency_check` walks every arena from its prologue to its epilogue and then the free list, and checks every invariant the allocator relies on:

```c
            if (block->is_free) {
                if (prev_free) {
                    return false; /* Two adjacent free blocks were not merged */
                }
                free_blocks++;
                free_bytes += block->size - FOOTER_SIZE;
            }
```

Every block has a valid header and a matching footer; no two free blocks are adjacent (coalescing always merges them); every block on the free list is free and inside an arena, with correct back links; the list has no cycle and holds exactly the free blocks the walk found; and the free byte count matches `heap.total_free`. The test program calls it after every test, which catches a bookkeeping bug at the test that caused it.
