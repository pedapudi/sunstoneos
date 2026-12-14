/* SPDX-License-Identifier: BSD-3-Clause */
/* Control: run the checksum at the raised clocks inside the PMU window. */
#include "sunstone_app.h"
#include "FreeRTOS.h"
#include "task.h"
extern void __real_hello_compute_main(void);
void __wrap_hello_compute_main(void)
{
    while (!ss_clock_ready() || ss_throttled()) {
        ss_progress();
        vTaskDelay(1);
    }
    ss_activity_begin();
    __real_hello_compute_main();
}
