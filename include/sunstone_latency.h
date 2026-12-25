#ifndef SUNSTONE_LATENCY_H
#define SUNSTONE_LATENCY_H
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Create a task of the OS, not of the application: it carries no application tag, so a stop does not suspend it and its
 * waits use the OS's notification index (include/os_space.h). For the workers that measure the OS's own wake latency
 * (apps/latency). */
void *ss_latency_os_task_create(void (*entry)(void *), const char *name, uint32_t stack_words, void *arg,
                                unsigned long priority, void *stack, void *tcb, unsigned long affinity);

#ifdef SUNSTONE_LATENCY_SYSINFO_TOP
struct latency_top_report;
struct latency_idle_sample;
void ss_latency_top_init(uint64_t period_us);
#ifdef SUNSTONE_ACCOUNT_IRQ_COMPARE
void ss_latency_top_select_irq_writer(uint64_t original);
#endif
int ss_latency_top_enabled(void);
void ss_latency_top_run(void);
void ss_latency_top_stop(void);
void ss_latency_top_snapshot(struct latency_top_report *out);
void ss_latency_cpu0_idle_sample(struct latency_idle_sample *out);
#ifdef SUNSTONE_LATENCY_CLOCK_PARK
#ifdef SUNSTONE_CPU0_ONESHOT
uint64_t ss_latency_cpu0_wfi(uint64_t *ticks);
#endif
void ss_latency_clock_park_snapshot(uint64_t intervals_ticks[3][2]);
#endif
#endif

enum ss_latency_region {
    SS_LAT_IRQ, SS_LAT_MASKED, SS_LAT_LOCK_WAIT0, SS_LAT_LOCK_HOLD0,
    SS_LAT_LOCK_WAIT1, SS_LAT_LOCK_HOLD1, SS_LAT_SCHED_IDLE, SS_LAT_SCHED_BUSY,
    SS_LAT_DMA, SS_LAT_GPU, SS_LAT_NPU, SS_LAT_METRICS
};
enum ss_latency_phase {
    SS_LAT_INIT, SS_LAT_IDLE, SS_LAT_BUSY, SS_LAT_PHASES, SS_LAT_PHASE_NONE
};
/* Nearest-rank quantiles are upper endpoints of logarithmic bins, with sixteen
 * subdivisions per power of two (at most 6.25% width). Zero is exact; the
 * final bin ends at UINT64_MAX. Maximum and its provenance are exact. */
struct ss_latency_distribution {
    uint64_t count, p50_upper, p99_upper, maximum, start, site;
    uint64_t overflow_bin_count; /* Samples whose bin upper endpoint is UINT64_MAX. */
};
struct ss_latency_phase_core {
    struct ss_latency_distribution metric[SS_LAT_METRICS];
};
struct ss_latency_metric {
    uint64_t count, maximum, start, site;
    uint64_t first_over_start, first_over_ticks, first_over_site;
};
struct ss_latency_core {
    struct ss_latency_metric metric[SS_LAT_METRICS];
} __attribute__((aligned(64)));
#define SS_LAT_SITE_KINDS 2U
#define SS_LAT_SITE_SLOTS 3U
/* Longest nonzero masked sections (kind 0) and task-lock holds (kind 1).
 * Sites are return addresses at entry and exit. Tables cover each phase and
 * an aggregate at index SS_LAT_PHASES, including gaps and crossing intervals. */
struct ss_latency_site {
    uint64_t ticks, start, enter_site, exit_site;
};

/* Optional PMU capture (SUNSTONE_LATENCY_PMU, off by default): the counts a core
 * executed inside each of its longest masked spans, parallel to ss_latency_site
 * entries of kind 0. Differences are modulo 2^32. An event the core does not
 * implement counts zero; ss_latency_pmu_supported tells which are implemented. */
struct ss_latency_site_pmu {
    uint32_t instructions, cycles, stall_backend, mem_access, bus_access, l1d_refills;
};
/* Rows of the exported tail: the busy phase and the aggregate. */
#define SS_LAT_PMU_ROWS 2U

/* Optional sweep of every masked-span pair (SUNSTONE_LATENCY_SWEEP). */
#define SS_LAT_SWEEP_ENTRIES 64u
#define SS_LAT_SWEEP_BINS 22u
struct ss_latency_sweep {
    uintptr_t open, close;
    uint64_t count;
    uint32_t core, max_us, bins[SS_LAT_SWEEP_BINS];
    uint32_t wait_in_max_us, max_wait_us; /* lock wait inside the longest span; longest lock wait in any span */
    uint64_t long_count, long_span_us, long_wait_us; /* spans above 5 us: count, total length, total lock wait */
};
/* reject: not an EL1 task, mask closed, interrupts disabled, core holds the lock, queue shallow, other */
struct ss_latency_prewait { uint64_t count, timed_out, max_us, total_us, reject[6]; uint32_t core; };
#ifdef SUNSTONE_LATENCY_SWEEP
unsigned ss_latency_prewait_read(unsigned core, struct ss_latency_prewait *out);
unsigned ss_latency_sweep_read(unsigned index, struct ss_latency_sweep *out);
unsigned ss_latency_sweep_overflow(unsigned core);
#endif

#ifdef SUNSTONE_LATENCY
static inline uint64_t ss_latency_now(void)
{
    uint64_t value;
    __asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(value) :: "memory");
    return value;
}
extern struct ss_latency_core ss_latency_results[8];
extern uint64_t ss_latency_frequency;
extern const uint64_t ss_latency_budget_us[SS_LAT_METRICS];
/* Initialize once before measurement; each core freezes itself before the
 * coordinator snapshots. A region has one writer per core, including IRQs. */
void ss_latency_init(uint64_t frequency);
uint64_t ss_latency_counter_frequency(void);
void ss_latency_freeze(unsigned core);
/* Diagnostic query for a suspended target's saved-frame acknowledgment.
 * The caller keeps the target suspended and alive through its snapshot. */
bool ss_latency_task_suspended(void *task);
void ss_latency_snapshot(struct ss_latency_core out[8]);
#ifdef SUNSTONE_SCHED_LATENCY_TRACE
/* Optional scheduler diagnostic, read after all eight recorders are frozen.
 * Its versioned layout is defined by kernel/scheduler/latency_trace.h. */
struct ss_sched_trace_report;
void ss_sched_trace_snapshot(struct ss_sched_trace_report *out);
/* Record a busy wake after its running timestamp. A brief API mask captures
 * the current task identity; completed IRQ/switch histories use bounded atomic
 * snapshots with the mask open. Observer cost can affect later work. */
void ss_sched_trace_wake(unsigned core, uint64_t ready, uint64_t running, unsigned busy);
#endif
#ifdef SUNSTONE_SCHED_PMU
/* The diagnostic arms after clock readiness. Each pinned worker acknowledges
 * freeze before the controller copies the versioned report. PMU register
 * access remains inside the kernel's EL1 measurement windows. */
struct ss_sched_pmu_report;
void ss_sched_pmu_arm(void);
int ss_sched_pmu_freeze(unsigned core);
void ss_sched_pmu_snapshot(struct ss_sched_pmu_report *out);
#endif
#ifdef SUNSTONE_LATENCY_CAUSE
/* Diagnostic control uses ordinary memory. Only the current EL1 CPU enables
 * its cycle counter; a task may read that counter after core_ready succeeds. */
void ss_latency_cause_arm(void);
bool ss_latency_cause_core_ready(unsigned core);
uint64_t ss_latency_cause_irq_count(unsigned core);
void ss_latency_cause_bench_request(void);
bool ss_latency_cause_bench_done(void);
void ss_latency_cause_freeze(unsigned core);
bool ss_latency_cause_snapshot(void *out, size_t bytes);
/* These two entry points are called only by the diagnostic's EL1 tick hook. */
void ss_latency_cause_release_begin(unsigned target, unsigned phase);
void ss_latency_cause_release_end(unsigned target);
#endif
/* Snapshot only after every writer has frozen; packed in descending duration. */
void ss_latency_sites_snapshot(struct ss_latency_site out[SS_LAT_PHASES + 1][8][SS_LAT_SITE_KINDS][SS_LAT_SITE_SLOTS]);
#ifdef SUNSTONE_LATENCY_PMU
/* Same order as the kind-0 site table; zero for a span measured before the
 * core's counters were enabled. Enable runs from the IRQ hook at EL1. */
void ss_latency_site_pmu_snapshot(struct ss_latency_site_pmu out[SS_LAT_PMU_ROWS][8][SS_LAT_SITE_SLOTS]);
/* Bit i is set when counter i's event (INST_RETIRED, STALL_BACKEND, MEM_ACCESS,
 * BUS_ACCESS, L1D_CACHE_REFILL) is implemented on that core; zero if the PMU is unavailable. */
uint32_t ss_latency_pmu_supported(unsigned core);
void ss_latency_pmu_enable(void);
#endif
/* Single coordinator; each named phase opens once. Only intervals wholly inside
 * a phase enter its distribution. Crossing intervals and gaps retain their
 * aggregate record. Bounds use a common counter across all cores. */
void ss_latency_phase_set(unsigned phase);
void ss_latency_phase_snapshot(struct ss_latency_phase_core out[SS_LAT_PHASES][8]);
/* Call on this core with recording excluded, or after it has frozen. Counts
 * include recursive acquisitions; wait/hold samples cover outer acquisitions. */
void ss_latency_lock_counts(unsigned core, uint64_t out[2]);
/* Phase counts use the existing acquisition-request timestamp, including recursion. */
void ss_latency_phase_lock_counts(unsigned phase, unsigned core, uint64_t out[2]);
void ss_latency_phase_bounds(uint64_t out[SS_LAT_PHASES][2]);
void ss_latency_record(unsigned core, unsigned region, uint64_t start, uintptr_t site);
void ss_latency_record_at(unsigned core, unsigned region, uint64_t start,
                          uint64_t end, uintptr_t site);
void ss_latency_mask_open(unsigned core, uint64_t start, uintptr_t site);
void ss_latency_mask_close(unsigned core, uintptr_t site);
/* Bracket the lock primitive before calling any recorder. Recursive
 * acquisitions use a single timestamp for phase counts. */
void ss_latency_lock_acquired(unsigned core, unsigned lock, uint64_t start,
                              uint64_t acquired, uintptr_t site);
void ss_latency_lock_releasing(unsigned core, unsigned lock, uintptr_t site);
/* One outstanding masked interrupt source per metric. Coalesced IRQs retain
 * the earliest timestamp until the worker completes its observation pass. */
void ss_latency_event_begin(unsigned region);
void ss_latency_event_end(unsigned region);
uint64_t ss_latency_event_take(unsigned region);
void ss_latency_event_finish(unsigned region, uint64_t start);
void ss_latency_gpu_arm(void);
void ss_latency_gpu_post(unsigned client);
void ss_latency_gpu_received(unsigned client);
/* CPU0's tick, with the compare value its interrupt was due at. */
void ss_latency_tick_hook(uint64_t due);
/* A timer interrupt's sample on its own core: recorded at once, or, on CPUs
 * 1-7 when ss_latency_timer_defer (weak, false by default) names the core,
 * kept until ss_latency_timer_flush on that core. */
bool ss_latency_timer_defer(unsigned core);
void ss_latency_timer_irq(unsigned core, uint64_t due, uint64_t now, uintptr_t site);
void ss_latency_timer_flush(unsigned core);
void ss_latency_task_ready(void *task);
/* The kernel calls this on the owning core when a deadline expires for
 * `task`, before the task becomes ready: `counter` is the counter value at
 * which the deadline came due, the start of its tick for a tick wait. */
void ss_latency_deadline_ready(void *task, uint64_t counter);
/* The counter value at which kernel tick `tick` begins; it needs the time
 * base the platform publishes when it starts the tick. */
uint64_t ss_latency_tick_counter(uint64_t tick);
/* The precise mode's waits (apps/latency/workload.c, SUNSTONE_LATENCY_PRECISE):
 * runtime/deadline.c's sunstone_deadline_register and
 * sunstone_deadline_wait_until, for a task of the diagnostic application. */
int ss_latency_deadline_register(void);
int ss_latency_deadline_wait_until(uint64_t absolute_us);
void ss_latency_current_set(unsigned core, void *task, int idle);
#define SS_LATENCY_RECORD(core, region, start, site) \
    ss_latency_record((core), (region), (start), (uintptr_t)(site))
#define SS_LATENCY_EVENT_BEGIN(region) ss_latency_event_begin(region)
#define SS_LATENCY_EVENT_END(region) ss_latency_event_end(region)
#define SS_LATENCY_EVENT_CLAIM(name, region) uint64_t name = ss_latency_event_take(region)
#define SS_LATENCY_EVENT_FINISH(name, region) ss_latency_event_finish((region), (name))
#define SS_LATENCY_GPU_ARM() ss_latency_gpu_arm()
#define SS_LATENCY_GPU_POST(client) ss_latency_gpu_post(client)
#define SS_LATENCY_GPU_RECEIVED(client) ss_latency_gpu_received(client)
#else
#define SS_LATENCY_RECORD(core, region, start, site) ((void)0)
#define SS_LATENCY_EVENT_BEGIN(region) ((void)0)
#define SS_LATENCY_EVENT_END(region) ((void)0)
#define SS_LATENCY_EVENT_CLAIM(name, region)
#define SS_LATENCY_EVENT_FINISH(name, region) ((void)0)
#define SS_LATENCY_GPU_ARM() ((void)0)
#define SS_LATENCY_GPU_POST(client) ((void)0)
#define SS_LATENCY_GPU_RECEIVED(client) ((void)0)
#endif
#ifdef SUNSTONE_LATENCY_SERVICE_CYCLES
/* Measurement build only (kernel/scheduler/service_cycles.h): the latency
 * workload copies the service cycle report after every CPU has frozen. */
struct ss_service_cycles_report;
bool ss_service_cycles_snapshot(struct ss_service_cycles_report *out);
#endif
#ifdef SUNSTONE_LATENCY_BAND_SWITCH
/* Measurement build only (kernel/scheduler/bands.h): the band mask setting a
 * core applied last (1 on, 0 off), the counter bit that switches it, and the
 * PMR change cost samples the cause bench took (count[2], cycles[2][64]). */
unsigned ss_band_switch_on(unsigned core);
unsigned ss_band_switch_shift(void);
bool ss_band_pmr_snapshot(uint64_t count[2], uint64_t cycles[2][64]);
#endif
#ifdef SUNSTONE_LATENCY_WAKE_SEGMENTS
/* Measurement build only (kernel/scheduler/latency_cause.h): the woken task
 * closes its wake chain with its deadline, release and running times and the band
 * setting at the wake; the workload copies the report after every CPU froze. */
struct ss_wake_seg_report;
void ss_wake_seg_mark(unsigned core);
void ss_wake_seg_running(unsigned core, uint64_t deadline, uint64_t release, uint64_t running, uint64_t index,
                         unsigned setting);
bool ss_wake_seg_snapshot(struct ss_wake_seg_report *out);
#endif
#ifdef __cplusplus
}
#endif
#endif
