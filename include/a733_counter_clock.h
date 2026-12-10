#ifndef SUNSTONE_A733_COUNTER_CLOCK_H
#define SUNSTONE_A733_COUNTER_CLOCK_H
#include <stdatomic.h>
#include <stdint.h>
#define A733_COUNTER_CLOCK_CORES 8u
/* One private platform-lifetime object for ALL clock registry, register-lock and platform now callbacks. Initialize
 * once at EL1 before concurrent use. A read is an ISB, the physical counter, a load that depends on the value read (so
 * that later loads and stores are ordered after the read, as Linux arch_counter_enforce_ordering does) and the
 * conversion of include/a733_counter_time.h. Every core keeps its own history of its largest reading, on its own cache
 * line, which only that core writes: a reading below its core's history faults the object. No line is shared between
 * cores on a read. Readings by different cores need no shared history: the DSU distributes one count to every core
 * (Arm DynamIQ Shared Unit TRM r3p0, section A2.2), and on the board no core read the counter below a reading another
 * core made before a release-acquire handoff, in 2.8 million handoffs over every pair of cores; the smallest margin
 * was 3 ticks (apps/counter-skew, run 1796904871766763029-1e90496b). */
struct a733_counter_clock {
    atomic_uint failed;
    uint32_t frequency, initialized;
    struct { _Alignas(64) _Atomic uint64_t ticks; } history[A733_COUNTER_CLOCK_CORES];
};
/* expected_frequency is the established platform counter rate, not a requested clock change. Refuse a differing
 * CNTFRQ value. */
int a733_counter_clock_init(struct a733_counter_clock *, uint32_t expected_frequency);
/* Absolute microseconds; no origin reset. Output unchanged on failure. A reading below the calling core's history
 * permanently faults this object. All clients then retain their own state. */
int a733_counter_clock_now(void *, uint64_t *);
#endif
