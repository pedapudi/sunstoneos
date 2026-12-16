#ifndef SUNSTONE_A733_COUNTER_CLOCK_H
#define SUNSTONE_A733_COUNTER_CLOCK_H
#include <stdint.h>
/* One private platform-lifetime object for ALL clock registry, register-lock and platform now callbacks. Initialize
 * once at EL1 before concurrent use. A read is an ISB, the physical counter, a load that depends on the value read (so
 * that later loads and stores are ordered after the read, as Linux arch_counter_enforce_ordering does) and the
 * conversion of include/a733_counter_time.h. It shares no state between callers and keeps none: the counter only rises
 * (Arm ARM DDI 0487, the system counter), and the DSU distributes one count to every core (Arm DynamIQ Shared Unit TRM
 * r3p0, section A2.2). On the board no core read the counter below a reading another core made before a
 * release-acquire handoff, in 2.8 million handoffs over every pair of cores; the smallest margin was 3 ticks
 * (apps/counter-skew, run 1796904871766763029-1e90496b). */
struct a733_counter_clock { uint32_t frequency, initialized; };
/* expected_frequency is the established platform counter rate, not a requested clock change. Refuse a differing
 * CNTFRQ value. */
int a733_counter_clock_init(struct a733_counter_clock *, uint32_t expected_frequency);
/* Absolute microseconds; no origin reset. 0, with the output unchanged, only before the initialization. */
int a733_counter_clock_now(void *, uint64_t *);
#endif
