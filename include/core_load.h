#ifndef SUNSTONE_CORE_LOAD_H
#define SUNSTONE_CORE_LOAD_H
#include <stdint.h>
/* Core 0's time, per task and per interrupt, for an image that links apps/os/core_load.c (the radio scan image, which
 * shares core 0 among the network service and every housekeeping service). Each context switch on core 0 charges the
 * task switched out with its time since it was switched in, less the interrupts taken meanwhile; each interrupt on core
 * 0 is charged to its number. The IP task is followed on whichever core it runs: its time running, ready (preempted,
 * or woken and not yet run) and blocked (in its event wait with nothing queued).
 *
 * Diagnostic: the functions are weak references from the radio code, so an image without the unit records nothing. */
#define CORE_LOAD_TASKS 32u
#define CORE_LOAD_IRQS 16u
#define CORE_LOAD_NAME 12u
struct core_load_report {
    uint32_t span_us; /* since the previous report */
    unsigned tasks, irqs;
    struct { char name[CORE_LOAD_NAME]; uint32_t us; uint8_t index, first; } task[CORE_LOAD_TASKS];
    struct { uint32_t id, us, count; } irq[CORE_LOAD_IRQS];
    uint32_t ip_run_us, ip_ready_us, ip_blocked_us; /* the IP task, on whichever core it runs */
};
/* Core 0's load since the previous call, which starts the next span. Any core; one caller at a time. */
void core_load_take(struct core_load_report *out);
/* The IP task's time running, ready and blocked since boot, in microseconds (wrapping). */
void core_load_ip(uint32_t us[3]);
/* The IP task returned from its event wait (iptraceNETWORK_EVENT_RECEIVED). */
void core_load_ip_event(void);
#endif
