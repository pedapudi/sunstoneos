#ifndef SUNSTONE_GPU_QUEUE_DISPATCH_PROBE_H
#define SUNSTONE_GPU_QUEUE_DISPATCH_PROBE_H

#include "gpu_queue.h"

/* Only the lifecycle recovery diagnostic uses reserved. Its low 31 bits
 * encode the peer delay in microseconds plus one. Bit 31 marks a firmware
 * UPDATE first visible after sealing and sampled before restart. */
#define GPU_QUEUE_PEER_UPDATE_AFTER_SEAL UINT32_C(0x80000000)

/* Optional gpu-fast diagnostics. CPU times are 24 MHz CNTVCT ticks.
 * The firmware clock correlation maps a 48-bit device timer to OS ns.
 * The two state samples bracket a serial dispatch on retained mappings. */
struct gpu_dispatch_state {
    uint64_t timer_before, timer_after, timer, clock_status;
    uint32_t power_state, executed;
};
struct gpu_queue_dispatch_probe {
    uint64_t stage_before;
    uint64_t kick_before, kick_after;
    uint64_t kccb_last, kccb_first;
    uint64_t cccb_last, cccb_first;
    uint64_t timeline_last, timeline_first;
    uint64_t firmware_pre, firmware_post;
    uint64_t correlation_os, correlation_cr, correlation_scale;
    struct gpu_dispatch_state before, after;
    uint32_t apm_latency_ms, clock_hz, correlation_sequence, sampled_after;
};

#if defined(SUNSTONE_GPU_FAST_TIMING) && defined(__aarch64__)
static inline uint64_t gpu_dispatch_counter(void)
{
    uint64_t value;
    __asm__ volatile("isb\n mrs %0,cntvct_el0" : "=r"(value) :: "memory");
    return value;
}
#endif
#endif
