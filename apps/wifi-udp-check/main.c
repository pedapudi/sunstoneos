/* Validate the session input, hand it to the station and publish the result. */
#include "sunstone_app.h"
#include "check.h"
#include <string.h>

struct wifi_udp_check check;

void wifi_udp_check_init(void);
void wifi_udp_check_main(const struct ss_grant *grant);

void wifi_udp_check_init(void)
{
    ss_main_task(2, 4096, SS_CORE(2));
}

void wifi_udp_check_main(const struct ss_grant *grant)
{
    if (!grant || !(grant->devices & SS_DEVICE_RADIO) ||
        grant->region_count != 1 || grant->regions[0].bytes != INPUT_BYTES)
        ss_fail(0xa61);
    const uint8_t *input = grant->regions[0].base;
    check.peer = (uint32_t)input[0] << 24 | (uint32_t)input[1] << 16 | (uint32_t)input[2] << 8 | input[3];
    memcpy(check.token, input + 4, sizeof(check.token));
    atomic_store_explicit(&check.requested, 1, memory_order_release);
    const TaskHandle_t client = atomic_load_explicit(&check.client_task, memory_order_acquire);
    if (client) xTaskNotifyGive(client);
    while (!atomic_load_explicit(&check.done, memory_order_acquire)) {
        struct ss_radio_status radio_status;
        ss_radio_status(&radio_status);
        if (ss_live() < 0 || radio_status.done) ss_fail_value(0xa62, radio_status.stage);
        ss_wait_until(UINT64_MAX);              /* the client's wake or the radio's: the check bounds its own steps */
    }
    ss_finish(&check.result, sizeof(check.result));
}
