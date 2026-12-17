#ifndef SUNSTONE_TASK_STACK_H
#define SUNSTONE_TASK_STACK_H

#include <stdint.h>

/* Reserve a permanent OS task stack above an invalid guard page. Call from EL1
 * before making the task runnable. The depth is in AArch64 stack words. */
void *os_guarded_task_stack(uint32_t words);

#endif
