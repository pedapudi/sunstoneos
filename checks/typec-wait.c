/* Host model of the Type-C provider's wait for the FUSB302 interrupt (apps/os/typec-wait.h, compiled as written).
 *
 * Modeled: time; the pin manager's answer to the interrupt arm; the distributor's pending disable; the precise wait,
 * which returns at its deadline, plus `preempt_us` in which core 0 ran something else. The provider's poll is the LOOK
 * state's: it waits for the interrupt and has no deadline of its own. No hardware is accessed.
 *
 * TYPEC_WAIT_MUTANT makes every busy answer of the pin manager count as a pending distributor. */
#include "../apps/os/board-slots.h"
#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef void *TaskHandle_t;
typedef unsigned UBaseType_t;
typedef int BaseType_t;
#define pdFALSE 0
#define pdTRUE 1
#define portMAX_DELAY UINT32_MAX
static unsigned critical;
#define taskENTER_CRITICAL() (++critical)
#define taskEXIT_CRITICAL() (--critical)
#define taskENTER_CRITICAL_FROM_ISR() (++critical, 0u)
#define taskEXIT_CRITICAL_FROM_ISR(saved) ((void)(saved), --critical)
#define portYIELD_FROM_ISR(woken) ((void)(woken))
#define taskYIELD() ((void)0)
static void vTaskDelay(unsigned t) { (void)t; assert(0); }
static unsigned ulTaskNotifyTake(int clear, uint32_t t) { (void)clear; (void)t; assert(0); return 0; }
static unsigned notifications;
static void xTaskNotifyGive(TaskHandle_t t) { (void)t; ++notifications; }
static void vTaskNotifyGiveFromISR(TaskHandle_t t, BaseType_t *w) { (void)t; *w = pdTRUE; }
#define OS_NO_DEADLINE_US (UINT64_MAX/24)
enum { BOARD_SERVICE_PMIC, BOARD_SERVICE_USB0, BOARD_SERVICE_TYPEC, BOARD_SERVICE_POWER };
enum { A733_TWI_IDLE, A733_TWI_BEGIN, A733_TWI_WAIT };
struct a733_typec { uint64_t wait_until; unsigned wait_irq; struct { uint64_t provider; unsigned pd_ma; } published; atomic_uint revoked; };
struct a733_typec_native { struct a733_typec provider; struct { unsigned state; } bus; uint32_t rate_hz; };
static struct { struct a733_typec_native typec; TaskHandle_t handles[BOARD_SLOT_COUNT]; } board;
static void a733_typec_revoke(struct a733_typec *s) { atomic_store(&s->revoked, 1); }

static uint64_t now_us = 1000;
static unsigned sleeps, preempt_us, pin_busy, pin_fault, rwp_pending;
static uint64_t slept_until;
uint64_t a733_smp_counter(void) { return now_us * 24; }
static int board_service_deadline_register(unsigned s) { return s == BOARD_SERVICE_TYPEC; }
static int board_service_blocked_until(unsigned s, uint64_t d) { return s == BOARD_SERVICE_TYPEC && d == OS_NO_DEADLINE_US; }
static int a733_typec_native_irq_arm(struct a733_typec_native *n, uint64_t deadline);
#include "../apps/os/typec-wait.h"

enum sunstone_deadline_result sunstone_deadline_wait_until(uint64_t until)
{
    ++sleeps; slept_until = until;
    if (until < OS_NO_DEADLINE_US) now_us = until + preempt_us;
    return SUNSTONE_DEADLINE_EXPIRED;
}
int gicv3_spi_mask(const struct gicv3_spi *s) { assert(s->intid == 230 && critical); return 1; }
int gicv3_spi_rearm(const struct gicv3_spi *s)
{
    assert(s->intid == 230 && critical);
    if (rwp_pending) { --rwp_pending; return 0; }
    return 1;
}
static int a733_typec_native_irq_arm(struct a733_typec_native *n, uint64_t deadline)
{
    assert(n == &board.typec && deadline == now_us + TYPEC_PIN_US);
    if (pin_fault) return -1;
#ifdef TYPEC_WAIT_MUTANT
    if (pin_busy) { --pin_busy; ++rwp_pending; return 1; }
#endif
    if (pin_busy) { --pin_busy; return 0; }
    return 1;
}
/* Polls until the provider sleeps on the interrupt alone, or is revoked. */
static void run(const char *name, unsigned busy, unsigned fault, unsigned pending, unsigned preempt)
{
    memset(&board, 0, sizeof(board)); memset(&typec_wait, 0, sizeof(typec_wait));
    typec_wait.masked = 1; sleeps = 0; slept_until = 0;
    pin_busy = busy; pin_fault = fault; rwp_pending = pending; preempt_us = preempt;
    typec_owner_bind(BOARD_SERVICE_TYPEC);
    const uint64_t began = now_us;
    for (unsigned i = 0; i < 100000 && slept_until != OS_NO_DEADLINE_US && !atomic_load(&board.typec.provider.revoked); ++i) {
        board.typec.provider.wait_until = UINT64_MAX; board.typec.provider.wait_irq = 1;
        typec_provider_wait(1);
        assert(!critical);
    }
    printf("{\"case\": \"%s\", \"revoked\": %u, \"armed\": %d, \"sleeps\": %u, \"us\": %llu}\n", name,
           atomic_load(&board.typec.provider.revoked), !typec_wait.masked && slept_until == OS_NO_DEADLINE_US, sleeps,
           (unsigned long long)(now_us - began));
}
int main(void)
{
    board.handles[BOARD_SLOT_USB2]=&board;
    board.typec.provider.published.provider=1;
    typec_host_notify();
    board.typec.provider.published.pd_ma=1200;
    typec_host_notify();typec_host_notify();
    assert(notifications==2);
    board.typec.provider.published.pd_ma=400;
    typec_host_notify();
    assert(notifications==3);
    run("armed-at-once", 0, 0, 0, 0);
    run("pins-busy-twice-around-a-preemption", 2, 0, 0, 1500);
    run("pins-busy-10-ms", 200, 0, 0, 0);
    run("distributor-pending-twice-around-a-preemption", 0, 0, 2, 1500);
    run("distributor-stalled", 0, 0, 1000000, 0);
    run("pin-fault", 0, 1, 0, 0);
    return 0;
}
