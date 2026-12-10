#ifndef SUNSTONE_A733_RADIO_EVENTS_H
#define SUNSTONE_A733_RADIO_EVENTS_H
#include "a733_radio_platform.h"
#include "FreeRTOS.h"
#include "task.h"
#include "gicv3_spi.h"

/* The generated image owns the level NS Group 1 route at API-safe priority.
 * Storage and the owner task survive every normal and failed retirement. */
struct a733_radio_events {
    struct a733_radio_platform *platform;
    TaskHandle_t owner;
    struct gicv3_spi irq;
    atomic_uint pending,failed;
    unsigned initialized,started,registered,masked,retired;
    /* The core the route names, read at the first begin; the owner runs there (a733_radio_events_begin). */
    unsigned core;
    uint64_t wakes,deadline_wakes;
    _Atomic uint64_t interrupts;
    /* The microsecond clock (sunstone_deadline_now_us) at the first interrupt since the owner last cleared it: the
     * handler sets it only from zero, and the owner exchanges it for zero around its waits. */
    _Atomic uint64_t irq_us;
};
int a733_radio_events_init(struct a733_radio_events *,struct a733_radio_platform *,TaskHandle_t);
/* Owner-only route validation before the platform starts. No route mutation. The route must name one core, and the
 * owner must run on it, so that its handler and its owner share that core's cache (A733_SMP_NETWORK_CORE,
 * include/a733_smp_placement.h). */
int a733_radio_events_begin(struct a733_radio_events *);
void a733_radio_events_irq(struct a733_radio_events *);
/* Arm/recheck without blocking, for the existing owned socket worker. */
int a733_radio_events_prepare(struct a733_radio_events *,uint64_t *until);
/* The caller checks transport software work before this call. until includes
 * its immutable lifetime and protocol timers. 1 woke/work, 0 fault. */
int a733_radio_events_wait(struct a733_radio_events *,uint64_t until);
/* Platform hook. 1 disabled, source quiet, inactive and no pending state;
 * 0 propagation/active state still pending; -1 retained failure. */
int a733_radio_events_retire(void *);
#endif
