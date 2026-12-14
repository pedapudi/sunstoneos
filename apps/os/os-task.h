#ifndef SUNSTONE_OS_TASK_H
#define SUNSTONE_OS_TASK_H
/* OS-side task creation with the address space as an argument (include/os_space.h). space is the tag of an application's
 * space, or null for a task of the OS, which runs in the kernel's table whoever creates it. */
#include "FreeRTOS.h"
#include "task.h"
#include "sunstone_task_stack.h"
int os_scheduler_tasks_prepare(void);
TaskHandle_t os_guarded_task_create_runtime(TaskFunction_t entry, const char *name, uint32_t words,
    void *arg, UBaseType_t priority, StaticTask_t *tcb, UBaseType_t affinity, StackType_t **stack);
TaskHandle_t os_task_create_static_affinity_set(const void *space,TaskFunction_t entry,const char *name,uint32_t stack_words,
    void *arg,UBaseType_t priority,StackType_t *stack,StaticTask_t *tcb,UBaseType_t affinity);
TaskHandle_t os_task_create_static(const void *space,TaskFunction_t entry,const char *name,uint32_t stack_words,
    void *arg,UBaseType_t priority,StackType_t *stack,StaticTask_t *tcb);

static inline __attribute__((always_inline)) TaskHandle_t os_guarded_task_create_words(TaskFunction_t entry, const char *name, uint32_t words,
    void *arg, UBaseType_t priority, StaticTask_t *tcb)
{
    StackType_t *stack = os_guarded_task_stack(words);
    return stack ? os_task_create_static(NULL, entry, name, words, arg, priority, stack, tcb) : NULL;
}

static inline __attribute__((always_inline)) TaskHandle_t os_guarded_task_create_affinity_words(TaskFunction_t entry, const char *name, uint32_t words,
    void *arg, UBaseType_t priority, StaticTask_t *tcb, UBaseType_t affinity)
{
    StackType_t *stack = os_guarded_task_stack(words);
    return stack ? os_task_create_static_affinity_set(NULL, entry, name, words, arg, priority, stack, tcb, affinity) : NULL;
}

#define os_guarded_task_create(entry, name, words, arg, priority, tcb) \
    os_guarded_task_create_words(entry, name, OS_TASK_STACK_WORDS(entry, words), arg, priority, tcb)
#define os_guarded_task_create_affinity(entry, name, words, arg, priority, tcb, affinity) \
    os_guarded_task_create_affinity_words(entry, name, OS_TASK_STACK_WORDS(entry, words), arg, priority, tcb, affinity)
#endif
