# Chapter 03: Memory Sourcing

Before the allocator can hand out blocks, it needs memory to cut them from. This chapter covers how it asks the kernel for memory and how it lays a fresh chunk out as an **arena**.

## sbrk, kept aligned

```c
static char *sbrk_memory(size_t length)
{
#if USE_SBRK
    if (length > (size_t)INTPTR_MAX - ALIGNMENT) {
        return NULL;
    }
    char *current = sbrk(0);
    if (current == (char *)-1) {
        return NULL;
    }
    size_t pad = (ALIGNMENT - ((uintptr_t)current % ALIGNMENT)) % ALIGNMENT;
    char *result = sbrk((intptr_t)(length + pad));
    if (result == (char *)-1) {
        return NULL;
    }
    return result + pad;
#else
    (void)length;
    return NULL;
#endif
}
```

`sbrk(0)` returns the current program break without moving it. The break is not necessarily 16-byte aligned (other code may have moved it by an odd amount), so the function asks for a few extra bytes and skips them. `sbrk` takes a signed `intptr_t`, so lengths above `INTPTR_MAX` are refused instead of being passed in as negative numbers, which would shrink the heap.

macOS has deprecated `sbrk`, so there `USE_SBRK` is 0 and every arena comes from `mmap`. `sbrk` can also fail under some sandboxes and memory limits; the allocator then falls back to `mmap` too.

## mmap

```c
static void *map_memory(size_t length)
{
    void *ptr = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return ptr == MAP_FAILED ? NULL : ptr;
}
```

An anonymous private mapping is fresh zero-filled memory not backed by a file. `mmap` returns `MAP_FAILED` (not `NULL`) on failure, which is easy to get wrong. Mappings start on a page boundary, so they are always 16-byte aligned.

## Arenas: a prologue and an epilogue

A new chunk of memory becomes an arena: one large free block, fenced by two permanently allocated blocks.

```text
+----------+-------------------------------------------+----------+
| prologue | one free block (the rest of the arena)    | epilogue |
| 16 bytes |                                           | header,  |
| payload  |                                           | size 0   |
+----------+-------------------------------------------+----------+
```

```c
static block_t *init_arena(char *start, size_t length, bool from_sbrk)
{
    block_t *prologue = (block_t *)start;
    write_header(prologue, PROLOGUE_PAYLOAD, 0);
    set_footer(prologue);

    block_t *block = get_next_block(prologue);
    char *end = start + length;
    block_t *epilogue = (block_t *)(end - HEADER_SIZE);
    write_header(block, (size_t)((char *)epilogue - (char *)block) - HEADER_SIZE, 1);
    set_footer(block);
    write_header(epilogue, 0, 0);
    ...
}
```

The prologue and epilogue exist to remove special cases. When `free` looks at the neighbours of a block to merge with them (chapter 5), every real block has a neighbour on each side, and the fences are never free. So the merging code never needs to check whether it is at the start or end of the arena.

Each arena's start and end go into a fixed table:

```c
typedef struct {
    char *start;
    char *end;
    bool from_sbrk;
} arena_t;
```

A fixed array, not a growing list, because growing a list would need `malloc`, and this is `malloc`. `find_arena` searches the table to decide whether a pointer belongs to an arena at all (chapter 7).

## Growing the heap

When no free block is large enough, `extend_heap_unsafe` gets more memory:

```c
    size_t length = payload + overhead;
    length = length < ARENA_CHUNK_SIZE ? ARENA_CHUNK_SIZE : ALIGN_SIZE(length);
```

It asks for at least `ARENA_CHUNK_SIZE` (64 KiB) at a time. Asking for exactly what one request needs would mean a system call for nearly every `malloc`; a larger chunk is cut into many blocks.

Memory from `sbrk` usually lands directly after the previous arena. Then there is no need for a second arena with its own fences:

```c
        if (last->from_sbrk && memory == last->end) {
            /* Contiguous growth: the old epilogue becomes a free block. */
            block_t *block = (block_t *)(last->end - HEADER_SIZE);
            char *new_end = memory + length;
            block_t *epilogue = (block_t *)(new_end - HEADER_SIZE);
            write_header(block, (size_t)((char *)epilogue - (char *)block) - HEADER_SIZE, 1);
            set_footer(block);
            write_header(epilogue, 0, 0);
            last->end = new_end;
            heap.heap_end = new_end;
            return coalesce_blocks(block);
        }
```

```text
before:  | ... | last block (free) | epilogue |
after:   | ... | last block (free) | new free block ............ | epilogue |
                                     ^ old epilogue header reused
merged:  | ... | one free block ................................ | epilogue |
```

The old epilogue's header becomes the header of the new free block, a new epilogue goes at the new end, and `coalesce_blocks` merges the new block with the arena's last block if that one is free. The heap stays one arena, and large free regions stay in one piece.

If the new memory is somewhere else (another library moved the break, or it came from `mmap`), it becomes a new arena.

## Large requests get their own mapping

```c
    if (payload >= MMAP_THRESHOLD) {
        return mmap_alloc_unsafe(size);
    }
```

Requests of 128 KiB or more skip the arenas. Each gets a mapping of its own, with a header marked `MMAP_MAGIC`, and `free` returns it to the kernel with `munmap` at once. Memory inside an `sbrk` arena can only be returned by lowering the break, which is possible only for memory at the very end; a large block freed in the middle would stay in the process for good. glibc's `malloc` uses the same idea and starts with the same threshold, though it raises it at run time when large blocks are freed.

## Memory is not returned

Arena memory stays in the process until it exits. Freed blocks are reused, but the arenas never shrink. `allocator_cleanup` is empty and says why: other code, including the C library, may still hold pointers into the arenas at any time. Production allocators release the free pages inside arenas with `madvise(MADV_DONTNEED)`, which keeps the addresses valid but gives the physical memory back.
