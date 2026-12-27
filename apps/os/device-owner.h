#ifndef SUNSTONE_OS_DEVICE_OWNER_H
#define SUNSTONE_OS_DEVICE_OWNER_H
/* The owner of a device that the application calls (docs/application-guide.md): one OS task, at EL1 on the service core,
 * that runs every register operation of the device. An application call names an operation and its arguments; the
 * owner runs the calls one at a time in the order they arrived, and the calling task sleeps until its call has run and
 * then returns the operation's result. Several application tasks may call the same device: their calls queue. There is
 * no polling and no trap; the call is a list insertion and a notification each way.
 *
 * A stop of the OS ends the service: after the call it is running, the owner closes the device, and every later call
 * returns -1.
 *
 * The helpers below are what every such owner needs and nothing device-specific: register access, the common
 * register lock for read-modify-write of the shared clock and reset registers, sleeps on the precise timer, waits for
 * an interrupt's notification, the clock lease and the GIC line. They run on the owner task only. */
#include <stdatomic.h>
#include <stdint.h>
#include "FreeRTOS.h"
#include "task.h"
#include "a733_clock_leases.h"
#include "gicv3_spi.h"
#include "os-services.h"
#include "quiesce.h"

/* The longest the owner's own helpers retry a lease (clock, pins, rail, PCK) that another owner's change holds, and the
 * longest it waits for the register lock of os_owner_update: the terms of a service's bound (struct os_owner). */
#define OS_OWNER_LEASE_US 50000u
#define OS_OWNER_LOCK_US 10000u
/* What a service that turns its power domain on waits for beyond its leases (os_owner_domain_on): the supply's
 * verification, the domain's transition and the two service ticks the power owner allows its consumers
 * (include/a733_power_domains.h; the PMIC provider's own start-up, which has no deadline, is the PMIC task's to report). */
#define OS_OWNER_POWER_US (A733_POWER_SUPPLY_BUDGET_US+A733_POWER_PCK_BOUND_US+2u*(1000000u/configTICK_RATE_HZ))
struct os_owner_call;
struct os_owner {
    /* Published once. Provider callbacks may run before storage has launched this task. */
    _Atomic(TaskHandle_t) task;
    unsigned priority;
    struct os_owner_call *head, *tail;
    struct os_quiesce quiesce;
    /* The longest the owner takes to run one call once it starts it, from the device's own limits (leases, settles, the
     * protocol's time), which the service sets before the scheduler starts; 0 declares none. A caller that waits for a
     * call certifies its wait to that time past the work already queued (os_owner_call), so that an owner that hangs is
     * found by the supervisor, which stops renewing the watchdogs, and a wait that is valid is not mistaken for one. A call
     * whose own length the caller chooses (a transfer's timeout) adds it (os_owner_call_for). */
    uint64_t bound_us;
    /* When the work queued and running ends, by the bounds of its calls; 0 when there is none. Under the kernel lock. */
    uint64_t committed_us;
    /* 1 once the owner task could not start (os_owner_begin): it serves nothing, and every call returns -1. Set and read
     * so that no call is queued after the last ones are refused. */
    atomic_uint unserved;
};
/* Application task: have the owner run call `op` of its service on arg, and return its result; -1 when the owner has
 * not started or the OS is stopping. The owner dispatches each call directly on op. */
int os_owner_call(struct os_owner *, unsigned op, void *arg);
/* As os_owner_call for a call that takes extra_us more than the owner's bound (UINT64_MAX when it has none). */
int os_owner_call_for(struct os_owner *, unsigned op, void *arg, uint64_t extra_us);
/* The application's first use of the device, in the one order that keeps the service's state true: the service is marked
 * started before the owner touches the device (so that a stop waits for the owner), and ready only after an open has
 * succeeded. os_owner_start marks it started, for a call that probes the device before any open (1; 0 when there is no
 * owner or a fault has made the service unavailable, so that no device is offered). os_owner_open starts it, runs the
 * open (op, arg) and marks it ready when the open returns 1. An open that fails leaves the service started and not
 * ready, and a retry may succeed. Every later call is os_owner_call. */
int os_owner_start(struct os_owner *);
int os_owner_open(struct os_owner *, unsigned op, void *arg);
/* As os_owner_open for an open that takes extra_us more than the owner's bound. */
int os_owner_open_for(struct os_owner *, unsigned op, void *arg, uint64_t extra_us);
/* The service's start entry, before it creates the task: the OS stop includes this owner. 1 registered. */
int os_owner_register(struct os_owner *, enum os_quiesce_owner, enum os_service);
/* Owner task: the oldest queued call, waiting for one (os_owner_next: NULL asks the owner to close the device for a
 * stop and report it with os_owner_closed) or NULL when there is none (os_owner_take, for an owner with other work of
 * its own, the Crypto Engine's refills); its op and argument; and its end, with the result
 * that the caller's os_owner_call returns. */
struct os_owner_call *os_owner_next(struct os_owner *);
struct os_owner_call *os_owner_take(struct os_owner *);
/* Owner task, for an owner whose device has work of its own that ends at a time or on an interrupt (an alarm, a transfer
 * deadline): as os_owner_next, but a wake with no call to run returns NULL with *stop 0 once the time `until` has passed
 * or a notification has come (os_owner_notify_from_isr), so that the owner can do that work and ask again. *stop 1: close the
 * device, as os_owner_next's NULL. */
struct os_owner_call *os_owner_next_until(struct os_owner *, uint64_t until, int *stop);
unsigned os_owner_call_op(const struct os_owner_call *);
void *os_owner_call_arg(const struct os_owner_call *);
void os_owner_finish(struct os_owner_call *, int result);
void os_owner_closed(struct os_owner *, int result);
/* Owner task, first: its deadline registration, which every wait on a time needs. When no slot is left the owner can run
 * no call and no close: the device was never touched, so the fault (os_owner_fault's record) ends this service only,
 * the queued and later calls return -1 and a stop finds it done. The task then sleeps for good. */
void os_owner_begin(struct os_owner *);
/* Owner task: the device could not be returned to the state in which it uses nothing (a reset, a gate, an interrupt, a
 * pin or a lease did not hold), so it may still drive its bus or hold what it leased. Its service becomes unavailable
 * ("no device" at the next open) and the board runs on: a fault stays with the device that had it. step and detail are
 * the service's own record of the first failure. The record is the first one only; a failure that the close puts right
 * is no fault, and a fault in a stop is the close's result (os_owner_closed), so nothing is recorded in a stop. */
void os_owner_fault(struct os_owner *, unsigned step, uint32_t detail);
/* The owner task's body: serve calls through the service's dispatch until a stop, which evaluates close: the device
 * closed from whatever state it is in, 1 when every step held. */
#define OS_OWNER_SERVE(o, dispatch, close) \
    for(os_owner_begin(o);;){struct os_owner_call *const call_=os_owner_next(o); \
        if(call_)os_owner_finish(call_,(dispatch)(os_owner_call_op(call_),os_owner_call_arg(call_))); \
        else os_owner_closed(o,close);}

/* Owner task only. */
uint32_t os_owner_rd(uintptr_t);
void os_owner_wr(uintptr_t, uint32_t);
/* 16-bit access, for registers whose neighbouring half has write-one-to-clear bits or that are 16 bits wide. */
uint16_t os_owner_rd16(uintptr_t);
void os_owner_wr16(uintptr_t, uint16_t);
/* Byte registers (blocks such as the DesignWare HDMI controller that the vendor accesses a byte at a time). */
uint8_t os_owner_rd8(uintptr_t);
void os_owner_wr8(uintptr_t, uint8_t);
/* Read-modify-write under the common register lock, for registers that other owners also write (the CCU); 1 when the
 * readback shows the field written. */
int os_owner_update(uintptr_t, uint32_t mask, uint32_t value);
/* Microseconds on the precise timer (sunstone_deadline_now_us). */
uint64_t os_owner_now_us(void);
void os_owner_sleep_us(uint64_t);
/* Sleep until ready(context) or the absolute time `until`; an interrupt handler that makes it true notifies the owner
 * (os_owner_notify_from_isr). 1 ready, 0 the time passed first. */
int os_owner_wait(int (*ready)(void *), void *context, uint64_t until);
/* Test ready(context) every step_us until it holds or the time `until` passes, for controller bits that settle within
 * microseconds and raise no interrupt. 1 ready, 0 the time passed first. */
int os_owner_settle(int (*ready)(void *), void *context, uint64_t until, uint64_t step_us);
void os_owner_notify_from_isr(const struct os_owner *);
/* Take a clock lease for owner_id, retrying while the registry is busy with another owner's change; 1 held. */
int os_owner_clock(uint64_t owner_id, a733_clock_mask_t shared, a733_clock_mask_t exclusive, struct a733_clock_token *);
int os_owner_clock_release(struct a733_clock_token *);
/* A use of the DE_SYS subsystem (DE0, DI, G2D; apps/os/de-sys.c), by a service whose block lies in it, in place of a
 * lease of A733_CLOCK_DE_SYS: the first use takes that lease for all the users and the last returns it, asserting the
 * shared DE_SYS reset (CCU 0xa74 bit 16) after the last user has closed its own gates. A user releases that reset in
 * its own bring-up as before (a release under another user changes nothing) and never asserts it. *held is the
 * caller's flag, so a repeated get or put changes nothing. 1 done; 0 refused (the lease, or another user's change
 * that did not end) or, for a put, the reset or the lease failed and the use stays held. */
int os_de_sys_get(unsigned *held);
int os_de_sys_put(unsigned *held);
/* Lease pins for owner_id in the function each request names, retrying while the pin manager is busy; 1 held. A
 * lease the manager could not complete is retained by it (and so by the caller): 0, with *retained set. */
struct a733_pin_request_banked;
struct a733_pin_lease_banked;
int os_owner_pins(uint64_t owner_id, const struct a733_pin_request_banked *, unsigned count,
    struct a733_pin_lease_banked *, int *retained);
/* Return the pins to the state they held before the lease; 1 released. */
int os_owner_pins_release(struct a733_pin_lease_banked *);
/* Drive leased outputs and verify by readback. Stop at the earlier of until or the lease timeout. */
int os_owner_pins_write(const struct a733_pin_lease_banked *, unsigned bank, uint32_t mask, uint32_t levels, uint64_t until);
struct a733_rail_token;
struct a733_pmic_snapshot;
/* Under an existing lease. Both deadlines are absolute microseconds. Use a
 * fixed result interval or zero for exponential backoff. 1 read, 0 refused,
 * -1 the provider may still hold a borrow. Keep the lease then. */
int os_owner_rail_snapshot(uint64_t owner_id,unsigned rail,const struct a733_rail_token *lease,
    uint64_t deadline,uint64_t reap_until,unsigned poll_us,struct a733_pmic_snapshot *shot,uint32_t *detail);
/* The programmed state of PMIC output rail (enum a733_rail) under a shared lease of it, which the caller keeps until
 * os_owner_rail_release so that no other owner switches the output off or changes it meanwhile: whether the output is
 * enabled and its decoded setpoint in microvolts. A PMIC read proves programmed values only, not the voltage on the
 * board. 1 read and decoded. */
int os_owner_rail(uint64_t owner_id, unsigned rail, struct a733_rail_token *lease, unsigned *enabled, uint32_t *uv);
int os_owner_rail_release(struct a733_rail_token *);
/* The shared rate of the APB1 bus (CCU+0x518) and the leases it needs: the 24 MHz oscillator or PERI0, as boot left it.
 * 0 when the parent is neither. */
uint32_t os_owner_apb1_hz(a733_clock_mask_t *shared);
/* Enable a routed SPI at the distributor, or disable it and observe the disable; 1 done. */
int os_owner_gic_enable(const struct gicv3_spi *);
int os_owner_gic_disable(const struct gicv3_spi *);

/* A PCK600 power domain (1 DE_SYS, 2 VE_DEC, 3 VE_ENC, 4 NPU) for a device whose block lies in it, through the one
 * power-domain owner (include/a733_power_domains.h): the DCDC2 rail lease, the PCK600 bus lease for the service's PCK
 * client (it keeps the PPU clock, R_CCU+0x1ac bit 0, that the owner reads), the boot verification of DCDC2, then the
 * row's ON answer. Nothing here writes a rail or a PPU: the power-domain owner does. The leases and the row stay held
 * once the domain is ON, because the owner keeps a counted row's rail pinned and turns domains 1 to 4 off never. */
#include "a733_power_domain_row.h"
#include "a733_power_domains.h"
#include "a733_rail_leases.h"
struct os_owner_domain {
    struct a733_power_domain_row row;
    struct a733_rail_token rail;
    uint64_t pck_token;
    const struct os_owner *owner;
    /* On the power service's clock (microseconds), for the service's records: when the verification was first seen,
     * when the row was requested and when it was answered ON. 0 until then. */
    uint64_t verified_us, request_us, on_us;
};
/* Before the scheduler (the service's start entry, before the power service first runs): register the row for
 * owner_id; the owner answers it by notifying the device owner's task. 1 registered. */
void os_owner_domain_wake(void *context);
int os_owner_domain_register(struct os_owner_domain *, const struct os_owner *, unsigned domain, uint64_t owner_id);
/* The first two stages of os_owner_domain_hold, for a device whose own open sequence requests the row itself (the video decoder and
 * encoder, apps/os/video-unit.c): the DCDC2 rail lease, and the PCK bus lease for the service's PCK client. 1 held; 0 refused
 * or failed, with *detail the stage (1 rail, 2 PCK lease) << 24 | the registry's answer. */
int os_owner_domain_rail(struct os_owner_domain *, uint32_t *detail);
int os_owner_domain_pck(struct os_owner_domain *, unsigned pck_client, uint32_t *detail);
/* Owner task: the leases and the verified supply, with no request of the row, for a service that reads the domain's
 * state before it asks for the domain. limit is the time (os_owner_now_us, OS_NO_DEADLINE_US for none) that clips the
 * wait for the verification and the wait for the answer; both also end when the owner's stop has been requested. 1
 * held; 0 refused, with *detail the stage (1 rail, 2 PCK lease, 3 supply) << 24 | that stage's result. */
int os_owner_domain_hold(struct os_owner_domain *, unsigned pck_client, uint64_t limit, uint32_t *detail);
/* Owner task: the domain ON, after os_owner_domain_hold. 1 ON; 0 refused or failed, with *detail the stage (those of
 * os_owner_domain_hold, 4 row request, 5 row answer) << 24 | that stage's result; for a row answer, bits 2:0 the row
 * state, bit 3 the PPU clock gate, bits 15:8 and 23:16 the low bytes of the domain's PCK policy and status words. */
int os_owner_domain_on(struct os_owner_domain *, unsigned pck_client, uint64_t limit, uint32_t *detail);
#endif
