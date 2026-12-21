/* Deterministic interval inputs test maximum and first-failure provenance. */
#include <stdbool.h>
#include "FreeRTOS.h"
#include "task.h"
#include "platform.h"
#include "sunstone_latency.h"
#include "latency_trace.h"
extern _Noreturn void platform_exit_privileged(unsigned status);
static struct ss_latency_core copy[8];
static struct ss_latency_phase_core phases[SS_LAT_PHASES][8];
static struct ss_latency_site sites[SS_LAT_PHASES + 1][8][SS_LAT_SITE_KINDS][SS_LAT_SITE_SLOTS];
/* CPU2's timer samples wait for its woken task while this is set. */
static bool defer_timer;
bool ss_latency_timer_defer(unsigned core) { return defer_timer && core == 2; }
void vApplicationStackOverflowHook(TaskHandle_t task, char *name)
{ (void)task; platform_panic(name, 1); }
void kernel_main(void)
{
    ss_latency_event_begin(SS_LAT_DMA); /* Startup must not seed a sample. */
    ss_latency_mask_open(0, 0, 1);
    ss_latency_init(1000000);
    configASSERT(ss_latency_event_take(SS_LAT_DMA) == 0);
    ss_latency_mask_close(0, 321);
    configASSERT(ss_latency_results[0].metric[SS_LAT_MASKED].count == 0);
    ss_latency_record_at(0, SS_LAT_IRQ, 100, 110, 1);
    ss_latency_record_at(0, SS_LAT_IRQ, 200, 270, 77);
    ss_latency_record_at(0, SS_LAT_IRQ, 300, 390, 88);
    ss_latency_record_at(0, SS_LAT_IRQ, 400, 450, 99);
    ss_latency_record_at(0, SS_LAT_IRQ, 500, 499, 100);
    ss_latency_record_at(8, SS_LAT_IRQ, 1, 2, 3);
    ss_latency_record_at(0, SS_LAT_METRICS, 1, 2, 3);
    struct ss_latency_metric *m = &ss_latency_results[0].metric[SS_LAT_IRQ];
    configASSERT(m->count == 4 && m->maximum == 90 && m->site == 88 && m->start == 300);
    configASSERT(m->first_over_start == 200 && m->first_over_ticks == 70 && m->first_over_site == 77);
    ss_latency_mask_open(0, ss_latency_now(), 123);
    ss_latency_mask_open(0, ss_latency_now(), 456);
    ss_latency_mask_close(0, 321);
    ss_latency_mask_close(0, 321);
    m = &ss_latency_results[0].metric[SS_LAT_MASKED];
    configASSERT(m->count == 1 && m->site == 123);
    /* Recorder entry can lag the actual acquisition. Hold time begins at
     * ownership and a recursive call contributes no second wait. */
    ss_latency_lock_acquired(0, 0, 100, 130, 789);
    ss_latency_lock_acquired(0, 0, 150, 150, 999);
    ss_latency_lock_releasing(0, 0, 987);
    configASSERT(ss_latency_results[0].metric[SS_LAT_LOCK_HOLD0].count == 0);
    ss_latency_lock_releasing(0, 0, 987);
    configASSERT(ss_latency_results[0].metric[SS_LAT_LOCK_HOLD0].count == 1);
    m = &ss_latency_results[0].metric[SS_LAT_LOCK_WAIT0];
    configASSERT(m->count == 1 && m->start == 100 && m->maximum == 30);
    configASSERT(m->first_over_ticks == 30 && m->first_over_site == 789);
    configASSERT(ss_latency_results[0].metric[SS_LAT_LOCK_HOLD0].start == 130);
    configASSERT(ss_latency_results[0].metric[SS_LAT_LOCK_HOLD0].site == 789);
    ss_latency_event_begin(SS_LAT_DMA);
    uint64_t first = ss_latency_event_take(SS_LAT_DMA);
    ss_latency_event_begin(SS_LAT_DMA); /* IRQ during the worker's sweep. */
    ss_latency_event_finish(SS_LAT_DMA, first);
    configASSERT(first && ss_latency_event_take(SS_LAT_DMA));
    uint64_t counts[2];
    ss_latency_lock_counts(0, counts);
    configASSERT(counts[0] == 2 && counts[1] == 0);
#ifdef SUNSTONE_SCHED_LATENCY_TRACE
    static struct ss_sched_trace_lock lock;
    struct ss_sched_trace_wait wait = ss_sched_trace_lock_begin(&lock, 0, 0, 0, 0, 0);
#endif
    portGET_TASK_LOCK(0);
#ifdef SUNSTONE_SCHED_LATENCY_TRACE
    ss_sched_trace_lock_acquired(&lock, 0, &wait);
#if SUNSTONE_LOCK_TAS_CONTROL
    configASSERT(!(wait.flags & SS_SCHED_WAIT_ACTUAL_FIFO));
#else
    configASSERT(wait.flags & SS_SCHED_WAIT_ACTUAL_FIFO);
    m = &ss_latency_results[0].metric[SS_LAT_LOCK_WAIT1];
    configASSERT(m->maximum == wait.fifo_end - wait.fifo_start);
    configASSERT(!m->maximum || m->start == wait.fifo_start);
#endif
#endif
    portGET_TASK_LOCK(0);
    portRELEASE_TASK_LOCK(0);
    configASSERT(ss_latency_results[0].metric[SS_LAT_LOCK_HOLD1].count == 0);
#ifdef SUNSTONE_SCHED_LATENCY_TRACE
    ss_sched_trace_lock_release(&lock);
#endif
    portRELEASE_TASK_LOCK(0);
    ss_latency_lock_counts(0, counts);
    configASSERT(counts[1] == 2);
    configASSERT(ss_latency_results[0].metric[SS_LAT_LOCK_WAIT1].count == 1);
    configASSERT(ss_latency_results[0].metric[SS_LAT_LOCK_HOLD1].count == 1);
    ss_latency_phase_set(SS_LAT_IDLE);
    uint64_t windows[SS_LAT_PHASES][2];
    ss_latency_phase_bounds(windows);
    uint64_t original_idle = windows[SS_LAT_IDLE][0];
    ss_latency_phase_set(SS_LAT_IDLE); /* Reopening cannot rewrite a window. */
    ss_latency_phase_bounds(windows);
    configASSERT(windows[SS_LAT_IDLE][0] == original_idle);
    uint64_t idle_start = ss_latency_now();
    for (unsigned i = 0; i <= 100; ++i)
        ss_latency_record_at(7, SS_LAT_NPU, idle_start, idle_start + i, 1000 + i);
    ss_latency_phase_set(SS_LAT_PHASE_NONE);
    uint64_t gap_start = ss_latency_now();
    ss_latency_record_at(7, SS_LAT_NPU, gap_start, gap_start + 9999, 9999);
    ss_latency_phase_set(SS_LAT_BUSY);
    /* A crossing interval remains in the aggregate only. */
    ss_latency_record_at(7, SS_LAT_DMA, idle_start, ss_latency_now(), 222);
    uint64_t busy_start = ss_latency_now();
    ss_latency_record_at(7, SS_LAT_NPU, busy_start, busy_start + UINT64_MAX - busy_start, 333);
    /* A majority of zeros must keep an exact zero median. */
    for (unsigned i = 0; i < 3; ++i)
        ss_latency_record_at(6, SS_LAT_NPU, busy_start, busy_start, 444);
    ss_latency_record_at(5, SS_LAT_GPU, busy_start, busy_start, 666);
    ss_latency_record_at(6, SS_LAT_NPU, busy_start, busy_start + 3, 555);
    for (unsigned i = 0; i < 12; ++i) {
        ss_latency_mask_open(4, ss_latency_now(), 0x100 + i);
        ss_latency_mask_open(4, ss_latency_now(), 0x900); /* Preserve outer origin. */
        ss_latency_mask_close(4, 0x200 + i);
    }
    const uint64_t taken = ss_latency_now();
    ss_latency_lock_acquired(4, 1, taken, taken, 0x300);
    ss_latency_lock_acquired(4, 1, taken, taken, 0x999);
    ss_latency_lock_releasing(4, 1, 0x998);
    configASSERT(ss_latency_results[4].metric[SS_LAT_LOCK_HOLD1].count == 0);
    ss_latency_lock_releasing(4, 1, 0x400);
    /* A timer sample that a woken task follows waits for that task's flush;
     * a second one before the flush is recorded at once, and so is one whose
     * core the fixture does not name. */
    struct ss_latency_metric *t = &ss_latency_results[2].metric[SS_LAT_IRQ];
    defer_timer = true;
    ss_latency_timer_irq(2, 1000, 1040, 0x500);
    configASSERT(t->count == 0);
    ss_latency_timer_irq(2, 2000, 2010, 0x501);
    configASSERT(t->count == 1 && t->maximum == 10 && t->site == 0x501);
    ss_latency_timer_flush(2);
    configASSERT(t->count == 2 && t->maximum == 40 && t->start == 1000 && t->site == 0x500);
    ss_latency_timer_flush(2);
    configASSERT(t->count == 2);
    defer_timer = false;
    ss_latency_timer_irq(2, 4000, 4001, 0x503);
    configASSERT(t->count == 3);
    /* A sample still kept when its core freezes is recorded first. */
    defer_timer = true;
    ss_latency_timer_irq(2, 5000, 5100, 0x504);
    configASSERT(t->count == 3);
    for (unsigned c = 0; c < 8; ++c) ss_latency_freeze(c);
    configASSERT(t->count == 4 && t->maximum == 100 && t->site == 0x504);
    /* Frozen close paths must not write either the metrics or site tables. */
    ss_latency_mask_open(4, ss_latency_now(), 0xdead);
    ss_latency_mask_close(4, 0xbeef);
    ss_latency_record_at(0, SS_LAT_IRQ, 100, 10000, 999);
    ss_latency_snapshot(copy);
    ss_latency_phase_snapshot(phases);
    ss_latency_sites_snapshot(sites);
    for (unsigned p = SS_LAT_BUSY; p <= SS_LAT_PHASES; ++p) {
        for (unsigned i = 0; i < SS_LAT_SITE_SLOTS; ++i) {
            const struct ss_latency_site *s = &sites[p][4][0][i];
            configASSERT(s->ticks && s->enter_site >= 0x100 && s->enter_site < 0x10c);
            configASSERT(s->exit_site == s->enter_site + 0x100);
            if (i) configASSERT(sites[p][4][0][i - 1].ticks >= s->ticks);
        }
        configASSERT(sites[p][4][1][0].enter_site == 0x300);
        configASSERT(sites[p][4][1][0].exit_site == 0x400);
        configASSERT(sites[p][4][1][1].ticks == 0);
    }
    const struct ss_latency_distribution *d = &phases[SS_LAT_IDLE][7].metric[SS_LAT_NPU];
    configASSERT(d->count == 101 && d->p50_upper == 51 && d->p99_upper == 99);
    configASSERT(d->maximum == 100 && d->start == idle_start && d->site == 1100);
    configASSERT(copy[7].metric[SS_LAT_NPU].count == 103);
    configASSERT(phases[SS_LAT_INIT][0].metric[SS_LAT_IRQ].count == 4);
    configASSERT(phases[SS_LAT_IDLE][7].metric[SS_LAT_DMA].count == 0);
    configASSERT(phases[SS_LAT_BUSY][7].metric[SS_LAT_DMA].count == 0);
    configASSERT(phases[SS_LAT_BUSY][7].metric[SS_LAT_NPU].count == 1);
    configASSERT(phases[SS_LAT_BUSY][7].metric[SS_LAT_NPU].p99_upper == UINT64_MAX);
    configASSERT(phases[SS_LAT_BUSY][7].metric[SS_LAT_NPU].overflow_bin_count == 1);
    d = &phases[SS_LAT_BUSY][6].metric[SS_LAT_NPU];
    configASSERT(d->p50_upper == 0 && d->p99_upper == 3 && d->maximum == 3);
    configASSERT(phases[SS_LAT_BUSY][5].metric[SS_LAT_GPU].start == busy_start);
    configASSERT(phases[SS_LAT_BUSY][5].metric[SS_LAT_GPU].site == 666);
    configASSERT(copy[0].metric[SS_LAT_IRQ].count == 4);
    configASSERT(copy[1].metric[SS_LAT_IRQ].count == 0);
    configASSERT(copy[2].metric[SS_LAT_IRQ].count == 4);
    platform_puts("PASS latency recorder maximum, nesting, first fault, phase quantiles, origin, deferred timer samples and freeze\n");
    platform_exit_privileged(0);
}
