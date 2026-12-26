#ifndef VISION_CONTROL_H
#define VISION_CONTROL_H
#include "../accel-overlap/result.h"

struct control_report {
    uint32_t core, opened, closed, sleep_failed, read_failures;
    uint32_t samples, skipped, late, min_code, max_code;
    uint32_t wake_max_ticks, store_max_ticks; /* from scheduled release at 24 MHz */
    uint32_t loopback, edges, edge_late, edge_max_ticks;
    struct accel_pi_sample pi[ACCEL_OVERLAP_RELEASES];
};
_Static_assert(sizeof(struct control_report) == 240064, "host.py capture layout");

/* The caller supplies zeroed storage, starts one worker on CPU7 and joins it
 * before publishing the report. Timing misses are independent of API success. */
extern struct control_report *const control_result;
int control_run(uint64_t start_us); /* ss_sleep_until epoch, returns 1 or -1 */
#endif
