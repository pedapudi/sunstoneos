/* Refresh the traffic counters and, while online, measure signal and rate. */
#include "wifi-status.h"
#include "sunstone_deadline.h"
#include "sunstone_net.h"

/* One call serves every command: the owner holds it until it completes it, which it does by the call's deadline or when the
 * network closes, so a command that stops waiting leaves nothing to free. A second command asks again once it is done. */
static struct sunstone_net_call call;
static atomic_flag submitting = ATOMIC_FLAG_INIT;

uint64_t os_wifi_status_probe_start(uint64_t timeout_us)
{
    /* Posting before construction would start the station. Serialize producers until the owner takes the call. */
    if (!os_wifi_station_built() || atomic_flag_test_and_set_explicit(&submitting, memory_order_acquire)) return 0;
    uint64_t deadline = 0;
    if (atomic_load_explicit(&call.state, memory_order_acquire) != SUNSTONE_NET_CALL_POSTED) {
        call.op = SUNSTONE_NET_CALL_WIFI_STATUS;
        call.task = xTaskGetCurrentTaskHandle();
        call.handle = 0;
        deadline = call.deadline = sunstone_deadline_now_us() + timeout_us;
        if (!sunstone_net_call_post(&call)) deadline = 0;
    }
    atomic_flag_clear_explicit(&submitting, memory_order_release);
    return deadline;
}

int os_wifi_status_probe_done(void)
{
    return atomic_load_explicit(&call.state, memory_order_acquire) != SUNSTONE_NET_CALL_POSTED;
}

void os_wifi_status_probe(uint64_t timeout_us)
{
    const uint64_t deadline = os_wifi_status_probe_start(timeout_us);
    while (deadline && !os_wifi_status_probe_done() && sunstone_deadline_now_us() < deadline)
        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10));
}
