/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef THERMAL_PERF_RESULT_H
#define THERMAL_PERF_RESULT_H
#include <stdint.h>

#define THERMAL_PERF_MAGIC "THRMPF01"
#define HEAT_WORKERS 6
#define HEAT_MASK 0xbeu /* CPUs 1 through 5 and 7; 0 owns services and 6 runs the observer. */
/* The heat's length, microseconds as a little-endian 64-bit word: how long the run may heat without a passive
 * crossing before it reports a soak (host.py heat-input). */
#define THERMAL_PERF_INPUT "/input/heat-us"
/* After the heat: 20 s for natural cooling through the 2 C hysteresis and the restore to top (the slowest recorded
 * cooling, -0.34 C/s, crosses 2 C in about 6 s), then 2 s to join the workers and report. */
#define COOL_US 20000000u
#define JOIN_US 2000000u

enum thermal_step { TOP_BEFORE, PASSIVE, MIDDLE, CLEARED, TOP_AFTER, STEP_COUNT };
/* SOAKED: the heat ran for its whole length without a passive crossing; the clocks stayed at top. NO_BUDGET (the OS
 * stopped the application) is no longer produced, since the OS's stop parks the application where it stands; its number
 * stays so that SOAKED and the decoder (host.py REASONS) keep theirs. */
enum trial_status { COMPLETE, CLOCK_LINE, UNAVAILABLE, START_TIMEOUT, HEAT_TIMEOUT,
                    COOL_TIMEOUT, JOIN_TIMEOUT, WORK_ERROR, NO_BUDGET, SOAKED };

struct observed_point { uint32_t little_mhz, big_mhz, little_mv, big_mv, transitions, dsu_mhz; };
struct trial_sample {
    uint64_t us;
    uint32_t sequence, level, seen, passive, stale, cause;
    int32_t temperature[5];
    struct observed_point point;
    uint32_t reserved;
};
struct thermal_trial {
    char magic[8];
    uint32_t status, recorded, workers, joined;
    uint64_t iterations[HEAT_WORKERS];
    struct trial_sample steps[STEP_COUNT], last;
};
_Static_assert(sizeof(struct trial_sample) == 80, "host sample layout");
_Static_assert(sizeof(struct thermal_trial) == 552, "host result layout");
#endif
