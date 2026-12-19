/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNSTONE_A733_TYPEC_NATIVE_H
#define SUNSTONE_A733_TYPEC_NATIVE_H
#include "a733_typec.h"
#include "a733_pmic.h"
#include "a733_fault_block.h"
struct a733_platform_locks;
struct sunstone_usb_port;
struct a733_typec_native_config {
    struct a733_clock_leases *clocks;
    struct a733_pins *pins;
    struct a733_rail_leases *rails;
    struct a733_pmic *pmic;
    struct a733_platform_locks *locks;
    void *provider_task,*power_task; /* Different permanent FreeRTOS tasks. */
    struct a733_typec_config electrical; /* ops/context/bus supplied natively. */
    struct a733_pin_config expected[4]; /* Not read: the pin manager takes the pins' present fields. */
};
struct a733_typec_native {
    struct a733_typec_native *self;
    struct a733_typec_native_config config,sealed;
    const struct sunstone_usb_port *wiring;
    struct a733_typec provider;
    struct a733_twi bus;
    struct a733_twi_ops bus_ops;
    struct a733_clock_token clock;
    struct a733_pin_lease_banked pin;
    struct a733_rail_token rail;
    struct a733_pmic_lifetime pmic_lifetime;
    struct a733_pmic_request requests[2];
    struct a733_pmic_snapshot supplies[2];
    struct a733_pin_request_banked pin_requests[4];
    atomic_uint gpio_ready,command,result,output_state;
    atomic_uint_fast64_t command_deadline;
    atomic_uint_fast64_t stop_deadline;
    atomic_uint stop_power_ready,provider_stopped,power_stopped;
    uint64_t deadline,last_now,power_now,power_shutdown_deadline,power_stop_deadline;
    uint32_t divider,rate_hz,input_hz;
    uint32_t bgr_found; /* S_TWI1's bus gate and reset word (R_CCU+0x19c) as preparation found it, a diagnostic. */
    /* The first register check that read a value outside its mask, and the preparation checkpoint that faulted (stage 8:
     * 1 authority, 2 pins held, 3 register lock, 4 S_TWI1 gate and reset, 5 APBS1 and oscillator, 6 divider, 7 gate and
     * reset release and controller reset values, 8 controller init), diagnostics. */
    uint32_t check_address,check_value;unsigned fault_point;
    /* APBS1 and the oscillator word as preparation found them, S_TWI1's line control and status right after its reset,
     * and the bus clears preparation issued: diagnostics. */
    uint32_t apbs1_found,oscillator_found,lcr_found,stat_found;unsigned bus_clears,fault_clears;
    unsigned stage,index,held,bus_fault,setup_fault,power_fault,enable_issued,stop_phase,irq_enabled;
    unsigned stop_faulted; /* The provider stop failed; it is terminal once its PMIC requests are reaped. */
    /* Why the power task first stopped the source, a diagnostic: 1 ownership not confirmed (BUSY or lost), 3 the
     * provider's progress or power deadline lapsed, 4 the provider revoked or another stop input, 5 a pin access, 6 the
     * command deadline. 2 is in older records only: INT_N low while VBUS was on. */
    unsigned stop_reason;
    unsigned power_retry; /* The last power poll found a lease registry or the pin lock BUSY: poll again at once. */
    unsigned opened; /* stage 8 has opened S_TWI1's gate and reset */
    unsigned power_priority;
    uint32_t fault_order; /* a733_fault_order.h: taken at the provider task's first fault */
    enum a733_fault_block block; /* what that fault did to S_TWI1's own gate and reset */
};
/* One fixed TYPEC24 boot owner; zero private storage once before scheduling.
 * Physical qualification includes exact SY6280 population, source capacity,
 * comparator bounds, independent recovery, remote exclusion, Device mappings,
 * EL1 security access, and initialized bank-L latch authority in the pin manager.
 * APBS1 must already select raw DCXO with divider1; no shared parent retune.
 * Derive its24/19.2/26MHz rate from the enabled/stable XO_CTRL0 image.
 * DCDC1/DC1SW2 must be enabled at3.3V. Selected TWI gate/reset start asserted/off.
 * The PMIC provider has its independent task. This function performs no MMIO.
 */
int a733_typec_native_init(struct a733_typec_native *,const struct a733_typec_native_config *);
/* Separate power task, polled again at a733_typec_native_power_next. It consumes bounded atomic
 * requests and disables PL8 on provider revocation or expired
 * real progress/attachment observations. xHCI never renews these deadlines.
 * It needs no I2C access, even when the provider task retains the I2C mutex.
 * Pre-effect metadata/pin contention revokes admission and permits at most5ms
 * of pending shutdown. Uncertain writes and actual authority loss are terminal.
 * A clock, pin, register-mutex or MMIO failure cannot prove VBUS off: resources
 * remain retained and independent whole-system recovery is then required.
 * Return1 healthy,0 initialization pending,-1 permanently revoked. Continue
 * polling after -1 while power_fault is zero and output_state is not1: a
 * revoked provider can still have a bounded GPIO shutdown pending. Read
 * power_fault only from this designated task; output_state is atomic.
 * A power_fault is terminal.
 */
int a733_typec_native_power_poll(struct a733_typec_native *);
/* Power task, after each poll: when it next needs one, from the time t. UINT64_MAX means a notification only: a VBUS
 * command or GPIO readiness from the provider task, or a stop request. While VBUS is on or
 * commanded, the earlier of progress_until and power_until; a pending pin write retries after a short interval. */
uint64_t a733_typec_native_power_next(struct a733_typec_native *,uint64_t t);
/* Provider task, before a wait with wait_irq: enable PL9's EINT on first use, then clear its pending bit. INT_N is
 * level low, so a level still low latches again at once and the caller's GIC rearm delivers it.
 * 1 done, 0 busy, -1 fault. */
int a733_typec_native_irq_arm(struct a733_typec_native *,uint64_t deadline);
/* Host publishes one absolute supervisor deadline. No hardware access; an
 * accepted repeat must name the same deadline. These functions read immutable
 * configuration and atomic fields only. Result: 1 DONE, 0 PENDING, -1 FAULT. */
int a733_typec_native_stop_request(struct a733_typec_native *,uint64_t absolute_deadline);
int a733_typec_native_stop_requested(struct a733_typec_native *);
int a733_typec_native_stop_result(struct a733_typec_native *);
/* Run only on the original provider/power task after stop_requested. Park
 * each task after its terminal return; no hardware access follows publication.
 * Shared clock and rail leases remain held. The provider releases pins only
 * after the power task has confirmed PL8 low and published DONE. */
int a733_typec_native_provider_stop_poll(struct a733_typec_native *);
int a733_typec_native_power_stop_poll(struct a733_typec_native *);
#endif
