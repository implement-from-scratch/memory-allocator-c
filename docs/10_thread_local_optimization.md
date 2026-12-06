# Chapter 10: Beyond One Lock

This chapter is a design. Nothing in it is implemented in `src/`, and its code blocks are sketches. It describes how production allocators remove the global lock from the common path, and how this allocator could be changed to do the same.

## The problem

Every `malloc` and `free` here takes the global mutex (chapter 9). In a program with many threads that allocate often, that one lock becomes the bottleneck: threads spend their time waiting for it, and the cache line holding it bounces between cores.

Most allocations are small, short-lived, and freed by the thread that allocated them. A design that serves those without touching shared state removes almost all of the contention.

## Thread caches

Give each thread a small private stock of free blocks, grouped by size class:

```c example
#define CACHE_CLASSES 16       /* 16, 32, ..., 256 bytes */
#define CACHE_DEPTH 32         /* blocks kept per class */

typedef struct {
    block_t *blocks[CACHE_CLASSES][CACHE_DEPTH];
    int count[CACHE_CLASSES];
} thread_cache_t;

static _Thread_local thread_cache_t cache;
```

`_Thread_local` gives every thread its own copy of the variable, with no locking needed to use it.

- **`malloc`** of a small size looks in the thread's cache for its class first. If there is a block, it is returned with no lock at all.
- **`free`** of a small block puts it in the freeing thread's cache, if there is room. No lock.
- Only when the cache for a class is empty (on `malloc`) or full (on `free`) does the thread take the global lock, and then it moves several blocks at once, so the lock is taken once per batch instead of once per call.

```c example
void *cached_malloc(size_t size)
{
    int cls = size_class(size);
    if (cls >= 0 && cache.count[cls] > 0) {
        block_t *block = cache.blocks[cls][--cache.count[cls]];
        return get_ptr_from_block(block);
    }
    return malloc(size); /* slow path: global lock, and refill the cache */
}
```

This is the design of glibc's `tcache` (added in glibc 2.26), and the core idea of tcmalloc and jemalloc.

## The hard parts

A thread cache is simple to describe and full of edge cases. Each of these is a real problem production allocators solve:

- **Blocks in a cache look allocated to the heap.** A cached block must not be merged with its neighbours, or `free` of the block next to it would absorb memory a thread still holds. Cached blocks therefore stay marked allocated, and coalescing for them is deferred until they leave the cache.
- **Thread exit.** When a thread ends, its cache must be returned to the heap, or the memory leaks. That needs a destructor registered with `pthread_key_create`, since `_Thread_local` variables have none in C.
- **Memory held hostage.** A thread that allocates a lot and then goes idle keeps its cache full. Caches are kept small for that reason, and some allocators let other threads reclaim them.
- **Cross-thread frees.** Producer-consumer programs allocate in one thread and free in another. The consumer's cache fills with blocks that the producer then has to get back through the global heap. jemalloc and mimalloc route such frees back to the owning thread's heap.
- **Double-free checks get weaker.** A block freed twice into a cache, without the heap's checks, ends up in the cache twice. glibc added a per-entry key to `tcache` to detect this after it became a common exploitation technique.

## Per-thread arenas

The next step after caches is to give threads separate heaps. glibc creates up to eight arenas per CPU core, each with its own lock, and assigns threads to them; contention drops because threads rarely share an arena. The cost is memory: free space in one arena cannot serve another thread's request.

## Where to start

To add a thread cache to this allocator:

1. Add size classes and a `_Thread_local` cache as above.
2. In `malloc`, try the cache before taking the lock. In `free`, after the pointer checks, put small blocks into the cache instead of calling `free_unsafe`.
3. Refill and flush in batches under the lock.
4. Flush a thread's cache from a `pthread_key_create` destructor.
5. Extend the eight-thread test to count how often the slow path runs, and check that every block still has its owner's byte pattern at the end.

The test from chapter 9 is a good safety net for this work, because any bug that hands one block to two threads shows up as a corrupted pattern.
