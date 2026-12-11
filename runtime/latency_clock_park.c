/* SPDX-License-Identifier: Apache-2.0 */
#include "sunstone_latency_clock_park.h"
#include "a733_counter_time.h"

/* The clock owner writes each interval once. The application reads it after
 * the workload, possibly on another CPU. */
static struct {
    _Atomic uint64_t begin_us;
    _Atomic uint64_t end_us;
} park[A733_CPU_DOMAINS];

enum a733_cpu_clock_status __real_a733_cpu_clock_burst(struct a733_cpu_clock *, uint64_t);
enum a733_cpu_clock_status __wrap_a733_cpu_clock_burst(struct a733_cpu_clock *, uint64_t);
enum a733_cpu_clock_status __wrap_a733_cpu_clock_burst(struct a733_cpu_clock *clock, uint64_t budget_us)
{
    const uint64_t previous_park = clock ? clock->park_at : 0;
    const enum a733_cpu_clock_status status = __real_a733_cpu_clock_burst(clock, budget_us);
    if (!clock || status == A733_CPU_CLOCK_INVALID || clock->failed ||
        clock->cluster >= A733_CPU_DOMAINS || !clock->park_at)
        return status;

    const unsigned domain = clock->cluster;
    if (atomic_load_explicit(&park[domain].end_us, memory_order_relaxed)) return status;
    const uint64_t begin = atomic_load_explicit(&park[domain].begin_us, memory_order_relaxed);
    if (!begin && clock->park_at != previous_park)
        atomic_store_explicit(&park[domain].begin_us, clock->park_at, memory_order_relaxed);
    else if (begin != clock->park_at)
        return status;

    /* park_at is sampled before the oscillator write. After PLL selection
     * the driver waits for settling before this burst ends. Its last clock
     * sample therefore provides an upper bound on the park. */
    if (!a733_cpu_clock_parked(clock))
        atomic_store_explicit(&park[domain].end_us, clock->last_now, memory_order_release);
    return status;
}

void ss_latency_clock_park_snapshot(uint64_t intervals_ticks[A733_CPU_DOMAINS][2])
{
    for (unsigned domain = 0; domain < A733_CPU_DOMAINS; ++domain) {
        const uint64_t end = atomic_load_explicit(&park[domain].end_us, memory_order_acquire);
        const uint64_t begin = atomic_load_explicit(&park[domain].begin_us, memory_order_relaxed);
        intervals_ticks[domain][0] = end ? a733_counter_time_ticks(begin) : 0;
        /* The clock owner rounds counter samples down to microseconds. */
        intervals_ticks[domain][1] = end ? a733_counter_time_ticks(end + 1) : 0;
    }
}
