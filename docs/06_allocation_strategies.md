# Chapter 06: Allocation Strategies

When several free blocks are large enough, which one should `malloc` take? The choice, the **placement policy**, decides how fast `malloc` is and how badly the heap fragments over time. This allocator uses first fit. This chapter explains why, and what the alternatives cost.

## First fit (what this allocator does)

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

The search stops at the first match, so it is fast when a suitable block is near the front of the list. With LIFO insertion (chapter 4), the front holds recently freed blocks, which often have exactly the size the program is about to ask for again: programs tend to free and reallocate objects of the same type.

The weakness is that large blocks near the front get split for small requests, leaving a trail of small leftovers, and in the worst case the search walks the whole list.

## The alternatives

The other classic policies differ only in this one function. Each is shown here as a sketch; none of them is in `src/`.

**Best fit** takes the smallest block that is large enough, which wastes the least space per allocation but must look at every free block unless it finds an exact match:

```c example
block_t *best_fit(size_t size)
{
    block_t *best = NULL;
    for (block_t *b = heap.free_head; b; b = b->next_free) {
        if (b->size >= size && (!best || b->size < best->size)) {
            best = b;
            if (b->size == size) {
                break; /* cannot do better */
            }
        }
    }
    return best;
}
```

Studies of real programs (Johnstone and Wilson, 1998) found best fit and address-ordered first fit both fragment very little; the difference that matters more is how fast the search is.

**Next fit** starts each search where the last one stopped. It spreads allocations through the heap and avoids rescanning the same small blocks at the front, but in practice it fragments more than first fit, because it keeps cutting into blocks all over the heap instead of leaving some untouched.

**Worst fit** takes the largest block, so the leftover is as large as possible. It sounds sensible and works badly: it destroys exactly the large blocks that large requests need.

## Segregated free lists

Production allocators avoid the linear search altogether. They keep one free list per **size class** (for example 16, 32, 48, 64, ... bytes, then powers of two):

```text
class   16: [b] -> [b] -> [b]
class   32: [b]
class   48: (empty)
class   64: [b] -> [b]
...
class 4096+: [b] -> [b]       (sorted or searched)
```

A request goes to its class; if that list is empty, to the next larger class. Small allocations become constant time, and best fit falls out almost for free, since every block in a class has nearly the right size. glibc's bins, jemalloc's and tcmalloc's size classes, and the kernel's slab caches (see [slab-allocator-c](https://github.com/implement-from-scratch/slab-allocator-c)) are all versions of this idea.

Changing this allocator to segregated lists would replace `heap.free_head` with an array of heads, pick the list in `add_to_free_list` and `remove_from_free_list` from the block size, and search upward from the request's class in `find_free_block`. Splitting and coalescing would not change. It is a good exercise once the single list is clear.

## Measuring the result

`allocator_stats` prints how much of the heap is free:

```c
    if (snapshot.total_allocated + snapshot.total_free > 0) {
        double fragmentation = (double)snapshot.total_free /
                               (double)(snapshot.total_allocated + snapshot.total_free) * 100.0;
        printf("Free share of heap:       %.2f%%\n", fragmentation);
    }
```

A high free share is not necessarily bad (it may be memory freed after a peak, ready for reuse). Fragmentation is when that free memory is split into pieces too small for the requests that arrive. A fuller measure would compare the largest free block with the total free bytes: if they are close, free space is in one piece.
