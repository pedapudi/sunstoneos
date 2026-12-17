/* The real I2C service (apps/os/i2c.c) on a modeled owner: a transfer that outlives its bound is aborted by the owner,
 * and the stop closes the healthy bus before it reports the faulted one. RTOS, the device owner's helpers, lease
 * providers and MMIO are modeled; the engine is the real one (drivers/i2c/a733_i2c_bus.c) on a modeled controller. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "a733_clock_leases.h"
#include "a733_pins.h"
#include "gicv3_spi.h"
#include "sunstone_deadline.h"
#include "sunstone_app.h"
#include "sunstone_i2c.h"
#include "../apps/os/os-task.h"
#define SUNSTONE_OS_H
#define SUNSTONE_OS_APPLICATION_H
#define SUNSTONE_BOARD_APPLICATION_PRIVATE_H
#define SUNSTONE_OS_DEVICE_OWNER_H
#define pdFALSE 0
#define portYIELD_FROM_ISR(x) ((void)(x))
#define taskENTER_CRITICAL() ((void)0)
#define taskEXIT_CRITICAL() ((void)0)
struct os_quiesce { unsigned faults; uint32_t site, value; };
struct os_owner_call;
struct os_owner { TaskHandle_t task; struct os_owner_call *head, *tail; struct os_quiesce quiesce; uint64_t bound_us; };
#define OS_OWNER_LEASE_US 50000u
#define OS_OWNER_LOCK_US 10000u
enum os_service { OS_SERVICE_I2C };
enum os_quiesce_owner { OS_QUIESCE_I2C };
TaskHandle_t xTaskGetCurrentTaskHandle(void) { return (void *)1; }
static unsigned wakes;
static void os_application_wake_task(TaskHandle_t t) { (void)t; ++wakes; }
static void os_application_wake_task_from_isr(TaskHandle_t t, long *w) { (void)t; *w = 0; }
static int os_application_wait_unless(uint64_t t, int (*p)(void)) { (void)t; (void)p; return 1; }
static uint32_t os_owner_rd(uintptr_t);
static void os_owner_wr(uintptr_t, uint32_t);
static uint64_t os_owner_now_us(void);
static uint32_t os_owner_apb1_hz(a733_clock_mask_t *);
static int os_owner_settle(int (*)(void *), void *, uint64_t, uint64_t);
static int os_owner_update(uintptr_t, uint32_t, uint32_t);
static void os_owner_sleep_us(uint64_t);
static int os_owner_clock(uint64_t, a733_clock_mask_t, a733_clock_mask_t, struct a733_clock_token *);
static int os_owner_clock_release(struct a733_clock_token *);
static int os_owner_pins(uint64_t, const struct a733_pin_request_banked *, unsigned, struct a733_pin_lease_banked *, int *);
static int os_owner_pins_release(struct a733_pin_lease_banked *);
static int os_owner_gic_enable(const struct gicv3_spi *);
static int os_owner_gic_disable(const struct gicv3_spi *);
static int os_owner_register(struct os_owner *o, enum os_quiesce_owner who, enum os_service s)
{ (void)o; (void)who; (void)s; return 1; }
static struct os_owner_call *os_owner_next_until(struct os_owner *o, uint64_t until, int *stop)
{ (void)o; (void)until; *stop = 0; return NULL; }
static unsigned os_owner_call_op(const struct os_owner_call *c) { (void)c; return 0; }
static void *os_owner_call_arg(const struct os_owner_call *c) { (void)c; return NULL; }
static void os_owner_finish(struct os_owner_call *c, int r) { (void)c; (void)r; }
static void os_owner_closed(struct os_owner *o, int r) { (void)o; (void)r; }
static int os_owner_call(struct os_owner *o, unsigned op, void *arg) { (void)o; (void)op; (void)arg; return -1; }
/* The device owner's open, begin and fault (apps/os/device-owner.c, checked by checks/device-owner.c). */
static unsigned faults, fault_step, fault_detail;
static int os_owner_open(struct os_owner *o, unsigned op, void *arg) { return os_owner_call(o, op, arg); }
static void os_owner_begin(struct os_owner *o) { (void)o; }
static void os_owner_fault(struct os_owner *o, unsigned step, uint32_t detail)
{ (void)o; if (!faults++) { fault_step = step; fault_detail = detail; } }
static int os_quiesce_fault(struct os_quiesce *q, uint32_t s, uint32_t v, const void *c)
{ (void)c; if (!q->faults++) { q->site = s; q->value = v; } return 1; }
#include "../apps/os/i2c.c"

/* The controller is idle: its status register reads the idle code and both lines are high. */
static struct { uintptr_t address; uint32_t value; } registers[32];
static unsigned register_count;
static uint32_t *reg(uintptr_t a)
{
    for (unsigned i = 0; i < register_count; ++i) if (registers[i].address == a) return &registers[i].value;
    assert(register_count < 32);
    registers[register_count].address = a;
    return &registers[register_count++].value;
}
static uint64_t clock_us;
static unsigned masked, pin_releases, clock_releases;
static uint32_t os_owner_rd(uintptr_t a) { return *reg(a); }
static void os_owner_wr(uintptr_t a, uint32_t v) { *reg(a) = v; }
static uint64_t os_owner_now_us(void) { return clock_us; }
static void os_owner_sleep_us(uint64_t d) { clock_us += d; }
static int os_owner_update(uintptr_t a, uint32_t mask, uint32_t v)
{ *reg(a) = (*reg(a) & ~mask) | (v & mask); return (*reg(a) & mask) == (v & mask); }
static int os_owner_settle(int (*ready)(void *), void *c, uint64_t until, uint64_t step)
{ while (!ready(c)) { if (clock_us >= until) return 0; clock_us += step; } return 1; }
static int os_owner_gic_enable(const struct gicv3_spi *g) { (void)g; return 1; }
static int gic_fails;
static int os_owner_gic_disable(const struct gicv3_spi *g) { (void)g; ++masked; return !gic_fails; }
static int os_owner_clock_release(struct a733_clock_token *t)
{ if (!t->id) return 1; assert(t->id == 1); ++clock_releases; *t = (struct a733_clock_token){0}; return 1; }
static int os_owner_pins_release(struct a733_pin_lease_banked *l)
{ if (!l->id) return 1; assert(l->id == 1); ++pin_releases; *l = (struct a733_pin_lease_banked){0}; return 1; }
static int os_owner_clock(uint64_t o, a733_clock_mask_t s, a733_clock_mask_t e, struct a733_clock_token *t)
{ (void)o; (void)s; (void)e; (void)t; abort(); }
static int os_owner_pins(uint64_t o, const struct a733_pin_request_banked *r, unsigned n, struct a733_pin_lease_banked *l, int *x)
{ (void)o; (void)r; (void)n; (void)l; (void)x; abort(); }
static uint32_t os_owner_apb1_hz(a733_clock_mask_t *s) { (void)s; abort(); }
uint64_t ss_counter_ticks(void) { return clock_us * 24; }
uint64_t sunstone_deadline_now_us(void) { return clock_us; }
int sunstone_deadline_register(void) { return 1; }
void ss_fail(uint32_t s) { (void)s; abort(); }
int gicv3_spi_mask(const struct gicv3_spi *g) { (void)g; return 1; }
TaskHandle_t os_task_create_static_affinity_set(const void *space, TaskFunction_t entry, const char *name, uint32_t words,
    void *arg, UBaseType_t priority, StackType_t *stack, StaticTask_t *task, UBaseType_t affinity)
{ (void)space; (void)entry; (void)name; (void)words; (void)arg; (void)priority; (void)stack; (void)affinity; return task; }
static _Alignas(4096) StackType_t owner_stack[2048];
void *os_guarded_task_stack(uint32_t words) { (void)words; return owner_stack; }

int main(void)
{
    struct a733_pin_handoff pins = {0};
    assert(os_i2c_pins(&pins) && os_i2c_start());
    unsigned n[2], count = 0;
    for (unsigned i = 0; i < A733_I2C_BUS_COUNT && count < 2; ++i) if (routed_mask & (1u << i)) n[count++] = i;
    assert(count == 2);
    struct bus *bad = &buses[n[0]], *good = &buses[n[1]];
    bad->phase = FAULT;
    bad->fault = F_CLOSE_PINS; bad->fault_detail = 7;
    good->phase = OPEN;
    atomic_store(&good->live, 1);
    good->clock.id = good->pins.id = 1;
    a733_i2c_engine_init(&good->engine, &(struct a733_i2c_io){engine_read, engine_write, good});
    *reg(good->data->base + A733_I2C_STAT) = A733_I2C_STAT_IDLE;
    *reg(good->data->base + A733_I2C_LCR) = 0x3a;
    *reg(good->data->bgr) = good->data->gate | good->data->reset;

    /* A transfer is started by the submit call; a second submit finds it in flight, and a bus that is not open refuses. */
    struct ss_i2c_message message = {.address = 0x50, .flags = 0, .data = (uint8_t[]){1, 2}, .length = 2};
    struct call_args a = {.bus = n[1], .count = 1, .timeout_us = 1000, .messages = &message, .waiter = (void *)1};
    assert(dispatch(CALL_SUBMIT, &a) == 1 && atomic_load(&good->transfer) == ACTIVE);
    assert(dispatch(CALL_SUBMIT, &a) == 0);
    struct call_args refused = a;
    refused.bus = n[0];
    assert(dispatch(CALL_SUBMIT, &refused) == -1);
    /* The owner enforces the bound: it wakes at the deadline, not before, and the engine ends the transfer as a timeout. */
    assert(next_deadline() == 1000);
    clock_us = 999;
    abort_overdue();
    assert(atomic_load(&good->transfer) == ACTIVE && !wakes);
    clock_us = 1000;
    abort_overdue();
    assert(atomic_load(&good->transfer) == DONE && wakes == 1 && good->result.status == (int32_t)SS_I2C_TIMEOUT);
    assert(next_deadline() == OS_NO_DEADLINE_US);
    struct ss_i2c_result result;
    assert(ss_i2c_result(n[1], &result) == 1 && result.status == (int32_t)SS_I2C_TIMEOUT && ss_i2c_result(n[1], &result) == -1);

    /* The stop: the healthy bus is closed (interrupt masked, gate and reset closed, pins and clock returned), the faulted
     * one is left as it is and reported once, with its bus, step and detail. */
    assert(close_all() == -1);
    assert(good->phase == CLOSED && masked == 1 && pin_releases == 1 && clock_releases == 1);
    assert(!(*reg(good->data->bgr) & (good->data->gate | good->data->reset)));
    assert(bad->phase == FAULT && owner.quiesce.faults == 1);
    assert(owner.quiesce.site == (SUNSTONE_CRUMB_FAIL_RETURN | SUNSTONE_CRUMB_FAIL_BOARD << 12 | 0x911));
    assert(owner.quiesce.value == (n[0] | F_CLOSE_PINS << 8 | 7u << 16));
    /* A bus that cannot be closed is this device's fault when it happens, not only at a stop: the owner reports it with the
     * bus's own first failure, and the transfers of the other buses go on. */
    assert(!faults);
    good->phase = OPEN;
    good->clock.id = good->pins.id = 1;
    gic_fails = 1;
    assert(dispatch(CALL_CLOSE, &(struct call_args){.bus = n[1]}) == -1 && good->phase == FAULT);
    assert(faults == 1 && fault_step == good->fault && fault_step == F_CLOSE_GIC);
    puts("PASS I2C service: the owner bounds a transfer, and a stop closes the healthy bus before it reports the faulted one");
}
