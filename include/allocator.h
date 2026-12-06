#ifndef ALLOCATOR_H
#define ALLOCATOR_H

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Memory Allocator - Core Header
 *
 * An educational, thread-safe replacement for malloc and free:
 * - Small blocks come from arenas grown with sbrk (mmap on macOS, or when
 *   sbrk fails). Requests of MMAP_THRESHOLD bytes or more get their own mmap.
 * - Every pointer returned is aligned to 16 bytes.
 * - First-fit search of an explicit, doubly linked free list.
 * - Boundary tags (a footer at the end of each block) let free() merge a
 *   block with both of its neighbours in constant time.
 * - Magic numbers and footers detect double frees and overwritten headers.
 * - One global mutex protects all heap state.
 */

/* Configuration Constants */
#define ALIGNMENT 16
#define MAGIC_NUMBER 0xDEADBEEF                /* Header of a block inside an arena */
#define MMAP_MAGIC 0xFEEDFACE                  /* Header of a block with its own mapping */
#define MMAP_THRESHOLD ((size_t)(128 * 1024))  /* 128KB threshold for mmap vs arena */
#define MIN_ALLOC_SIZE (sizeof(void *) * 2)    /* Minimum usable size of a block */
#define ARENA_CHUNK_SIZE ((size_t)(64 * 1024)) /* Smallest amount to grow an arena by */

/* Alignment Macros */
#define ALIGN_SIZE(size) (((size) + ALIGNMENT - 1) & ~((size_t)ALIGNMENT - 1))
#define IS_ALIGNED(ptr) (((uintptr_t)(ptr) % ALIGNMENT) == 0)

/* Block Header Structure (32 bytes on 64-bit systems)
 *
 *   block_t *                      user pointer
 *   |                              |
 *   v                              v
 *   +------+---------+-------+-----+-----+------------------------+--------+
 *   | size | is_free | magic | prev_free | next_free | user data  | footer |
 *   |  8   |    4    |   4   |     8     |     8     |            |   8    |
 *   +------+---------+-------+-----+-----+------------------------+--------+
 *   |<------------- HEADER_SIZE -------------------->|<------- size ------>|
 *
 * size is the number of bytes after the header, including the footer, and is
 * always a multiple of ALIGNMENT. The footer holds a copy of size, so the
 * block before any header can be found by reading the 8 bytes in front of it.
 * The footer is outside the area given to the user, so it stays valid while
 * the block is allocated: malloc_usable_size() is size - FOOTER_SIZE.
 *
 * prev_free and next_free link the block into the free list. They are only
 * meaningful while is_free == 1.
 *
 * Blocks larger than MMAP_THRESHOLD live in their own mapping. Their header
 * has magic == MMAP_MAGIC, no footer, and size is the usable size.
 */
typedef struct block {
    size_t size;      /* Bytes after the header, including the footer */
    uint32_t is_free; /* 0 = allocated, 1 = free */
    uint32_t magic;   /* MAGIC_NUMBER or MMAP_MAGIC */

    /* Free list pointers - only valid when is_free == 1 */
    struct block *prev_free;
    struct block *next_free;
} block_t;

/* Heap Management Structure */
typedef struct heap_info {
    void *heap_start; /* Start of the first arena */
    void *heap_end;   /* End of the most recently grown arena */

    block_t *free_head;      /* Head of free block list */
    size_t total_allocated;  /* Usable bytes in allocated blocks */
    size_t total_free;       /* Usable bytes in free blocks */
    size_t allocation_count; /* Number of live allocations */
    size_t mmap_count;       /* Live allocations that have their own mapping */
    size_t arena_count;      /* Number of separate arenas */

    pthread_mutex_t heap_mutex; /* Protects everything in this structure */
} heap_info_t;

/* Error Codes */
typedef enum {
    ALLOC_SUCCESS = 0,
    ALLOC_ERROR_OUT_OF_MEMORY,
    ALLOC_ERROR_INVALID_SIZE,
    ALLOC_ERROR_DOUBLE_FREE,
    ALLOC_ERROR_CORRUPTION,
    ALLOC_ERROR_MISALIGNED,
    ALLOC_ERROR_INVALID_POINTER
} alloc_error_t;

/* Block Validation Status */
typedef enum {
    BLOCK_VALID,
    BLOCK_CORRUPT_MAGIC,
    BLOCK_INVALID_SIZE,
    BLOCK_MISALIGNED,
    BLOCK_INVALID_FREE_STATE,
    BLOCK_OUT_OF_BOUNDS
} block_status_t;

/* Utility Macros */
#define HEADER_SIZE sizeof(block_t)
#define FOOTER_SIZE sizeof(size_t)
/* Smallest size field a block can have: room for MIN_ALLOC_SIZE plus a footer */
#define MIN_BLOCK_PAYLOAD ALIGN_SIZE(MIN_ALLOC_SIZE + FOOTER_SIZE)
#define MIN_BLOCK_SIZE (HEADER_SIZE + MIN_BLOCK_PAYLOAD)

/* Standard Allocator Interface (thread safe) */
void *malloc(size_t size);
void *calloc(size_t nmemb, size_t size);
void *realloc(void *ptr, size_t size);
void free(void *ptr);

/* Aligned allocation and introspection (thread safe) */
void *aligned_alloc(size_t alignment, size_t size);
int posix_memalign(void **memptr, size_t alignment, size_t size);
void *memalign(size_t alignment, size_t size);
void *valloc(size_t size);
void *pvalloc(size_t size);
size_t malloc_usable_size(void *ptr);

/* Lifecycle and statistics (thread safe) */
int allocator_init(void);
void allocator_cleanup(void);
void allocator_stats(void);

/* Address Conversion
 * The header sits just before the user pointer. The arithmetic goes through
 * uintptr_t because, to the compiler, the header is outside the object that
 * malloc returned, and pointer arithmetic would look out of bounds. */
static inline block_t *get_block_from_ptr(void *ptr)
{
    return ptr ? (block_t *)((uintptr_t)ptr - sizeof(block_t)) : NULL;
}

static inline void *get_ptr_from_block(block_t *block)
{
    return block ? (void *)((char *)block + sizeof(block_t)) : NULL;
}

/*
 * Building blocks of the allocator. They are exported so that the chapters
 * and tests can call them directly, but they are NOT thread safe: the caller
 * must hold heap.heap_mutex.
 */
block_status_t verify_block_integrity(block_t *block);
block_t *get_next_block(block_t *block);
block_t *get_prev_block(block_t *block);
bool blocks_are_adjacent(const block_t *first, const block_t *second);
void add_to_free_list(block_t *block);
void remove_from_free_list(block_t *block);
block_t *find_free_block(size_t size);
bool can_split_block(const block_t *block, size_t needed_size);
block_t *split_block(block_t *block, size_t size);
block_t *coalesce_blocks(block_t *block);

/* Debugging and Validation (thread safe) */
bool is_valid_heap_pointer(const void *ptr);
bool heap_consistency_check(void);
void print_heap_layout(void);
void print_free_list(void);

/* Error Handling */
extern alloc_error_t last_error; /* Last error seen by any thread */
const char *get_error_string(alloc_error_t error);
/* Called before abort() when free() or realloc() detects heap corruption.
 * The heap lock is held during the call, so the handler must not allocate. */
void set_error_handler(void (*handler)(alloc_error_t, const char *));

/* Performance Optimization Hints */
#define LIKELY(x) __builtin_expect(!!(x), 1)
#define UNLIKELY(x) __builtin_expect(!!(x), 0)

/* Global State */
extern heap_info_t heap;
extern bool allocator_initialized;

#endif /* ALLOCATOR_H */
