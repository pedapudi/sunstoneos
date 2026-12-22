/* Image-side measurement for the sustained sweep. The pinned reader and
 * its local timer use the same counter. No other CPU writes these stamps. */
#include "FreeRTOS.h"
#include "task.h"
#include "wake.h"

extern void __real_ss_kernel_local_timer_irq(void);
extern BaseType_t __real_ssKernelOwnerIRQExit(void);
extern void __real_vTaskSwitchContext(BaseType_t core);
extern int __real_ss_kernel_notify_take_until(UBaseType_t index, uint64_t key);

/* The port and IRQ accounting keep IRQs masked from the vector through
 * timer dispatch. Copy this CPU's entry before any later IRQ can reuse it. */
_Alignas(64) volatile uint64_t accel_irq_entry;

static uint64_t counter(void)
{
    uint64_t ticks;
    __asm__ volatile("isb\n mrs %0,cntpct_el0" : "=r"(ticks) :: "memory");
    return ticks;
}

void __wrap_ss_kernel_local_timer_irq(void)
{
    if (portGET_CORE_ID() == CONTROL_CORE) {
        const uint64_t entry = counter();
        uint64_t compare, control;
        __asm__ volatile("mrs %0,cntp_cval_el0\n mrs %1,cntp_ctl_el0" : "=r"(compare), "=r"(control));
        /* PPI30 may be stale or belong to an earlier slice. Require an
         * enabled, unmasked, expired compare for this release. */
        if ((control & 7) == 5 && compare == control_stamps.due && entry >= compare && !control_stamps.dispatch) {
            control_stamps.vector = accel_irq_entry;
            control_stamps.dispatch = entry;
        }
    }
    __real_ss_kernel_local_timer_irq();
}

/* The outer IRQ calls the owner after EOI. A return of pdTRUE requests
 * a switch. The port saves the outgoing frame before vTaskSwitchContext
 * and restores the incoming frame after it. Reject a deferred switch or
 * a second selection between the timer and the reader. */
BaseType_t __wrap_ssKernelOwnerIRQExit(void)
{
    const BaseType_t result = __real_ssKernelOwnerIRQExit();
    const uint64_t task = ullPortGetTaskRegister();
    if ((uint8_t)(task >> portTASK_REGISTER_CORE_SHIFT) == CONTROL_CORE &&
        control_stamps.due && control_stamps.dispatch && !control_stamps.serviced) {
        const uintptr_t interrupted = task & portTASK_REGISTER_TCB_MASK;
        control_stamps.serviced = result == pdTRUE && interrupted == (uintptr_t)control_stamps.competitor
            ? counter() : UINT64_MAX;
    }
    return result;
}

void __wrap_vTaskSwitchContext(BaseType_t core)
{
    if (core != CONTROL_CORE || !control_stamps.due || !control_stamps.dispatch || control_stamps.resumed) {
        __real_vTaskSwitchContext(core);
        return;
    }
    control_stamps.saved = control_stamps.saved ? UINT64_MAX : counter();
    __real_vTaskSwitchContext(core);
    control_stamps.selected = counter();
}

int __wrap_ss_kernel_notify_take_until(UBaseType_t index, uint64_t key)
{
    const int outcome = __real_ss_kernel_notify_take_until(index, key);
    if (outcome == 2 && portGET_CORE_ID() == CONTROL_CORE && control_stamps.due == key) {
        const uint64_t resumed = counter();
        /* A second task could wait for the same counter value. */
        if ((uintptr_t)control_stamps.task == (ullPortGetTaskRegister() & portTASK_REGISTER_TCB_MASK))
            control_stamps.resumed = resumed;
    }
    return outcome;
}
