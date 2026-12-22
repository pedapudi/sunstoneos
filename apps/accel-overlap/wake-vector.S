#include "wake.h"

/* apps/os/continue.S branches here with IRQs masked and SP_EL1 active.
 * Preserve the interrupted registers before using either. The real port
 * saves SPSR_EL1, which already holds the interrupted condition flags. */
.section .text.__wrap_FreeRTOS_IRQ_Handler,"ax",%progbits
.global __wrap_FreeRTOS_IRQ_Handler
.type __wrap_FreeRTOS_IRQ_Handler,%function
__wrap_FreeRTOS_IRQ_Handler:
    stp x0, x1, [sp, #-16]!
    isb
    mrs x0, cntpct_el0
    mrs x1, tpidr_el1
    and x1, x1, #255
    cmp x1, #CONTROL_CORE
    b.ne 1f
    adrp x1, accel_irq_entry
    str x0, [x1, :lo12:accel_irq_entry]
1:  ldp x0, x1, [sp], #16
    b __real_FreeRTOS_IRQ_Handler
.size __wrap_FreeRTOS_IRQ_Handler, .-__wrap_FreeRTOS_IRQ_Handler
