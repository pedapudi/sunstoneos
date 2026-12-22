/* Image-side measurement for the sustained sweep. The pinned reader and
 * its local timer use the same counter. No other CPU writes these stamps. */
#include "FreeRTOS.h"
#include "task.h"
#include "wake.h"

extern void __real_ss_kernel_local_timer_irq(void);
extern int __real_ss_kernel_notify_take_until(UBaseType_t index, uint64_t key);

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
        if ((control & 7) == 5 && compare == control_stamps.due && entry >= compare && !control_stamps.dispatch)
            control_stamps.dispatch = entry;
    }
    __real_ss_kernel_local_timer_irq();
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
