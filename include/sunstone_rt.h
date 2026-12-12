#ifndef SUNSTONE_RT_H
#define SUNSTONE_RT_H
/* Declared real-time cores and DSU L3 cache partitioning
 * (docs/application-guide.md, docs/designs/scheduler-realtime.md).
 *
 * An application that runs latency-critical tasks beside bulk memory traffic
 * or OS services defines ss_rt_cores in its image:
 *
 *     const struct ss_rt_cores ss_rt_cores = {
 *         .mask = SS_CORE(1) | SS_CORE(6) | SS_CORE(7),
 *     };
 *
 * mask selects the application's real-time cores using SS_CORE(n) (cores 1..7;
 * core 0 is the service core and cannot be declared as an application real-time
 * core). working_set_bytes is optional: 0 reserves L3 capacity for the OS
 * wake-path working set alone, while a nonzero value adds the application's
 * L3-resident real-time working set when computing the reserved 4-way DSU L3
 * way groups (Arm DSU TRM 100453_0300_00_en, sections A5.3 and B1.12).
 *
 * When ss_rt_cores is declared with a nonzero mask, the OS:
 *   - reserves private DSU L3 way groups for the quiet scheme (the declared
 *     real-time cores plus the service core) at EL3 boot and clears the
 *     partition on every exit;
 *   - keeps default application tasks, movable OS services and background
 *     drivers off the declared real-time cores;
 *   - reports the active reservation and measured per-core-class latency
 *     bounds through the system-information registry (rt/partition and
 *     rt/class/<class>).
 *
 * Images that do not define ss_rt_cores leave the DSU L3 unpartitioned and
 * keep all default placement masks unchanged. */
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ss_rt_cores {
    uint32_t mask;              /* bitmask of declared real-time cores (subset of cores 1..7) */
    uint32_t working_set_bytes; /* optional RT L3 working set beyond the OS wake path (0: wake path only) */
};
extern const struct ss_rt_cores ss_rt_cores;

/* Admitted real-time core mask (0 when no real-time cores are declared). */
uint32_t ss_rt_core_mask(void);

/* Bulk / non-real-time application core mask: every core outside the service
 * mask, dedicated OS cores and declared real-time cores. Applications should
 * pin memory-streaming and bulk workers to this mask (or its A55/A76 subsets)
 * so bulk traffic stays off quiet real-time cores. */
uint32_t ss_bulk_core_mask(void);

#ifdef __cplusplus
}
#endif
#endif
