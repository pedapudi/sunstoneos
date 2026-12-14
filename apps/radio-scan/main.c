/* radio-scan: the application of the scanning radio image. It waits until the radio station has scanned,
 * or failed, and finishes with a short summary. The OS then shuts the module down with a readback at each
 * step, publishes the full scan result (apps/os/radio_scan.c) and returns to the host.
 * It requires the radio device, which grants it the OS radio station. */
#include "sunstone_app.h"

void radio_scan_main(const struct ss_grant *grant);
void radio_scan_init(void);

struct radio_scan_result {
    uint32_t stage, failed, done, reserved;
};
_Static_assert(sizeof(struct radio_scan_result) == 16, "radio-scan result size is the --result-bytes of its session");

void radio_scan_init(void)
{
    ss_main_task(2, 4096, SS_CORE(2));
}
void radio_scan_main(const struct ss_grant *grant)
{
    if(!grant)ss_fail(2);
    /* The station's own startup deadline ends a scan that stalls (apps/board/radio.c), and its publication wakes this
     * task, so the wait has no bound of its own. */
    struct ss_radio_status status;
    for (;;) {
        if (ss_live() < 0) ss_fail(1);
        ss_progress();
        ss_radio_status(&status);
        if (status.done) break;
        ss_wait_until(UINT64_MAX);
    }
#ifdef SUNSTONE_RADIO_SCAN_FAILURE_TEST
    /* The public radio-status ABI stores the completed scan as stage 7.
     * Inject only after that successful observation, before exporting output. */
    if(!status.failed&&status.stage==7u)ss_fail(UINT32_C(0x524107));
#endif
    const struct radio_scan_result result = {status.stage, status.failed, status.done, 0};
    ss_finish(&result, sizeof(result));
}
