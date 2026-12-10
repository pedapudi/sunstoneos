#ifndef SUNSTONE_ACCEL_OBS_H
#define SUNSTONE_ACCEL_OBS_H
#include <stdint.h>

/* OS owner events. Compute and graphics share a device but can have overlapping jobs. */
enum os_accel_source {
    OS_ACCEL_COMPUTE, OS_ACCEL_RENDER, OS_ACCEL_REPLAY, OS_ACCEL_NPU,
    OS_ACCEL_DECODER, OS_ACCEL_ENCODER, OS_ACCEL_DMA, OS_ACCEL_SOURCES
};
enum os_accel_event {
    OS_ACCEL_ADMIT, OS_ACCEL_SUBMIT, OS_ACCEL_SIGNAL, OS_ACCEL_COMPLETE,
    OS_ACCEL_FAULT, OS_ACCEL_CANCEL, OS_ACCEL_ABORT,
    OS_ACCEL_FENCE_BASE, OS_ACCEL_FENCE_SUBMIT, OS_ACCEL_FENCE_DONE
};
#ifdef SUNSTONE_SYSINFO
void os_accel_event(enum os_accel_source, enum os_accel_event, uint64_t);
#else
#define os_accel_event(source, event, value) ((void)0)
#endif
int os_obs_accels_start(void);
#endif
