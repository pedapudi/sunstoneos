/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_A733_RT_PARTITION_H
#define SUNSTONE_A733_RT_PARTITION_H
/* Real-time core reservation and DSU L3 cache partitioning for the A733.
 *
 * All L3 partition geometry and register encodings come from the Arm DynamIQ
 * Shared Unit Technical Reference Manual r3p0 (100453_0300_00_en, cached at
 * ~/.cache/sunstoneos/sources/dsu/dsu-trm.pdf, SHA-256
 * 71d02b94b0f57300aabd37390ecf7e3ae194e72141fb829599b1ac8a50431622; matching
 * r4p1 100453_0401):
 *   - Section A5.3 (L3 cache partitioning, page A5-66): partitioning assigns
 *     groups of 4 cache ways to 3-bit partition scheme IDs (0..7).
 *   - Section B1.7 (CLUSTERCFR_EL1, S3_0_C15_C3_0): bit [4] indicates L3 cache
 *     presence.
 *   - Section B1.12 (CLUSTERPARTCR_EL1, S3_0_C15_C4_3, pages B1-132..B1-134):
 *     bit (4 * id + g) marks way group g (0..3) private to scheme ID id.
 *     Scheme 0 must retain at least one private way group because bulk cores,
 *     ACP requests (CLUSTERACPSID_EL1 = 0, section B1.4) and cache stashes
 *     (CLUSTERSTASHSID_EL1 = 0, section B1.17) allocate under scheme 0; leaving
 *     a used scheme with zero private and zero shared ways is a programming
 *     error that falls back to way group 0.
 *   - Section B1.15 (CLUSTERPWRSTAT_EL1, S3_0_C15_C3_7): bits [7:4] report
 *     which of the four L3 cache portions are powered (0b1111 = all 16 ways).
 *   - Section B1.18 (CLUSTERTHREADSID_EL1, S3_0_C15_C4_0): per-core 3-bit
 *     scheme ID in bits [2:0], reset value 0.
 *
 * A733 L3 geometry (platform/a733/cpu_topology.c, CCSIDR 0x707fe07a):
 *   1 MiB unified 16-way set-associative L3, 64-byte cache lines, 1024 sets,
 *   giving 4 way groups of 4 ways (256 KiB each).
 *
 * Way-group split derivation (no chosen constant):
 *   The OS wake-path working set is derived from the measured QEMU line trace
 *   budget (checks/wake-footprint-budget.json) after moving the per-CPU port
 *   state into xPortCoreStates: at most 97 shared physical instruction lines
 *   and 65 production data lines per quiet core (64 bytes each). Adding the
 *   application's optional working_set_bytes and rounding up to whole 256 KiB
 *   DSU way groups gives the number of reserved groups for scheme 1 (quiet),
 *   subject to 1 <= rt_groups <= 3 so scheme 0 keeps at least one group. */
#include <stdint.h>
#if !defined(configNUMBER_OF_CORES) || configNUMBER_OF_CORES >= 8
#include "a733_smp_placement.h"
#define A733_RT_A55_MASK        A733_SMP_A55_MASK
#define A733_RT_SERVICE_CORE    A733_SMP_SERVICE_CORE
#define A733_RT_SERVICE_MASK    A733_SMP_SERVICE_MASK
#define A733_RT_DEDICATED_MASK  A733_SMP_DEDICATED_MASK
#define A733_RT_APP_MASK        A733_SMP_APPLICATION_MASK
#else
#ifndef A733_SMP_SERVICE_CORE
#define A733_SMP_SERVICE_CORE   0u
#endif
#define A733_RT_A55_MASK        0x3Fu
#define A733_RT_SERVICE_CORE    A733_SMP_SERVICE_CORE
#define A733_RT_SERVICE_MASK    (1u << A733_RT_SERVICE_CORE)
#define A733_RT_DEDICATED_MASK  0u
#define A733_RT_APP_MASK        (A733_RT_A55_MASK & ~A733_RT_SERVICE_MASK)
#endif
#include "sunstone_rt.h"

#define A733_DSU_CORES                 8u
#define A733_DSU_L3_BYTES              UINT32_C(1048576)
#define A733_DSU_L3_WAYS               16u
#define A733_DSU_L3_WAYS_PER_GROUP     4u
#define A733_DSU_L3_WAY_GROUPS         (A733_DSU_L3_WAYS / A733_DSU_L3_WAYS_PER_GROUP)
#define A733_DSU_L3_GROUP_BYTES        (A733_DSU_L3_BYTES / A733_DSU_L3_WAY_GROUPS)
#define A733_DSU_L3_LINE_BYTES         64u

#define A733_DSU_SCHEME_BULK           0u
#define A733_DSU_SCHEME_RT             1u
#define A733_DSU_CFR_L3_PRESENT        (UINT64_C(1) << 4)
#define A733_DSU_PWRSTAT_PORTIONS_MASK UINT64_C(0xf0)
#define A733_DSU_PWRSTAT_ALL_PORTIONS  UINT64_C(0xf0)

/* Measured worst-case wake-path cache-line footprint (checks/wake-footprint-budget.json):
 * cross_core SGI wake = 97 physical instruction lines, 65 production data lines. */
#define A733_WAKE_CODE_LINES           97u
#define A733_WAKE_DATA_LINES_PER_CORE  65u

enum a733_rt_plan_status {
    A733_RT_PLAN_OK = 0,
    A733_RT_PLAN_ERR_BAD_MASK,
    A733_RT_PLAN_ERR_SERVICE_CORE,
    A733_RT_PLAN_ERR_DEDICATED_CORE,
    A733_RT_PLAN_ERR_NO_BULK_A55,
    A733_RT_PLAN_ERR_L3_OVERFLOW,
};

struct a733_rt_plan {
    uint8_t active;
    uint8_t rt_groups;
    uint8_t rt_ways;
    uint8_t bulk_ways;
    uint32_t rt_mask;
    uint32_t quiet_mask;
    uint32_t effective_service_mask;
    uint32_t effective_app_mask;
    uint32_t bulk_mask;
    uint64_t wake_footprint_bytes;
    uint64_t working_set_bytes;
    uint64_t clusterpartcr;
    uint8_t threadsid[A733_DSU_CORES];
};

static inline unsigned a733_rt_popcount(uint32_t mask)
{
    unsigned count = 0;
    while (mask) {
        count += mask & 1u;
        mask >>= 1;
    }
    return count;
}

static inline enum a733_rt_plan_status a733_rt_plan_compute(
    const struct ss_rt_cores *decl,
    uint32_t service_mask,
    uint32_t dedicated_mask,
    uint32_t app_mask,
    struct a733_rt_plan *out)
{
    if (!out) return A733_RT_PLAN_ERR_BAD_MASK;
    *out = (struct a733_rt_plan){
        .active = 0,
        .rt_groups = 0,
        .rt_ways = 0,
        .bulk_ways = A733_DSU_L3_WAYS,
        .effective_service_mask = service_mask,
        .effective_app_mask = app_mask,
        .bulk_mask = 0xffu & ~service_mask & ~dedicated_mask,
    };
    if (!decl || (!decl->mask && !decl->working_set_bytes))
        return A733_RT_PLAN_OK;
    if (!decl->mask || (decl->mask & ~0xffu))
        return A733_RT_PLAN_ERR_BAD_MASK;
    if (decl->mask & (1u << A733_RT_SERVICE_CORE))
        return A733_RT_PLAN_ERR_SERVICE_CORE;
    if (decl->mask & dedicated_mask)
        return A733_RT_PLAN_ERR_DEDICATED_CORE;
    const uint32_t eff_app = app_mask & ~decl->mask;
    if (!eff_app)
        return A733_RT_PLAN_ERR_NO_BULK_A55;
    const uint32_t eff_service = service_mask & ~decl->mask;
    if (!(eff_service & (1u << A733_RT_SERVICE_CORE)))
        return A733_RT_PLAN_ERR_SERVICE_CORE;
    const uint32_t bulk = 0xffu & ~eff_service & ~dedicated_mask & ~decl->mask;
    if (!bulk)
        return A733_RT_PLAN_ERR_NO_BULK_A55;
    const uint32_t quiet = decl->mask | eff_service;
    const unsigned quiet_count = a733_rt_popcount(quiet);
    const uint64_t wake_bytes =
        ((uint64_t)A733_WAKE_CODE_LINES + (uint64_t)quiet_count * A733_WAKE_DATA_LINES_PER_CORE) *
        A733_DSU_L3_LINE_BYTES;
    const uint64_t extra_bytes = decl->working_set_bytes;
    if (extra_bytes > UINT64_MAX - wake_bytes)
        return A733_RT_PLAN_ERR_L3_OVERFLOW;
    const uint64_t total_bytes = wake_bytes + extra_bytes;
    const uint64_t groups = (total_bytes + A733_DSU_L3_GROUP_BYTES - 1u) / A733_DSU_L3_GROUP_BYTES;
    if (groups < 1u || groups >= A733_DSU_L3_WAY_GROUPS)
        return A733_RT_PLAN_ERR_L3_OVERFLOW;

    /* DSU TRM B1.12: bit (4 * scheme + g) assigns way group g as private to scheme.
     * Scheme 1 (quiet/RT) takes groups 0 .. groups-1; scheme 0 (bulk/ACP/stash)
     * takes groups .. A733_DSU_L3_WAY_GROUPS-1. No way group is left shared. */
    const uint64_t rt_group_bits = (UINT64_C(1) << groups) - 1u;
    const uint64_t all_group_bits = (UINT64_C(1) << A733_DSU_L3_WAY_GROUPS) - 1u;
    const uint64_t bulk_group_bits = all_group_bits & ~rt_group_bits;
    const uint64_t partcr =
        (rt_group_bits << (4u * A733_DSU_SCHEME_RT)) |
        (bulk_group_bits << (4u * A733_DSU_SCHEME_BULK));

    out->active = 1;
    out->rt_groups = (uint8_t)groups;
    out->rt_ways = (uint8_t)(groups * A733_DSU_L3_WAYS_PER_GROUP);
    out->bulk_ways = (uint8_t)(A733_DSU_L3_WAYS - out->rt_ways);
    out->rt_mask = decl->mask;
    out->quiet_mask = quiet;
    out->effective_service_mask = eff_service;
    out->effective_app_mask = eff_app;
    out->bulk_mask = bulk;
    out->wake_footprint_bytes = wake_bytes;
    out->working_set_bytes = extra_bytes;
    out->clusterpartcr = partcr;
    for (unsigned c = 0; c < A733_DSU_CORES; ++c)
        out->threadsid[c] = ((quiet >> c) & 1u) ? A733_DSU_SCHEME_RT : A733_DSU_SCHEME_BULK;
    return A733_RT_PLAN_OK;
}

/* Optional linked application declaration (NULL when an image does not define ss_rt_cores). */
#ifdef __cplusplus
extern "C" {
#endif
extern const struct ss_rt_cores ss_rt_cores __attribute__((weak));
#ifdef __cplusplus
}
#endif

static inline enum a733_rt_plan_status a733_rt_plan_image(struct a733_rt_plan *out)
{
    return a733_rt_plan_compute(&ss_rt_cores, A733_RT_SERVICE_MASK,
                                A733_RT_DEDICATED_MASK, A733_RT_APP_MASK, out);
}

/* Effective declared RT mask, OS service mask and default A55 application mask,
 * excluding any valid declared RT cores. Non-declared images return 0 for the
 * RT mask and the build macros unchanged for service/application masks. */
static inline uint32_t a733_rt_effective_rt_mask(void)
{
    struct a733_rt_plan plan;
    if (a733_rt_plan_image(&plan) == A733_RT_PLAN_OK && plan.active)
        return plan.rt_mask;
    return 0u;
}

static inline uint32_t a733_rt_effective_service_mask(void)
{
    struct a733_rt_plan plan;
    if (a733_rt_plan_image(&plan) == A733_RT_PLAN_OK && plan.active)
        return plan.effective_service_mask;
    return A733_RT_SERVICE_MASK;
}

static inline uint32_t a733_rt_effective_app_mask(void)
{
    struct a733_rt_plan plan;
    if (a733_rt_plan_image(&plan) == A733_RT_PLAN_OK && plan.active)
        return plan.effective_app_mask;
    return A733_RT_APP_MASK;
}

static inline uint32_t a733_rt_effective_bulk_mask(void)
{
    struct a733_rt_plan plan;
    if (a733_rt_plan_image(&plan) == A733_RT_PLAN_OK && plan.active)
        return plan.bulk_mask;
    return 0xffu & ~A733_RT_SERVICE_MASK & ~A733_RT_DEDICATED_MASK;
}

/* Background driver affinity: keeps preferred_core unless that core is
 * declared RT, in which case it selects the highest non-RT A55 core. */
static inline uint32_t a733_rt_driver_affinity(unsigned preferred_core)
{
    struct a733_rt_plan plan;
    if (a733_rt_plan_image(&plan) != A733_RT_PLAN_OK || !plan.active ||
        !((plan.rt_mask >> preferred_core) & 1u))
        return 1u << preferred_core;
    uint32_t pool = plan.effective_app_mask ? plan.effective_app_mask : plan.effective_service_mask;
    return 1u << (31u - (unsigned)__builtin_clz(pool));
}

/* Measured board busy-phase wake latency bounds per core class at top OPP
 * (CPU-L 1794 MHz, CPU-B 2002 MHz, DSU 1274 MHz, 128 busy wakes per core).
 * A zero value means that figure has not been measured on the board and is
 * reported as unavailable by the system-information registry. */
enum a733_rt_core_class {
    A733_RT_CLASS_QUIET_A55 = 0,
    A733_RT_CLASS_QUIET_A76,
    A733_RT_CLASS_STREAMING_A55,
    A733_RT_CLASS_STREAMING_A76,
    A733_RT_CLASS_SERVICE,
    A733_RT_CLASS_COUNT
};

struct a733_rt_class_bound {
    const char *name;
    uint32_t cores;
    uint8_t l3_partitioned;
    uint8_t l3_scheme;
    uint8_t l3_ways;
    uint64_t wake_mean_ns;     /* 0: unmeasured / unavailable */
    uint64_t wake_max_ns;      /* 0: unmeasured / unavailable */
    uint64_t wake_lines;       /* measured wake-path cache-line footprint (I + D) */
    const char *conditions;
};

static inline void a733_rt_class_bounds(const struct a733_rt_plan *plan,
                                        struct a733_rt_class_bound out[A733_RT_CLASS_COUNT])
{
    const uint64_t lines = A733_WAKE_CODE_LINES + A733_WAKE_DATA_LINES_PER_CORE;
    const uint8_t part = plan && plan->active ? 1u : 0u;
    const uint8_t rt_ways = part ? plan->rt_ways : A733_DSU_L3_WAYS;
    const uint8_t bulk_ways = part ? plan->bulk_ways : A733_DSU_L3_WAYS;
    const uint32_t rt_mask = part ? plan->rt_mask : 0u;
    const uint32_t bulk_a55 = part ? (plan->bulk_mask & A733_RT_A55_MASK) : A733_RT_APP_MASK;
    const uint32_t bulk_a76 = part ? (plan->bulk_mask & 0xc0u) : 0xc0u;
    const uint32_t svc_mask = part ? plan->effective_service_mask : A733_RT_SERVICE_MASK;
    /* Busy-phase ready-to-running wake latency on the A733 at the top CPU points, 128 wakes per core, 1 MiB memory
     * streams on the bulk cores (docs/designs/scheduler-realtime.md, "Board measurement"). Declared: largest mean and
     * largest max of three runs with cores 1, 6 and 7 declared. Undeclared: one run with streams on every core, so every
     * core may share its time with bulk work. */
    const char *cond_part = "top opp, 128 wakes/core, streams on bulk cores, max of 3 runs";
    const char *cond_base = "top opp, 128 wakes/core, streams on all cores, 1 run";

    out[A733_RT_CLASS_QUIET_A55] = (struct a733_rt_class_bound){
        .name = "quiet-a55",
        .cores = rt_mask & A733_RT_A55_MASK,
        .l3_partitioned = part,
        .l3_scheme = (uint8_t)(part ? A733_DSU_SCHEME_RT : A733_DSU_SCHEME_BULK),
        .l3_ways = rt_ways,
        .wake_mean_ns = part ? 4900u : 0u,
        .wake_max_ns = part ? 7200u : 0u,
        .wake_lines = lines,
        .conditions = part ? cond_part : cond_base,
    };
    out[A733_RT_CLASS_QUIET_A76] = (struct a733_rt_class_bound){
        .name = "quiet-a76",
        .cores = rt_mask & 0xc0u,
        .l3_partitioned = part,
        .l3_scheme = (uint8_t)(part ? A733_DSU_SCHEME_RT : A733_DSU_SCHEME_BULK),
        .l3_ways = rt_ways,
        .wake_mean_ns = part ? 3800u : 0u,
        .wake_max_ns = part ? 6400u : 0u,
        .wake_lines = lines,
        .conditions = part ? cond_part : cond_base,
    };
    out[A733_RT_CLASS_STREAMING_A55] = (struct a733_rt_class_bound){
        .name = "streaming-a55",
        .cores = bulk_a55,
        .l3_partitioned = part,
        .l3_scheme = (uint8_t)A733_DSU_SCHEME_BULK,
        .l3_ways = bulk_ways,
        .wake_mean_ns = part ? 19400u : 30000u,
        .wake_max_ns = part ? 24500u : 37000u,
        .wake_lines = lines,
        .conditions = part ? cond_part : cond_base,
    };
    out[A733_RT_CLASS_STREAMING_A76] = (struct a733_rt_class_bound){
        .name = "streaming-a76",
        .cores = bulk_a76,
        .l3_partitioned = part,
        .l3_scheme = (uint8_t)A733_DSU_SCHEME_BULK,
        .l3_ways = bulk_ways,
        .wake_mean_ns = part ? 0u : 17000u,
        .wake_max_ns = part ? 0u : 21200u,
        .wake_lines = lines,
        .conditions = part ? cond_part : cond_base,
    };
    out[A733_RT_CLASS_SERVICE] = (struct a733_rt_class_bound){
        .name = "service",
        .cores = svc_mask,
        .l3_partitioned = part,
        .l3_scheme = (uint8_t)(part ? A733_DSU_SCHEME_RT : A733_DSU_SCHEME_BULK),
        .l3_ways = rt_ways,
        .wake_mean_ns = part ? 10300u : 137000u,
        .wake_max_ns = part ? 20600u : 244800u,
        .wake_lines = lines,
        .conditions = part ? cond_part : cond_base,
    };
}
#endif
