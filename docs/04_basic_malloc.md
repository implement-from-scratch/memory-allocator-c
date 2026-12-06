# Chapter 04: malloc

With blocks (chapter 2) and arenas (chapter 3) in place, `malloc` is four steps: work out the block size, find a free block that fits, split off what is not needed, and grow the heap if nothing fits.

## The entry point

```c
void *malloc(size_t size)
{
    if (UNLIKELY(!allocator_initialized)) {
        allocator_init();
    }
    pthread_mutex_lock(&heap.heap_mutex);
    void *result = malloc_unsafe(size);
    pthread_mutex_unlock(&heap.heap_mutex);
    if (!result && size != 0) {
        errno = ENOMEM;
    }
    return result;
}
```

The public function takes the lock and calls `malloc_unsafe`, which does the work assuming the lock is held. Chapter 9 explains this split. A failed allocation sets `errno` to `ENOMEM`, as the C standard library's contract requires.

```c
static void *malloc_unsafe(size_t size)
{
    if (size == 0) {
        return NULL;
    }
    size_t payload = payload_for_request(size);
    if (payload == 0) {
        last_error = ALLOC_ERROR_INVALID_SIZE;
        return NULL;
    }
    if (payload >= MMAP_THRESHOLD) {
        return mmap_alloc_unsafe(size);
    }
    return arena_alloc_unsafe(payload);
}
```

`malloc(0)` may return either `NULL` or a unique pointer; this allocator returns `NULL`. Large requests get their own mapping (chapter 3); everything else comes from an arena.

## Finding a free block

```c
block_t *find_free_block(size_t size)
{
    /* First fit: take the first block that is large enough. */
    for (block_t *current = heap.free_head; current; current = current->next_free) {
        if (current->size >= size) {
            return current;
        }
    }
    return NULL;
}
```

The free list links only free blocks, so the search skips allocated memory entirely: its cost depends on how many free blocks there are, not on how many blocks the heap holds. This is an **explicit free list**, as opposed to an implicit one, where the allocator walks every block header in address order looking for a free one.

The policy is **first fit**: the first block that is big enough wins. Chapter 6 compares it with the alternatives.

```c
static void *arena_alloc_unsafe(size_t payload)
{
    block_t *block = find_free_block(payload);
    if (block) {
        remove_from_free_list(block);
    } else {
        block = extend_heap_unsafe(payload);
        if (!block) {
            last_error = ALLOC_ERROR_OUT_OF_MEMORY;
            return NULL;
        }
    }
    return place_block_unsafe(block, payload);
}
```

If nothing fits, the heap grows by at least 64 KiB (chapter 3) and the new free block is used.

## The free list

```c
void add_to_free_list(block_t *block)
{
    if (!block || !block->is_free) {
        return;
    }
    /* LIFO: insert at the head */
    block->prev_free = NULL;
    block->next_free = heap.free_head;
    if (heap.free_head) {
        heap.free_head->prev_free = block;
    }
    heap.free_head = block;
    heap.total_free += block->size - FOOTER_SIZE;
}
```

New free blocks go to the front of the list (**LIFO** order). The block freed most recently is found first, and it is the one most likely to still be in the CPU cache. The list is doubly linked so that `remove_from_free_list` can unlink a block from the middle in constant time, which merging (chapter 5) needs.

## Splitting

A free block is usually bigger than the request. Handing out the whole block would waste the rest, so `split_block` cuts it in two:

```text
before:  | header | free block of 4096 bytes .......................... |
after:   | header | 112 bytes (allocated) | header | free, 3952 bytes .. |
```

```c
bool can_split_block(const block_t *block, size_t needed_size)
{
    if (!block || block->size < needed_size) {
        return false;
    }
    /* The remainder must hold a header and the smallest possible payload. */
    return block->size - needed_size >= MIN_BLOCK_SIZE;
}
```

```c
block_t *split_block(block_t *block, size_t size)
{
    if (!can_split_block(block, size)) {
        return NULL;
    }
    block_t *rest = (block_t *)((char *)block + HEADER_SIZE + size);
    write_header(rest, block->size - size - HEADER_SIZE, 1);
    set_footer(rest);

    block->size = size;
    set_footer(block);
    return rest;
}
```

The remainder needs room for its own 32-byte header and the minimum payload. If it would be smaller, the block is handed out whole and the few extra bytes are wasted inside it: **internal fragmentation**, the price of not tracking tiny pieces.

## Placing the block

```c
static void *place_block_unsafe(block_t *block, size_t payload)
{
    /* Mark it allocated first, or the remainder would merge straight back. */
    block->is_free = 0;
    block->magic = MAGIC_NUMBER;
    block_t *rest = split_block(block, payload);
    if (rest) {
        rest = coalesce_blocks(rest);
        add_to_free_list(rest);
    }
    set_footer(block);

    heap.total_allocated += block->size - FOOTER_SIZE;
    heap.allocation_count++;
    return get_ptr_from_block(block);
}
```

The remainder is merged with its right-hand neighbour if that one is free, then put on the free list. The comment explains an ordering detail: the block is marked allocated **before** the split, because merging looks at both neighbours of the remainder, and the block being handed out is one of them.

Finally the user gets the address just past the header.
