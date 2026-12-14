#ifndef SUNSTONE_OS_DEVICE_OWNER_H
#define SUNSTONE_OS_DEVICE_OWNER_H
/* The owner of a device that the application calls (docs/application-guide.md): one OS task, at EL1 on the service core,
 * that runs every register operation of the device. An application call names an operation and its arguments; the
 * owner runs the calls one at a time in the order they arrived, and the calling task sleeps until its call has run and
 * then returns the operation's result. Several application tasks may call the same device: their calls queue. There is
 * no polling and no trap; the call is a list insertion and a notification each way.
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

struct os_owner_call;
struct os_owner {
    TaskHandle_t task;
    struct os_owner_call *head, *tail;
};
/* Application task: run op(arg) on the owner and return its result; -1 when the owner has not started. */
int os_owner_call(struct os_owner *, int (*op)(void *), void *arg);
/* The owner task's body after its deadline registration: serve calls forever. */
_Noreturn void os_owner_serve(struct os_owner *);
/* For an owner with other work of its own (the Crypto Engine's refills): serve the oldest queued call, if any. 1 served. */
int os_owner_serve_one(struct os_owner *);

/* Owner task only. */
uint32_t os_owner_rd(uintptr_t);
void os_owner_wr(uintptr_t, uint32_t);
/* 16-bit access, for registers whose neighbouring half has write-one-to-clear bits or that are 16 bits wide. */
uint16_t os_owner_rd16(uintptr_t);
void os_owner_wr16(uintptr_t, uint16_t);
/* Read-modify-write under the common register lock, for registers that other owners also write (the CCU); 1 when the
 * readback shows the field written. */
int os_owner_update(uintptr_t, uint32_t mask, uint32_t value);
/* Microseconds on the precise timer (sunstone_deadline_now_us). */
uint64_t os_owner_now_us(void);
void os_owner_sleep_us(uint64_t);
/* Sleep until ready(context) or the absolute time `until`; an interrupt handler that makes it true notifies the owner
 * (os_owner_notify_from_isr). 1 ready, 0 the time passed first. */
int os_owner_wait(int (*ready)(void *), void *context, uint64_t until);
void os_owner_notify_from_isr(const struct os_owner *);
/* Take a clock lease for owner_id, retrying while the registry is busy with another owner's change; 1 held. */
int os_owner_clock(uint64_t owner_id, a733_clock_mask_t shared, a733_clock_mask_t exclusive, struct a733_clock_token *);
int os_owner_clock_release(struct a733_clock_token *);
/* Lease pins for owner_id in the function each request names, retrying while the pin manager is busy; 1 held. A
 * lease the manager could not complete is retained by it (and so by the caller): 0, with *retained set. */
struct a733_pin_request_banked;
struct a733_pin_lease_banked;
int os_owner_pins(uint64_t owner_id, const struct a733_pin_request_banked *, unsigned count,
    struct a733_pin_lease_banked *, int *retained);
/* Return the pins to the state they held before the lease; 1 released. */
int os_owner_pins_release(struct a733_pin_lease_banked *);
/* Drive the leased GPIO outputs in mask of one bank to levels; 1 written and read back. */
int os_owner_pins_write(const struct a733_pin_lease_banked *, unsigned bank, uint32_t mask, uint32_t levels);
/* The shared rate of the APB1 bus (CCU+0x518) and the leases it needs: the 24 MHz oscillator or PERI0, as boot left it.
 * 0 when the parent is neither. */
uint32_t os_owner_apb1_hz(a733_clock_mask_t *shared);
/* Enable a routed SPI at the distributor, or disable it and observe the disable; 1 done. */
int os_owner_gic_enable(const struct gicv3_spi *);
int os_owner_gic_disable(const struct gicv3_spi *);
#endif
