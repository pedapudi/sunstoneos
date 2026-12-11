/* The OS's UTC clock: the system counter plus an offset that one writer, the network task's time client
 * (network/sntp.c), steps and slews (docs/designs/wall-clock.md).
 *
 * UTC at counter time t (nanoseconds) is
 *     base_utc + (t - base) * (1 + frequency) + slew * (min(t, slew_end) - base) / (slew_end - base),
 * so a slew of `slew` nanoseconds runs linearly from base to slew_end and then stops. The writer publishes the line under
 * a sequence count: readers on any core and at EL0 retry while it is odd or when it changed during their read. Before
 * the first update base, base_utc and frequency are zero, so UTC equals the counter time: the epoch plus uptime. */
#ifndef SUNSTONE_WALLCLOCK_H
#define SUNSTONE_WALLCLOCK_H
#include <stdint.h>
#include "sunstone_time.h"

/* The most a slew and the frequency correction together change the clock's rate (RFC 5905 PPM, 500 ppm), and the rate at
 * which the error bound grows between updates: an oscillator further off than the discipline can correct cannot be kept
 * synchronized at all, so this bounds any counter the clock follows. */
#define WALLCLOCK_MAX_PPB 500000
/* RFC 5905 MAXDISP: an error bound this large means the clock is no longer synchronized. */
#define WALLCLOCK_MAX_ERROR_NS UINT64_C(16000000000)

/* The counter in nanoseconds since it started: CLOCK_MONOTONIC. */
uint64_t wallclock_monotonic_ns(void);
/* UTC in nanoseconds since 1970 at counter time t, by the published line. */
int64_t wallclock_utc_ns(uint64_t t);
/* The status at counter time t (sunstone_time.h). */
void wallclock_status_at(uint64_t t, struct ss_time_status *status);

/* One update by the writer. A sample that the clock does not follow (adjust 0) changes only the status. */
struct wallclock_update {
    unsigned adjust;            /* 1: apply step, slew and frequency, and take the error terms */
    int64_t step_ns;            /* added to the clock now; nonzero counts a step */
    int64_t slew_ns;            /* slewed out from now on, in place of any slew still running */
    int64_t frequency_ppb;      /* the new rate correction, within WALLCLOCK_MAX_PPB */
    uint64_t est_error_ns;      /* est_error_ns and max_error_ns of the status at this update, before the slew */
    uint64_t max_error_ns;
    int64_t last_offset_ns;     /* the sample's offset and delay, for the status */
    uint64_t last_delay_ns;
    uint32_t source, stratum;
};
void wallclock_update(const struct wallclock_update *u);
/* The status's source after the server list changed, without a sample. */
void wallclock_source(uint32_t source);
/* How much the running slew moves the clock between counter times a and b (nanoseconds, signed). */
int64_t wallclock_slewed(uint64_t a, uint64_t b);

/* Called after every update, from the writer's context, to wake the tasks in ss_time_wait. Weak: an image without
 * application waits (and the host checks) has none. */
void os_time_changed(void) __attribute__((weak));
#endif
