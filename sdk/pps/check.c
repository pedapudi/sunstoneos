#include "pps.h"
#include <assert.h>
#include <stdio.h>

int main(void)
{
    struct ss_pps p = {0};
    struct ss_pps_time t = {0};
    struct ss_gpio_tally pulse = {0};
    assert(ss_pps_update(&p, &pulse, 7, 2) == SS_PPS_REJECTED);
    pulse = (struct ss_gpio_tally){1, 100, 0};
    assert(ss_pps_update(&p, &pulse, 7, 2) == SS_PPS_FIRST);
    assert(!ss_pps_at(&p, 100, 100, 0, 0, &t));
    pulse = (struct ss_gpio_tally){2, 24000102, 0};
    assert(ss_pps_update(&p, &pulse, 8, 2) == SS_PPS_PAIR);
    assert(ss_pps_update(&p, &pulse, 8, 2) == SS_PPS_REJECTED);
    assert(ss_pps_at(&p, 12000101, 24000112, 10, 35, &t));
    assert(t.second == 7 && t.nanosecond == 500000000 && t.age_ticks == 10 && t.uncertainty_ns == 35);
    assert(!ss_pps_at(&p, 12000101, 24000113, 10, 35, &t)); /* Stale. */
    assert(!ss_pps_at(&p, 12000101, 24000101, 10, 35, &t)); /* Future edge. */
    assert(!ss_pps_at(&p, 99, 24000112, 10, 35, &t));
    assert(!ss_pps_at(&p, 24000103, 24000112, 10, 35, &t));
    assert(t.second == 7 && t.nanosecond == 500000000);
    assert(ss_pps_at(&p, 24000102, 24000102, 0, 35, &t) && t.second == 8 && !t.nanosecond);
    pulse = (struct ss_gpio_tally){4, 72000102, 0};
    assert(ss_pps_update(&p, &pulse, 10, 2) == SS_PPS_GAP);
    assert(!ss_pps_at(&p, 24000102, 72000102, 0, 35, &t));
    pulse = (struct ss_gpio_tally){5, 96000105, 0};
    assert(ss_pps_update(&p, &pulse, 11, 2) == SS_PPS_GAP);
    pulse = (struct ss_gpio_tally){6, 120000105, 0};
    assert(ss_pps_update(&p, &pulse, 12, 2) == SS_PPS_PAIR);
    pulse = (struct ss_gpio_tally){1, UINT64_MAX - 24000000, 0};
    assert(ss_pps_update(&p, &pulse, UINT64_MAX - 1, 0) == SS_PPS_REJECTED);
    p = (struct ss_pps){0};
    assert(ss_pps_update(&p, &pulse, UINT64_MAX - 1, 0) == SS_PPS_FIRST);
    pulse = (struct ss_gpio_tally){2, UINT64_MAX, 0};
    assert(ss_pps_update(&p, &pulse, UINT64_MAX, 0) == SS_PPS_PAIR);
    assert(ss_pps_at(&p, UINT64_MAX - 1, UINT64_MAX, 0, UINT64_MAX, &t));
    assert(t.uncertainty_ns == UINT64_MAX && t.second == UINT64_MAX - 1 && t.nanosecond == 999999958);
    assert(ss_pps_at(&p, UINT64_MAX - 1, UINT64_MAX, 0, 35, &t) && t.uncertainty_ns == 36);
    puts("PASS PPS interpolation, freshness, gaps, restart and arithmetic limits");
}
