/*
 * Memory Allocator - Core Implementation
 *
 * Layout of one arena (memory obtained with a single sbrk or mmap call):
 *
 *   +----------+---------+---------+-----+---------+----------+
 *   | prologue | block 1 | block 2 | ... | block n | epilogue |
 *   +----------+---------+---------+-----+---------+----------+
 *
 * The prologue is a permanently allocated block with the smallest possible
 * payload, and the epilogue is a permanently allocated header with size 0.
 * They guarantee that every real block has an allocated neighbour on each
 * side at worst, so coalescing never walks outside the arena.
 *
 * When an arena is grown with sbrk and the new memory directly follows it,
 * the old epilogue becomes the header of a new free block, a new epilogue is
 * written at the new end, and the new block is merged with the last block.
 *
 * Locking: every public function takes heap.heap_mutex exactly once and then
 * calls *_unsafe helpers that assume the lock is held. Nothing in this file
 * calls malloc, printf, or any other function that might allocate while the
 * lock is held, because that would re-enter malloc and deadlock.
 */

#include "allocator.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* sbrk is deprecated on macOS; arenas there always come from mmap. */
#ifdef __APPLE__
    #define USE_SBRK 0
#else
    #define USE_SBRK 1
#endif

#define MAX_ARENAS 1024
#define PROLOGUE_PAYLOAD ((size_t)ALIGNMENT) /* Just enough room for a footer */

typedef struct {
    char *start;
    char *end;
    bool from_sbrk;
} arena_t;

/* Global State */
heap_info_t heap = {.heap_mutex = PTHREAD_MUTEX_INITIALIZER};
bool allocator_initialized = false;
alloc_error_t last_error = ALLOC_SUCCESS;

static arena_t arenas[MAX_ARENAS];
static void (*error_handler)(alloc_error_t, const char *) = NULL;
static int atfork_registered = 0;

/* -------------------------------------------------------------------------
 * Small helpers
 * ---------------------------------------------------------------------- */

static size_t page_size(void)
{
    static size_t cached = 0;
    if (cached == 0) {
        long value = sysconf(_SC_PAGESIZE);
        cached = (value > 0) ? (size_t)value : 4096;
    }
    return cached;
}

/*
 * Converts a user request into a block size field: room for the request and
 * the footer, rounded up to ALIGNMENT. Returns 0 if the request is too large
 * to represent.
 */
static size_t payload_for_request(size_t size)
{
    if (size > SIZE_MAX - HEADER_SIZE - FOOTER_SIZE - 2 * ALIGNMENT - page_size()) {
        return 0;
    }
    size_t payload = ALIGN_SIZE(size + FOOTER_SIZE);
    return payload < MIN_BLOCK_PAYLOAD ? MIN_BLOCK_PAYLOAD : payload;
}

static void set_footer(block_t *block)
{
    size_t *footer = (size_t *)((char *)block + HEADER_SIZE + block->size - FOOTER_SIZE);
    *footer = block->size;
}

static size_t get_footer(const block_t *block)
{
    const size_t *footer =
        (const size_t *)((const char *)block + HEADER_SIZE + block->size - FOOTER_SIZE);
    return *footer;
}

static void write_header(block_t *block, size_t size, uint32_t is_free)
{
    block->size = size;
    block->is_free = is_free;
    block->magic = MAGIC_NUMBER;
    block->prev_free = NULL;
    block->next_free = NULL;
}

static const arena_t *find_arena(const void *ptr)
{
    for (size_t i = 0; i < heap.arena_count; i++) {
        if ((const char *)ptr >= arenas[i].start && (const char *)ptr < arenas[i].end) {
            return &arenas[i];
        }
    }
    return NULL;
}

/*
 * Reports a fatal heap error and aborts. Uses only snprintf on a stack buffer
 * and write(2), so it does not allocate.
 */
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

/* Make fork() safe: the child must not inherit a lock held by another thread. */
static void atfork_prepare(void)
{
    pthread_mutex_lock(&heap.heap_mutex);
}

static void atfork_release(void)
{
    pthread_mutex_unlock(&heap.heap_mutex);
}

static void register_atfork_once(void)
{
    /* pthread_atfork may itself call malloc, so mark the work done first. */
    if (__atomic_exchange_n(&atfork_registered, 1, __ATOMIC_ACQ_REL) == 0) {
        pthread_atfork(atfork_prepare, atfork_release, atfork_release);
    }
}

/* -------------------------------------------------------------------------
 * Block checks and navigation (caller holds the lock)
 * ---------------------------------------------------------------------- */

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

block_t *get_next_block(block_t *block)
{
    if (!block) {
        return NULL;
    }
    return (block_t *)((char *)block + HEADER_SIZE + block->size);
}

block_t *get_prev_block(block_t *block)
{
    if (!block) {
        return NULL;
    }
    const arena_t *arena = find_arena(block);
    if (!arena || (char *)block <= arena->start) {
        return NULL; /* The prologue has no predecessor */
    }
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
}

bool blocks_are_adjacent(const block_t *first, const block_t *second)
{
    if (!first || !second) {
        return false;
    }
    return (const char *)first + HEADER_SIZE + first->size == (const char *)second;
}

/* -------------------------------------------------------------------------
 * Free list (caller holds the lock)
 * ---------------------------------------------------------------------- */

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

void remove_from_free_list(block_t *block)
{
    if (!block || !block->is_free) {
        return;
    }
    if (block->prev_free) {
        block->prev_free->next_free = block->next_free;
    } else {
        heap.free_head = block->next_free;
    }
    if (block->next_free) {
        block->next_free->prev_free = block->prev_free;
    }
    heap.total_free -= block->size - FOOTER_SIZE;
    block->prev_free = NULL;
    block->next_free = NULL;
}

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

/* -------------------------------------------------------------------------
 * Splitting and coalescing (caller holds the lock)
 * ---------------------------------------------------------------------- */

bool can_split_block(const block_t *block, size_t needed_size)
{
    if (!block || block->size < needed_size) {
        return false;
    }
    /* The remainder must hold a header and the smallest possible payload. */
    return block->size - needed_size >= MIN_BLOCK_SIZE;
}

/*
 * Shrinks block to size bytes and turns the rest into a new free block,
 * which is returned. The new block is not on the free list yet. Returns NULL
 * if the remainder would be too small to be a block.
 */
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

/*
 * Merges a free block that is NOT on the free list with any free neighbours,
 * which are removed from the free list. Returns the merged block, which is
 * also not on the free list.
 */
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

/* Marks a free (unlisted) block as allocated, splitting off any excess. */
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

/* -------------------------------------------------------------------------
 * Getting memory from the operating system (caller holds the lock)
 * ---------------------------------------------------------------------- */

static void *map_memory(size_t length)
{
    void *ptr = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return ptr == MAP_FAILED ? NULL : ptr;
}

/*
 * Extends the program break by length bytes, keeping the start aligned.
 * Returns NULL if sbrk is unavailable or fails.
 */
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

/* Turns new memory into an arena: prologue, one free block, epilogue. */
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

    arenas[heap.arena_count].start = start;
    arenas[heap.arena_count].end = end;
    arenas[heap.arena_count].from_sbrk = from_sbrk;
    heap.arena_count++;
    if (!heap.heap_start) {
        heap.heap_start = start;
    }
    heap.heap_end = end;
    return block;
}

/*
 * Adds a free block of at least payload bytes to the heap and returns it,
 * merged with its neighbours and not on the free list.
 */
static block_t *extend_heap_unsafe(size_t payload)
{
    /* Room for the block itself, plus a prologue and epilogue if needed. */
    size_t overhead = HEADER_SIZE + PROLOGUE_PAYLOAD + 2 * HEADER_SIZE;
    if (payload > SIZE_MAX - overhead - ARENA_CHUNK_SIZE) {
        return NULL;
    }
    size_t length = payload + overhead;
    length = length < ARENA_CHUNK_SIZE ? ARENA_CHUNK_SIZE : ALIGN_SIZE(length);

    char *memory = sbrk_memory(length);
    if (memory && heap.arena_count > 0) {
        arena_t *last = &arenas[heap.arena_count - 1];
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
    }

    if (heap.arena_count == MAX_ARENAS) {
        /* The arena table is full. Memory from a non-contiguous sbrk is lost;
         * this only happens if other code keeps moving the program break. */
        return NULL;
    }
    if (memory) {
        return init_arena(memory, length, true);
    }

    /* sbrk is unavailable or failed (for example under some sandboxes). */
    length = (length + page_size() - 1) / page_size() * page_size();
    memory = map_memory(length);
    if (!memory) {
        return NULL;
    }
    return init_arena(memory, length, false);
}

/* Allocates from the arenas regardless of size. */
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

/* Gives a large request its own mapping, which free() returns with munmap. */
static void *mmap_alloc_unsafe(size_t size)
{
    size_t length = (HEADER_SIZE + size + page_size() - 1) / page_size() * page_size();
    block_t *block = map_memory(length);
    if (!block) {
        last_error = ALLOC_ERROR_OUT_OF_MEMORY;
        return NULL;
    }
    block->size = length - HEADER_SIZE;
    block->is_free = 0;
    block->magic = MMAP_MAGIC;
    block->prev_free = NULL;
    block->next_free = NULL;

    heap.total_allocated += block->size;
    heap.allocation_count++;
    heap.mmap_count++;
    return get_ptr_from_block(block);
}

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

/*
 * Checks that ptr is something this allocator handed out and returns its
 * header. Aborts on anything else, because continuing would corrupt the heap.
 */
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

    /* Not in an arena: it must be a block with its own mapping, which starts
     * on a page boundary. Check that before reading the header. */
    if ((uintptr_t)block % page_size() != 0) {
        fatal_error(ALLOC_ERROR_INVALID_POINTER, "free of pointer not from malloc", ptr);
    }
    if (block->magic != MMAP_MAGIC || block->is_free != 0 ||
        (block->size + HEADER_SIZE) % page_size() != 0) {
        if (block->magic == MAGIC_NUMBER || block->magic == MMAP_MAGIC) {
            fatal_error(ALLOC_ERROR_CORRUPTION, "heap corruption (bad block header)", ptr);
        }
        fatal_error(ALLOC_ERROR_INVALID_POINTER, "free of pointer not from malloc", ptr);
    }
    return block;
}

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

static size_t usable_size(const block_t *block)
{
    return block->magic == MMAP_MAGIC ? block->size : block->size - FOOTER_SIZE;
}

static void *realloc_unsafe(void *ptr, size_t size)
{
    block_t *block = checked_block_unsafe(ptr);
    size_t old_usable = usable_size(block);

    if (block->magic == MMAP_MAGIC) {
        if (size <= old_usable) {
            return ptr;
        }
    } else {
        size_t payload = payload_for_request(size);
        if (payload == 0) {
            last_error = ALLOC_ERROR_INVALID_SIZE;
            return NULL;
        }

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
    }

    /* Move: allocate a new block, copy, free the old one. */
    void *new_ptr = malloc_unsafe(size);
    if (!new_ptr) {
        return NULL;
    }
    memcpy(new_ptr, ptr, old_usable < size ? old_usable : size);
    free_unsafe(ptr);
    return new_ptr;
}

static void *aligned_alloc_unsafe(size_t alignment, size_t size)
{
    if (alignment <= ALIGNMENT) {
        return malloc_unsafe(size == 0 ? 1 : size);
    }
    size_t payload = payload_for_request(size == 0 ? 1 : size);
    if (payload == 0 || alignment > SIZE_MAX / 4 || payload > SIZE_MAX / 2 - alignment) {
        last_error = ALLOC_ERROR_INVALID_SIZE;
        return NULL;
    }

    /*
     * Allocate enough to find an aligned address that leaves room for a
     * whole free block in front of it, then split that front part off.
     */
    void *raw = arena_alloc_unsafe(payload + alignment + MIN_BLOCK_SIZE);
    if (!raw) {
        return NULL;
    }
    if ((uintptr_t)raw % alignment == 0) {
        block_t *block = get_block_from_ptr(raw);
        heap.total_allocated -= block->size - FOOTER_SIZE;
        block_t *rest = split_block(block, payload);
        if (rest) {
            rest = coalesce_blocks(rest);
            add_to_free_list(rest);
        }
        heap.total_allocated += block->size - FOOTER_SIZE;
        return raw;
    }

    block_t *front = get_block_from_ptr(raw);
    uintptr_t aligned = ((uintptr_t)raw + MIN_BLOCK_SIZE + alignment - 1) & ~(alignment - 1);
    block_t *block = (block_t *)(aligned - HEADER_SIZE);

    size_t front_size = (size_t)((char *)block - (char *)raw);
    size_t block_size = front->size - front_size - HEADER_SIZE;
    heap.total_allocated -= front->size - FOOTER_SIZE;

    write_header(block, block_size, 0);
    set_footer(block);

    front->size = front_size;
    front->is_free = 1;
    set_footer(front);
    front = coalesce_blocks(front);
    add_to_free_list(front);

    block_t *rest = split_block(block, payload);
    if (rest) {
        rest = coalesce_blocks(rest);
        add_to_free_list(rest);
    }
    heap.total_allocated += block->size - FOOTER_SIZE;
    return (void *)aligned;
}

/* -------------------------------------------------------------------------
 * Public interface
 * ---------------------------------------------------------------------- */

int allocator_init(void)
{
    (void)page_size(); /* Cache the page size before any threads start */
    register_atfork_once();
    allocator_initialized = true;
    return 0;
}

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

void free(void *ptr)
{
    if (!ptr) {
        return;
    }
    pthread_mutex_lock(&heap.heap_mutex);
    free_unsafe(ptr);
    pthread_mutex_unlock(&heap.heap_mutex);
}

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

void *realloc(void *ptr, size_t size)
{
    if (!ptr) {
        return malloc(size);
    }
    if (size == 0) {
        free(ptr);
        return NULL;
    }
    pthread_mutex_lock(&heap.heap_mutex);
    void *result = realloc_unsafe(ptr, size);
    pthread_mutex_unlock(&heap.heap_mutex);
    if (!result) {
        errno = ENOMEM;
    }
    return result;
}

void *aligned_alloc(size_t alignment, size_t size)
{
    if (alignment == 0 || (alignment & (alignment - 1)) != 0) {
        errno = EINVAL;
        return NULL;
    }
    if (UNLIKELY(!allocator_initialized)) {
        allocator_init();
    }
    pthread_mutex_lock(&heap.heap_mutex);
    void *result = aligned_alloc_unsafe(alignment, size);
    pthread_mutex_unlock(&heap.heap_mutex);
    if (!result) {
        errno = ENOMEM;
    }
    return result;
}

int posix_memalign(void **memptr, size_t alignment, size_t size)
{
    if (alignment < sizeof(void *) || (alignment & (alignment - 1)) != 0) {
        return EINVAL;
    }
    void *result = aligned_alloc(alignment, size);
    if (!result) {
        return ENOMEM;
    }
    *memptr = result;
    return 0;
}

void *memalign(size_t alignment, size_t size)
{
    return aligned_alloc(alignment, size);
}

void *valloc(size_t size)
{
    return aligned_alloc(page_size(), size);
}

void *pvalloc(size_t size)
{
    size_t rounded = (size + page_size() - 1) / page_size() * page_size();
    return aligned_alloc(page_size(), rounded == 0 ? page_size() : rounded);
}

size_t malloc_usable_size(void *ptr)
{
    if (!ptr) {
        return 0;
    }
    pthread_mutex_lock(&heap.heap_mutex);
    size_t result = usable_size(checked_block_unsafe(ptr));
    pthread_mutex_unlock(&heap.heap_mutex);
    return result;
}

/*
 * Memory is returned to the operating system when the process exits. Arenas
 * cannot be released early: other code (including the C library) may still
 * hold pointers into them. Kept for API compatibility.
 */
void allocator_cleanup(void)
{
}

void allocator_stats(void)
{
    /* Copy under the lock, print after releasing it: printf may call malloc. */
    pthread_mutex_lock(&heap.heap_mutex);
    heap_info_t snapshot = heap;
    pthread_mutex_unlock(&heap.heap_mutex);

    printf("=== Memory Allocator Statistics ===\n");
    printf("Allocated (usable bytes): %zu\n", snapshot.total_allocated);
    printf("Free (usable bytes):      %zu\n", snapshot.total_free);
    printf("Live allocations:         %zu (%zu with their own mapping)\n",
           snapshot.allocation_count,
           snapshot.mmap_count);
    printf("Arenas:                   %zu\n", snapshot.arena_count);
    if (snapshot.total_allocated + snapshot.total_free > 0) {
        double fragmentation = (double)snapshot.total_free /
                               (double)(snapshot.total_allocated + snapshot.total_free) * 100.0;
        printf("Free share of heap:       %.2f%%\n", fragmentation);
    }
}

/* -------------------------------------------------------------------------
 * Debugging
 * ---------------------------------------------------------------------- */

bool is_valid_heap_pointer(const void *ptr)
{
    pthread_mutex_lock(&heap.heap_mutex);
    bool result = ptr && find_arena(ptr) != NULL;
    pthread_mutex_unlock(&heap.heap_mutex);
    return result;
}

/*
 * Walks every arena and the free list and checks the invariants the allocator
 * relies on. Returns false at the first violation.
 */
static bool heap_consistency_check_unsafe(void)
{
    size_t free_blocks = 0;
    size_t free_bytes = 0;

    for (size_t i = 0; i < heap.arena_count; i++) {
        block_t *block = (block_t *)arenas[i].start;
        block_t *epilogue = (block_t *)(arenas[i].end - HEADER_SIZE);
        bool prev_free = false;

        while (block != epilogue) {
            if ((char *)block > (char *)epilogue || verify_block_integrity(block) != BLOCK_VALID ||
                block->magic != MAGIC_NUMBER || get_footer(block) != block->size) {
                return false;
            }
            if (block->is_free) {
                if (prev_free) {
                    return false; /* Two adjacent free blocks were not merged */
                }
                free_blocks++;
                free_bytes += block->size - FOOTER_SIZE;
            }
            prev_free = block->is_free;
            block = get_next_block(block);
        }
        if (epilogue->size != 0 || epilogue->is_free) {
            return false;
        }
    }

    size_t listed = 0;
    const block_t *prev = NULL;
    for (block_t *block = heap.free_head; block; block = block->next_free) {
        if (!block->is_free || block->prev_free != prev || !find_arena(block)) {
            return false;
        }
        prev = block;
        if (++listed > free_blocks) {
            return false; /* Cycle, or a block listed that the walk did not see */
        }
    }
    return listed == free_blocks && free_bytes == heap.total_free;
}

bool heap_consistency_check(void)
{
    pthread_mutex_lock(&heap.heap_mutex);
    bool result = heap_consistency_check_unsafe();
    pthread_mutex_unlock(&heap.heap_mutex);
    return result;
}

/* Writes a line to stdout with write(2), which does not allocate. */
static void print_line(const char *line, int len)
{
    if (len > 0) {
        size_t to_write = (size_t)len < 128 ? (size_t)len : 127;
        ssize_t written = write(STDOUT_FILENO, line, to_write);
        (void)written;
    }
}

void print_heap_layout(void)
{
    char line[128];
    fflush(stdout);
    pthread_mutex_lock(&heap.heap_mutex);
    for (size_t i = 0; i < heap.arena_count; i++) {
        size_t length = (size_t)(arenas[i].end - arenas[i].start);
        print_line(line,
                   snprintf(line, sizeof(line), "arena %p (%zu bytes)\n", (void *)arenas[i].start,
                            length));
        block_t *block = get_next_block((block_t *)arenas[i].start); /* Skip prologue */
        block_t *epilogue = (block_t *)(arenas[i].end - HEADER_SIZE);
        while (block < epilogue) {
            print_line(line,
                       snprintf(line,
                                sizeof(line),
                                "  block %p size %6zu %s\n",
                                (void *)block,
                                block->size,
                                block->is_free ? "free" : "used"));
            block = get_next_block(block);
        }
    }
    pthread_mutex_unlock(&heap.heap_mutex);
}

void print_free_list(void)
{
    char line[128];
    fflush(stdout);
    pthread_mutex_lock(&heap.heap_mutex);
    for (block_t *block = heap.free_head; block; block = block->next_free) {
        print_line(line,
                   snprintf(line, sizeof(line), "free %p size %6zu\n", (void *)block, block->size));
    }
    pthread_mutex_unlock(&heap.heap_mutex);
}

/* -------------------------------------------------------------------------
 * Error handling
 * ---------------------------------------------------------------------- */

const char *get_error_string(alloc_error_t error)
{
    switch (error) {
        case ALLOC_SUCCESS:
            return "Success";
        case ALLOC_ERROR_OUT_OF_MEMORY:
            return "Out of memory";
        case ALLOC_ERROR_INVALID_SIZE:
            return "Invalid size";
        case ALLOC_ERROR_DOUBLE_FREE:
            return "Double free detected";
        case ALLOC_ERROR_CORRUPTION:
            return "Heap corruption detected";
        case ALLOC_ERROR_MISALIGNED:
            return "Misaligned pointer";
        case ALLOC_ERROR_INVALID_POINTER:
            return "Invalid pointer";
        default:
            return "Unknown error";
    }
}

void set_error_handler(void (*handler)(alloc_error_t, const char *))
{
    pthread_mutex_lock(&heap.heap_mutex);
    error_handler = handler;
    pthread_mutex_unlock(&heap.heap_mutex);
}
