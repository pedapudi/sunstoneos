#include "sunstone_latency.h"
#include "os-task.h"

/* Built into the OS core: the application may not name OS task creation. */
void *ss_latency_os_task_create(void (*entry)(void *), const char *name, uint32_t stack_words, void *arg,
                                unsigned long priority, void *stack, void *tcb, unsigned long affinity)
{
    return os_task_create_static_affinity_set(NULL, entry, name, stack_words, arg, (UBaseType_t)priority,
                                              (StackType_t *)stack, (StaticTask_t *)tcb, (UBaseType_t)affinity);
}
