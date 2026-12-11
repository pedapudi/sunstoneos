/* Test application of checks/qemu-os-boot.py for a heap that grows from the application memory ledger
 * (docs/designs/application-memory-layout.md, step 1). The image links a 4096-byte heap (platform/qemu-os/link.ld), so a
 * larger request makes the C library's sbrk take 2 MiB blocks from the ledger (runtime_heap_grow, apps/os/memory.c).
 * The check fills memory the ledger may hand out with a pattern before the boot, so memory that is not zeroed shows.
 *
 * Its input region holds a mode (u64):
 *   mode 0: take 1 MiB from sbrk, which the linked heap cannot give: the ledger's memory, check that it is zero, write
 *           it, shrink and grow within it, grow it by one more block, run out of memory, and finish with the result
 *           {tag, base, peak, errno at the refusal, linked heap start}.
 *   mode 1: a task that runs in no application space creates a task, which must run in none either; the child
 *           reads the heap: it must fault.
 *   mode 4: the main task creates a task that creates a task that writes the heap; no call puts either in the
 *           application's space, and the main task reads what the grandchild wrote.
 *   mode 2: write the byte after the 2 MiB block: it must fault.
 *   mode 3: a worker task of the application writes the heap that the main task reads; no call attaches it. The
 *           main task waits on a flag the worker sets.
 *   mode 5: release a hole below the heap, block growth at its end, and grow into a free extent above it. */
#include "sunstone_app.h"

void heap_test_main(const struct ss_grant *grant);
void heap_test_init(void);
/* The session's only input (checks/qemu-os-boot.py) is the first of the grant's regions. */
#define HEAP_TEST_REGION_INPUT 0u

#include "FreeRTOS.h"
#include "task.h"
#include <stddef.h>
#include <sys/reent.h>
#include <sys/types.h>

extern void *_sbrk(ptrdiff_t change);
extern size_t runtime_heap_peak(void);
/* The C library is not linked into the virtual board; sbrk reaches its reentrancy structure through this pointer. */
static struct _reent test_reent;
struct _reent *_impure_ptr = &test_reent;

#define TAG_OK UINT64_C(0x48454150204f4b)       /* "HEAP OK" */
#define TAG_BAD UINT64_C(0x48454150204241)      /* "HEAP BA" */
#define MIB (1u << 20)

static StaticTask_t intruder_state, worker_state, helper_state, grandchild_state;
static StackType_t intruder_stack[512], worker_stack[512], helper_stack[512], grandchild_stack[512];
extern char __heap_start[], __heap_end[];
static volatile uint8_t *heap_base;
static TaskHandle_t main_handle;
static volatile uintptr_t writer_tag;
static volatile uint64_t writer_done;      /* the address-space tag of the task that wrote the heap */

static void intruder(void *unused)
{
    (void)unused;
    (void)*heap_base;                             /* no application space: a permission fault at EL0 */
    ss_fail(0xe02);
}

static void helper(void *unused)
{
    (void)unused;
    (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);             /* until the main task has taken it out of the space */
    xTaskCreateStatic(intruder, "child", 512, NULL, 3, intruder_stack, &intruder_state);   /* inherits no space */
    for (;;) vTaskDelay(1000);
}

static void worker(void *unused);
static void grandchild(void *unused)
{
    (void)unused;
    volatile uint64_t *words = (volatile uint64_t *)(heap_base + 128 * 1024);
    for (unsigned i = 0; i < 4096; ++i) words[i] = UINT64_C(0x9e3779b97f4a7c15) * (i + 1);
    writer_tag = (uintptr_t)xTaskGetApplicationTaskTag(NULL);
    writer_done = 1;
    for (;;) vTaskDelay(1000);
}

static void middle(void *unused)
{
    (void)unused;
    xTaskCreateStatic(grandchild, "grandchild", 512, NULL, 3, grandchild_stack, &grandchild_state);
    for (;;) vTaskDelay(1000);
}

static void worker(void *unused)
{
    (void)unused;
    volatile uint64_t *words = (volatile uint64_t *)(heap_base + 64 * 1024);
    for (unsigned i = 0; i < 4096; ++i) words[i] = UINT64_C(0x9e3779b97f4a7c15) * (i + 1);
    writer_tag = (uintptr_t)xTaskGetApplicationTaskTag(NULL);
    writer_done = 1;
    for (;;) vTaskDelay(1000);
}

static void finish(uint64_t tag, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    const uint64_t result[5] = {tag, a, b, c, d};
    ss_finish(result, sizeof(result));
}

void heap_test_init(void)
{
    ss_main_task(2, 8192, SS_CORE(2));
}

static void grow_past_blocker(void)
{
    const unsigned access = SS_MEMORY_READ | SS_MEMORY_WRITE;
    /* The 4 MiB hole is one size class above the 2 MiB growth request, so an unconstrained search picks it first. */
    void *hole, *blocker;
    if (ss_memory_acquire(4 * MIB, access, &hole) != SS_MEMORY_OK) ss_fail(0xe0d);
    volatile uint64_t *heap = _sbrk(MIB);
    if (heap == (void *)-1 || (uintptr_t)heap != (uintptr_t)hole + 4 * MIB) ss_fail(0xe0e);
    const uintptr_t end = (uintptr_t)heap + 2 * MIB;
    if (ss_memory_acquire(2 * MIB, access, &blocker) != SS_MEMORY_OK || (uintptr_t)blocker != end) ss_fail(0xe0f);
    heap[0] = UINT64_C(0x6f6c642068656170);
    if (ss_memory_release(hole) != SS_MEMORY_OK) ss_fail(0xe10);
    volatile uint64_t *next = _sbrk(2 * MIB);
    if (next == (void *)-1 || (uintptr_t)next < end + 2 * MIB)
        finish(TAG_BAD, (uintptr_t)hole, (uintptr_t)heap, (uintptr_t)blocker, (uintptr_t)next);
    if (next[0] || next[2 * MIB / sizeof(*next) - 1] || heap[0] != UINT64_C(0x6f6c642068656170)) ss_fail(0xe11);
    finish(TAG_OK, (uintptr_t)hole, (uintptr_t)heap, (uintptr_t)blocker, (uintptr_t)next);
}

void heap_test_main(const struct ss_grant *grant)
{
    const uint64_t mode = ((const uint64_t *)grant->regions[HEAP_TEST_REGION_INPUT].base)[0];
    if (mode == 5) grow_past_blocker();
    uint8_t *const linked = _sbrk(0);                        /* the linked heap's start: nothing has grown it */
    if (mode == 0 && (char *)linked != __heap_start) ss_fail(0xe0c);
    uint8_t *const base = _sbrk(MIB);                        /* more than the linked heap holds: a block of the ledger */
    if (base == (uint8_t *)-1 || (char *)base < __heap_end) ss_fail(0xe01);
    heap_base = base;
    if (mode == 1) {
        TaskHandle_t h = xTaskCreateStatic(helper, "helper", 512, NULL, 3, helper_stack, &helper_state);
        vTaskSetApplicationTaskTag(h, 0);                      /* a task of no application */
        xTaskNotifyGive(h);
        for (;;) vTaskDelay(10);
    }
    if (mode == 2) {
        *(volatile uint8_t *)(base + 2 * MIB) = 1;                                 /* the byte after the block */
        ss_fail(0xe03);
    }
    if (mode == 3) {
        main_handle = xTaskGetCurrentTaskHandle();
        TaskHandle_t w = xTaskCreateStaticAffinitySet(worker, "worker", 512, NULL, 3, worker_stack, &worker_state,
                                                      (UBaseType_t)(grant->worker_cores & -grant->worker_cores));
        (void)w;
        for (unsigned waited = 0; !writer_done && waited < 2000; ++waited) vTaskDelay(1);
        volatile const uint64_t *words = (volatile const uint64_t *)(base + 64 * 1024);
        uint64_t fold = 0;
        for (unsigned i = 0; i < 4096; ++i) fold ^= words[i];
        finish(TAG_OK, (uintptr_t)base, 0, writer_tag && writer_tag == (uintptr_t)xTaskGetApplicationTaskTag(NULL), fold);
    }

    if (mode == 4) {
        main_handle = xTaskGetCurrentTaskHandle();
        xTaskCreateStaticAffinitySet(middle, "middle", 512, NULL, 3, worker_stack, &worker_state,
                                     (UBaseType_t)(grant->worker_cores & -grant->worker_cores));
        for (unsigned waited = 0; !writer_done && waited < 2000; ++waited) vTaskDelay(1);
        volatile const uint64_t *words = (volatile const uint64_t *)(base + 128 * 1024);
        uint64_t fold = 0;
        for (unsigned i = 0; i < 4096; ++i) fold ^= words[i];
        finish(TAG_OK, (uintptr_t)base, 0, writer_tag && writer_tag == (uintptr_t)xTaskGetApplicationTaskTag(NULL), fold);
    }

    /* The block, which sbrk took beyond the linked heap, is zero. */
    volatile uint64_t *a = (volatile uint64_t *)base;
    uint64_t nonzero = 0;
    for (size_t i = 0; i < MIB / 8; ++i) nonzero |= a[i];
    if (nonzero) finish(TAG_BAD, 3, nonzero, 0, 0);          /* stale memory reached the application */
    for (size_t i = 0; i < MIB / 8; ++i) a[i] = ~(uint64_t)i;
    /* Shrink by half and grow again: the break moves, and the same memory is there. */
    if ((uint8_t *)_sbrk(-(ptrdiff_t)(MIB / 2)) != base + MIB) finish(TAG_BAD, 4, 0, 0, 0);
    volatile uint64_t *b = _sbrk(MIB / 2);
    if ((uint8_t *)b != base + MIB / 2 || b[0] != ~(uint64_t)(MIB / 16)) finish(TAG_BAD, 5, (uintptr_t)b, 0, 0);
    /* The first block holds 1 MiB more. Taking 2 MiB more crosses its end: sbrk takes a second block, zeroed. */
    volatile uint64_t *c = _sbrk(2 * MIB);
    if ((uint8_t *)c != base + MIB) finish(TAG_BAD, 6, (uintptr_t)c, 0, 0);
    uint64_t fold = 0;
    for (size_t i = 0; i < 2 * MIB / 8; i += 4096) fold |= c[i];
    if (fold) finish(TAG_BAD, 7, fold, 0, 0);
    /* More memory than the machine has: refused with ENOMEM. */
    test_reent._errno = 0;
    if (_sbrk((ptrdiff_t)(INT64_C(1) << 40)) != (void *)-1) finish(TAG_BAD, 9, 0, 0, 0);
    finish(TAG_OK, (uintptr_t)base, runtime_heap_peak(), (uint64_t)test_reent._errno, (uintptr_t)linked);
}
