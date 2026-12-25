/* Refresh the traffic counters and, while online, measure signal and rate. */
#include "wifi-status.h"
#include "sunstone_deadline.h"
#include "sunstone_net.h"
#include "sunstone_notify.h"
#include <stdatomic.h>

/* One call serves every command: the owner holds it until it completes it, which it does by the call's deadline or when the
 * network closes, so a command that stops waiting leaves nothing to free. A second command asks again once it is done. */
static struct sunstone_net_call call;
static atomic_flag submitting = ATOMIC_FLAG_INIT;
static _Atomic uint64_t generation;

uint64_t os_wifi_status_probe_start(uint64_t timeout_us, uint64_t *gen)
{
    /* Posting before construction would start the station. Serialize producers until the owner takes the call. */
    if (!os_wifi_station_built() || atomic_flag_test_and_set_explicit(&submitting, memory_order_acquire)) return 0;
    uint64_t deadline = 0;
    if (atomic_load_explicit(&call.state, memory_order_acquire) != SUNSTONE_NET_CALL_POSTED) {
        call.op = SUNSTONE_NET_CALL_WIFI_STATUS;
        call.task = xTaskGetCurrentTaskHandle();
        call.handle = 0;
        deadline = call.deadline = sunstone_deadline_now_us() + timeout_us;
        /* A previous caller can resume after reuse. Publish the new generation
         * before the radio queue's relaxed store of POSTED. */
        *gen = atomic_load_explicit(&generation, memory_order_relaxed) + 1;
        atomic_store_explicit(&generation, *gen, memory_order_relaxed);
        atomic_thread_fence(memory_order_release);
        if (!sunstone_net_call_post(&call)) deadline = 0;
    }
    atomic_flag_clear_explicit(&submitting, memory_order_release);
    return deadline;
}

int os_wifi_status_probe_done(uint64_t gen)
{
    return atomic_load_explicit(&call.state, memory_order_acquire) != SUNSTONE_NET_CALL_POSTED ||
           atomic_load_explicit(&generation, memory_order_relaxed) != gen;
}

void os_wifi_status_probe(uint64_t timeout_us)
{
    uint64_t gen = 0;
    const uint64_t deadline = os_wifi_status_probe_start(timeout_us, &gen);
    while (deadline && !os_wifi_status_probe_done(gen))
        if (sunstone_deadline_task_wait_until(deadline, SS_NOTIFY_OWN) != SUNSTONE_DEADLINE_NOTIFIED) break;
}
