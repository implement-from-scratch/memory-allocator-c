# Chapter 08: The Rest of the Standard Interface

A replacement `malloc` must also replace every other function that hands out or takes back heap memory. If a program called this library's `malloc` and the C library's `realloc` on the same pointer, the two allocators would corrupt each other's data. This chapter goes through `calloc`, `realloc`, the aligned allocators, and `malloc_usable_size`.

## calloc: zeroed, and overflow-checked

```c
void *calloc(size_t nmemb, size_t size)
{
    if (nmemb != 0 && size > SIZE_MAX / nmemb) {
        errno = ENOMEM;
        return NULL;
    }
    size_t total = nmemb * size;
    void *ptr = malloc(total);
    if (ptr) {
        memset(ptr, 0, total);
    }
    return ptr;
}
```

The multiplication is the dangerous part. `calloc(1u << 31, 4)` on a 32-bit system would overflow to 0, allocate nothing, and hand back a pointer the caller believes holds 8 GiB. The check `size > SIZE_MAX / nmemb` detects the overflow before it happens. This bug has caused real security holes, which is why the C standard requires `calloc` to check.

The `memset` is needed even though fresh memory from the kernel is zeroed: a block reused from the free list still holds its previous contents. (glibc skips the `memset` for fresh `mmap` memory; this allocator always clears.)

## realloc: in place when possible

`realloc` changes a block's size and keeps its contents. The simple version allocates, copies, and frees. This one first tries to avoid the copy:

```c
        if (payload > block->size) {
            /* Grow in place by absorbing a free block that follows. */
            block_t *next = get_next_block(block);
            if (next->is_free && next->magic == MAGIC_NUMBER &&
                block->size + HEADER_SIZE + next->size >= payload) {
                remove_from_free_list(next);
                heap.total_allocated -= block->size - FOOTER_SIZE;
                block->size += HEADER_SIZE + next->size;
                memset(next, 0xDD, HEADER_SIZE);
                heap.total_allocated += block->size - FOOTER_SIZE;
                set_footer(block);
            }
        }

        if (payload <= block->size) {
            /* Shrink in place, returning the tail to the free list. */
            size_t before = block->size;
            block_t *rest = split_block(block, payload);
            if (rest) {
                heap.total_allocated -= before - block->size;
                rest = coalesce_blocks(rest);
                add_to_free_list(rest);
            }
            return ptr;
        }
```

- **Growing:** if the block after this one is free and the two together are big enough, absorb it. No copy, and the pointer does not change. A string or vector that keeps growing at the end of the heap benefits most.
- **Shrinking**, or growing into the absorbed space: keep the block and split off the unused tail as a new free block.
- **Otherwise:** allocate a new block, copy the old contents, free the old block.

```c
    /* Move: allocate a new block, copy, free the old one. */
    void *new_ptr = malloc_unsafe(size);
    if (!new_ptr) {
        return NULL;
    }
    memcpy(new_ptr, ptr, old_usable < size ? old_usable : size);
    free_unsafe(ptr);
    return new_ptr;
```

If the new allocation fails, `realloc` returns `NULL` and leaves the old block untouched, as the standard requires. That is why `p = realloc(p, n)` is a leak when it fails: the old pointer is lost.

The public `realloc` also handles the edge cases the standard names: `realloc(NULL, n)` is `malloc(n)`, and `realloc(p, 0)` frees `p` and returns `NULL`.

## aligned_alloc and friends

Some memory needs stricter alignment than 16: a page-aligned buffer for `O_DIRECT` I/O, a 64-byte-aligned structure that must not share a cache line. `aligned_alloc(alignment, size)` provides it.

The approach is to over-allocate, then cut off the unaligned front as a free block:

```text
raw block from malloc:
| hdr | ........................................................ |
      ^ raw (16-aligned)
                         ^ aligned address (multiple of alignment)
result:
| hdr | free block (front)  | hdr | the aligned block    | free (rest) |
```

```c
    void *raw = arena_alloc_unsafe(payload + alignment + MIN_BLOCK_SIZE);
```

Asking for `alignment + MIN_BLOCK_SIZE` extra bytes guarantees an aligned address far enough into the block that the part in front can become a whole free block of its own, header included. The front part is then freed back to the heap and whatever is left after the requested size is split off too, so the only waste is temporary.

The other functions are wrappers with different conventions:

| Function | Difference |
| :--- | :--- |
| `posix_memalign(&p, alignment, size)` | returns an error code instead of setting `errno`; alignment must also be a multiple of `sizeof(void *)` |
| `memalign(alignment, size)` | obsolete glibc name for `aligned_alloc` |
| `valloc(size)` | aligned to the page size |
| `pvalloc(size)` | page-aligned, and the size rounded up to whole pages |

All of them reject an alignment that is not a power of two.

## malloc_usable_size

```c
static size_t usable_size(const block_t *block)
{
    return block->magic == MMAP_MAGIC ? block->size : block->size - FOOTER_SIZE;
}
```

A request is rounded up, so a block often has a few more usable bytes than were asked for. `malloc_usable_size` reports them. It is a glibc extension, but programs (and some libraries) call it, so a replacement allocator must provide it, and must report a size that really is usable: here that is everything except the footer.

## errno

Every function that can fail for lack of memory sets `errno` to `ENOMEM`; `aligned_alloc` with a bad alignment sets `EINVAL`. Many programs only check for `NULL`, but those that print `strerror(errno)` would otherwise report a stale, unrelated error.
