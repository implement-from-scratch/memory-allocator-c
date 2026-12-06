# Chapter 09: Thread Safety with a Global Mutex

The heap is shared by every thread in the process. Two threads that run `malloc` at once could both take the same free block, or both relink the free list and leave it pointing into nowhere. This allocator makes every operation safe with the simplest correct tool: one mutex around all heap state.

## One lock, taken once

```c
heap_info_t heap = {.heap_mutex = PTHREAD_MUTEX_INITIALIZER};
```

The mutex lives in the heap structure and is initialized statically, so it works before `main` runs, which matters because the C library allocates during startup.

Every public function follows the same pattern: lock, call an `_unsafe` helper, unlock.

```c
void free(void *ptr)
{
    if (!ptr) {
        return;
    }
    pthread_mutex_lock(&heap.heap_mutex);
    free_unsafe(ptr);
    pthread_mutex_unlock(&heap.heap_mutex);
}
```

The `_unsafe` helpers assume the lock is held and never take it themselves. That rule is what makes composition possible. `realloc_unsafe` calls `malloc_unsafe` and `free_unsafe`; if those took the lock, `realloc` would try to lock a mutex it already holds and deadlock (POSIX mutexes are not recursive by default). The naming makes the rule visible at every call site.

## Never allocate while holding the lock

The C library allocates behind the scenes. `printf` may allocate a buffer the first time it is used; so may `fopen`, `strerror`, and `qsort`. If the allocator called any of them with the lock held, the library would call `malloc`, which would try to take the lock the same thread already holds: deadlock.

The allocator is written around that:

- Error messages are built with `snprintf` into a stack buffer and written with `write(2)`, neither of which allocates (chapter 7).
- `allocator_stats` copies the statistics under the lock and prints them after releasing it:

```c
void allocator_stats(void)
{
    /* Copy under the lock, print after releasing it: printf may call malloc. */
    pthread_mutex_lock(&heap.heap_mutex);
    heap_info_t snapshot = heap;
    pthread_mutex_unlock(&heap.heap_mutex);
    ...
}
```

- The arena table is a fixed array rather than a growing list, so recording a new arena never needs memory.
- The page size is looked up once, in `allocator_init`, before any threads exist.

## fork

`fork` copies a process with only the calling thread. If another thread held the heap lock at that moment, the child inherits a locked mutex that no thread will ever unlock, and its first `malloc` hangs forever.

`pthread_atfork` registers functions to run around every `fork`:

```c
static void atfork_prepare(void)
{
    pthread_mutex_lock(&heap.heap_mutex);
}

static void atfork_release(void)
{
    pthread_mutex_unlock(&heap.heap_mutex);
}
```

Before the fork, the forking thread takes the heap lock, so no other thread is in the middle of changing the heap. After the fork, both parent and child release it. The child starts with a consistent heap and an unlocked mutex.

Registration itself has a trap:

```c
static void register_atfork_once(void)
{
    /* pthread_atfork may itself call malloc, so mark the work done first. */
    if (__atomic_exchange_n(&atfork_registered, 1, __ATOMIC_ACQ_REL) == 0) {
        pthread_atfork(atfork_prepare, atfork_release, atfork_release);
    }
}
```

`pthread_atfork` allocates memory to store the handlers, so it calls `malloc`, which, the first time, calls `allocator_init`, which would register again. Setting the flag atomically before calling `pthread_atfork` makes the nested call do nothing.

## What one lock costs

The global lock is correct and simple, and it serializes everything: with eight threads allocating at once, seven wait. The lock itself also costs an atomic operation even when uncontended, and the cache line holding it moves between CPU cores on every allocation from a different thread.

The test suite runs eight threads making thousands of mixed allocations each. Every thread fills its blocks with its own byte pattern and verifies them at the end, so if two threads were ever given overlapping memory, the patterns would collide and the test would fail. It checks correctness, not speed.

Chapter 10 describes how production allocators avoid the lock on the common path.
