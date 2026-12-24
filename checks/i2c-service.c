/* Run the I2C service and engine with modeled RTOS, owner, lease and MMIO providers. Check result ownership,
 * transfer deadlines, cancellation and closure during shutdown. */
#include <assert.h>
#include "register_latency.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "a733_clock_leases.h"
#include "a733_pins.h"
#include "gicv3_spi.h"
#include "sunstone_deadline.h"
#include "sunstone_app.h"
#include "sunstone_i2c.h"
#include "../apps/os/os-services.h"
#include "../apps/os/os-task.h"
#define SUNSTONE_OS_H
#define SUNSTONE_OS_APPLICATION_H
#define SUNSTONE_BOARD_APPLICATION_PRIVATE_H
#define SUNSTONE_OS_DEVICE_OWNER_H
#define pdFALSE 0
#define portYIELD_FROM_ISR(x) ((void)(x))
#undef taskENTER_CRITICAL
#undef taskEXIT_CRITICAL
static int critical;
static void (*before_lock)(void *);
static void (*after_unlock)(void *);
static void *switch_context;
static void run_once(void (**hook)(void *))
{
    if (*hook) {
        void (*run)(void *) = *hook;
        *hook = NULL;
        run(switch_context);
    }
}
static void enter_critical(void)
{
    assert(!critical);
    run_once(&before_lock);
    critical = 1;
}
static void exit_critical(void)
{
    assert(critical);
    critical = 0;
    run_once(&after_unlock);
}
#define taskENTER_CRITICAL() enter_critical()
#define taskEXIT_CRITICAL() exit_critical()
struct os_quiesce { unsigned faults; uint32_t site, value; };
struct os_owner_call;
struct os_owner { TaskHandle_t task; unsigned priority; struct os_owner_call *head, *tail; struct os_quiesce quiesce; uint64_t bound_us; };
#define OS_OWNER_LEASE_US 50000u
#define OS_OWNER_LOCK_US 10000u
enum os_quiesce_owner { OS_QUIESCE_I2C };
static StaticTask_t clients[2];
static TaskHandle_t current_task = &clients[0];
TaskHandle_t xTaskGetCurrentTaskHandle(void) { return current_task; }
static unsigned task_wakes, irq_wakes;
static TaskHandle_t woken_task;
static void os_application_wake_task(TaskHandle_t t) { woken_task = t; ++task_wakes; }
static void os_application_wake_task_from_isr(TaskHandle_t t, long *w) { woken_task = t; ++irq_wakes; *w = 0; }
static int wait_ready;
static int os_application_wait_unless(uint64_t t, int (*p)(void)) { (void)t; wait_ready = p(); return 1; }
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
static int os_owner_call(struct os_owner *o, unsigned op, void *arg);
/* The device owner's open, begin and fault (apps/os/device-owner.c, checked by checks/device-owner.c). */
static unsigned faults, fault_step, fault_detail;
static int os_owner_open(struct os_owner *o, unsigned op, void *arg) { return os_owner_call(o, op, arg); }
static void os_owner_begin(struct os_owner *o) { (void)o; }
static void os_owner_fault(struct os_owner *o, unsigned step, uint32_t detail)
{ (void)o; if (!faults++) { fault_step = step; fault_detail = detail; } }
static int os_quiesce_fault(struct os_quiesce *q, uint32_t s, uint32_t v, const void *c)
{ (void)c; if (!q->faults++) { q->site = s; q->value = v; } return 1; }
#include "../apps/os/i2c.c"

static int os_owner_call(struct os_owner *o, unsigned op, void *arg) { assert(o == &owner); return dispatch(op, arg); }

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
static struct register_latency stop;
static uintptr_t stop_control;
static uint32_t os_owner_rd(uintptr_t a)
{
    if (a == stop_control) *reg(a) = reg_latency_apply(&stop, clock_us, *reg(a));
    return *reg(a);
}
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
static _Alignas(4096) StackType_t owner_stack[4096];
void *os_guarded_task_stack(uint32_t words) { (void)words; return owner_stack; }

static void model_open(struct bus *b)
{
    b->phase = OPEN;
    b->want_rate = 100000;
    atomic_store(&b->live, 1);
    b->clock.id = b->pins.id = 1;
    a733_i2c_engine_init(&b->engine, &(struct a733_i2c_io){engine_read, engine_write, b});
    *reg(b->data->base + A733_I2C_CNTR) = A733_I2C_CNTR_BUS_EN | A733_I2C_CNTR_INT_EN;
    *reg(b->data->base + A733_I2C_STAT) = A733_I2C_STAT_IDLE;
    *reg(b->data->base + A733_I2C_LCR) = 0x3a;
    *reg(b->data->bgr) = b->data->gate | b->data->reset;
}

static void model_interrupt(unsigned bus, uint32_t status)
{
    const uintptr_t base = buses[bus].data->base;
    *reg(base + A733_I2C_STAT) = status;
    *reg(base + A733_I2C_CNTR) = A733_I2C_CNTR_BUS_EN | A733_I2C_CNTR_INT_EN | A733_I2C_CNTR_FLAG;
    irq(bus);
}

static void nack_interrupt(void *context) { model_interrupt(*(const unsigned *)context, 0x20); }

static void submit_after_collection(void *context)
{
    const unsigned bus = *(const unsigned *)context;
    static const struct ss_i2c_message probe = {.address = 0x51};
    current_task = &clients[1];
    /* The timeout result can be collected before STOP completes. No new START until both lines recover. */
    const uintptr_t base = buses[bus].data->base;
    stop_control = base + A733_I2C_CNTR;
    assert(*reg(stop_control) & A733_I2C_CNTR_STOP);
    *reg(stop_control) &= ~A733_I2C_CNTR_FLAG; /* write-one-to-clear */
    reg_latency_schedule(&stop, clock_us, 1, A733_I2C_CNTR_STOP, 0);
    assert(ss_i2c_submit(bus, &probe, 1, 1000) == -1 && (*reg(stop_control) & A733_I2C_CNTR_STOP));
    clock_us++;
    *reg(base + A733_I2C_LCR) &= ~A733_I2C_LCR_SDA;
    assert(ss_i2c_submit(bus, &probe, 1, 1000) == -1 && !stop.pending);
    assert(next_deadline() == OS_NO_DEADLINE_US && !irq_wakes && task_wakes == 1);
    *reg(base + A733_I2C_LCR) |= A733_I2C_LCR_SDA;
    assert(ss_i2c_submit(bus, &probe, 1, 1000) == 1);
    model_interrupt(bus, 0x08); /* START sent */
    /* The IRQ finishes after the deadline scan observes ACTIVE and before the abort takes the lock. */
    clock_us += 1000;
    before_lock = nack_interrupt;
    abort_overdue();
    assert(!before_lock && task_wakes == 1);
    assert(irq_wakes == 1 && woken_task == &clients[1]);
    current_task = &clients[0];
}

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
    model_open(good);

    /* A transfer is started by the submit call; a second submit finds it in flight, and a bus that is not open refuses. */
    struct ss_i2c_message message = {.address = 0x50, .flags = 0, .data = (uint8_t[]){1, 2}, .length = 2};
    assert(ss_i2c_submit(n[1], &message, 1, 1000) == 1 && atomic_load(&good->transfer) == ACTIVE);
    assert(ss_i2c_claim(n[1], 100000) == -1 && ss_i2c_open(n[1], 400000) == -1);
    assert(ss_i2c_open(n[1], 100000) == 1 && atomic_load(&good->transfer) == ACTIVE);
    struct ss_i2c_result result = {.status = -1};
    assert(ss_i2c_result(n[1], &result) == 0 && result.status == -1);
    ss_i2c_wait(100);
    assert(!wait_ready);
    current_task = &clients[1];
    assert(ss_i2c_submit(n[1], &message, 1, 1000) == 0);
    assert(ss_i2c_submit(n[0], &message, 1, 1000) == -1);
    assert(ss_i2c_result(n[1], &result) == -1 && result.status == -1);
    /* The owner enforces the bound: it wakes at the deadline, not before, and the engine ends the transfer as a timeout. */
    assert(next_deadline() == 1000);
    clock_us = 999;
    abort_overdue();
    assert(atomic_load(&good->transfer) == ACTIVE && !task_wakes);
    clock_us = 1000;
    abort_overdue();
    assert(atomic_load(&good->transfer) == DONE && task_wakes == 1 && woken_task == &clients[0]);
    assert(next_deadline() == OS_NO_DEADLINE_US);
    assert(ss_i2c_submit(n[1], &message, 1, 1000) == 0);
    assert(ss_i2c_result(n[1], &result) == -1 && result.status == -1);
    ss_i2c_wait(100);
    assert(wait_ready);
    current_task = &clients[0];
    ss_i2c_wait(100);
    assert(wait_ready);

    /* Schedule another caller's complete transfer as soon as collection releases the critical section. */
    switch_context = &n[1];
    after_unlock = submit_after_collection;
    assert(ss_i2c_result(n[1], &result) == 1 && !after_unlock);
    assert(result.status == SS_I2C_TIMEOUT && result.started_ticks == 0 && result.finished_ticks == 1000 * 24);
    assert(ss_i2c_result(n[1], &result) == -1);
    current_task = &clients[1];
    assert(ss_i2c_result(n[1], &result) == 1 && result.status == SS_I2C_NACK_ADDRESS && result.hardware_status == 0x20);
    assert(result.started_ticks == 1001 * 24 && result.finished_ticks == 2001 * 24);
    assert(ss_i2c_result(n[1], &result) == -1);

    /* Closing an active transfer wakes its submitter and discards its slot after the controller is closed. */
    uint8_t byte = 0;
    const struct ss_i2c_message read = {.address = 0x52, .flags = SS_I2C_READ, .data = &byte, .length = 1};
    assert(ss_i2c_submit(n[1], &read, 1, 1000) == 1);
    assert(ss_i2c_result(n[1], &result) == 0);
    current_task = &clients[0];
    *reg(good->data->base + A733_I2C_STAT) = A733_I2C_STAT_IDLE;
    assert(ss_i2c_close(n[1]) == 1 && good->phase == CLOSED);
    assert(task_wakes == 2 && woken_task == &clients[1] && !good->engine.active);
    model_interrupt(n[1], 0x58); /* Late interrupt after closure */
    assert(irq_wakes == 1 && byte == 0 && atomic_load(&good->strays) == 1);
    current_task = &clients[1];
    /* This submitter observed ACTIVE before close and registers its wait after the close wake. */
    ss_i2c_wait(100);
    assert(wait_ready);
    assert(ss_i2c_result(n[1], &result) == -1);
    model_open(good);
    current_task = &clients[0];
    assert(ss_i2c_submit(n[1], &read, 1, 1000) == 1);
    current_task = &clients[1];
    assert(ss_i2c_result(n[1], &result) == -1 && next_deadline() == 3001);
    ss_i2c_wait(100);
    assert(wait_ready);

    /* The stop: the healthy bus is closed (interrupt masked, gate and reset closed, pins and clock returned), the faulted
     * one is left as it is and reported once, with its bus, step and detail. */
    assert(close_all() == -1);
    assert(good->phase == CLOSED && masked == 2 && pin_releases == 2 && clock_releases == 2);
    assert(task_wakes == 3 && woken_task == &clients[0]);
    assert(!(*reg(good->data->bgr) & (good->data->gate | good->data->reset)));
    assert(bad->phase == FAULT && owner.quiesce.faults == 1);
    assert(owner.quiesce.site == (SUNSTONE_CRUMB_FAIL_RETURN | SUNSTONE_CRUMB_FAIL_BOARD << 12 | 0x911));
    assert(owner.quiesce.value == (n[0] | F_CLOSE_PINS << 8 | 7u << 16));
    /* A bus that cannot be closed is this device's fault when it happens, not only at a stop: the owner reports it with the
     * bus's own first failure, and the transfers of the other buses go on. */
    assert(!faults);
    model_open(good);
    assert(ss_i2c_submit(n[1], &message, 1, 1000) == 1);
    gic_fails = 1;
    assert(ss_i2c_close(n[1]) == -1 && good->phase == FAULT);
    assert(faults == 1 && fault_step == good->fault && fault_step == F_CLOSE_GIC);
    assert(ss_i2c_result(n[1], &result) == 1 && result.status == SS_I2C_TIMEOUT);
    assert(pin_releases == 2 && clock_releases == 2);
    puts("PASS I2C service: task-owned collection, immediate slot reuse, targeted wakes, deadlines and cancellation");
}
