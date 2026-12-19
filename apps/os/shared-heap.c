#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include "os-mutex.h"
#include "application.h"
#include "umem.h"
#if defined(__aarch64__)
#include "a733_task_context.h"
#endif
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

/* The OS heap's own lock: a static FreeRTOS OS mutex (apps/os/os-mutex.h), created once on the first allocation after
 * the scheduler starts. Keeping the heap off taskENTER_CRITICAL avoids masking interrupts and stalling other cores
 * across free-list scans. Interrupt handlers and callers holding a kernel critical section, object lock or scheduler
 * suspension may not allocate, free or query the heap (os_memory_shared_acquire/release map/unmap pages and broadcast
 * TLBIs, and the heap mutex is task-only); heap_assert_task_context refuses them. */
static StaticSemaphore_t heap_mutex_storage;
static _Atomic(SemaphoreHandle_t) heap_mutex;

static BaseType_t heap_assert_task_context(void)
{
#if defined(__aarch64__)
    uint64_t flags, nesting, critical;
    __asm__ volatile("mrs %0, daif\n msr daifset, #2" : "=r"(flags) :: "memory");
    a733_task_context_nesting_masked(&nesting, &critical);
    __asm__ volatile("msr daif, %0" :: "r"(flags) : "memory");
    configASSERT(!nesting && !critical);
#elif defined(portASSERT_IF_IN_ISR)
    portASSERT_IF_IN_ISR();
#endif
    const BaseType_t state = xTaskGetSchedulerState();
    configASSERT(state == taskSCHEDULER_NOT_STARTED || state == taskSCHEDULER_RUNNING);
    return state;
}

static SemaphoreHandle_t heap_lock(void)
{
    if (heap_assert_task_context() == taskSCHEDULER_NOT_STARTED) return NULL;
    SemaphoreHandle_t m = os_mutex(&heap_mutex, &heap_mutex_storage);
#if !defined(INCLUDE_xTaskGetIdleTaskHandle) || INCLUDE_xTaskGetIdleTaskHandle != 1
#error "apps/os/shared-heap.c requires INCLUDE_xTaskGetIdleTaskHandle == 1 so idle TCB cleanup never blocks"
#endif
#if configNUMBER_OF_CORES > 1
    const int idle = xTaskGetCurrentTaskHandle() == xTaskGetIdleTaskHandleForCore(portGET_CORE_ID());
#else
    const int idle = xTaskGetCurrentTaskHandle() == xTaskGetIdleTaskHandle();
#endif
    if (idle) {
        /* Idle tasks reclaim deleted TCBs (kernel/scheduler/freertos.c ssKernelCleanup) and must never block; the
         * holder never blocks or suspends while holding the heap mutex, so bounded try-take with yields completes. */
        while (xSemaphoreTake(m, 0) != pdTRUE) portYIELD();
        return m;
    }
    configASSERT(xSemaphoreTake(m, portMAX_DELAY) == pdTRUE);
    return m;
}

static void heap_unlock(SemaphoreHandle_t m)
{
    if (m) configASSERT(xSemaphoreGive(m) == pdTRUE);
}

struct span;
struct block {
    _Alignas(max_align_t) struct span *span;
    struct block *previous, *next;
    size_t bytes;
    int free;
};
struct span {
    struct span *next;
    struct block first;
};
static struct span *spans;
/* Bytes in allocated blocks, under the heap mutex that guards the block lists: a long run's leak check reads it
 * (apps/os/pools.c), because a leaked block inside a span the heap keeps shows in no ledger count. */
static size_t in_use;
size_t os_heap_in_use(void)
{
    SemaphoreHandle_t m = heap_lock();
    const size_t bytes = in_use;
    heap_unlock(m);
    return bytes;
}

static void *take(struct block *block, size_t bytes)
{
    const size_t rest = block->bytes - bytes;
    if (rest >= sizeof(*block) + _Alignof(max_align_t)) {
        struct block *next = (void *)((unsigned char *)(block + 1) + bytes);
        *next = (struct block){block->span, block, block->next, rest - sizeof(*block), 1};
        if (next->next) next->next->previous = next;
        block->next = next;
        block->bytes = bytes;
    }
    block->free = 0;
    return block + 1;
}

void *pvPortMalloc(size_t bytes)
{
    (void)heap_assert_task_context();
    const size_t alignment = _Alignof(max_align_t);
    if (!bytes || bytes > SIZE_MAX - sizeof(struct span) - UMEM_PAGE - alignment) return NULL;
    bytes = (bytes + alignment - 1) & ~(alignment - 1);
    SemaphoreHandle_t m = heap_lock();
    for (struct span *s = spans; s; s = s->next)
        for (struct block *b = &s->first; b; b = b->next)
            if (b->free && b->bytes >= bytes) {
                void *result = take(b, bytes);
                in_use += b->bytes;
                heap_unlock(m);
                return result;
            }
    heap_unlock(m);

    /* A new span is private until linked. Page operations run outside the heap lock. */
    const size_t length = (sizeof(struct span) + bytes + UMEM_PAGE - 1) & ~(UMEM_PAGE - 1);
    struct span *s = os_memory_shared_acquire(length);
    if (!s) return NULL;
    s->first = (struct block){.span = s, .bytes = length - sizeof(*s)};
    void *result = take(&s->first, bytes);
    m = heap_lock();
    s->next = spans;
    spans = s;
    in_use += s->first.bytes;
    heap_unlock(m);
    return result;
}

static void join_next(struct block *block)
{
    struct block *next = block->next;
    block->bytes += sizeof(*block) + next->bytes;
    block->next = next->next;
    if (block->next) block->next->previous = block;
}

void vPortFree(void *pointer)
{
    (void)heap_assert_task_context();
    if (!pointer) return;
    struct block *block = (struct block *)pointer - 1;
    struct span *span = block->span;
    SemaphoreHandle_t m = heap_lock();
    in_use -= block->bytes;
    block->free = 1;
    if (block->next && block->next->free) join_next(block);
    if (block->previous && block->previous->free) join_next(block->previous);
    const int empty = span->first.free && !span->first.next;
    if (empty) {
        struct span **link = &spans;
        while (*link != span) link = &(*link)->next;
        *link = span->next;
    }
    heap_unlock(m);
    if (empty) os_memory_shared_release(span);
}
