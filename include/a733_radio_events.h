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
    uint64_t wakes,deadline_wakes;
    _Atomic uint64_t interrupts;
    /* The microsecond clock (sunstone_deadline_now_us) at the first interrupt since the owner last cleared it: the
     * handler sets it only from zero, and the owner exchanges it for zero around its waits. */
    _Atomic uint64_t irq_us;
};
int a733_radio_events_init(struct a733_radio_events *,struct a733_radio_platform *,TaskHandle_t);
/* The cores the build places the radio's interrupt and its owner on, which the image table declares beside the route
 * (apps/os/image-tables.c, A733_SMP_RADIO_IRQ_CORE and A733_SMP_NETWORK_CORE in include/a733_smp_placement.h): one core
 * unless the build splits them. */
extern const unsigned a733_radio_irq_core,a733_radio_owner_core;
/* Owner-only route validation before the platform starts. No route mutation. The route must be targeted at
 * a733_radio_irq_core and the owner must run on a733_radio_owner_core. The handler and the owner exclude each other
 * across cores: both take the kernel's interrupt lock around the masked and pending state, and the rest they share is
 * atomic. */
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
