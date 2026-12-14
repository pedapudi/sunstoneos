/* Case 32 of checks/os-npu-service.py: the calls that the NPU's open makes (apps/os/npu.c construct and the bootstrap).
 * An NPU the application has not opened must make none of them, so each stops the program. */
#include <stdio.h>
#include <stdlib.h>
#define TRAP(name) void name(void) { fprintf(stderr, "unopened NPU start reached " #name "\n"); abort(); }
/* The graph pack path of the open: an unopened NPU reads neither the application's pack nor its graph index. */
#include "application.h"
const struct ss_application ss_application;
TRAP(os_npu_index_check)
TRAP(os_npu_index_entry)
TRAP(os_npu_index_copy)
TRAP(a733_npu_startup_init)
TRAP(os_npu_client_task)
TRAP(os_npu_complete)
TRAP(os_npu_irq_bind)
TRAP(os_npu_sdk_bind)
