/* bluetooth-check: the application of the Bluetooth bring-up image (docs/designs/bluetooth-bringup.md). It waits until
 * the radio station is done and the Bluetooth controller service has identified the controller or failed, and finishes
 * with both records. The OS then closes UART1, shuts the module down and returns to the host.
 * Its image is built with SUNSTONE_A733_OS_BLUETOOTH, and its session grants the radio device. */
#include "sunstone_app.h"

void bluetooth_check_main(const struct ss_grant *grant);
void bluetooth_check_init(void);

struct bluetooth_check_result {
    struct ss_radio_status radio;
    struct ss_bluetooth_status bluetooth;
};
_Static_assert(sizeof(struct ss_bluetooth_status) == 136, "the Bluetooth status layout of apps/bluetooth-check/host.py");
_Static_assert(sizeof(struct bluetooth_check_result) == 152, "bluetooth-check result size is the --result-bytes of its session");

void bluetooth_check_init(void)
{
    ss_main_task(2, 4096, SS_CORE(2));
}
void bluetooth_check_main(const struct ss_grant *grant)
{
    if(!grant||!grant->finish_by_us||!(grant->devices&SS_DEVICE_RADIO))ss_fail(2);
    const uint64_t until=grant->finish_by_us;
    struct bluetooth_check_result result;
    for (;;) {
        if (ss_live() < 0) ss_fail(1);
        ss_progress();
        ss_radio_status(&result.radio);
        if(ss_bluetooth_status(&result.bluetooth)!=1)ss_fail(3);
        if(ss_counter_ticks()/24>=until)ss_fail(4);
        /* A failed radio ends the check: the Bluetooth service then reports its radio fault. */
        if(result.bluetooth.state!=SS_BLUETOOTH_STARTING&&result.radio.done)break;
        ss_wait_until(until);
    }
    ss_finish(&result, sizeof(result));
}
