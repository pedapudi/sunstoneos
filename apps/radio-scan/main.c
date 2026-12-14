/* radio-scan: the application of the scanning radio image. Its first ss_radio_status call opens the Wi-Fi station; it
 * waits until the station has scanned or failed, and finishes with a short summary. The OS publishes the full scan result (apps/os/radio_scan.c) at the
 * descriptor os_radio_result_descriptor. A stop before the scan ends the application with ss_fail(1). */
#include "sunstone_app.h"

void radio_scan_main(void);
void radio_scan_init(void);

struct radio_scan_result {
    uint32_t stage, failed, done, reserved;
};
_Static_assert(sizeof(struct radio_scan_result) <= 48, "radio-scan result fits the fixed result record");

void radio_scan_init(void)
{
    ss_main_task(2, 4096, SS_CORE(2));
}
void radio_scan_main(void)
{
    struct ss_radio_status status;
    for (;;) {
        if (ss_stop_requested()) ss_fail(1);
        ss_progress();
        ss_radio_status(&status);
        if (status.done) break;
        /* The radio owner wakes the main task at each change of the station's state (apps/os/radio_scan.c). */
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
