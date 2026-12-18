/* Test application of checks/qemu-os-boot.py for memory taken while the application runs (ss_memory_acquire,
 * docs/designs/application-memory-layout.md). The file /input/mode holds a mode (mode.h):
 *   mode 0: acquire 256 MiB read-write and write a pattern to every 4 KiB, release it, and acquire 256 MiB again, which
 *           must read zero wherever it lies; a task on a worker core acquires, writes and releases 64 MiB; then 1 GiB is
 *           acquired, written at both ends and released; and the refusals: a second release, a release of a static
 *           object the ledger never gave, of an address inside an acquired extent, an acquire of no bytes and a write-only acquire. The result
 *           is {tag, first base, second base, nonzero words seen, worker status, 1 GiB base, the five refusals packed in
 *           bytes 0 to 4 as negated statuses, the GPU memory word}. The GPU memory word holds negated statuses in bytes
 *           0 to 4: the acquire and release of 2 MiB that the GPU may read, which no queue leases; the acquire of 2 MiB
 *           uncached that both the CPU and the GPU may write; its release; and a write-back acquire with CPU and GPU
 *           write. Byte 5 counts the words of the uncached memory that did not read back as written. Word 8 counts the failures
 *           of three small extents (the end of memory_test_main). */
#include "sunstone_app.h"
#include "mode.h"
#include "sunstone_task_capacity.h"

/* Application data that no acquire returned: its release is refused as not owned. */
static uint64_t input_unowned;
/* The result is nine words, more than the 48 bytes of the fixed record. */
const uint32_t ss_result_bytes = 72;
void memory_test_main(void);
void memory_test_init(void);

#include "FreeRTOS.h"
#include "task.h"

#define TAG UINT64_C(0x4d454d4f5259)      /* "MEMORY" */
#define MIB (UINT64_C(1) << 20)

static StaticTask_t worker_state;
SS_LINKED_TASKS(worker, worker_state);
static StackType_t worker_stack[1024];
static volatile int worker_status = 1;

static void worker(void *unused)
{
    (void)unused;
    void *p;
    int s = ss_memory_acquire(64 * MIB, SS_MEMORY_READ | SS_MEMORY_WRITE, &p);
    if (s == SS_MEMORY_OK) {
        volatile uint64_t *w = p;
        for (uint64_t i = 0; i < 64 * MIB / 8; i += 512) w[i] = i;
        s = ss_memory_release(p);
    }
    worker_status = s;
    for (;;) vTaskDelay(1000);
}

void memory_test_init(void)
{
    ss_main_task(2, 8192, SS_CORE(2));
}

void memory_test_main(void)
{
    const uint64_t mode = qemu_test_mode();
    void *p;
    uint64_t result[9] = {TAG};
    if (ss_memory_acquire(256 * MIB, SS_MEMORY_READ | SS_MEMORY_WRITE, &p)) ss_fail(0xe05);
    result[1] = (uintptr_t)p;
    volatile uint64_t *w = p;
    for (uint64_t i = 0; i < 256 * MIB / 8; i += 512) w[i] = ~i;
    if (ss_memory_release(p)) ss_fail(0xe06);
    if (ss_memory_acquire(256 * MIB, SS_MEMORY_READ | SS_MEMORY_WRITE, &p)) ss_fail(0xe07);
    result[2] = (uintptr_t)p;
    w = p;
    for (uint64_t i = 0; i < 256 * MIB / 8; i += 512) result[3] += w[i] != 0;
    if (!ss_task_create_static_affinity_set(worker, "memory-worker", 1024, NULL, 2, worker_stack, &worker_state,
                                            ss_worker_cores() & -ss_worker_cores())) ss_fail(0xe08);
    while (worker_status == 1) { ss_progress(); vTaskDelay(1); }
    result[4] = (uint64_t)(int64_t)worker_status;
    void *g;
    if (ss_memory_acquire(UINT64_C(1) << 30, SS_MEMORY_READ | SS_MEMORY_WRITE, &g)) ss_fail(0xe09);
    result[5] = (uintptr_t)g;
    volatile uint64_t *gw = g;
    gw[0] = 1;
    gw[(UINT64_C(1) << 30) / 8 - 1] = 2;
    if (gw[0] + gw[(UINT64_C(1) << 30) / 8 - 1] != 3 || ss_memory_release(g)) ss_fail(0xe0a);
    void *unused;
    const int refusals[5] = {
        ss_memory_release(g),
        ss_memory_release((void *)&input_unowned),
        ss_memory_release((uint8_t *)p + 2 * MIB),
        ss_memory_acquire(0, SS_MEMORY_READ, &unused),
        ss_memory_acquire(2 * MIB, SS_MEMORY_WRITE, &unused),
    };
    for (unsigned i = 0; i < 5; ++i) result[6] |= (uint64_t)(uint8_t)-refusals[i] << (8 * i);
    if (ss_memory_release(p)) ss_fail(0xe0b);
    void *gpu, *both, *refused;
    int gpu_status[5];
    gpu_status[0] = ss_memory_acquire(2 * MIB, SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_GPU_READ, &gpu);
    gpu_status[1] = gpu_status[0] ? 0 : ss_memory_release(gpu);
    gpu_status[2] = ss_memory_acquire(2 * MIB, SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_GPU_WRITE | SS_MEMORY_UNCACHED, &both);
    uint64_t mismatched = 0;
    if (!gpu_status[2]) {
        volatile uint64_t *u = both;
        for (uint64_t i = 0; i < 2 * MIB / 8; i += 64) u[i] = ~i;
        for (uint64_t i = 0; i < 2 * MIB / 8; i += 64) mismatched += u[i] != ~i;
    }
    gpu_status[3] = gpu_status[2] ? 0 : ss_memory_release(both);
    gpu_status[4] = ss_memory_acquire(2 * MIB, SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_GPU_WRITE, &refused);
    for (unsigned i = 0; i < 5; ++i) result[7] |= (uint64_t)(uint8_t)-gpu_status[i] << (8 * i);
    result[7] |= (mismatched < 255 ? mismatched : 255) << 40;
    /* Small extents take pages, not blocks: three of 1, 5000 and 8192 bytes lie within one 2 MiB of each other, read zero, hold
     * what is written to them, and a release of one leaves the others whole. Word 8 counts what failed. */
    void *small[3];
    static const uint64_t sizes[3] = {1, 5000, 8192};
    uint64_t failed = 0;
    for (unsigned i = 0; i < 3; ++i) {
        if (ss_memory_acquire(sizes[i], SS_MEMORY_READ | SS_MEMORY_WRITE, &small[i])) { ++failed; small[i] = NULL; continue; }
        const uint64_t distance = (uintptr_t)small[i] > (uintptr_t)small[0] ? (uintptr_t)small[i] - (uintptr_t)small[0]
                                                                              : (uintptr_t)small[0] - (uintptr_t)small[i];
        failed += ((uintptr_t)small[i] & 0xfff) != 0 || distance >= 2 * MIB;
        volatile uint8_t *bytes = small[i];
        for (uint64_t k = 0; k < sizes[i]; ++k) failed += bytes[k] != 0;
        for (uint64_t k = 0; k < sizes[i]; ++k) bytes[k] = (uint8_t)(k + i + 1);
    }
    if (small[1] && ss_memory_release(small[1])) ++failed;
    for (unsigned i = 0; i < 3; i += 2) {
        volatile uint8_t *bytes = small[i];
        for (uint64_t k = 0; bytes && k < sizes[i]; ++k) failed += bytes[k] != (uint8_t)(k + i + 1);
        if (bytes && ss_memory_release(small[i])) ++failed;
    }
    result[8] = failed;
    ss_finish(result, sizeof result);
}
