# Chapter 02: Block Structure

`free(p)` gets a pointer and nothing else. The allocator needs the block's size, whether it is free, and (for merging) where its neighbours are. All of that is stored in the memory itself, in a header in front of every block and a footer at its end.

## The header

```c
typedef struct block {
    size_t size;      /* Bytes after the header, including the footer */
    uint32_t is_free; /* 0 = allocated, 1 = free */
    uint32_t magic;   /* MAGIC_NUMBER or MMAP_MAGIC */

    /* Free list pointers - only valid when is_free == 1 */
    struct block *prev_free;
    struct block *next_free;
} block_t;
```

On a 64-bit system this is 32 bytes: 8 for `size`, 4 each for `is_free` and `magic`, and 8 for each list pointer. The user's memory starts right after it:

```text
  block_t *                      user pointer
  |                              |
  v                              v
  +------+---------+-------+-----+-----+------------------------+--------+
  | size | is_free | magic | prev_free | next_free | user data  | footer |
  |  8   |    4    |   4   |     8     |     8     |            |   8    |
  +------+---------+-------+-----+-----+------------------------+--------+
  |<------------- HEADER_SIZE -------------------->|<------- size ------>|
```

- **`size`** counts every byte after the header: the user's bytes and the 8-byte footer.
- **`magic`** is a fixed value (`0xDEADBEEF` for blocks in an arena, `0xFEEDFACE` for blocks with their own mapping). A pointer that was never returned by `malloc`, or a header that a buffer overflow has overwritten, is unlikely to contain it (chapter 7).
- **`prev_free`** and **`next_free`** link free blocks together. They only mean something while the block is free.

Keeping the list pointers in every header costs 16 bytes per allocated block. Many allocators instead store them inside the free block's user area, which nobody is using. This one keeps them in the header for clarity: the user area is never touched by the allocator.

## Converting between header and user pointer

```c
static inline block_t *get_block_from_ptr(void *ptr)
{
    return ptr ? (block_t *)((uintptr_t)ptr - sizeof(block_t)) : NULL;
}
```

The header is exactly `sizeof(block_t)` bytes before the pointer the user holds. The arithmetic goes through `uintptr_t` rather than `char *`: to the compiler, the memory before the user's pointer is outside the object `malloc` returned, and with optimization on, GCC warns that pointer arithmetic there is out of bounds. Integer arithmetic says what is meant.

## The footer

```c
static void set_footer(block_t *block)
{
    size_t *footer = (size_t *)((char *)block + HEADER_SIZE + block->size - FOOTER_SIZE);
    *footer = block->size;
}
```

The last 8 bytes of every arena block repeat its size. That gives `free` a way to find the block **before** any block: the 8 bytes just in front of a header are the previous block's footer, so its size, so its header address (chapter 5). This is Knuth's **boundary tag** technique.

The footer sits after the user's bytes, not inside them, so it stays valid while the block is allocated. That is why the usable size of a block is `size - FOOTER_SIZE`, and why `malloc_usable_size` reports exactly that.

## Alignment

Every pointer `malloc` returns must be suitably aligned for any type. On x86-64 and arm64 that is 16 bytes (`long double` and SIMD types need it).

```c
#define ALIGNMENT 16
...
#define ALIGN_SIZE(size) (((size) + ALIGNMENT - 1) & ~((size_t)ALIGNMENT - 1))
#define IS_ALIGNED(ptr) (((uintptr_t)(ptr) % ALIGNMENT) == 0)
```

`ALIGN_SIZE` rounds up to a multiple of 16: adding 15 pushes any value that is not already a multiple past the next one, and the mask clears the low four bits. 1 becomes 16, 16 stays 16, 17 becomes 32.

Alignment holds by construction. Arenas start on a 16-byte boundary (chapter 3), the header is 32 bytes, and every block's `size` is a multiple of 16. So every header, and every user pointer 32 bytes after it, is aligned.

## From request to block size

```c
static size_t payload_for_request(size_t size)
{
    if (size > SIZE_MAX - HEADER_SIZE - FOOTER_SIZE - 2 * ALIGNMENT - page_size()) {
        return 0;
    }
    size_t payload = ALIGN_SIZE(size + FOOTER_SIZE);
    return payload < MIN_BLOCK_PAYLOAD ? MIN_BLOCK_PAYLOAD : payload;
}
```

A request for `n` bytes needs `n` plus the footer, rounded up to 16: 100 bytes become a 112-byte payload. There is also a minimum, so that every block can hold a footer and a little data; with `MIN_ALLOC_SIZE` at 16 bytes it is 32, so a request for 1 byte gets a 32-byte payload:

```c
#define MIN_BLOCK_PAYLOAD ALIGN_SIZE(MIN_ALLOC_SIZE + FOOTER_SIZE)
#define MIN_BLOCK_SIZE (HEADER_SIZE + MIN_BLOCK_PAYLOAD)
```

The first check rejects sizes so close to `SIZE_MAX` that adding the header and footer would wrap around to a small number. Without it, `malloc(SIZE_MAX)` would compute a tiny block size and succeed, and the caller would write far past its end.
