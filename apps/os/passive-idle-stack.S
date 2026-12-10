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

.section .note.GNU-stack, "", %progbits
