/*
 * Memory Allocator - Comprehensive Test Suite
 *
 * Tests for production-style, thread-safe memory allocator including:
 * - Basic allocation and deallocation functionality
 * - Alignment verification and block integrity
 * - Free list management and coalescing
 * - Memory sourcing strategies (sbrk vs mmap)
 * - Error handling and corruption detection
 * - Thread safety and concurrent operations
 * - Performance benchmarking and stress testing
 */

#include "../include/allocator.h"

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Test configuration */
#define MAX_TEST_ALLOCATIONS 10000
#define STRESS_TEST_ITERATIONS 100000
#define THREAD_COUNT 8
#define TEST_TIMEOUT_SECONDS 30

/* Test result tracking */
static int tests_run = 0;
static int tests_passed = 0;
static int tests_failed = 0;

/* Test macros */
#define TEST_START(name)                \
    do {                                \
        printf("Testing %s... ", name); \
        fflush(stdout);                 \
        tests_run++;                    \
    } while (0)

#define TEST_PASS()       \
    do {                  \
        printf("PASS\n"); \
        tests_passed++;   \
    } while (0)

#define TEST_FAIL(msg)             \
    do {                           \
        printf("FAIL: %s\n", msg); \
        tests_failed++;            \
    } while (0)

#define ASSERT_TEST(condition, msg) \
    do {                            \
        if (!(condition)) {         \
            TEST_FAIL(msg);         \
            return;                 \
        }                           \
    } while (0)

/* Thread test data structure */
typedef struct {
    int thread_id;
    int iterations;
    void **allocations;
    int allocation_count;
    bool completed;
} thread_test_data_t;

/* Test Helper Functions */
static void fill_pattern(void *ptr, size_t size, unsigned char pattern)
{
    memset(ptr, pattern, size);
}

static bool verify_pattern(void *ptr, size_t size, unsigned char pattern)
{
    unsigned char *bytes = (unsigned char *)ptr;
    for (size_t i = 0; i < size; i++) {
        if (bytes[i] != pattern) {
            return false;
        }
    }
    return true;
}

static double get_time_diff(struct timespec start, struct timespec end)
{
    return (end.tv_sec - start.tv_sec) + (end.tv_nsec - start.tv_nsec) / 1e9;
}

/* Basic Functionality Tests */
void test_basic_allocation(void)
{
    TEST_START("basic allocation");

    /* Test normal allocation */
    void *ptr = malloc(64);
    ASSERT_TEST(ptr != NULL, "Failed to allocate 64 bytes");
    ASSERT_TEST(IS_ALIGNED(ptr), "Allocation not properly aligned");

    /* Verify we can write to allocated memory */
    fill_pattern(ptr, 64, 0xAA);
    ASSERT_TEST(verify_pattern(ptr, 64, 0xAA), "Cannot write to allocated memory");

    free(ptr);
    TEST_PASS();
}

void test_zero_allocation(void)
{
    TEST_START("zero-size allocation");

    void *ptr = malloc(0);
    ASSERT_TEST(ptr == NULL, "Zero allocation should return NULL");

    TEST_PASS();
}

void test_large_allocation(void)
{
    TEST_START("large allocation (mmap threshold)");

    size_t large_size = 256 * 1024; /* 256KB - above mmap threshold */
    void *ptr = malloc(large_size);
    ASSERT_TEST(ptr != NULL, "Failed to allocate large block");
    ASSERT_TEST(IS_ALIGNED(ptr), "Large allocation not properly aligned");

    /* Verify memory is accessible */
    fill_pattern(ptr, large_size, 0xBB);
    ASSERT_TEST(verify_pattern(ptr, large_size, 0xBB), "Cannot access large allocation");

    free(ptr);
    TEST_PASS();
}

void test_alignment_properties(void)
{
    TEST_START("alignment properties");

    /* Test various allocation sizes */
    size_t test_sizes[] = {1, 7, 8, 15, 16, 17, 31, 32, 33, 63, 64, 65, 127, 128, 129};
    int num_sizes = sizeof(test_sizes) / sizeof(test_sizes[0]);

    for (int i = 0; i < num_sizes; i++) {
        void *ptr = malloc(test_sizes[i]);
        ASSERT_TEST(ptr != NULL, "Allocation failed");
        ASSERT_TEST(IS_ALIGNED(ptr), "Allocation not aligned");
        ASSERT_TEST(((uintptr_t)ptr % ALIGNMENT) == 0, "Alignment requirement violated");

        /* Verify usable size is at least requested size */
        fill_pattern(ptr, test_sizes[i], 0xCC);
        ASSERT_TEST(verify_pattern(ptr, test_sizes[i], 0xCC), "Insufficient usable space");

        free(ptr);
    }

    TEST_PASS();
}

void test_calloc_functionality(void)
{
    TEST_START("calloc functionality");

    size_t nmemb = 10;
    size_t size = 64;
    void *ptr = calloc(nmemb, size);

    ASSERT_TEST(ptr != NULL, "calloc failed");
    ASSERT_TEST(IS_ALIGNED(ptr), "calloc result not aligned");

    /* Verify memory is zeroed */
    unsigned char *bytes = (unsigned char *)ptr;
    for (size_t i = 0; i < nmemb * size; i++) {
        ASSERT_TEST(bytes[i] == 0, "calloc memory not zeroed");
    }

    /* Test overflow detection */
    /* volatile keeps the compiler from rejecting the oversized request. */
    volatile size_t half = SIZE_MAX / 2;
    void *overflow_ptr = calloc(half, half);
    ASSERT_TEST(overflow_ptr == NULL, "calloc should detect overflow");

    free(ptr);
    TEST_PASS();
}

void test_realloc_functionality(void)
{
    TEST_START("realloc functionality");

    /* Test realloc with NULL pointer (should behave like malloc) */
    void *ptr1 = realloc(NULL, 64);
    ASSERT_TEST(ptr1 != NULL, "realloc(NULL, size) failed");
    fill_pattern(ptr1, 64, 0xDD);

    /* Test expanding allocation */
    void *ptr2 = realloc(ptr1, 128);
    ASSERT_TEST(ptr2 != NULL, "realloc expansion failed");
    ASSERT_TEST(verify_pattern(ptr2, 64, 0xDD), "realloc lost original data");

    /* Test shrinking allocation */
    void *ptr3 = realloc(ptr2, 32);
    ASSERT_TEST(ptr3 != NULL, "realloc shrink failed");
    ASSERT_TEST(verify_pattern(ptr3, 32, 0xDD), "realloc shrink lost data");

    /* Test realloc to zero (should behave like free) */
    void *ptr4 = realloc(ptr3, 0);
    ASSERT_TEST(ptr4 == NULL, "realloc(ptr, 0) should return NULL");

    TEST_PASS();
}

/* Free List Management Tests */
void test_free_list_management(void)
{
    TEST_START("free list management");

    const int num_blocks = 10;
    void *ptrs[num_blocks];

    /* Allocate multiple blocks */
    for (int i = 0; i < num_blocks; i++) {
        ptrs[i] = malloc(64);
        ASSERT_TEST(ptrs[i] != NULL, "Block allocation failed");
        fill_pattern(ptrs[i], 64, i + 1);
    }

    /* Free every other block to create fragmentation */
    for (int i = 0; i < num_blocks; i += 2) {
        free(ptrs[i]);
        ptrs[i] = NULL;
    }

    /* Allocate new blocks - should reuse freed space */
    for (int i = 0; i < num_blocks / 2; i++) {
        void *new_ptr = malloc(64);
        ASSERT_TEST(new_ptr != NULL, "Free block reuse failed");
        fill_pattern(new_ptr, 64, 0xEE);

        /* Store for cleanup */
        for (int j = 0; j < num_blocks; j += 2) {
            if (ptrs[j] == NULL) {
                ptrs[j] = new_ptr;
                break;
            }
        }
    }

    /* Clean up all allocations */
    for (int i = 0; i < num_blocks; i++) {
        if (ptrs[i] != NULL) {
            free(ptrs[i]);
        }
    }

    TEST_PASS();
}

void test_block_splitting(void)
{
    TEST_START("block splitting");

    /* Allocate a large block, then free it */
    void *large_ptr = malloc(1024);
    ASSERT_TEST(large_ptr != NULL, "Large block allocation failed");
    free(large_ptr);

    /* The freed block is now at the head of the free list, so the small
     * blocks are split off it one after another, each next to the last. */
    void *small_ptrs[8];
    for (int i = 0; i < 8; i++) {
        small_ptrs[i] = malloc(64);
        ASSERT_TEST(small_ptrs[i] != NULL, "Small block allocation failed");
        if (i > 0) {
            ASSERT_TEST(blocks_are_adjacent(get_block_from_ptr(small_ptrs[i - 1]),
                                            get_block_from_ptr(small_ptrs[i])),
                        "Small blocks were not split from one free block");
        }
    }

    /* Clean up */
    for (int i = 0; i < 8; i++) {
        free(small_ptrs[i]);
    }

    TEST_PASS();
}

/* Error Detection Tests */
/* Run fn in a child process and report whether the child died with SIGABRT. */
static bool child_aborts(void (*fn)(void))
{
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) {
        return false;
    }
    if (pid == 0) {
        /* Silence the allocator's diagnostic in the child. */
        if (freopen("/dev/null", "w", stderr) == NULL) {
            _exit(2);
        }
        fn();
        _exit(0); /* Reaching here means the error was not detected. */
    }
    int status = 0;
    if (waitpid(pid, &status, 0) != pid) {
        return false;
    }
    return WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
}

static void do_double_free(void)
{
    void *ptr = malloc(64);
    /* The volatile copy hides the intentional double free from the compiler. */
    void *volatile alias = ptr;
    free(ptr);
    // cppcheck-suppress doubleFree
    free(alias);
}

static void do_corrupt_free(void)
{
    void *ptr = malloc(64);
    get_block_from_ptr(ptr)->magic = 0xDEADC0DE;
    free(ptr);
}

void test_double_free_detection(void)
{
    TEST_START("double free detection");
    ASSERT_TEST(child_aborts(do_double_free), "Double free did not abort");
    TEST_PASS();
}

void test_invalid_pointer_detection(void)
{
    TEST_START("invalid pointer detection");

    /* free(NULL) must be a no-op. */
    free(NULL);

    /* Freeing a block whose header magic was overwritten must abort. */
    ASSERT_TEST(child_aborts(do_corrupt_free), "Free of corrupted block did not abort");

    TEST_PASS();
}

void test_corruption_detection(void)
{
    TEST_START("corruption detection");

    void *ptr = malloc(64);
    ASSERT_TEST(ptr != NULL, "Allocation failed");

    /* Simulate buffer overflow by writing past allocation boundary */
    /* This should corrupt the next block's magic number */
    block_t *block = get_block_from_ptr(ptr);

    /* Verify initial integrity */
    ASSERT_TEST(verify_block_integrity(block) == BLOCK_VALID, "Block initially corrupt");

    /* Corrupt magic number directly (simulating overflow) */
    block->magic = 0xDEADC0DE;

    /* Verify corruption is detected */
    ASSERT_TEST(verify_block_integrity(block) == BLOCK_CORRUPT_MAGIC, "Corruption not detected");

    /* Restore magic for safe cleanup */
    block->magic = MAGIC_NUMBER;
    free(ptr);

    TEST_PASS();
}

/* Memory Sourcing Tests */
void test_memory_sourcing_strategy(void)
{
    TEST_START("memory sourcing strategy");

    size_t mmap_before = heap.mmap_count;

    /* Small allocation comes from an arena */
    void *small = malloc(1024);
    ASSERT_TEST(small != NULL, "Small allocation failed");
    ASSERT_TEST(is_valid_heap_pointer(small), "Small allocation is not in an arena");

    /* Large allocation gets its own mapping */
    void *large = malloc(256 * 1024);
    ASSERT_TEST(large != NULL, "Large allocation failed");
    ASSERT_TEST(!is_valid_heap_pointer(large), "Large allocation should not be in an arena");
    ASSERT_TEST(heap.mmap_count == mmap_before + 1, "Large allocation was not mmapped");
    ASSERT_TEST(malloc_usable_size(large) >= 256 * 1024, "Large usable size too small");
    fill_pattern(large, 256 * 1024, 0x5A);

    free(small);
    free(large);
    ASSERT_TEST(heap.mmap_count == mmap_before, "Large block was not unmapped");

    TEST_PASS();
}

/* Thread Safety Tests */
void *thread_allocation_test(void *arg)
{
    thread_test_data_t *data = (thread_test_data_t *)arg;

    data->allocations = malloc((size_t)data->iterations * sizeof(void *));
    size_t *sizes = malloc((size_t)data->iterations * sizeof(size_t));
    if (!data->allocations || !sizes) {
        free(data->allocations);
        free(sizes);
        return NULL;
    }
    /* Each thread has its own seed: rand() shares state between threads. */
    unsigned int seed = (unsigned int)data->thread_id * 2654435761u;
    bool ok = true;

    /* Allocation phase: mixed sizes, some of them above MMAP_THRESHOLD */
    for (int i = 0; i < data->iterations; i++) {
        seed = seed * 1103515245u + 12345u;
        size_t size = (i % 97 == 0) ? MMAP_THRESHOLD + (seed % 4096) : (seed % 2048) + 1;
        data->allocations[i] = malloc(size);
        if (!data->allocations[i]) {
            ok = false;
            break;
        }
        sizes[i] = size;
        fill_pattern(data->allocations[i], size, (unsigned char)data->thread_id);
        data->allocation_count++;

        /* Free some blocks early so that threads reuse each other's space. */
        if (i % 3 == 2) {
            int victim = i - 1;
            if (!verify_pattern(
                    data->allocations[victim], sizes[victim], (unsigned char)data->thread_id)) {
                ok = false;
            }
            free(data->allocations[victim]);
            data->allocations[victim] = NULL;
        }
    }

    /* Verification phase: no other thread may have written into our blocks. */
    for (int i = 0; i < data->allocation_count; i++) {
        if (data->allocations[i] &&
            !verify_pattern(data->allocations[i], sizes[i], (unsigned char)data->thread_id)) {
            ok = false;
        }
    }

    /* Deallocation phase */
    for (int i = 0; i < data->allocation_count; i++) {
        free(data->allocations[i]);
    }

    free(data->allocations);
    free(sizes);
    data->completed = ok;
    return ok ? data : NULL;
}

void test_thread_safety(void)
{
    TEST_START("thread safety");

    pthread_t threads[THREAD_COUNT];
    thread_test_data_t thread_data[THREAD_COUNT];

    /* Initialize thread data */
    srand(42); /* Set deterministic seed for reproducible tests */
    for (int i = 0; i < THREAD_COUNT; i++) {
        thread_data[i].thread_id = i + 1;
        thread_data[i].iterations = 2000;
        thread_data[i].allocation_count = 0;
        thread_data[i].completed = false;
        thread_data[i].allocations = NULL;
    }

    /* Start threads */
    for (int i = 0; i < THREAD_COUNT; i++) {
        int result = pthread_create(&threads[i], NULL, thread_allocation_test, &thread_data[i]);
        ASSERT_TEST(result == 0, "Thread creation failed");
    }

    /* Wait for completion */
    for (int i = 0; i < THREAD_COUNT; i++) {
        void *thread_result;
        int result = pthread_join(threads[i], &thread_result);
        ASSERT_TEST(result == 0, "Thread join failed");
        ASSERT_TEST(thread_result != NULL, "Thread returned failure");
        ASSERT_TEST(thread_data[i].completed, "Thread did not complete successfully");
    }

    TEST_PASS();
}

/* Performance Tests */
void test_allocation_performance(void)
{
    TEST_START("allocation performance");

    const int iterations = 1000; /* Reduced for initial testing */
    void **allocations = malloc(iterations * sizeof(void *));
    ASSERT_TEST(allocations != NULL, "Failed to allocate test array");

    struct timespec start, end;

    /* Benchmark allocation */
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (int i = 0; i < iterations; i++) {
        size_t size = (i % 1000) + 1;
        allocations[i] = malloc(size);
        ASSERT_TEST(allocations[i] != NULL, "Allocation failed during benchmark");
    }
    clock_gettime(CLOCK_MONOTONIC, &end);

    double alloc_time = get_time_diff(start, end);
    double alloc_per_sec = iterations / alloc_time;

    /* Benchmark deallocation */
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (int i = 0; i < iterations; i++) {
        free(allocations[i]);
    }
    clock_gettime(CLOCK_MONOTONIC, &end);

    double free_time = get_time_diff(start, end);
    double free_per_sec = iterations / free_time;

    printf("(%.0f allocs/sec, %.0f frees/sec) ", alloc_per_sec, free_per_sec);

    free(allocations);
    TEST_PASS();
}

void test_fragmentation_resistance(void)
{
    TEST_START("fragmentation resistance");

    const int cycles = 10; /* Reduced for initial testing */
    const int allocs_per_cycle = 10;

    for (int cycle = 0; cycle < cycles; cycle++) {
        void **ptrs = malloc(allocs_per_cycle * sizeof(void *));
        ASSERT_TEST(ptrs != NULL, "Pointer array allocation failed");

        /* Allocate blocks */
        for (int i = 0; i < allocs_per_cycle; i++) {
            size_t size = ((cycle + i) % 500) + 32;
            ptrs[i] = malloc(size);
            ASSERT_TEST(ptrs[i] != NULL, "Allocation failed during fragmentation test");
        }

        /* Free every other block to create fragmentation */
        for (int i = 0; i < allocs_per_cycle; i += 2) {
            free(ptrs[i]);
            ptrs[i] = NULL;
        }

        /* Free remaining blocks */
        for (int i = 1; i < allocs_per_cycle; i += 2) {
            free(ptrs[i]);
        }

        free(ptrs);
    }

    TEST_PASS();
}

/* Stress Tests */
void test_memory_pressure(void)
{
    TEST_START("memory pressure handling");

    struct rlimit old_limit, new_limit;

    /* Valgrind needs address space of its own; do not limit it. */
    if (getenv("ALLOCATOR_TEST_NO_RLIMIT") != NULL) {
        printf("(Skipped - ALLOCATOR_TEST_NO_RLIMIT is set) ");
        TEST_PASS();
        return;
    }

    /* Get current memory limit */
    getrlimit(RLIMIT_AS, &old_limit);

    /* Set restrictive memory limit (100MB) */
    new_limit = old_limit;
    new_limit.rlim_cur = 100 * 1024 * 1024;

    if (setrlimit(RLIMIT_AS, &new_limit) == 0) {
        /* Try to allocate beyond limit */
        errno = 0;
        void *ptr = malloc(200 * 1024 * 1024); /* 200MB */
        int saved_errno = errno;
        alloc_error_t saved_error = last_error;
        setrlimit(RLIMIT_AS, &old_limit);
        free(ptr);
        ASSERT_TEST(ptr == NULL, "Should fail under memory pressure");
        ASSERT_TEST(saved_errno == ENOMEM, "errno should be ENOMEM");
        ASSERT_TEST(saved_error == ALLOC_ERROR_OUT_OF_MEMORY, "Wrong error code");
    } else {
        printf("(Skipped - cannot set memory limit) ");
    }

    TEST_PASS();
}

void test_extreme_sizes(void)
{
    TEST_START("extreme size handling");

    /* Test very large allocation */
    volatile size_t huge_size = SIZE_MAX / 2;
    void *huge = malloc(huge_size);
    ASSERT_TEST(huge == NULL, "Huge allocation should fail");

    /* Test allocation that would overflow when aligned */
    volatile size_t overflow_size = SIZE_MAX - 8;
    void *overflow = malloc(overflow_size);
    ASSERT_TEST(overflow == NULL, "Overflow allocation should fail");

    TEST_PASS();
}

/* Coalescing and Reuse Tests */
void test_coalescing(void)
{
    TEST_START("coalescing of neighbours");

    /* Put one free block big enough for everything at the head of the list,
     * so that the next allocations are carved from it side by side. */
    void *area = malloc(1024);
    ASSERT_TEST(area != NULL, "Setup allocation failed");
    free(area);

    void *a = malloc(100);
    void *b = malloc(100);
    void *c = malloc(100);
    void *guard = malloc(100);
    ASSERT_TEST(a && b && c && guard, "Allocation failed");
    ASSERT_TEST(blocks_are_adjacent(get_block_from_ptr(a), get_block_from_ptr(b)) &&
                    blocks_are_adjacent(get_block_from_ptr(b), get_block_from_ptr(c)),
                "Blocks were not carved side by side");

    /* Free the outer two, then the middle: all three must become one block. */
    size_t merged = 3 * get_block_from_ptr(a)->size + 2 * HEADER_SIZE;
    free(a);
    free(c);
    free(b);
    ASSERT_TEST(get_block_from_ptr(a)->is_free, "Merged block should start at a");
    ASSERT_TEST(get_block_from_ptr(a)->size == merged, "Neighbours were not merged");
    ASSERT_TEST(heap_consistency_check(), "Heap inconsistent after coalescing");

    /* A request for the merged size fits exactly where a was. */
    void *big = malloc(merged - FOOTER_SIZE);
    ASSERT_TEST(big == a, "Merged block was not reused");

    free(big);
    free(guard);
    TEST_PASS();
}

void test_realloc_in_place(void)
{
    TEST_START("realloc grows and shrinks in place");

    void *area = malloc(1024);
    ASSERT_TEST(area != NULL, "Setup allocation failed");
    free(area);

    unsigned char *a = malloc(64);
    void *b = malloc(64);
    void *guard = malloc(64);
    ASSERT_TEST(a && b && guard, "Allocation failed");
    fill_pattern(a, 64, 0x3C);

    /* With b freed, a can grow into the space b occupied. */
    free(b);
    unsigned char *grown = realloc(a, 120);
    ASSERT_TEST(grown == a, "realloc did not grow in place");
    ASSERT_TEST(verify_pattern(grown, 64, 0x3C), "realloc lost data while growing");
    ASSERT_TEST(malloc_usable_size(grown) >= 120, "Usable size too small after growing");

    /* Shrinking keeps the pointer and returns the tail to the heap. */
    unsigned char *shrunk = realloc(grown, 16);
    ASSERT_TEST(shrunk == a, "realloc did not shrink in place");
    ASSERT_TEST(verify_pattern(shrunk, 16, 0x3C), "realloc lost data while shrinking");
    ASSERT_TEST(heap_consistency_check(), "Heap inconsistent after realloc");

    free(shrunk);
    free(guard);
    TEST_PASS();
}

void test_aligned_allocation(void)
{
    TEST_START("aligned_alloc and posix_memalign");

    const size_t alignments[] = {16, 32, 64, 256, 4096};
    const size_t sizes[] = {1, 100, 5000};
    for (size_t i = 0; i < sizeof(alignments) / sizeof(alignments[0]); i++) {
        for (size_t j = 0; j < sizeof(sizes) / sizeof(sizes[0]); j++) {
            void *ptr = aligned_alloc(alignments[i], sizes[j]);
            ASSERT_TEST(ptr != NULL, "aligned_alloc failed");
            ASSERT_TEST((uintptr_t)ptr % alignments[i] == 0, "aligned_alloc result misaligned");
            ASSERT_TEST(malloc_usable_size(ptr) >= sizes[j], "aligned_alloc block too small");
            fill_pattern(ptr, sizes[j], 0x77);
            free(ptr);
        }
    }

    void *ptr = NULL;
    ASSERT_TEST(posix_memalign(&ptr, 64, 200) == 0 && ptr != NULL, "posix_memalign failed");
    ASSERT_TEST((uintptr_t)ptr % 64 == 0, "posix_memalign result misaligned");
    free(ptr);
    ASSERT_TEST(posix_memalign(&ptr, 24, 200) == EINVAL, "Non power of two alignment accepted");
    volatile size_t bad_alignment = 3; /* volatile: clang rejects a constant 3 */
    void *bad = aligned_alloc(bad_alignment, 16);
    free(bad);
    ASSERT_TEST(bad == NULL, "aligned_alloc accepted alignment 3");
    ASSERT_TEST(heap_consistency_check(), "Heap inconsistent after aligned allocations");

    TEST_PASS();
}

void test_usable_size(void)
{
    TEST_START("malloc_usable_size");

    for (size_t size = 1; size <= 4096; size = size * 3 + 1) {
        void *ptr = malloc(size);
        ASSERT_TEST(ptr != NULL, "Allocation failed");
        size_t usable = malloc_usable_size(ptr);
        ASSERT_TEST(usable >= size, "Usable size smaller than request");
        /* The usable area ends where the footer begins. (Writing past the
         * requested size is not allowed by the C standard, and glibc's
         * _FORTIFY_SOURCE checks would abort, so check the layout instead.) */
        ASSERT_TEST(usable == get_block_from_ptr(ptr)->size - FOOTER_SIZE,
                    "Usable size does not end at the footer");
        memset(ptr, 0xAB, size);
        free(ptr);
    }
    ASSERT_TEST(malloc_usable_size(NULL) == 0, "Usable size of NULL should be 0");
    ASSERT_TEST(heap_consistency_check(), "Heap inconsistent after filling usable area");

    TEST_PASS();
}

/* Utility Functions */
void print_allocator_stats(void)
{
    printf("\n=== Allocator Statistics ===\n");
    allocator_stats();
}

void run_all_tests(void)
{
    printf("Memory Allocator Test Suite\n");
    printf("===========================\n\n");

    /* Initialize allocator */
    printf("Initializing allocator...\n");
    if (allocator_init() != 0) {
        printf("FATAL: Failed to initialize allocator\n");
        exit(1);
    }
    printf("Allocator initialized successfully.\n");

#define RUN(test)                                                \
    do {                                                         \
        test();                                                  \
        if (!heap_consistency_check()) {                         \
            printf("FAIL: heap inconsistent after %s\n", #test); \
            tests_failed++;                                      \
        }                                                        \
    } while (0)

    /* Basic functionality tests */
    RUN(test_basic_allocation);
    RUN(test_zero_allocation);
    RUN(test_large_allocation);
    RUN(test_alignment_properties);
    RUN(test_calloc_functionality);
    RUN(test_realloc_functionality);

    /* Free list management tests */
    RUN(test_free_list_management);
    RUN(test_block_splitting);
    RUN(test_coalescing);
    RUN(test_realloc_in_place);

    /* Standard interface tests */
    RUN(test_aligned_allocation);
    RUN(test_usable_size);

    /* Error detection tests */
    RUN(test_double_free_detection);
    RUN(test_invalid_pointer_detection);
    RUN(test_corruption_detection);

    /* Memory sourcing tests */
    RUN(test_memory_sourcing_strategy);

    /* Thread safety tests */
    RUN(test_thread_safety);

    /* Performance tests */
    RUN(test_allocation_performance);
    RUN(test_fragmentation_resistance);

    /* Stress tests */
    RUN(test_memory_pressure);
    RUN(test_extreme_sizes);

    /* Print results */
    printf("\n=== Test Results ===\n");
    printf("Tests run: %d\n", tests_run);
    printf("Tests passed: %d\n", tests_passed);
    printf("Tests failed: %d\n", tests_failed);

    if (tests_failed == 0) {
        printf("All tests PASSED!\n");
    } else {
        printf("Some tests FAILED!\n");
    }

    /* Print allocator statistics */
    print_allocator_stats();

    /* Cleanup */
    allocator_cleanup();
}

int main(void)
{
    /* Set random seed for reproducible tests */
    srand(42);

    /* Run test suite */
    run_all_tests();

    return (tests_failed == 0) ? 0 : 1;
}