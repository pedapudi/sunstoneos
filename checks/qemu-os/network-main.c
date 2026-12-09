/* Test application of checks/qemu-os-boot.py ('network-loopback'): it waits for the board's TCP stream over the loopback
 * interface (network.c) and finishes with its result {tag, bytes received, mismatches, status}. */
#include "sunstone_app.h"
#include "FreeRTOS.h"
#include "task.h"

void network_test_main(const struct ss_grant *grant);
void network_test_init(void);

extern volatile uint64_t network_result[4];

/* The main task on core 2 with an 8 KiB stack. */
void network_test_init(void)
{
    ss_main_task(2, 8192, SS_CORE(2));
}

void network_test_main(const struct ss_grant *grant)
{
    (void)grant;
    while (!network_result[0] && !network_result[3]) { ss_progress(); vTaskDelay(1); }
    uint64_t result[4];
    for (unsigned i = 0; i < 4; ++i) result[i] = network_result[i];
    ss_finish(result, sizeof result);
}
