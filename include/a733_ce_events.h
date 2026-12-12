/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_A733_CE_EVENTS_H
#define SUNSTONE_A733_CE_EVENTS_H
#include "a733_ce.h"
#include "gicv3_spi.h"
#include "FreeRTOS.h"
#include "task.h"
#include <stdatomic.h>
#include <stdint.h>

/* Completion-interrupt driver for the A733 non-secure Crypto Engine (GIC INTID 200,
 * SPI 168). The EL3 image table (apps/os/image-tables.c) routes INTID 200 to the
 * radio owner's core (A733_SMP_NETWORK_CORE) at stored priority 0xd8 as active-high
 * level-sensitive; secure INTID 201 stays permanently masked.
 *
 * The ISR touches no CE registers: it masks INTID 200 in the GIC distributor, marks
 * pending, and notifies the owner task. All CE register reads and writes remain in
 * task context under the platform register lock.
 *
 * Fast-completion and trigger-mode safety: the owner unmasks INTID 200 before SUBMIT
 * writes CE_TLR_NS (arm_before_submit), so a completion in nanoseconds cannot miss an
 * edge or level. If prepare() ever unmasks while the engine is already in WAIT, it
 * re-reads CE_ISR_NS in task context under the register lock after unmasking so a
 * completion racing the unmask is detected immediately. */
struct a733_ce_events {
    struct a733_ce *engine;
    TaskHandle_t owner;
    struct gicv3_spi irq;
    unsigned core, started, masked, retired;
    atomic_uint initialized, pending, failed, interrupts;
};

/* Bind the CE engine and its single owner task before enabling INTID 200. */
int a733_ce_events_init(struct a733_ce_events *, struct a733_ce *, TaskHandle_t owner);
/* Authenticate the GIC route, priority, level configuration, quiet INTID 200 and
 * masked secure INTID 201 on the owner's core (once, then verify core affinity). */
int a733_ce_events_begin(struct a733_ce_events *);
/* ISR context on A733_SMP_NETWORK_CORE: mask INTID 200, set pending, notify owner.
 * Never accesses CE MMIO. */
void a733_ce_events_irq(struct a733_ce_events *);
/* Unmask INTID 200 while CE_ICR_NS/CE_ISR_NS are quiet, immediately before SUBMIT
 * writes CE_TLR_NS. Returns 1 armed, 0 if GICD_CTLR.RWP is busy (defer SUBMIT),
 * or -1 on route/GIC failure. */
int a733_ce_events_arm_before_submit(struct a733_ce_events *);
/* Mask INTID 200 once a CE task completes (or fails) so INTID 200 stays disabled
 * whenever the engine is idle. Returns 1 on success, 0 on error. */
int a733_ce_events_disarm(struct a733_ce_events *);
/* Owner-task wait preparation. Returns 1 when CE work or completion is ready now,
 * 0 when waiting for INTID 200 (with *until bounded by the CE task deadline or a
 * bounded RWP/lock retry), or -1 on GIC/engine fault. */
int a733_ce_events_prepare(struct a733_ce_events *, uint64_t *until);
/* Bounded retirement step before gating CE clocks: mask INTID 200, wait for RWP
 * and inactive state, clear any latched pending state, verify INTID 200 quiet and
 * secure INTID 201 masked. Returns 1 retired, 0 pending, -1 fault. */
int a733_ce_events_retire(struct a733_ce_events *);
#endif
