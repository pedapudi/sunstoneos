#include "FreeRTOSConfig.h"
#include "portmacro.h"

/* The native build writes the verified sizes after linking the image. */
.section .rodata.os_linked_stack_bytes, "aR", %progbits
.balign 4
.macro stack_size name
.global \name
.type \name, %object
\name:
    .word 0
.size \name, .-\name
.endm
stack_size os_passive_idle_stack_bytes
stack_size os_primary_idle_stack_bytes
stack_size os_main_app_stack_bytes
stack_size os_gpu_peer_stack_bytes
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
