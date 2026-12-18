/* The shell's one owner call for the Wi-Fi status: measure the signal and rate now. */
#include "wifi-status.h"
#include "sunstone_deadline.h"
#include "sunstone_net.h"

/* One call serves every command: the owner holds it until it completes it, which it does by the call's deadline or when the
 * network closes, so a command that stops waiting leaves nothing to free. A second command asks again once it is done. */
static struct sunstone_net_call call;
static _Atomic bool posted;

uint64_t os_wifi_status_probe_start(uint64_t timeout_us)
{
    struct os_wifi_status s;
    os_wifi_status_read(&s);
    /* Only a station with an address has a link to ask on; the owner is then running its passes. */
    if (s.phase != OS_WIFI_ONLINE) return 0;
    if (atomic_load_explicit(&posted, memory_order_acquire) &&
        atomic_load_explicit(&call.state, memory_order_acquire) != SUNSTONE_NET_CALL_DONE)
        return 0;
    call = (struct sunstone_net_call){.op = SUNSTONE_NET_CALL_WIFI_PROBE, .task = xTaskGetCurrentTaskHandle(),
        .deadline = sunstone_deadline_now_us() + timeout_us};
    const uint64_t deadline = call.deadline;
    atomic_store_explicit(&posted, true, memory_order_release);
    if (sunstone_net_call_post(&call)) return deadline;
    atomic_store_explicit(&posted, false, memory_order_release);
    return 0;
}

int os_wifi_status_probe_done(void)
{
    return atomic_load_explicit(&call.state, memory_order_acquire) == SUNSTONE_NET_CALL_DONE;
}

void os_wifi_status_probe(uint64_t timeout_us)
{
    if (!os_wifi_status_probe_start(timeout_us)) return;
    while (!os_wifi_status_probe_done())
        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10));
}
