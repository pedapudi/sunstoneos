#include "sunstone_app.h"
#include "sunstone_task_capacity.h"
#include "FreeRTOS.h"
#include "task.h"
#include "workload.h"
#ifdef SUNSTONE_LATENCY_SYSINFO_TOP
#include "top.h"
static struct latency_idle_sample quiet_cpu0[2];
static uint64_t quiet_cpu0_wfi[2];
#endif
#ifdef SUNSTONE_LATENCY_CLOCK_PARK
#include "sunstone_latency_clock_park.h"
#endif
#include "a733_smp_placement.h"
#include <stdatomic.h>
#include <stdbool.h>
#ifdef SUNSTONE_LATENCY_MODEL
#include "platform.h"
#endif
#ifdef SUNSTONE_LATENCY_PRECISE
#include "sunstone_deadline.h"   /* the wait's results */
#endif

_Static_assert(configNUMBER_OF_CORES == LATENCY_CORES, "requires eight cores");
/* Cores whose memory task streams in the busy phase. The other cores keep
 * their wake probes and idle between samples, as isolated real-time cores. */
#ifndef SUNSTONE_LATENCY_STREAM_MASK
#define SUNSTONE_LATENCY_STREAM_MASK 0xffu
#endif
_Static_assert(SUNSTONE_LATENCY_STREAM_MASK > 0 && SUNSTONE_LATENCY_STREAM_MASK <= 0xff,
               "at least one streaming core");
static inline uint32_t latency_stream_mask(void)
{
#ifndef SUNSTONE_LATENCY_MODEL
    if (ss_rt_core_mask()) return ss_bulk_core_mask();
#endif
    return SUNSTONE_LATENCY_STREAM_MASK;
}
#define LATENCY_STREAMS(c) ((latency_stream_mask() >> (c)) & 1u)
#ifdef SUNSTONE_LATENCY_SYSINFO_TOP
_Static_assert(!((SUNSTONE_LATENCY_STREAM_MASK >> A733_SMP_SERVICE_CORE) & 1u), "CPU0 runs top while the other selected cores stream");
#endif
/* Cores whose wake CPU0's tick releases. The wake task of every other core
 * waits on its own deadline, one tick ahead, so its wake comes from that
 * core's own deadline expiry, and its release stamp is the counter value at
 * which the deadline's tick begins. Every wake is measured from its deadline:
 * that value for a core that times itself, and the compare value of CPU0's
 * tick interrupt for a released core. */
#ifndef SUNSTONE_LATENCY_RELEASE_MASK
#define SUNSTONE_LATENCY_RELEASE_MASK 0xffu
#endif
_Static_assert(SUNSTONE_LATENCY_RELEASE_MASK <= 0xff, "a core mask");
#define LATENCY_RELEASED(c) ((SUNSTONE_LATENCY_RELEASE_MASK >> (c)) & 1u)
/* The precise mode (SUNSTONE_LATENCY_PRECISE): the wake task of a core outside
 * the release mask waits with the precise deadline wait (runtime/deadline.c)
 * instead of a one-tick delay, for the same phase: the counter value at which
 * the next kernel tick begins, rounded up to the wait's whole microsecond. Its
 * wake is measured from the counter value at which that microsecond begins,
 * and that value is also its release stamp. The SDK's ss_wait_until reaches
 * the same wait but serves the main application task only
 * (include/sunstone_app.h), so these tasks register and wait through the
 * diagnostic's own calls (include/sunstone_latency.h). */
#ifdef SUNSTONE_LATENCY_NPU
/* Stage 3b splits the busy phase into sub-phases of LATENCY_NPU_SUBPHASE_WAKES samples per core (npu.h). Each core stops
 * at the current quota, so the NPU starts and stops only while every core is between samples. */
_Static_assert(LATENCY_NPU_SUBPHASES * LATENCY_NPU_SUBPHASE_WAKES == LATENCY_BUSY_SAMPLES, "the sub-phases fill the busy phase");
static atomic_uint busy_quota;
#define LATENCY_BUSY_LIMIT() (LATENCY_IDLE_SAMPLES + atomic_load_explicit(&busy_quota, memory_order_acquire))
#else
#define LATENCY_BUSY_LIMIT() (LATENCY_IDLE_SAMPLES + LATENCY_BUSY_SAMPLES)
#endif
enum phase { QUIET, IDLE, BUSY, STOP };
/* One line per core: only that core and CPU0's tick share it. The core
 * also publishes here the task it last switched to, so that CPU0's release
 * admits a sample from a line it writes anyway, rather than from the core's
 * pxCurrentTCBs line. The alignment applies to the first member alone; on a
 * declarator list it would align every member and spread a slot over three
 * lines. */
struct wake_slot {
    _Alignas(64) atomic_uint pending;
    atomic_uint completed, parked;
    unsigned metric;
    uint64_t released;
    _Atomic(void *) running;
    uint64_t deadline;
    atomic_uint running_idle;
    /* The releases that gave this core no sample, which the releaser notes here with stores to the line it writes anyway
     * and the core's wake task files in the report (drop_file) once it has run: the count of pending skips in the low
     * 16 bits and of unadmitted releases in the high 16, then the latest one's counter value and, if unadmitted, the
     * task that was running (zero for a pending skip). */
    atomic_uint drops;
    uint64_t drop_due;
    _Atomic(void *) drop_task;
};
_Static_assert(sizeof(struct wake_slot) == 64, "one line per wake slot");
struct load_slot {
    _Alignas(64) atomic_uint ready;
    atomic_uint stopped;
    atomic_uint_fast64_t sweeps;
    uint64_t digest;
#ifdef SUNSTONE_LATENCY_SYSINFO_TOP
    uint64_t stream_begin, stream_end;
#endif
};
_Static_assert(sizeof(struct load_slot) == 64, "one line per load slot");
static struct wake_slot wake[LATENCY_CORES];
static struct load_slot load[LATENCY_CORES];
#ifdef SUNSTONE_LATENCY_MODEL
static _Alignas(64) volatile uint64_t memory[LATENCY_CORES][LATENCY_BYTES_PER_CORE / 8];
#else
static volatile uint64_t (*memory)[LATENCY_BYTES_PER_CORE / 8];
static atomic_uint memory_bound;
#endif
static StaticTask_t wake_state[LATENCY_CORES], load_state[LATENCY_CORES];
SS_LINKED_TASKS(latency_wake, wake_state);
SS_LINKED_TASKS(latency_load, load_state);
static StackType_t wake_stack[LATENCY_CORES][1024], load_stack[LATENCY_CORES][1024];
static TaskHandle_t wake_task[LATENCY_CORES], load_task[LATENCY_CORES];
static atomic_uint phase, ready_mask, stop_load;
static TickType_t began;
static struct latency_result *report;
/* Core c's wake task is the only writer of its rows, and the report is read after every wake task has parked. */
static struct latency_drop_report drops;

#ifdef SUNSTONE_LATENCY_SYSINFO_TOP
/* Spread the read/write traffic across the sweep. Each 4 KiB block moves
 * twice its size, and the fractional counter period preserves the rate. */
enum { STREAM_CHUNK_BYTES = 4096, STREAM_TICK_FRACTION_BITS = 16 };
_Static_assert(LATENCY_BYTES_PER_CORE % STREAM_CHUNK_BYTES == 0, "whole stream blocks");
static uint64_t a76_stream_rate[2], a76_stream_period[2];

void latency_workload_pace_a76(const uint64_t bytes_per_second[2], uint64_t counter_hz)
{
    for (unsigned i = 0; i < 2; ++i) {
        uint64_t rate = bytes_per_second[i];
        if (!rate) continue;
        uint64_t period = ((2 * STREAM_CHUNK_BYTES * counter_hz) << STREAM_TICK_FRACTION_BITS) / rate;
        if (!LATENCY_STREAMS(6 + i) ||
            period < (UINT64_C(1) << STREAM_TICK_FRACTION_BITS) ||
            period > ((counter_hz / configTICK_RATE_HZ) << STREAM_TICK_FRACTION_BITS))
            ss_fail(0xb18);
        a76_stream_rate[i] = rate;
        a76_stream_period[i] = period;
    }
}
#endif

#ifndef SUNSTONE_LATENCY_MODEL
void latency_workload_bind(void *buffer)
{
    /* The controller reaches this rendezvous after the granted clocks settle.
     * Each worker consumes one notification before touching the buffer. */
    memory = buffer;
    atomic_store_explicit(&memory_bound, 1, memory_order_release);
    for (unsigned c = 0; c < LATENCY_CORES; ++c) xTaskNotifyGive(load_task[c]);
}
#endif

#ifdef SUNSTONE_LATENCY_BAND_SWITCH
/* The band probes (workload.h). Probe i and background task i run on CPU
 * 1 + i; CPU3's wake task notifies the background tasks. */
#define BAND_NOTIFIER 3U
#define BAND_PROBE_PRIORITY 6U
#define BAND_BACKGROUND_PRIORITY 2U
static StaticTask_t probe_state[LATENCY_BAND_PROBES], background_state[LATENCY_BAND_PROBES];
SS_LINKED_TASKS(latency_probe, probe_state);
SS_LINKED_TASKS(latency_band_background, background_state);
static StackType_t probe_stack[LATENCY_BAND_PROBES][1024], background_stack[LATENCY_BAND_PROBES][1024];
static TaskHandle_t probe_task[LATENCY_BAND_PROBES], background_task[LATENCY_BAND_PROBES];
/* armed: the probe's window is open; CPU3 notifies only into an open window.
 * notified: CPU3's notification count. One line each. */
static struct { _Alignas(64) atomic_uint armed; } band_armed[LATENCY_BAND_PROBES];
static struct { _Alignas(64) atomic_uint notified; } band_notify;
static struct { _Alignas(64) atomic_uint runs; } band_background[LATENCY_BAND_PROBES];
static struct latency_band_report bands;
static inline uint64_t band_cycles(void)
{
    uint64_t value;
    __asm__ volatile("mrs %0, pmccntr_el0" : "=r"(value) :: "memory");
    return value;
}
static unsigned band_bin(uint64_t gap)
{
    unsigned bin = 0;
    for (uint64_t edge = 512; bin + 1 < LATENCY_BAND_BINS && gap >= edge; edge <<= 1) ++bin;
    return bin;
}
/* One window: from the probe's start to LATENCY_BAND_MARGIN_CYCLES after
 * CPU3's next notification. The loop touches only the cycle counter, the
 * notification line and the phase until it sees a gap. */
static void band_window(unsigned i, unsigned c)
{
    struct latency_band_cell w = {0};
    const unsigned on = ss_band_switch_on(c);
    const unsigned given = atomic_load_explicit(&band_notify.notified, memory_order_acquire);
    uint64_t irqs = ss_latency_cause_irq_count(c);
    unsigned seen = atomic_load_explicit(&wake[c].completed, memory_order_acquire);
    atomic_store_explicit(&band_armed[i].armed, 1, memory_order_release);
    const uint64_t begin = band_cycles();
    uint64_t previous = begin, end = 0;
    int finished = 0;
    for (;;) {
        uint64_t now = band_cycles();
        const uint64_t gap = now - previous;
        if (gap > LATENCY_BAND_GAP_CYCLES) {
            const unsigned done = atomic_load_explicit(&wake[c].completed, memory_order_acquire);
            const uint64_t taken = ss_latency_cause_irq_count(c);
            if (done != seen) {
                ++w.own;
                if (gap > w.own_max) w.own_max = gap;
                seen = done;
            } else {
                ++w.foreign;
                w.foreign_sum += gap;
                if (gap > w.foreign_max) w.foreign_max = gap;
                if (taken != irqs) ++w.foreign_irq;
                ++w.bins[band_bin(gap)];
            }
            irqs = taken;
            now = band_cycles();
        }
        previous = now;
        if (end) {
            if (now >= end) { finished = 1; break; }
        } else if (atomic_load_explicit(&band_notify.notified, memory_order_acquire) != given) {
            end = now + LATENCY_BAND_MARGIN_CYCLES;
        } else if (atomic_load_explicit(&phase, memory_order_relaxed) != BUSY ||
                   atomic_load_explicit(&wake[BAND_NOTIFIER].completed, memory_order_acquire) >=
                       LATENCY_IDLE_SAMPLES + LATENCY_BUSY_SAMPLES) {
            /* CPU3 has no more samples, so no notification will end this
             * window. Spinning on would keep this core from idling, and only
             * an idle core admits its next sample. */
            break;
        }
    }
    atomic_store_explicit(&band_armed[i].armed, 0, memory_order_release);
    w.windows = 1;
    w.cycles = previous - begin;
    if (!finished) { ++bands.unfinished[i]; return; }
    if (ss_band_switch_on(c) != on) { ++bands.discarded[i]; return; }
    struct latency_band_cell *cell = &bands.cell[i][on];
    cell->windows += w.windows; cell->cycles += w.cycles;
    cell->foreign += w.foreign; cell->foreign_irq += w.foreign_irq; cell->foreign_sum += w.foreign_sum;
    if (w.foreign_max > cell->foreign_max) cell->foreign_max = w.foreign_max;
    cell->own += w.own;
    if (w.own_max > cell->own_max) cell->own_max = w.own_max;
    for (unsigned b = 0; b < LATENCY_BAND_BINS; ++b) cell->bins[b] += w.bins[b];
}
/* Started by its core's wake task after each busy-phase sample. */
static void probe_worker(void *argument)
{
    unsigned i = (unsigned)(uintptr_t)argument, c = 1 + i;
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        configASSERT(portGET_CORE_ID() == c);
        if (atomic_load_explicit(&phase, memory_order_acquire) == BUSY) band_window(i, c);
    }
}
static void background_worker(void *argument)
{
    unsigned i = (unsigned)(uintptr_t)argument;
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        configASSERT(portGET_CORE_ID() == 1 + i);
        atomic_fetch_add_explicit(&band_background[i].runs, 1, memory_order_relaxed);
    }
}
/* CPU3's wake task, after its own sample: wait, bounded, until each probe's
 * window is open or its core has no more samples, then notify both
 * background tasks. */
static void band_notify_background(void)
{
    if (atomic_load_explicit(&phase, memory_order_acquire) != BUSY) return;
    const uint64_t deadline = ss_latency_now() + ss_latency_counter_frequency() / 5000u; /* 200 us */
    for (unsigned i = 0; i < LATENCY_BAND_PROBES; ++i)
        while (!atomic_load_explicit(&band_armed[i].armed, memory_order_acquire) &&
               atomic_load_explicit(&wake[1 + i].completed, memory_order_acquire) <
                   LATENCY_IDLE_SAMPLES + LATENCY_BUSY_SAMPLES) {
            if (ss_latency_now() >= deadline) { ++bands.wait_timeouts; break; }
        }
    for (unsigned i = 0; i < LATENCY_BAND_PROBES; ++i) xTaskNotifyGive(background_task[i]);
    ++bands.notified;
    atomic_fetch_add_explicit(&band_notify.notified, 1, memory_order_release);
}
#endif
__attribute__((weak)) void latency_workload_progress(void) {}
#ifndef SUNSTONE_LATENCY_DMA
static void latency_dma_native_start(void) {}
static unsigned latency_dma_native_stop(void) { return 0; }
#endif

/* The kernel calls this on a core right after it stores its new current
 * task, with idle nonzero when that task is an idle task. Some model
 * configurations let idle tasks migrate, so being any idle task establishes
 * that the core is idle. The ready hook on CPU0 reads this slot, which it
 * writes in every release anyway, instead of the kernel's current-task entries
 * or the idle-task handles. */
void ss_latency_current_set(unsigned core, void *task, int idle)
{
    if (core >= LATENCY_CORES) return;
    atomic_store_explicit(&wake[core].running_idle, idle != 0, memory_order_relaxed);
    atomic_store_explicit(&wake[core].running, task, memory_order_release);
}
/* The releaser's note of a release that gave no sample: reason LATENCY_DROP_PENDING or LATENCY_DROP_UNADMITTED, and the
 * task that was running in the second case. A release is noted once: the deadline path and the notification of a precise
 * wake both test its admission. Only one releaser writes a slot at a time: CPU0's tick hook skips a core only while that
 * core's wake task has not finished, and a core outside the release mask is admitted only on that core. */
static void drop_note(unsigned c, unsigned reason, uint64_t due, void *task)
{
    if (wake[c].drop_due == due) return;
    wake[c].drop_due = due;
    atomic_store_explicit(&wake[c].drop_task, task, memory_order_relaxed);
    atomic_store_explicit(&wake[c].drops,
        atomic_load_explicit(&wake[c].drops, memory_order_relaxed) + (reason == LATENCY_DROP_PENDING ? 1u : 1u << 16), memory_order_release);
}
_Static_assert(configMAX_TASK_NAME_LEN == 16, "a drop event keeps the whole task name");
/* Core c's wake task, after each wake: add the releases noted since the last call to the report's counts, and keep the
 * latest as an event while the core's phase has room, with the number of samples the core has taken by then. A note's
 * counter value places it in its phase. The count word is read on both sides of the note, which a releaser writes before
 * it counts. Counts are exact; when one call files several releases, only the
 * latest has an event, and the decoder refuses a skip with none. */
static void drop_file(unsigned c, unsigned *filed)
{
    unsigned count, again = atomic_load_explicit(&wake[c].drops, memory_order_acquire);
    uint64_t due;
    void *task;
    do {
        count = again;
        due = wake[c].drop_due;
        task = atomic_load_explicit(&wake[c].drop_task, memory_order_relaxed);
        again = atomic_load_explicit(&wake[c].drops, memory_order_acquire);
    } while (count != again);
    if (count == *filed) return;
    uint64_t bounds[SS_LAT_PHASES][2];
    ss_latency_phase_bounds(bounds);
    const unsigned row = bounds[SS_LAT_BUSY][0] && due >= bounds[SS_LAT_BUSY][0]; /* the busy bound is set when it begins */
    uint64_t *total = drops.count[row][c];
    const uint64_t seen = total[0] + total[1];
    total[0] += (count - *filed) & 0xffffu;
    total[1] += ((count >> 16) - (*filed >> 16)) & 0xffffu;
    *filed = count;
    if (seen >= LATENCY_DROP_EVENTS) return;
    struct latency_drop_event *e = &drops.event[row][c][seen];
    e->due = due;
    e->index = atomic_load_explicit(&wake[c].completed, memory_order_relaxed);
    e->reason = task != NULL;
    e->task = (uintptr_t)task;
    if (task) __builtin_memcpy(e->name, pcTaskGetName((TaskHandle_t)task), sizeof e->name);
}
/* The kernel calls this after ready-list insertion while its locks exclude
 * changes to the running task. Admit a sample only when its target core runs
 * the idle task or this diagnostic's memory task, as the phase requires. The
 * running task comes from the target's own copy in its wake slot. */
static bool admitted(unsigned c, unsigned p)
{
    void *running = atomic_load_explicit(&wake[c].running, memory_order_acquire);
    /* Local CPU0 comparisons keep service work in both phases. The legacy
     * tick-release diagnostic still restricts idle-phase samples to idle. */
    if (c == A733_SMP_SERVICE_CORE && (p == BUSY || !SUNSTONE_LATENCY_RELEASE_MASK)) return true;
    /* Any other core outside the streaming mask stays idle in the busy phase. */
    if (p == IDLE || !LATENCY_STREAMS(c)) return atomic_load_explicit(&wake[c].running_idle, memory_order_relaxed);
    return running == load_task[c];
}
/* admitted(), and for a release that is not admitted the task that was running, as the reason for its lost sample. */
static bool admit(unsigned c, unsigned p)
{
    if (admitted(c, p)) return true;
    drop_note(c, LATENCY_DROP_UNADMITTED, wake[c].deadline, atomic_load_explicit(&wake[c].running, memory_order_acquire));
    return false;
}
void ss_latency_task_ready(void *task)
{
    const uint64_t ready = ss_latency_now();
    unsigned p = atomic_load_explicit(&phase, memory_order_acquire);
    if (p != IDLE && p != BUSY) return;
    for (unsigned c = 0; c < LATENCY_CORES; ++c) {
#ifdef SUNSTONE_LATENCY_PRECISE
        if (task != wake_task[c] || !atomic_load_explicit(&wake[c].pending, memory_order_acquire)) continue;
        if (!LATENCY_RELEASED(c)) {
            /* A precise wake that its own core's deadline expiry has not
             * stamped already (ss_latency_deadline_ready): the notification
             * of CPU0's deadline interrupt. */
            if (wake[c].metric < SS_LAT_METRICS || !admit(c, p)) return;
            wake[c].released = wake[c].deadline;
            wake[c].metric = p == IDLE ? SS_LAT_SCHED_IDLE : SS_LAT_SCHED_BUSY;
            return;
        }
#else
        if (!LATENCY_RELEASED(c) || task != wake_task[c] ||
            !atomic_load_explicit(&wake[c].pending, memory_order_acquire)) continue;
#endif
        if (!admit(c, p)) return;
        wake[c].released = ready;
        wake[c].metric = p == IDLE ? SS_LAT_SCHED_IDLE : SS_LAT_SCHED_BUSY;
        return;
    }
}
/* The kernel calls this on the owning core when a deadline that came due at
 * the counter value `counter` expires for `task`, before it makes the task
 * ready. */
void ss_latency_deadline_ready(void *task, uint64_t counter)
{
    unsigned p = atomic_load_explicit(&phase, memory_order_acquire);
    if (p != IDLE && p != BUSY) return;
    const unsigned c = portGET_CORE_ID();
    if (c >= LATENCY_CORES || LATENCY_RELEASED(c) || task != wake_task[c] ||
        !atomic_load_explicit(&wake[c].pending, memory_order_acquire) || !admit(c, p)) return;
    wake[c].released = wake[c].deadline = counter;
    wake[c].metric = p == IDLE ? SS_LAT_SCHED_IDLE : SS_LAT_SCHED_BUSY;
}
/* A core that times itself keeps its timer sample, taken at its interrupt's
 * entry, until its woken task has recorded its own wake. */
bool ss_latency_timer_defer(unsigned core)
{
    unsigned p = atomic_load_explicit(&phase, memory_order_relaxed);
    return core < LATENCY_CORES && !LATENCY_RELEASED(core) && (p == IDLE || p == BUSY) &&
        atomic_load_explicit(&wake[core].pending, memory_order_relaxed);
}
/* A core outside the release mask: wait one tick on this task's own deadline
 * while the phase wants samples from it, otherwise for the phase control's
 * notification. Returns at once in the stop phase. */
static void wait_own(unsigned c)
{
    for (;;) {
        unsigned p = atomic_load_explicit(&phase, memory_order_acquire);
        if (p == STOP) return;
        unsigned limit = p == IDLE ? LATENCY_IDLE_SAMPLES : p == BUSY ? LATENCY_BUSY_LIMIT() : 0;
        if (atomic_load_explicit(&wake[c].completed, memory_order_acquire) < limit) {
            wake[c].metric = SS_LAT_METRICS;
#ifdef SUNSTONE_LATENCY_PRECISE
            /* Whole periods first, so that neither product overflows. */
            const uint64_t f = ss_latency_counter_frequency(), tick = ss_latency_tick_counter(xTaskGetTickCount() + 1);
            const uint64_t until = tick / f * 1000000u + (tick % f * 1000000u + f - 1) / f;
            wake[c].deadline = until / 1000000u * f + (until % 1000000u * f + 999999u) / 1000000u;
            atomic_store_explicit(&wake[c].pending, 1, memory_order_release);
            configASSERT(ss_latency_deadline_wait_until(until) != SUNSTONE_DEADLINE_ERROR);
#elif defined(SUNSTONE_LATENCY_NOTIFY_TIMEOUT)
            /* The notification-timeout mode: the same one-tick phase through a timed notification wait that nothing
             * notifies, on index 1, which the phase starts' gives on index 0 (start_own) cannot end. In the OS image index 1
             * is the task's request-wait index, which the OS gives only to a task that made a request. */
            atomic_store_explicit(&wake[c].pending, 1, memory_order_release);
            configASSERT(ulTaskNotifyTakeIndexed(1, pdTRUE, 1) == 0);
#else
            atomic_store_explicit(&wake[c].pending, 1, memory_order_release);
            vTaskDelay(1);
#endif
            return;
        }
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    }
}
/* Start the sampling phase just published on the cores that time themselves. */
static void start_own(void)
{
    for (unsigned c = 0; c < LATENCY_CORES; ++c)
        if (!LATENCY_RELEASED(c)) xTaskNotifyGive(wake_task[c]);
}
#ifdef SUNSTONE_LATENCY_TLBI
/* docs/designs/application-memory-layout.md, step 7: the cost of a broadcast TLB invalidation to the cores that do not issue
 * it. CPU0's tick hook issues one on every tick of the measured phases, immediately before it releases the pinned tasks, so
 * that every wake sample is taken beside an invalidation (an upper bound on a release every 100 ms). The form is the build's
 * SUNSTONE_LATENCY_TLBI: 1 the page of the traffic buffer (TLBI VAE1IS), 2 one ASID (TLBI ASIDE1IS), 3 everything
 * (TLBI VMALLE1IS). The largest ticks the issuing core spent, from the instruction to the end of the DSB, go to the
 * report's dma_jobs word, which an image without the DMA client leaves zero. */
static atomic_uint_fast64_t tlbi_issue_max;
static atomic_uint tlbi_issued;
static inline void tlbi_broadcast(void)
{
    uint64_t begin, end;
#ifdef SUNSTONE_LATENCY_MODEL
    (void)begin; (void)end;                 /* the host model has no TLB: count the issue only */
    atomic_fetch_add_explicit(&tlbi_issued, 1, memory_order_relaxed);
    return;
#else
    __asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(begin) :: "memory");
#if SUNSTONE_LATENCY_TLBI == 1
    __asm__ volatile("tlbi vae1is, %0" :: "r"((uint64_t)(uintptr_t)memory >> 12) : "memory");
#elif SUNSTONE_LATENCY_TLBI == 2
    __asm__ volatile("tlbi aside1is, %0" :: "r"((uint64_t)1 << 48) : "memory");
#else
    __asm__ volatile("tlbi vmalle1is" ::: "memory");
#endif
    __asm__ volatile("dsb ish\n isb\n mrs %0, cntvct_el0" : "=r"(end) :: "memory");
    uint64_t cost = end - begin, seen = atomic_load_explicit(&tlbi_issue_max, memory_order_relaxed);
    if (cost > seen) atomic_store_explicit(&tlbi_issue_max, cost, memory_order_relaxed);
    atomic_fetch_add_explicit(&tlbi_issued, 1, memory_order_relaxed);
#endif
}
#endif
/* CPU0's periodic interrupt releases each pinned task. Remote-core samples
 * include SGI delivery. One outstanding sample prevents overwritten stamps. */
void ss_latency_tick_hook(uint64_t due)
{
    unsigned p = atomic_load_explicit(&phase, memory_order_acquire);
    if (p != IDLE && p != BUSY) return;
    /* A tick that came due before this phase began belongs to the phase before it: the interrupt reached this core late. The
     * recorder places a sample in the phase that holds its whole interval, so a release for such a tick would count toward
     * the phase's samples without being in its window. Release only ticks that came due inside the phase. */
    uint64_t bounds[SS_LAT_PHASES][2];
    ss_latency_phase_bounds(bounds);
    if (due < bounds[p == IDLE ? SS_LAT_IDLE : SS_LAT_BUSY][0]) return;
#ifdef SUNSTONE_LATENCY_TLBI
    tlbi_broadcast();
#endif
    if (!SUNSTONE_LATENCY_RELEASE_MASK) return;
#ifndef SS_LATENCY_TEST_TICK_MASK_HELD
    /* Each notification takes its own API guard. Admit interrupts between
     * releases rather than masking this diagnostic's whole eight-task loop. */
    __asm__ volatile("msr daifclr, #2" ::: "memory");
#endif
    unsigned limit = p == IDLE ? LATENCY_IDLE_SAMPLES : LATENCY_BUSY_LIMIT();
    BaseType_t woken = pdFALSE;
    for (unsigned c = 0; c < LATENCY_CORES; ++c) {
#ifdef SUNSTONE_LATENCY_MODEL
        uint64_t admission;
        __asm__ volatile("mrs %0, daif" : "=r"(admission));
        configASSERT(!(admission & UINT64_C(0x80)));
#endif
        if (!LATENCY_RELEASED(c) || atomic_load_explicit(&wake[c].completed, memory_order_acquire) >= limit) continue;
        if (atomic_load_explicit(&wake[c].pending, memory_order_acquire)) {
            drop_note(c, LATENCY_DROP_PENDING, due, NULL);
            continue;
        }
        wake[c].metric = SS_LAT_METRICS;
        wake[c].deadline = due;
        atomic_store_explicit(&wake[c].pending, 1, memory_order_release);
#ifdef SUNSTONE_LATENCY_CAUSE
        ss_latency_cause_release_begin(c, p == IDLE ? 0u : 1u);
#endif
        vTaskNotifyGiveFromISR(wake_task[c], &woken);
#ifdef SUNSTONE_LATENCY_CAUSE
        ss_latency_cause_release_end(c);
#endif
    }
    portYIELD_FROM_ISR(woken);
    /* FromISR mask restoration can clear PSTATE.I. The following production
     * tick handler requires the masked state supplied by IRQ entry. */
#ifdef SUNSTONE_LATENCY_RESTORE_SPANS
    const uint64_t restore_start = ss_latency_now();
#endif
    __asm__ volatile("msr daifset, #2" ::: "memory");
#ifdef SUNSTONE_LATENCY_RESTORE_SPANS
    ss_latency_mask_open(portGET_CORE_ID(), restore_start, (uintptr_t)ss_latency_tick_hook);
#endif
}
static void wake_worker(void *argument)
{
    unsigned c = (unsigned)(uintptr_t)argument;
#ifdef SUNSTONE_LATENCY_PRECISE
    /* Every wake task registers, those of the released cores too, which wait one tick and never use the slot: the
     * image's slot count is then the eight tasks of latency_workload_init (OS_LATENCY_PRECISE_OWNERS), which
     * checks/deadline-owners.py counts from wake_state without reading the release mask. */
    configASSERT(ss_latency_deadline_register());
#endif
    atomic_fetch_or_explicit(&ready_mask, 1U << c, memory_order_release);
    unsigned filed = 0;
    for (;;) {
        if (LATENCY_RELEASED(c)) (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        else wait_own(c);
        configASSERT(portGET_CORE_ID() == c);
        if (atomic_load_explicit(&phase, memory_order_acquire) == STOP) {
            ss_latency_freeze(c);
#ifdef SUNSTONE_SCHED_PMU
            configASSERT(ss_sched_pmu_freeze(c) == SS_SCHED_PMU_OK);
#endif
#ifdef SUNSTONE_LATENCY_CAUSE
            ss_latency_cause_freeze(c);
#endif
            atomic_store_explicit(&wake[c].parked, 1, memory_order_release);
            vTaskSuspend(NULL);
            configASSERT(0);
        }
        configASSERT(atomic_load_explicit(&wake[c].pending, memory_order_acquire));
        if (wake[c].metric < SS_LAT_METRICS) {
            const uint64_t running = ss_latency_now();
#ifdef SUNSTONE_LATENCY_WAKE_SEGMENTS
            /* The last segment ends here, before this task's own bookkeeping. */
            ss_wake_seg_mark(c);
#endif
#ifdef SUNSTONE_SCHED_LATENCY_TRACE
            ss_sched_trace_wake(c, wake[c].deadline, running, wake[c].metric == SS_LAT_SCHED_BUSY);
#endif
            unsigned index = atomic_load_explicit(&wake[c].completed, memory_order_relaxed);
            configASSERT(index < LATENCY_IDLE_SAMPLES + LATENCY_BUSY_SAMPLES);
            report->wakes[c][index] = (struct latency_wake_sample){
                wake[c].deadline, running, wake[c].metric,
                wake[c].metric == SS_LAT_SCHED_IDLE ? LATENCY_WAKE_IDLE : LATENCY_WAKE_BUSY};
            ss_latency_record_at(c, wake[c].metric, wake[c].deadline, running, (uintptr_t)wake_worker);
#ifdef SUNSTONE_LATENCY_BAND_SWITCH
            bands.wake_on[c][index / 64] |= (uint64_t)(ss_band_switch_on(c) & 1u) << (index % 64);
#endif
#ifdef SUNSTONE_LATENCY_WAKE_SEGMENTS
            if (wake[c].metric == SS_LAT_SCHED_BUSY && index >= LATENCY_IDLE_SAMPLES) {
#ifdef SUNSTONE_LATENCY_BAND_SWITCH
                const unsigned setting = ss_band_switch_on(c) & 1u;
#else
                const unsigned setting = 1u;
#endif
                ss_wake_seg_running(c, wake[c].deadline, wake[c].released, running, index - LATENCY_IDLE_SAMPLES,
                                    setting);
            }
#endif
            atomic_fetch_add_explicit(&wake[c].completed, 1, memory_order_release);
        }
        drop_file(c, &filed);
        ss_latency_timer_flush(c);
        atomic_store_explicit(&wake[c].pending, 0, memory_order_release);
#ifdef SUNSTONE_LATENCY_BAND_SWITCH
        if (c - 1u < LATENCY_BAND_PROBES && atomic_load_explicit(&phase, memory_order_acquire) == BUSY)
            xTaskNotifyGive(probe_task[c - 1u]);
        if (c == BAND_NOTIFIER) band_notify_background();
#endif
    }
}
static void load_worker(void *argument)
{
    unsigned c = (unsigned)(uintptr_t)argument;
#ifndef SUNSTONE_LATENCY_MODEL
    (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    configASSERT(atomic_load_explicit(&memory_bound, memory_order_acquire));
    for (unsigned i = 0; i < LATENCY_BYTES_PER_CORE / 8; ++i) memory[c][i] = 0;
#endif
    atomic_store_explicit(&load[c].ready, 1, memory_order_release);
    (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    if (!LATENCY_STREAMS(c)) {
#ifdef SUNSTONE_LATENCY_SYSINFO_TOP
        if (c == A733_SMP_SERVICE_CORE && ss_latency_top_enabled()) ss_latency_top_run();
#endif
        atomic_store_explicit(&load[c].stopped, 1, memory_order_release);
        vTaskSuspend(NULL);
        configASSERT(0);
    }
    /* Every sweep reads and rewrites every word in a private 1 MiB extent.
     * Volatile accesses preserve that traffic even in optimized builds. */
    uint64_t digest = 0, sweep = 0;
    const unsigned words = LATENCY_BYTES_PER_CORE / sizeof(uint64_t);
    unsigned chunk_words = words;
#ifdef SUNSTONE_LATENCY_SYSINFO_TOP
    load[c].stream_begin = ss_latency_now();
    const uint64_t period = c >= 6 ? a76_stream_period[c - 6] : 0;
    uint64_t scheduled = 0;
    if (period) chunk_words = STREAM_CHUNK_BYTES / sizeof(uint64_t);
#endif
    while (!atomic_load_explicit(&stop_load, memory_order_acquire)) {
        configASSERT(portGET_CORE_ID() == c);
        for (unsigned begin = 0; begin < words; begin += chunk_words) {
            for (unsigned i = begin; i < begin + chunk_words; ++i) {
                uint64_t old = memory[c][i];
                configASSERT(old == sweep);
                digest += old ^ ((uint64_t)c << 32) ^ i;
                memory[c][i] = sweep + 1;
            }
#ifdef SUNSTONE_LATENCY_SYSINFO_TOP
            if (period) {
                scheduled += period;
                while (ss_latency_now() - load[c].stream_begin <
                       (scheduled >> STREAM_TICK_FRACTION_BITS))
                    __asm__ volatile("yield");
            }
#endif
        }
        ++sweep;
        atomic_store_explicit(&load[c].sweeps, sweep, memory_order_release);
    }
    load[c].digest = digest;
#ifdef SUNSTONE_LATENCY_SYSINFO_TOP
    load[c].stream_end = ss_latency_now();
#endif
    atomic_store_explicit(&load[c].stopped, 1, memory_order_release);
    vTaskSuspend(NULL);
    configASSERT(0);
}
#ifdef SUNSTONE_LATENCY_SYSINFO_TOP
void latency_workload_snapshot(struct latency_workload_report *out)
{
    *out = (struct latency_workload_report){
        .magic = LATENCY_WORKLOAD_REPORT_MAGIC,
        .stream_mask = latency_stream_mask(),
        .release_mask = SUNSTONE_LATENCY_RELEASE_MASK,
        .a76 = {
            {load[6].stream_begin, load[6].stream_end},
            {load[7].stream_begin, load[7].stream_end},
        },
        .quiet_cpu0 = {quiet_cpu0[0], quiet_cpu0[1]},
        .quiet_cpu0_wfi = {quiet_cpu0_wfi[0], quiet_cpu0_wfi[1]},
        .a76_bytes_per_second = {a76_stream_rate[0], a76_stream_rate[1]},
    };
#ifdef SUNSTONE_LATENCY_CLOCK_PARK
    ss_latency_clock_park_snapshot(out->clock_park);
#endif
}
#endif
#ifdef SS_SCHED_TRACE_TEST_EXIT_SUSPEND
/* Model case: CPU1's memory task interrupts itself between publishing its
 * final self-suspension and masking, so the SGI exit's control drain parks it.
 * The trace must record that suspension (flags 197); apps/latency/model.c
 * checks it. If the SGI arrives too late, the task suspends itself and the
 * check fails. */
void ss_kernel_test_self_suspend_published(void)
{
    if (portGET_CORE_ID() != 1 || xTaskGetCurrentTaskHandle() != load_task[1] ||
        !atomic_load_explicit(&stop_load, memory_order_acquire)) return;
    portYIELD_CORE(1);
    for (unsigned spin = 0; spin < 100000; ++spin) __asm__ volatile("isb" ::: "memory");
}
#endif
#if defined(SUNSTONE_LATENCY_MODEL) && defined(SUNSTONE_LATENCY_CAUSE)
/* The failure line is one write of one string, so that another core's output cannot split it. apps/latency/model.c's
 * broken-ping check (checks/latency-cause-model.py) looks for it: a planted defect is seen when its peer reports it,
 * whatever other failure a slow host reaches first. */
void ss_latency_cause_ping_failed(unsigned pair, unsigned status)
{
    char line[] = "latency cause ping failed: pair=0 status=0\n";
    line[sizeof("latency cause ping failed: pair=") - 1] = (char)('0' + pair % 10u);
    line[sizeof("latency cause ping failed: pair=0 status=") - 1] = (char)('0' + status % 10u);
    platform_puts(line);
}
#endif
static void wait_period(unsigned milliseconds)
{
    const TickType_t budget = (TickType_t)(((uint64_t)SUNSTONE_LATENCY_RUN_US * configTICK_RATE_HZ + 999999u) / 1000000u);
#ifdef SUNSTONE_LATENCY_MODEL
    if ((TickType_t)(xTaskGetTickCount() - began) >= budget) {
        platform_puts("FAIL latency phase="); platform_hex(atomic_load(&phase));
        platform_puts(" ready="); platform_hex(atomic_load(&ready_mask));
        for (unsigned c = 0; c < LATENCY_CORES; ++c) {
            platform_puts("\ncore="); platform_hex(c);
            platform_puts(" samples="); platform_hex(atomic_load(&wake[c].completed));
            platform_puts(" pending="); platform_hex(atomic_load(&wake[c].pending));
            platform_puts(" load_ready="); platform_hex(atomic_load(&load[c].ready));
            platform_puts(" sweeps="); platform_hex(atomic_load(&load[c].sweeps));
        }
        platform_puts("\n");
    }
#endif
    configASSERT((TickType_t)(xTaskGetTickCount() - began) < budget);
    latency_workload_progress();
    vTaskDelay(pdMS_TO_TICKS(milliseconds));
}
static void wait_tick(void) { wait_period(1); }
#ifdef SUNSTONE_LATENCY_CONTROL
static void qualify_control(void)
{
    configASSERT(latency_control_start(SUNSTONE_LATENCY_CONTROL_MODE));
    /* Waiting twenty milliseconds keeps the lifetime progress window serviced without
     * imposing a 1 kHz controller wake on the control-only idle phase. */
    while (!latency_control_ready() && latency_control_complete() == 0) wait_period(20);
    while (latency_control_complete() == 0) wait_period(20);
    /* A published error stops sampling and remains visible in the report. */
    latency_control_stop();
    while (!latency_control_stopped() || !ulSunstoneControlTasksSuspended()) wait_period(20);
}
#endif
static void wait_samples(unsigned expected)
{
    for (unsigned c = 0; c < LATENCY_CORES; ++c)
        while (atomic_load_explicit(&wake[c].completed, memory_order_acquire) < expected ||
               atomic_load_explicit(&wake[c].pending, memory_order_acquire)) wait_tick();
}
#ifdef SUNSTONE_LATENCY_NPU
static struct latency_npu_report npu_report;
static uint64_t npu_ticks(uint64_t us) { return ss_latency_counter_frequency() / 1000000u * us; }
static void npu_snapshot(uint64_t *at, uint64_t *jobs, uint64_t sweeps[LATENCY_CORES], uint32_t *in_flight, uint32_t *run)
{
    *at = ss_latency_now();
    *jobs = latency_npu_jobs();
    *in_flight = latency_npu_in_flight();
    *run = (uint32_t)latency_npu_running();
    for (unsigned c = 0; c < LATENCY_CORES; ++c) sweeps[c] = atomic_load_explicit(&load[c].sweeps, memory_order_acquire);
}
static void npu_window_start(struct latency_npu_window *w)
{ npu_snapshot(&w->start, &w->jobs_start, w->sweeps_start, &w->in_flight_start, &w->run_start); }
static void npu_window_end(struct latency_npu_window *w)
{ npu_snapshot(&w->end, &w->jobs_end, w->sweeps_end, &w->in_flight_end, &w->run_end); }
/* Start a run and wait until it has completed LATENCY_NPU_WARM_JOBS, so that a window opens on jobs in steady flow. */
static void npu_on(struct latency_npu_run *run)
{
    const uint64_t base = latency_npu_jobs(), began = ss_latency_now();
    latency_npu_start(run);
    while (latency_npu_jobs() - base < LATENCY_NPU_WARM_JOBS) {
        if (ss_latency_now() - began > npu_ticks(LATENCY_NPU_WARM_US))
            latency_npu_fail(LATENCY_NPU_FAIL_WARM, (uint32_t)(latency_npu_jobs() - base));
        wait_tick();
    }
    run->warm = ss_latency_now();
}
/* Stop the run and wait until its jobs have completed and its last output has been compared. */
static void npu_off(struct latency_npu_run *run)
{
    latency_npu_stop(run);
    const uint64_t began = ss_latency_now();
    while (!latency_npu_drained()) {
        if (ss_latency_now() - began > npu_ticks(LATENCY_NPU_DRAIN_US)) latency_npu_fail(LATENCY_NPU_FAIL_DRAIN, latency_npu_in_flight());
        wait_tick();
    }
}
/* wait_samples with the sub-phase deadline. */
static void npu_wait_subphase(unsigned expected, uint64_t start, unsigned subphase)
{
    for (unsigned c = 0; c < LATENCY_CORES; ++c)
        while (atomic_load_explicit(&wake[c].completed, memory_order_acquire) < expected ||
               atomic_load_explicit(&wake[c].pending, memory_order_acquire)) {
            if (ss_latency_now() - start > npu_ticks(LATENCY_NPU_SUBPHASE_US)) latency_npu_fail(LATENCY_NPU_FAIL_SUBPHASE, subphase);
            wait_tick();
        }
}
#endif
/* Every wake worker measures the OS's own wake latency at the top priority. It is instrumentation of the OS, not
 * application work, so in OS images it is an OS task (apps/latency/os-task.c), as in the board records its results are
 * compared with; an application task could take the same priority. The QEMU model has no application spaces. */
static void *create_wake(unsigned c)
{
#ifndef SUNSTONE_LATENCY_MODEL
    return ss_latency_os_task_create(wake_worker, "latency-wake", 1024, (void *)(uintptr_t)c, configMAX_PRIORITIES - 1,
                                     wake_stack[c], &wake_state[c], 1U << c);
#else
    return ss_task_create_static_affinity_set(wake_worker, "latency-wake", 1024, (void *)(uintptr_t)c,
                                              configMAX_PRIORITIES - 1, wake_stack[c], &wake_state[c], 1U << c);
#endif
}
void latency_workload_init(void)
{
    for (unsigned c = 0; c < LATENCY_CORES; ++c) {
        wake_task[c] = create_wake(c);
        unsigned priority = 1;
#ifdef SUNSTONE_LATENCY_SYSINFO_TOP
        /* The SSH service runs commands at priority 3. */
        if (c == A733_SMP_SERVICE_CORE && ss_latency_top_enabled()) priority = 3;
#endif
        load_task[c] = ss_task_create_static_affinity_set(load_worker, "latency-memory", 1024,
            (void *)(uintptr_t)c, priority, load_stack[c], &load_state[c], 1U << c);
        configASSERT(wake_task[c] && load_task[c]);
    }
#ifdef SUNSTONE_LATENCY_CAUSE
    latency_cause_ping_init();
#endif
#ifdef SUNSTONE_LATENCY_NPU
    latency_npu_init();
#endif
#ifdef SUNSTONE_LATENCY_NC
    latency_nc_init();
#endif
#ifdef SUNSTONE_LATENCY_BAND_SWITCH
    for (unsigned i = 0; i < LATENCY_BAND_PROBES; ++i) {
#ifndef SUNSTONE_LATENCY_MODEL
        probe_task[i] = ss_latency_os_task_create(probe_worker, "latency-band-probe", 1024,
            (void *)(uintptr_t)i, BAND_PROBE_PRIORITY, probe_stack[i], &probe_state[i], 1U << (1 + i));
        background_task[i] = ss_latency_os_task_create(background_worker, "latency-band-background", 1024,
            (void *)(uintptr_t)i, BAND_BACKGROUND_PRIORITY, background_stack[i], &background_state[i], 1U << (1 + i));
#else
        probe_task[i] = ss_task_create_static_affinity_set(probe_worker, "latency-band-probe", 1024,
            (void *)(uintptr_t)i, BAND_PROBE_PRIORITY, probe_stack[i], &probe_state[i], 1U << (1 + i));
        background_task[i] = ss_task_create_static_affinity_set(background_worker, "latency-band-background", 1024,
            (void *)(uintptr_t)i, BAND_BACKGROUND_PRIORITY, background_stack[i], &background_state[i], 1U << (1 + i));
#endif
        configASSERT(probe_task[i] && background_task[i]);
    }
#endif
}
void latency_workload_drops(struct latency_drop_report *out)
{
    *out = drops;
    out->magic = LATENCY_DROP_MAGIC;
    out->version = 1;
    out->bytes = sizeof *out;
    out->events_per_slot = LATENCY_DROP_EVENTS;
    out->cores = LATENCY_CORES;
    out->phases = 2;
    out->idle_samples = LATENCY_IDLE_SAMPLES;
    out->busy_samples = LATENCY_BUSY_SAMPLES;
}
void latency_workload_run(struct latency_result *out)
{
    report = out;
    began = xTaskGetTickCount();
    while (atomic_load_explicit(&ready_mask, memory_order_acquire) != 0xff) wait_tick();
    for (unsigned c = 0; c < LATENCY_CORES; ++c)
        while (!atomic_load_explicit(&load[c].ready, memory_order_acquire)) wait_tick();
#ifdef SUNSTONE_LATENCY_NPU
    /* The queue opens and the graph registers before the first measured window. */
    {
        const uint64_t opening = ss_latency_now();
        while (!latency_npu_ready()) {
            if (ss_latency_now() - opening > npu_ticks(LATENCY_NPU_OPEN_US)) latency_npu_fail(LATENCY_NPU_FAIL_READY, 0);
            wait_tick();
        }
    }
#endif
    ss_latency_phase_set(SS_LAT_IDLE);
    atomic_store_explicit(&phase, IDLE, memory_order_release);
    start_own();
    wait_samples(LATENCY_IDLE_SAMPLES);
    atomic_store_explicit(&phase, QUIET, memory_order_release);
    ss_latency_phase_set(SS_LAT_PHASE_NONE);
#ifdef SUNSTONE_LATENCY_NPU
    /* The NPU alone, before the streams start: its job rate without CPU traffic. */
    npu_on(&npu_report.runs[0]);
    npu_window_start(&npu_report.alone);
    while (ss_latency_now() - npu_report.alone.start < npu_ticks(LATENCY_NPU_ALONE_MS * 1000u)) wait_tick();
    npu_window_end(&npu_report.alone);
    npu_off(&npu_report.runs[0]);
#endif
    for (unsigned c = 0; c < LATENCY_CORES; ++c) {
#ifdef SUNSTONE_LATENCY_SYSINFO_TOP
        if (c == A733_SMP_SERVICE_CORE && ss_latency_top_enabled()) continue;
#endif
        xTaskNotifyGive(load_task[c]);
    }
    /* Require a full sweep on every core before taking loaded samples. */
    for (unsigned c = 0; c < LATENCY_CORES; ++c)
        while (LATENCY_STREAMS(c) && !atomic_load_explicit(&load[c].sweeps, memory_order_acquire)) wait_tick();
    latency_dma_native_start();
    ss_latency_phase_set(SS_LAT_BUSY);
#ifdef SUNSTONE_LATENCY_SYSINFO_TOP
    if (ss_latency_top_enabled()) xTaskNotifyGive(load_task[A733_SMP_SERVICE_CORE]);
#endif
#ifdef SUNSTONE_LATENCY_NPU
    /* Off, on, on, off: one run spans the two on sub-phases, warmed before the first and drained after the second. */
    for (unsigned k = 0; k < LATENCY_NPU_SUBPHASES; ++k) {
        const bool on = (LATENCY_NPU_ON_MASK >> k) & 1u, next_on = (LATENCY_NPU_ON_MASK >> (k + 1u)) & 1u;
        if (on && !latency_npu_running()) npu_on(&npu_report.runs[1]);
        struct latency_npu_window *window = &npu_report.sub[k];
        npu_window_start(window);
        atomic_store_explicit(&busy_quota, LATENCY_NPU_SUBPHASE_WAKES * (k + 1u), memory_order_release);
        if (!k) atomic_store_explicit(&phase, BUSY, memory_order_release);
        start_own();
        npu_wait_subphase(LATENCY_IDLE_SAMPLES + LATENCY_NPU_SUBPHASE_WAKES * (k + 1u), window->start, k);
        npu_window_end(window);
        if (on && !next_on) npu_off(&npu_report.runs[1]);
    }
#else
#ifdef SUNSTONE_LATENCY_NC
    latency_nc_start();
#endif
    atomic_store_explicit(&phase, BUSY, memory_order_release);
    start_own();
#endif
    wait_samples(LATENCY_IDLE_SAMPLES + LATENCY_BUSY_SAMPLES);
#ifdef SUNSTONE_LATENCY_SYSINFO_TOP
    if (ss_latency_top_enabled()) {
        ss_latency_top_stop();
        xTaskNotifyGive(load_task[A733_SMP_SERVICE_CORE]);
    }
#endif
#ifdef SUNSTONE_LATENCY_CONTROL
    atomic_store_explicit(&phase, QUIET, memory_order_release);
    if (SUNSTONE_LATENCY_CONTROL_MODE == LATENCY_CONTROL_BUSY) qualify_control();
#endif
    ss_latency_phase_set(SS_LAT_PHASE_NONE);
#ifdef SUNSTONE_LATENCY_NC
    /* The buffers go back after the measured phases: the task finishes its last acquire and releases them. */
    {
        latency_nc_stop();
        const uint64_t waiting = ss_latency_now();
        while (!latency_nc_done()) {
            if (ss_latency_now() - waiting > ss_latency_counter_frequency()) ss_fail_value(LATENCY_NC_FAIL_STOP, 0);
            wait_tick();
        }
    }
#endif
    /* Measurement is complete. Stop background traffic before draining the
     * modeled DMA client; completion IRQs remain enabled throughout cleanup. */
    atomic_store_explicit(&stop_load, 1, memory_order_release);
    for (unsigned c = 0; c < LATENCY_CORES; ++c)
        while (!atomic_load_explicit(&load[c].stopped, memory_order_acquire)) wait_tick();
#if defined(SUNSTONE_SCHED_LATENCY_TRACE) || defined(SUNSTONE_LATENCY_CONTROL)
    /* stopped precedes suspension publication. Wait for the saved frame and
     * owner acknowledgment before the wake task freezes this core's records. */
    for (unsigned c = 0; c < LATENCY_CORES; ++c)
        while (!ss_latency_task_suspended(load_task[c])) wait_tick();
#endif
    out->dma_jobs = latency_dma_native_stop();
#ifdef SUNSTONE_LATENCY_NPU
    /* The queue closes after the last measured window. */
    {
        latency_npu_close();
        const uint64_t closing = ss_latency_now();
        while (!latency_npu_closed()) {
            if (ss_latency_now() - closing > npu_ticks(LATENCY_NPU_CLOSE_US)) latency_npu_fail(LATENCY_NPU_FAIL_CLOSE, 0);
            wait_tick();
        }
    }
#endif
#ifdef SUNSTONE_LATENCY_TLBI
    configASSERT(atomic_load_explicit(&tlbi_issued, memory_order_relaxed) >= LATENCY_IDLE_SAMPLES);
    out->dma_jobs = (uint32_t)atomic_load_explicit(&tlbi_issue_max, memory_order_relaxed);
#endif
    atomic_store_explicit(&phase, QUIET, memory_order_release);
#ifdef SUNSTONE_LATENCY_CAUSE
    /* The load workers are suspended and every measured wake has completed.
     * One barrier sample per tick lets CPU1 consume its reschedule SGI before
     * the next sample. Progress and the run budget bound this wait. */
    ss_latency_cause_bench_request();
    while (!ss_latency_cause_bench_done()) wait_tick();
    configASSERT(latency_cause_ping_start(ss_latency_counter_frequency()));
    while (!latency_cause_ping_done()) wait_tick();
    configASSERT(latency_cause_ping_snapshot(&out->ping));
#endif
#ifdef SUNSTONE_LATENCY_SYSINFO_TOP
    if (!SUNSTONE_LATENCY_RELEASE_MASK) {
        /* Four 25 ms service intervals with the wake probes and streams asleep. */
        ss_latency_cpu0_idle_sample(&quiet_cpu0[0]);
#if defined(SUNSTONE_LATENCY_CLOCK_PARK) && defined(SUNSTONE_CPU0_ONESHOT)
        uint64_t first, last;
        const uint64_t begin = ss_latency_cpu0_wfi(&first);
#endif
        wait_period(100);
#if defined(SUNSTONE_LATENCY_CLOCK_PARK) && defined(SUNSTONE_CPU0_ONESHOT)
        const uint64_t end = ss_latency_cpu0_wfi(&last);
        if (begin && end > begin && last - first <= end - begin) {
            quiet_cpu0_wfi[0] = end - begin;
            quiet_cpu0_wfi[1] = last - first;
        }
#endif
        ss_latency_cpu0_idle_sample(&quiet_cpu0[1]);
    }
#endif
#ifdef SUNSTONE_LATENCY_CONTROL
    if (SUNSTONE_LATENCY_CONTROL_MODE == LATENCY_CONTROL_IDLE) qualify_control();
    configASSERT(latency_control_snapshot(&out->control));
#endif
    atomic_store_explicit(&phase, STOP, memory_order_release);
    for (unsigned c = 0; c < LATENCY_CORES; ++c) xTaskNotifyGive(wake_task[c]);
    for (unsigned c = 0; c < LATENCY_CORES; ++c)
        while (!atomic_load_explicit(&wake[c].parked, memory_order_acquire)) wait_tick();
    /* Every core has disabled its recorder, including future idle and timer
     * hooks. No mutable metric is read while a writer can still change it. */
    ss_latency_snapshot(out->core);
    ss_latency_phase_snapshot(out->phases);
    ss_latency_sites_snapshot(out->sites);
#ifdef SUNSTONE_SCHED_LATENCY_TRACE
    ss_sched_trace_snapshot(&out->scheduler);
#endif
#ifdef SUNSTONE_SCHED_PMU
    ss_sched_pmu_snapshot(&out->pmu_windows);
#endif
#ifdef SUNSTONE_LATENCY_CAUSE
    configASSERT(ss_latency_cause_snapshot(&out->cause, sizeof(out->cause)));
    /* Version 2 names the streaming cores in the last word. */
    const uint64_t footer[8] = {LATENCY_CAUSE_FOOTER_MAGIC, 2, sizeof(*out),
        offsetof(struct latency_result, cause), sizeof(out->cause),
        offsetof(struct latency_result, ping), sizeof(out->ping), latency_stream_mask()};
    for (unsigned word = 0; word < 8; ++word) out->cause_footer[word] = footer[word];
#endif
#ifdef SUNSTONE_LATENCY_PMU
    ss_latency_site_pmu_snapshot(out->site_pmu);
    for (unsigned c = 0; c < LATENCY_CORES; ++c) out->pmu_supported[c] = ss_latency_pmu_supported(c);
#endif
    for (unsigned c = 0; c < LATENCY_CORES; ++c)
        ss_latency_lock_counts(c, out->acquisitions[c]);
    for (unsigned p = 0; p < SS_LAT_PHASES; ++p)
        for (unsigned c = 0; c < LATENCY_CORES; ++c)
            ss_latency_phase_lock_counts(p, c, out->phase_acquisitions[p][c]);
    ss_latency_phase_bounds(out->phase_bounds);
    for (unsigned c = 0; c < LATENCY_CORES; ++c) out->wake_site[c] = (uintptr_t)wake_worker;
    for (unsigned c = 0; c < LATENCY_CORES; ++c) {
        uint64_t sweeps = atomic_load_explicit(&load[c].sweeps, memory_order_acquire);
        configASSERT(LATENCY_STREAMS(c) ? sweeps >= 2 : sweeps == 0);
        out->traffic[c] = (struct latency_traffic){sweeps, sweeps * LATENCY_BYTES_PER_CORE,
            sweeps * LATENCY_BYTES_PER_CORE, load[c].digest};
    }
    out->magic = LATENCY_RESULT_MAGIC;
    out->frequency = ss_latency_counter_frequency();
    out->elapsed_ticks = (TickType_t)(xTaskGetTickCount() - began);
    out->core_mask = 0xff;
#if defined(configSS_LOCAL_TIMERS) && configSS_LOCAL_TIMERS
    out->timer_irq_core_mask = 0xff; /* CPUs 1-7 arm their own one-shot timers. */
#else
    out->timer_irq_core_mask = 1;
#endif
#ifdef SUNSTONE_LATENCY_MODEL
    out->model = 1;
#endif
#ifdef SUNSTONE_LATENCY_SERVICE_CYCLES
    /* Last in the file, so the production image's assertion lines are unchanged. */
    configASSERT(ss_service_cycles_snapshot(&out->service));
    const uint64_t service_footer[8] = {SS_SERVICE_CYCLES_FOOTER_MAGIC, 1, sizeof(*out),
        offsetof(struct latency_result, service), sizeof(out->service), 0, 0, 0};
    for (unsigned word = 0; word < 8; ++word) out->service_footer[word] = service_footer[word];
#endif
#ifdef SUNSTONE_LATENCY_BAND_SWITCH
    /* After the service section, so the lines above are unchanged. */
    bands.magic = LATENCY_BAND_MAGIC; bands.version = 1; bands.bytes = sizeof(bands);
    bands.gap_cycles = LATENCY_BAND_GAP_CYCLES; bands.margin_cycles = LATENCY_BAND_MARGIN_CYCLES;
    bands.switch_shift = ss_band_switch_shift();
    for (unsigned i = 0; i < LATENCY_BAND_PROBES; ++i)
        bands.background_runs[i] = atomic_load_explicit(&band_background[i].runs, memory_order_relaxed);
    configASSERT(ss_band_pmr_snapshot(bands.pmr_count, bands.pmr_cycles));
    bands.complete = 1;
    out->bands = bands;
    const uint64_t band_footer[8] = {LATENCY_BAND_FOOTER_MAGIC, 1, sizeof(*out),
        offsetof(struct latency_result, bands), sizeof(out->bands), 0, 0, 0};
    for (unsigned word = 0; word < 8; ++word) out->band_footer[word] = band_footer[word];
#endif
#ifdef SUNSTONE_LATENCY_WAKE_SEGMENTS
    configASSERT(ss_wake_seg_snapshot(&out->wake_segments));
    const uint64_t wake_footer[8] = {SS_WAKE_SEG_FOOTER_MAGIC, 1, sizeof(*out),
        offsetof(struct latency_result, wake_segments), sizeof(out->wake_segments), 0, 0, 0};
    for (unsigned word = 0; word < 8; ++word) out->wake_footer[word] = wake_footer[word];
#endif
#ifdef SUNSTONE_LATENCY_NPU
    /* Last, after every other section. */
    npu_report.magic = LATENCY_NPU_MAGIC; npu_report.version = LATENCY_NPU_VERSION; npu_report.bytes = sizeof(npu_report);
    npu_report.subphase_wakes = LATENCY_NPU_SUBPHASE_WAKES; npu_report.on_mask = LATENCY_NPU_ON_MASK;
    npu_report.in_flight = LATENCY_NPU_IN_FLIGHT; npu_report.alone_ms = LATENCY_NPU_ALONE_MS;
    npu_report.warm_jobs = LATENCY_NPU_WARM_JOBS; npu_report.core = LATENCY_NPU_CORE;
#ifdef SUNSTONE_LATENCY_MODEL
    npu_report.model = 1;
#endif
    latency_npu_setup(&npu_report);
    npu_report.complete = 1;
    out->npu = npu_report;
    const uint64_t npu_footer[8] = {LATENCY_NPU_FOOTER_MAGIC, LATENCY_NPU_VERSION, sizeof(*out),
        offsetof(struct latency_result, npu), sizeof(out->npu), 0, 0, 0};
    for (unsigned word = 0; word < 8; ++word) out->npu_footer[word] = npu_footer[word];
#endif
#ifdef SUNSTONE_LATENCY_NC
    /* Last, after every other section. */
    struct latency_nc_report nc;
    latency_nc_setup(&nc);
    out->nc = nc;
    const uint64_t nc_footer[8] = {LATENCY_NC_FOOTER_MAGIC, LATENCY_NC_VERSION, sizeof(*out),
        offsetof(struct latency_result, nc), sizeof(out->nc), 0, 0, 0};
    for (unsigned word = 0; word < 8; ++word) out->nc_footer[word] = nc_footer[word];
#endif
}
