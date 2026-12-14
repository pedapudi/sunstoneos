/* nc-qualify: the board qualification of the ledger's non-cacheable conversion (docs/designs/ledger-nc.md, "Validation and
 * remaining qualification"; docs/designs/unified-memory.md, open questions 8 and 11).
 *
 * The conversion turns a free 2 MiB write-back chunk into a non-cacheable one: DC CIVAC over the chunk, break-before-make of its
 * descriptors, a broadcast TLB invalidate, make. The host model proves the instruction order; this run asks whether the
 * hardware agrees. The risk is a mismatched-attribute alias: a line of the chunk that survives in a cache of either core type
 * and is written back over, or hit by, a later non-cacheable access.
 *
 * One round runs on one core. It fills 16 MiB of write-back memory with a poison pattern and gives it back with no clean, so
 * dirty lines of the chunks sit in this core's caches. It then takes four 2 MiB non-cacheable buffers, which the ledger makes
 * from free write-back chunks (the poisoned ones, unless the ledger prefers others; `in_poison` counts those that are). Each
 * buffer must read zero, takes a unique pattern in every word, and after a 32 MiB write-back sweep that evicts what this core
 * and its cluster hold, must read the pattern back. The other core type then reads every word of the round too. Round 0 runs
 * on the Cortex-A76 main task and round 1 on a Cortex-A55 task, so both core types poison and both read back.
 *
 * The result is {tag, the two cores, then per round: the poison base and the four buffers' records}. Times are 24 MHz counter
 * ticks. A status other than SS_MEMORY_OK ends the application with ss_fail(0xb00 | step << 4 | -status). */
#include "../os/application.h"
#include "sunstone_task_capacity.h"
#include "FreeRTOS.h"
#include "task.h"

void nc_qualify_main(void);
void nc_qualify_init(void);

#define TAG UINT64_C(0x4e43514c49465931)     /* "NCQLIFY1" */
#define MIB (UINT64_C(1) << 20)
#define BUFFERS 4u
#define BUFFER_BYTES (2 * MIB)
#define POISON_BYTES (16 * MIB)
#define SWEEP_BYTES (32 * MIB)

struct buffer {
    uint64_t base, acquire_ticks, release_ticks, zero_ticks, in_poison;
    uint64_t nonzero, mismatch_self, mismatch_other;
};
struct round { uint64_t core, poison_base, poisoned_words, sweep_base; struct buffer buffer[BUFFERS]; };
struct nc_qualify_result { uint64_t tag, main_core, worker_core, reserved; struct round round[2]; };
_Static_assert(sizeof(struct nc_qualify_result) == 32 + 2 * (32 + BUFFERS * 64), "result size");
const uint32_t ss_result_bytes = sizeof(struct nc_qualify_result);
static struct nc_qualify_result result;
static void *nc_memory[2][BUFFERS];

static uint64_t pattern(unsigned round, uint64_t address) { return (address >> 3) * UINT64_C(0x9e3779b97f4a7c15) ^ (round + 1) * UINT64_C(0xa5a5a5a5c3c3c3c3); }
static void *take(unsigned step, uint64_t bytes, unsigned access, uint64_t *ticks, struct os_memory_prepare_times *times)
{
    void *p;
    const uint64_t start = ss_counter_ticks();
    const int s = sunstone_memory_acquire_measured(bytes, access, &p, times);
    if (ticks) *ticks = ss_counter_ticks() - start;
    if (s) ss_fail(0xb00 | step << 4 | (unsigned)-s);
    return p;
}
static void give(unsigned step, void *p, uint64_t *ticks)
{
    const uint64_t start = ss_counter_ticks();
    const int s = ss_memory_release(p);
    if (ticks) *ticks = ss_counter_ticks() - start;
    if (s) ss_fail(0xb80 | step << 4 | (unsigned)-s);
}
static uint64_t verify(unsigned round, unsigned index)
{
    volatile uint64_t *w = nc_memory[round][index];
    uint64_t bad = 0;
    for (uint64_t i = 0; i < BUFFER_BYTES / 8; ++i) {
        bad += w[i] != pattern(round, (uintptr_t)&w[i]);
        if (!(i & 0x3fff)) ss_progress();
    }
    return bad;
}
/* Poison, convert, fill, evict, read back. */
static void run_round(unsigned round)
{
    struct round *r = &result.round[round];
    r->core = portGET_CORE_ID();
    volatile uint64_t *poison = take(1, POISON_BYTES, SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_CPU_ONLY, NULL, NULL);
    r->poison_base = (uintptr_t)poison;
    for (uint64_t i = 0; i < POISON_BYTES / 8; ++i) poison[i] = ~pattern(round, (uintptr_t)&poison[i]);
    r->poisoned_words = POISON_BYTES / 8;
    give(1, (void *)poison, NULL);          /* no clean: the dirty lines stay in this core's caches */
    for (unsigned b = 0; b < BUFFERS; ++b) {
        struct buffer *x = &r->buffer[b];
        struct os_memory_prepare_times times = {0};
        nc_memory[round][b] = take(2, BUFFER_BYTES, SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_UNCACHED, &x->acquire_ticks, &times);
        x->base = (uintptr_t)nc_memory[round][b];
        x->zero_ticks = times.zero_ticks;
        x->in_poison = x->base >= r->poison_base && x->base < r->poison_base + POISON_BYTES;
    }
    for (unsigned b = 0; b < BUFFERS; ++b) {
        volatile uint64_t *w = nc_memory[round][b];
        for (uint64_t i = 0; i < BUFFER_BYTES / 8; ++i) {
            r->buffer[b].nonzero += w[i] != 0;
            w[i] = pattern(round, (uintptr_t)&w[i]);
            if (!(i & 0x3fff)) ss_progress();
        }
    }
    volatile uint64_t *sweep = take(3, SWEEP_BYTES, SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_CPU_ONLY, NULL, NULL);
    r->sweep_base = (uintptr_t)sweep;
    uint64_t fold = 0;
    for (unsigned pass = 0; pass < 2; ++pass)
        for (uint64_t i = 0; i < SWEEP_BYTES / 8; i += 8) { sweep[i] = fold; fold += sweep[i + 1]; if (!(i & 0xffff)) ss_progress(); }
    give(3, (void *)sweep, NULL);
    for (unsigned b = 0; b < BUFFERS; ++b) r->buffer[b].mismatch_self = verify(round, b);
}
static void check_other(unsigned round)
{ for (unsigned b = 0; b < BUFFERS; ++b) result.round[round].buffer[b].mismatch_other = verify(round, b); }

static StaticTask_t worker_state;
SS_LINKED_TASKS(workers, worker_state);
static StackType_t worker_stack[2048];
static TaskHandle_t main_handle;
static volatile unsigned step;
static void worker(void *unused)
{
    (void)unused;
    result.worker_core = portGET_CORE_ID();
    while (step < 1) vTaskDelay(1);
    check_other(0);
    run_round(1);
    step = 2;
    xTaskNotifyGive(main_handle);
    for (;;) vTaskDelay(1000);
}
void nc_qualify_init(void)
{
    ss_main_task(2, 16384, SS_CORE(6));
    ss_progress_window(2000000);
}
void nc_qualify_main(void)
{
    while (!ss_clock_ready()) { ss_progress(); vTaskDelay(1); }
    result.tag = TAG;
    result.main_core = portGET_CORE_ID();
    main_handle = xTaskGetCurrentTaskHandle();
    /* A task an application task creates takes its space, and without an affinity runs on the Cortex-A55 cores. */
    if (!xTaskCreateStatic(worker, "nc-a55", sizeof worker_stack / sizeof worker_stack[0], NULL, 2, worker_stack, &worker_state))
        ss_fail(0xbf0);
    run_round(0);
    step = 1;
    while (!ulTaskNotifyTake(pdTRUE, 10)) ss_progress();
    check_other(1);
    for (unsigned round = 0; round < 2; ++round)
        for (unsigned b = 0; b < BUFFERS; ++b) give(4, nc_memory[round][b], &result.round[round].buffer[b].release_ticks);
    ss_finish(&result, sizeof result);
}
