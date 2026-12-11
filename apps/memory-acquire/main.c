/* memory-acquire: memory taken and given back while the application runs (ss_memory_acquire, ss_memory_release;
 * docs/designs/application-memory-layout.md, open item 2). The main task runs on a Cortex-A76 core and a task it creates
 * without an affinity runs on a Cortex-A55 core. Each acquires 256 MiB and then 1 GiB, read-write, in turn: it times the
 * acquire (the OS zeroes and maps the CPU-only memory before it returns) and the release, checks one word in every 4 KiB
 * reads zero, writes a pattern there and reads it back. It starts once ss_clock_ready() reports the top clocks. The result is {tag, the two tasks' cores, then per acquire (A76
 * 256 MiB, A76 1 GiB, A55 256 MiB, A55 1 GiB) its base, bytes, acquire and release time in counter ticks (24 MHz), the
 * nonzero words seen, the fold written XOR the fold read, and EL1 zero and clean pass times}. A status other than SS_MEMORY_OK ends the session with
 * ss_fail(0xa00 | index << 4 | -status). */
#include "../os/application.h"
#include "sunstone_task_capacity.h"
#include "FreeRTOS.h"
#include "task.h"

void memory_acquire_main(const struct ss_grant *grant);
void memory_acquire_init(void);

#define TAG UINT64_C(0x4d454d4143515232)     /* "MEMACQR2" */
#define MIB (UINT64_C(1) << 20)
#define PATTERN UINT64_C(0x9e3779b97f4a7c15)

struct take {
    uint64_t base, bytes, acquire_ticks, release_ticks, nonzero, fold_mismatch;
    struct os_memory_prepare_times prepare;
};
struct memory_acquire_result { uint64_t tag, main_core, worker_core, reserved; struct take take[4]; };
_Static_assert(sizeof(struct memory_acquire_result) == 32 + 4 * 64, "result size");
static struct memory_acquire_result result;

static void take(unsigned index, uint64_t bytes)
{
    struct take *t = &result.take[index];
    void *p;
    uint64_t start = ss_counter_ticks();
    int s = sunstone_memory_acquire_measured(bytes, SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_CPU_ONLY,
                                                &p, &t->prepare);
    t->acquire_ticks = ss_counter_ticks() - start;
    if (s) ss_fail(0xa00 | index << 4 | (unsigned)-s);
    t->base = (uintptr_t)p;
    t->bytes = bytes;
    volatile uint64_t *w = p;
    uint64_t written = 0, read = 0;
    for (uint64_t i = 0; i < bytes / 8; i += 512) {
        t->nonzero += w[i] != 0;
        w[i] = PATTERN * (i + 1);
        written ^= PATTERN * (i + 1);
        ss_progress();
    }
    for (uint64_t i = 0; i < bytes / 8; i += 512) read ^= w[i];
    t->fold_mismatch = written ^ read;
    start = ss_counter_ticks();
    s = ss_memory_release(p);
    t->release_ticks = ss_counter_ticks() - start;
    if (s) ss_fail(0xa80 | index << 4 | (unsigned)-s);
}

static StaticTask_t worker_state;
SS_LINKED_TASKS(workers, worker_state);
static StackType_t worker_stack[2048];
static TaskHandle_t main_handle;
static void worker(void *unused)
{
    (void)unused;
    result.worker_core = portGET_CORE_ID();
    take(2, 256 * MIB);
    take(3, 1024 * MIB);
    xTaskNotifyGive(main_handle);
    for (;;) vTaskDelay(1000);
}

void memory_acquire_init(void)
{
    ss_main_task(2, 16384, SS_CORE(6));
    ss_progress_window(2000000);
}
void memory_acquire_main(const struct ss_grant *grant)
{
    (void)grant;
    /* The rates are measured at the session's top clocks: the OS raises the clusters and the DSU after the session
     * starts, and an acquire before that zeroes at the boot clocks. */
    while (!ss_clock_ready()) { ss_progress(); vTaskDelay(1); }
    result.tag = TAG;
    result.main_core = portGET_CORE_ID();
    main_handle = xTaskGetCurrentTaskHandle();
    take(0, 256 * MIB);
    take(1, 1024 * MIB);
    /* A task an application task creates takes its space, and without an affinity runs on the Cortex-A55 cores. */
    if (!xTaskCreateStatic(worker, "memory-a55", sizeof worker_stack / sizeof worker_stack[0], NULL, 2, worker_stack,
                           &worker_state)) ss_fail(0xaf0);
    while (!ulTaskNotifyTake(pdTRUE, 10)) ss_progress();
    ss_finish(&result, sizeof result);
}
