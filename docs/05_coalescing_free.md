# Chapter 05: free and Coalescing

`free` has two jobs: mark the block free, and merge it with any free neighbours. Without merging, the heap would fill with small free blocks that are each too small for a larger request, even when together they would be plenty: **external fragmentation**.

## free

```c
static void free_unsafe(void *ptr)
{
    block_t *block = checked_block_unsafe(ptr);

    if (block->magic == MMAP_MAGIC) {
        heap.total_allocated -= block->size;
        heap.allocation_count--;
        heap.mmap_count--;
        block->magic = 0; /* A second free of this pointer will not find MMAP_MAGIC */
        munmap(block, HEADER_SIZE + block->size);
        return;
    }

    heap.total_allocated -= block->size - FOOTER_SIZE;
    heap.allocation_count--;
    block->is_free = 1;
    set_footer(block);
    block = coalesce_blocks(block);
    add_to_free_list(block);
}
```

`checked_block_unsafe` validates the pointer first and aborts on anything suspicious (chapter 7). A block with its own mapping goes straight back to the kernel. An arena block is marked free, merged with its neighbours, and put on the free list.

## Finding the neighbours

The block **after** a block is easy to find: it starts right after this block's last byte.

```c
block_t *get_next_block(block_t *block)
{
    if (!block) {
        return NULL;
    }
    return (block_t *)((char *)block + HEADER_SIZE + block->size);
}
```

The block **before** it is harder: nothing in the header points backwards. This is where the footer (chapter 2) earns its 8 bytes. The previous block's footer sits immediately in front of this block's header, and it holds the previous block's size:

```text
| prev header | prev data ...... | prev footer | this header | this data ...
                                 ^ size of prev, read from here
^ this header - HEADER_SIZE - prev size
```

```c
    /* The previous block's footer sits immediately before our header. */
    size_t prev_size = *(size_t *)((char *)block - FOOTER_SIZE);
    char *prev_addr = (char *)block - HEADER_SIZE - prev_size;
    if (prev_addr < arena->start) {
        return NULL;
    }
    block_t *prev = (block_t *)prev_addr;
    if (verify_block_integrity(prev) != BLOCK_VALID || prev->size != prev_size) {
        return NULL;
    }
    return prev;
```

Both directions take constant time. Without footers, finding the previous block would mean walking the arena from its start.

The result is checked before it is trusted: the computed address must be inside the arena and must hold a valid header whose size matches the footer. A corrupted footer then makes `get_prev_block` return `NULL` (no merge) instead of pointing at garbage.

## Merging

```c
block_t *coalesce_blocks(block_t *block)
{
    block_t *next = get_next_block(block);
    if (next->is_free && next->magic == MAGIC_NUMBER) {
        remove_from_free_list(next);
        block->size += HEADER_SIZE + next->size;
        set_footer(block);
        memset(next, 0xDD, HEADER_SIZE); /* Poison the dead header */
    }

    block_t *prev = get_prev_block(block);
    if (prev && prev->is_free) {
        remove_from_free_list(prev);
        prev->size += HEADER_SIZE + block->size;
        set_footer(prev);
        memset(block, 0xDD, HEADER_SIZE);
        block = prev;
    }
    return block;
}
```

There are four cases, depending on which neighbours are free:

```text
1. neither free:   [used][THIS][used]   ->  [used][THIS.........][used]  (no change)
2. next free:      [used][THIS][free]   ->  [used][THIS + next  ][used]
3. prev free:      [free][THIS][used]   ->  [prev + THIS        ][used]
4. both free:      [free][THIS][free]   ->  [prev + THIS + next ][used]
```

A merged block absorbs its neighbour's header as well as its data, so the merged size is the two sizes plus `HEADER_SIZE`. The absorbed header is overwritten with `0xDD` bytes, so that a stale pointer to it no longer looks like a valid block (its magic number is gone).

The merged neighbours are removed from the free list first, then the caller adds the result. That keeps a block from appearing on the list twice. Because the list is doubly linked, each removal is constant time. The rest of `free` is constant time too, except `find_arena`, which searches the arena table linearly; with `sbrk` growing one arena in place, that table usually has one entry.

Merging happens immediately on every `free` (**eager coalescing**), so no two free blocks are ever adjacent. `heap_consistency_check` verifies exactly that (chapter 7). Some allocators merge lazily, when an allocation fails to find a block, which makes `free` cheaper and leaves the work for later.

The arena's fences make the code above safe at the edges: the prologue and epilogue are never free, so the arena's first and last real blocks merge outward only into real blocks.
