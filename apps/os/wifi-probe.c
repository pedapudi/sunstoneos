/* The shell's one owner call for the Wi-Fi status: measure the signal and rate now. */
#include "wifi-status.h"
#include "sunstone_deadline.h"
#include "sunstone_net.h"

void os_wifi_status_probe(uint64_t timeout_us)
{
    struct os_wifi_status s;
    os_wifi_status_read(&s);
    /* Only a station with an address has a link to ask on; the owner is then running its passes. */
    if (s.phase != OS_WIFI_ONLINE) return;
    struct sunstone_net_call call = {.op = SUNSTONE_NET_CALL_WIFI_PROBE, .task = xTaskGetCurrentTaskHandle(),
        .deadline = sunstone_deadline_now_us() + timeout_us};
    if (!sunstone_net_call_post(&call)) return;
    /* The caller lends the call until the owner completes it, which it does by the deadline or when the network closes. */
    while (atomic_load_explicit(&call.state, memory_order_acquire) != SUNSTONE_NET_CALL_DONE)
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
}
