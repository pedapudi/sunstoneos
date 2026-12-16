/* The stop of the real I2C service (apps/os/i2c.c) with one bus faulted: the owner closes the other bus before the fault
 * is reported. RTOS, lease providers and MMIO are modeled; no transfer runs. */
#include <assert.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "a733_clock_leases.h"
#include "a733_counter_clock.h"
#include "a733_pins.h"
#include "sunstone_app.h"
#include "sunstone_i2c.h"
#include "../apps/os/os-task.h"
#define SUNSTONE_OS_H
#define SUNSTONE_OS_APPLICATION_H
#define SUNSTONE_BOARD_APPLICATION_PRIVATE_H
#define SUNSTONE_A733_PLATFORM_LOCKS_H
#define SUNSTONE_A733_MMIO_H
#define pdFALSE 0
#define portYIELD_FROM_ISR(x) ((void)(x))
struct a733_platform_locks { unsigned held; };
enum a733_platform_lock { A733_PLATFORM_REGISTER_LOCK };
static struct { struct { struct a733_counter_clock counter; struct a733_clock_leases clocks;
    struct a733_pins pins; struct a733_platform_locks locks; } shared; } providers;
static uint64_t clock_us;
static unsigned masked, pin_releases, clock_releases;
static uint32_t a733_mmio_read32_dsb_sy_both(uintptr_t);
static void a733_mmio_write32_dsb_sy_both(uintptr_t, uint32_t);
static int a733_platform_lock_enter(struct a733_platform_locks *l, enum a733_platform_lock k, uint64_t t)
{ (void)k; (void)t; assert(!l->held); l->held = 1; return 1; }
static void a733_platform_lock_leave(struct a733_platform_locks *l, enum a733_platform_lock k)
{ (void)k; assert(l->held); l->held = 0; }
TaskHandle_t xTaskGetCurrentTaskHandle(void) { return (void *)1; }
static void xTaskNotifyGive(TaskHandle_t t) { (void)t; }
static void vTaskSuspend(TaskHandle_t t) { (void)t; abort(); }
enum os_service { OS_SERVICE_I2C };
static int os_service_started(enum os_service s) { (void)s; return 1; }
static int os_service_open(enum os_service s) { (void)s; return 0; }
static void os_service_ready(enum os_service s) { (void)s; }
static void os_application_wake_task(TaskHandle_t t) { (void)t; }
static void os_application_wake_task_from_isr(TaskHandle_t t, long *w) { (void)t; *w = 0; }
static int os_application_wait_unless(uint64_t t, int (*p)(void)) { (void)t; (void)p; return 1; }
static void board_fail_at(uint32_t s, uint32_t v, const void *c) { (void)s; (void)v; (void)c; abort(); }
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
static uint32_t a733_mmio_read32_dsb_sy_both(uintptr_t a) { return *reg(a); }
static void a733_mmio_write32_dsb_sy_both(uintptr_t a, uint32_t v) { *reg(a) = v; }
static jmp_buf idle_wait;
uint64_t ss_counter_ticks(void) { return clock_us * 24; }
uint64_t sunstone_deadline_now_us(void) { return clock_us; }
int sunstone_deadline_wait_until(uint64_t t) { if (t > clock_us + 1000000) longjmp(idle_wait, 1); clock_us = t; return 1; }
int sunstone_deadline_register(void) { return 1; }
int a733_counter_clock_now(void *c, uint64_t *t) { (void)c; *t = clock_us; return 1; }
void ss_fail(uint32_t s) { (void)s; abort(); }
int gicv3_spi_mask(const struct gicv3_spi *g) { (void)g; ++masked; return 1; }
int gicv3_spi_masked(const struct gicv3_spi *g) { (void)g; return 1; }
int gicv3_spi_rearm(const struct gicv3_spi *g) { (void)g; return 1; }
enum a733_clock_result a733_clock_acquire(struct a733_clock_leases *l, uint64_t o, a733_clock_mask_t s,
    a733_clock_mask_t e, uint64_t t, struct a733_clock_token *token)
{ (void)l; (void)o; (void)s; (void)e; (void)t; (void)token; abort(); }
enum a733_clock_result a733_clock_release(struct a733_clock_leases *l, const struct a733_clock_token *token, uint64_t t)
{ (void)l; (void)t; assert(token->id == 1); ++clock_releases; return A733_CLOCK_OK; }
enum a733_pins_result a733_pins_acquire_banked(struct a733_pins *p, uint64_t o, const struct a733_pin_request_banked *r,
    size_t n, struct a733_pin_lease_banked *lease, uint64_t t)
{ (void)p; (void)o; (void)r; (void)n; (void)lease; (void)t; abort(); }
enum a733_pins_result a733_pins_release_banked(struct a733_pins *p, struct a733_pin_lease_banked *l, unsigned q, uint64_t t)
{ (void)p; (void)t; assert(l->id == 1 && q); ++pin_releases; return A733_PINS_OK; }
int os_quiesce_register(struct os_quiesce *q) { (void)q; return 1; }
int os_quiesce_fault(struct os_quiesce *q, uint32_t s, uint32_t v, const void *c)
{ (void)q; (void)s; (void)v; (void)c; return 1; }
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
    atomic_store(&bad->phase, FAULT);
    atomic_store(&good->phase, OPEN);
    atomic_store(&good->live, 1);
    good->clock.id = good->pins.id = 1;
    a733_i2c_engine_init(&good->engine, &(struct a733_i2c_io){engine_read, engine_write, good});
    *reg(good->data->base + A733_I2C_STAT) = A733_I2C_STAT_IDLE;
    *reg(good->data->base + A733_I2C_LCR) = 0x3a;
    *reg(good->data->bgr) = good->data->gate | good->data->reset;
    assert(quiesce_step(&i2c_quiesce) == OS_QUIESCE_PENDING);
    if (!setjmp(idle_wait)) owner_task_body();
    assert(atomic_load(&good->phase) == CLOSED && masked == 1 && pin_releases == 1 && clock_releases == 1);
    assert(!(*reg(good->data->bgr) & (good->data->gate | good->data->reset)));
    assert(quiesce_step(&i2c_quiesce) == OS_QUIESCE_FAULT && atomic_load(&bad->phase) == FAULT);
    puts("PASS I2C service: a stop closes the healthy bus before it reports the faulted one");
}
