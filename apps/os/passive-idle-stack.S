#include "FreeRTOSConfig.h"
#include "portmacro.h"

/* The native build writes the verified size after linking the image. */
.section .rodata.os_passive_idle_stack_bytes, "aR", %progbits
.balign 4
.global os_passive_idle_stack_bytes
.type os_passive_idle_stack_bytes, %object
os_passive_idle_stack_bytes:
    .word 0
.size os_passive_idle_stack_bytes, .-os_passive_idle_stack_bytes
.global os_task_stack_alignment
.set os_task_stack_alignment, portBYTE_ALIGNMENT

/* stack_macros.h checks the saved SP is above the bottom and, in mode 2,
 * reads the bottom four uint32_t fill words. AArch64 aligns SP to 16. */
.global os_task_stack_check_bytes
#if configCHECK_FOR_STACK_OVERFLOW
.set os_task_stack_check_bytes, 16
#else
.set os_task_stack_check_bytes, 0
#endif

.section .note.GNU-stack, "", %progbits
