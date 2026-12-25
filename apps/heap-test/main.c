/* heap-test: the C library's heap beyond its linked 1 MiB comes from the memory ledger (runtime/newlib.c): the first
 * large malloc makes sbrk take 2 MiB blocks, zeroed, at addresses the ledger chooses. No card file is involved.
 *
 * HEAP_TEST_MODE selects what the image does (the CMake cache variable SUNSTONE_HEAP_TEST_MODE):
 *   0  take 512 MiB with malloc, check that it lies inside the heap and reads as zero, write a pattern into every
 *      word, read it back, run the allocator out of memory, free and allocate again, and report the result.
 *   3  let a worker task write a heap block, and the main task read it back. No call tags the worker: a task takes
 *      the tag of the task that creates it.
 *   4  bench only, no result. After the same exchange the worker stops reporting. On the first 20 ms pass
 *      after 500 ms the supervisor should record BOARD_STOP reason 8, token 2. The watchdog then resets the board.
 * The result in modes 0 and 3 is deterministic: it holds no time or address that varies between boots. */
#include "sunstone_app.h"
#include "sunstone_task_capacity.h"
#include "FreeRTOS.h"
#include "task.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <unistd.h>

void heap_test_main(void);
void heap_test_init(void);

#ifndef HEAP_TEST_NOTIFY_WAIT
#define HEAP_TEST_NOTIFY_WAIT 0
#endif
#ifndef HEAP_TEST_MODE
#define HEAP_TEST_MODE 0
#endif
#if HEAP_TEST_MODE != 0 && HEAP_TEST_MODE != 3 && HEAP_TEST_MODE != 4
#error "heap-test modes are 0, 3 and 4"
#endif
#define MIB (UINT64_C(1) << 20)
#define TAKE (512 * MIB)
#define TAG_OK UINT64_C(0x48454150544f4b)        /* "HEAPTOK" */
#define TAG_BAD UINT64_C(0x48454150544241)       /* "HEAPTBA" */
#define PATTERN UINT64_C(0x9e3779b97f4a7c15)

struct heap_test_result {
    uint64_t tag, mode, take, reserved;         /* take: the size asked of malloc */
    uint64_t in_range;            /* 1 when the malloc'd block lies below the heap's break */
    uint64_t nonzero_words;       /* words that were not zero when malloc returned the block */
    uint64_t fold_written, fold_read;
    uint64_t out_of_memory;       /* 1 when a request beyond the remaining heap returned NULL */
    uint64_t reused;              /* 1 when the block freed and allocated again was usable and in range */
    /* Worker modes: what the worker and the main task saw, so that one run separates a worker that never ran from one
     * whose stores the main task did not see. */
    uint64_t worker_ran;          /* 1 when the worker set its flag before it notified the main task */
    uint64_t worker_core;         /* the core the worker ran on */
    uint64_t same_tag;            /* 1 when the worker's address-space tag equals the main task's */
    uint64_t main_tag_set;        /* 1 when the main task has an address-space tag */
    uint64_t notify_count;        /* 1 when the main task saw the worker's flag within 2 s, 0 for the timeout */
    uint64_t worker_readback;     /* the fold of the words the worker read back after it wrote them */
};
_Static_assert(sizeof(struct heap_test_result) == 128, "result layout");
const uint32_t ss_result_bytes = sizeof(struct heap_test_result);

static StaticTask_t worker_state;
SS_LINKED_TASKS(worker, worker_state);
static StackType_t worker_stack[512];
static volatile uint8_t *region_base;       /* the start of the heap block of the mode */
#define BLOCK_BYTES (2 * MIB)
static TaskHandle_t main_handle;

static _Atomic uint64_t worker_flag;  /* Publish the worker's stores to the main task on another core. */
static uint64_t worker_core_id, worker_tag, worker_fold;

static void worker(void *unused)
{
    (void)unused;
#if HEAP_TEST_MODE == 4
    /* Retire the first token so the stop record identifies the current watch. */
    static struct ss_worker_watch watch;
    const uint32_t first = ss_worker_watch_arm(&watch, 500000);
    if (!first || ss_worker_watch_disarm(&watch, first)) ss_fail(0x1e02);
    const uint32_t token = ss_worker_watch_arm(&watch, 500000);
    if (!token) ss_fail(0x1e03);
#endif
    volatile uint64_t *words = (volatile uint64_t *)region_base;
    for (unsigned i = 0; i < 4096; ++i) words[i] = PATTERN * (i + 1);
    uint64_t fold = 0;
    for (unsigned i = 0; i < 4096; ++i) fold ^= words[i];
    worker_fold = fold;
    worker_core_id = portGET_CORE_ID();
    worker_tag = (uintptr_t)xTaskGetApplicationTaskTag(NULL);
#if HEAP_TEST_MODE == 4
    if (ss_worker_progress(&watch, token)) ss_fail(0x1e04);
#endif
    atomic_store_explicit(&worker_flag, 1, memory_order_release);
#if HEAP_TEST_NOTIFY_WAIT
    xTaskNotifyGive(main_handle);
#endif
    for (;;) vTaskDelay(1000);
}

void heap_test_init(void)
{
    ss_main_task(2, 16384, SS_CORE(2));
    ss_progress_window(2000000);
}
void heap_test_main(void)
{
    static struct heap_test_result r;
    r.mode = HEAP_TEST_MODE;
    r.take = HEAP_TEST_MODE == 0 ? TAKE : 8 * MIB;
    /* The linked heap holds 1 MiB, so this request makes the allocator take its memory from the ledger. */
    uint8_t *base = malloc(r.take);
    if (!base) ss_fail(0x1e01);
    region_base = base;
    uint8_t *const heap_break = sbrk(0);
    r.in_range = base + r.take <= heap_break;
#if HEAP_TEST_MODE != 0
    main_handle = xTaskGetCurrentTaskHandle();
    (void)xTaskCreateStaticAffinitySet(worker, "worker", 512, NULL, 3, worker_stack, &worker_state,
                                       (UBaseType_t)(ss_worker_cores() & -ss_worker_cores()));
#if HEAP_TEST_NOTIFY_WAIT
    /* The wait that mode 3 first used: the worker's notification to the main task, at index 0. The OS's own wake-ups
     * of the main task must not end it (docs/notifications.md). */
    (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2000));
#else
    /* Wait on the flag the worker sets. */
    for (unsigned waited = 0; !worker_flag && waited < 2000; ++waited) vTaskDelay(1);
#endif
    r.notify_count = atomic_load_explicit(&worker_flag, memory_order_acquire);
    const uint64_t main_tag = (uintptr_t)xTaskGetApplicationTaskTag(NULL);
    r.worker_ran = r.notify_count;
    r.worker_core = r.worker_ran ? worker_core_id : 0;
    r.main_tag_set = main_tag != 0;
    r.same_tag = r.worker_ran && worker_tag == main_tag;
    r.worker_readback = r.worker_ran ? worker_fold : 0;
    volatile const uint64_t *check = (volatile const uint64_t *)base;
    for (unsigned i = 0; i < 4096; ++i) r.fold_read ^= check[i];
    for (unsigned i = 0; i < 4096; ++i) r.fold_written ^= PATTERN * (i + 1);
    r.tag = r.fold_read == r.fold_written ? TAG_OK : TAG_BAD;
#if HEAP_TEST_MODE == 4
    if (!r.worker_ran) ss_fail(0x1e05);
    if (r.tag != TAG_OK || r.worker_readback != r.fold_read) ss_fail(0x1e06);
    /* Keep main inside its 2 s window. Fail separately if the supervisor misses the stall for 3 s. */
    for (unsigned ms = 0; ms < 3000; ms += 50) {
        ss_progress();
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    ss_fail(0x1e07);
#else
    ss_finish(&r, sizeof r);
#endif
#else
    uint64_t *block = (uint64_t *)base;
    const size_t words = TAKE / 8;
    for (size_t i = 0; i < words; ++i) {
        r.nonzero_words += block[i] != 0;
        if (!(i & 0x3ffff)) ss_progress();
    }
    for (size_t i = 0; i < words; ++i) {
        uint64_t value = PATTERN * (i + 1);
        block[i] = value;
        r.fold_written ^= value;
        if (!(i & 0x3ffff)) ss_progress();
    }
    for (size_t i = 0; i < words; ++i) {
        r.fold_read ^= block[i];
        if (!(i & 0x3ffff)) ss_progress();
    }
    void *too_much = malloc(UINT64_C(1) << 40);     /* more than any ledger holds */
    r.out_of_memory = too_much == NULL;
    free(too_much);
    free(block);
    uint64_t *again = malloc(TAKE);
    r.reused = again && (uint8_t *)again + TAKE <= (uint8_t *)sbrk(0);
    if (again) { again[0] = 1; again[words - 1] = 2; r.reused = r.reused && again[0] == 1 && again[words - 1] == 2; }
    r.tag = r.in_range && !r.nonzero_words && r.fold_read == r.fold_written && r.out_of_memory && r.reused ? TAG_OK : TAG_BAD;
    ss_finish(&r, sizeof r);
#endif
}
