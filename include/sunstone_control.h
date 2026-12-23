/* SPDX-License-Identifier: Apache-2.0 */
/* Per-core interrupt and task histograms for the latency workload. */
#ifndef SUNSTONE_CONTROL_H
#define SUNSTONE_CONTROL_H
#include <stdint.h>
#define SS_CONTROL_CORES 8u
/* path 0: the control interrupt handler; path 1: a task woken by an interrupt at the API floor through the kernel */
struct ss_control_stats {
    uint32_t path;
    uint32_t core, rate_hz;
    uint64_t count, consumed, gaps, dropped, missed;
    uint32_t latency_max_ns, latency_p9999_ns, jitter_max_ns, jitter_p9999_ns;
};
#define SS_CONTROL_BINS 192u /* four counter ticks (167 ns) per bin, 32 us; the last bin takes the rest */
#define SS_CONTROL_BIN_TICKS 4u
enum ss_control_error {
    SS_CONTROL_ERROR_DEADLINE = 1u,
    SS_CONTROL_ERROR_NOTIFICATION = 2u,
    SS_CONTROL_ERROR_NS_RANGE = 4u,
    SS_CONTROL_ERROR_TASK_CREATE = 8u
};
/* Counts and acknowledgments are release-published by their respective writers.
 * Quiescent bits require both the local timer-ISR and requested task-path writer
 * to acknowledge stop. */
struct ss_control_progress {
    uint64_t frequency_hz, count[SS_CONTROL_CORES][2];
    uint32_t requested_mask, armed_mask, quiescent_mask;
    uint32_t errors[SS_CONTROL_CORES];
};
struct ss_control_metric {
    uint64_t count;
    uint32_t maximum_ticks, p9999_upper_ticks;
};
/* Start from a task. Each secondary selects the interrupt (bit 0), the
 * woken task (bit 1) or both. Rates must yield a nonzero timer period.
 * Returns the number started. Stopped cores cannot restart. */
unsigned ulSunstoneControlStartPaths(const unsigned *cores, const unsigned *rate_hz,
                                     const unsigned *paths, unsigned n);
unsigned ulSunstoneControlProgressRead(struct ss_control_progress *out);
unsigned ulSunstoneControlQuiescent(void);
/* Check saved task frames separately from the final histogram writes. */
unsigned ulSunstoneControlTasksSuspended(void);
/* Read after Quiescent returns true. Kinds match Histogram below. */
unsigned ulSunstoneControlMetricRead(unsigned core, unsigned path, unsigned kind,
                                    struct ss_control_metric *out);
/* The latency (kind 0) or jitter (kind 1) histogram of a path, SS_CONTROL_BINS counts with width SS_CONTROL_BIN_TICKS. The task
 * path also has kind 2, the handler's entry delay after the deadline, and kind 3, the task start after the handler.
 * Histogram and the legacy statistics/context getters require caller synchronization
 * with their writers; stop plus Quiescent provides that synchronization. */
const uint32_t *ulSunstoneControlHistogram(unsigned core, unsigned path, unsigned kind);
/* Request stop and wake each owner/task. The caller polls Quiescent; this
 * function does not wait. Owned stale timer interrupts remain handled. */
void vSunstoneControlStop(void);
struct ss_control_worst { uint32_t latency_ns, pmr; uint64_t elr, spsr, rpr, task, nesting, when_us; };
/* The rank-th largest control-path latency of a core with the interrupted context (see runtime/control_irq.c). */
unsigned ulSunstoneControlWorst(unsigned core, unsigned rank, struct ss_control_worst *out);
/* The rank-th largest task-path handler entry delay of a core with the interrupted context. */
unsigned ulSunstoneTaskEntryWorst(unsigned core, unsigned rank, struct ss_control_worst *out);
/* Refills of the woken task's wake, by gap class (see runtime/control_irq.c): field 0 wakes, 1 L1D refills, 2 L2D refills. */
uint64_t ulSunstoneTaskRefills(unsigned core, unsigned klass, unsigned field);
/* Owner-work drains of a CPU: which 0 from interrupt exit, 1 skipped at exit by the mask guard, 2 from the tick, 3 service passes run. */
uint64_t ulSunstoneOwnerCounters(unsigned cpu, unsigned which);
unsigned ulSunstoneControlWfi(unsigned core, uint64_t *count, uint64_t *max_ticks, uint64_t *over5, const uint32_t **bins);
unsigned long ulSunstoneIdleWaiting(unsigned core);
unsigned long ulSunstoneIdlePulls(void);
unsigned ulSunstoneControlStatsRead(unsigned core, unsigned path, struct ss_control_stats *out);
#endif
