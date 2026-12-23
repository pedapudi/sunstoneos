#ifndef SUNSTONE_OS_TASK_H
#define SUNSTONE_OS_TASK_H
/* OS-side task creation with the address space as an argument (include/os_space.h). space is the tag of an application's
 * space, or null for a task of the OS, which runs in the kernel's table whoever creates it. */
#include "FreeRTOS.h"
#include "task.h"
#include "a733_rt_partition.h"
#include "sunstone_task_stack.h"
int os_scheduler_tasks_prepare(void);
/* Elastic A55 pool for heavy movable OS owners (apps/os/elastic-pool.c): cores 1..5 minus declared real-time cores,
 * and minus core 1 (OS_NPU_CORE) while the NPU is open or statically declared. Weak declarations let standalone host
 * checks that do not link elastic-pool.c fall back to a733_rt_effective_app_mask(). */
uint32_t os_elastic_pool_mask(void) __attribute__((weak));
void os_elastic_pool_register(TaskHandle_t task) __attribute__((weak));
void os_elastic_pool_exclude_npu(int exclude) __attribute__((weak));
static inline UBaseType_t os_elastic_affinity(void)
{
    return (UBaseType_t)(os_elastic_pool_mask ? os_elastic_pool_mask() : a733_rt_effective_app_mask());
}
static inline void os_elastic_track(TaskHandle_t task)
{
    if (task && os_elastic_pool_register) os_elastic_pool_register(task);
}
static inline void os_elastic_exclude_npu(int exclude)
{
    if (os_elastic_pool_exclude_npu) os_elastic_pool_exclude_npu(exclude);
}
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
    os_guarded_task_create_words(entry, name, words, arg, priority, tcb)
#define os_guarded_task_create_affinity(entry, name, words, arg, priority, tcb, affinity) \
    os_guarded_task_create_affinity_words(entry, name, words, arg, priority, tcb, affinity)
#endif
