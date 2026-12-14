/* Memory while the application runs: ss_memory_acquire and ss_memory_release (include/sunstone_app.h,
 * docs/designs/application-memory-layout.md).
 *
 * The work needs EL1: the ledger's metadata, the zeroing through the kernel's mapping and the TLB invalidation. Each call
 * puts a request on its caller's stack, links it into one list and wakes one EL1 service task, which serves every request
 * in the list (apps/os/large.c does the work) and wakes the caller on its request index (sunstone_notify.h). The list has no
 * length limit: a request is a node of its own caller's stack. The service runs on the service cores at a low priority,
 * so zeroing a large extent delays no other service. */
#include "FreeRTOS.h"
#include "os-task.h"
#include "sunstone_task_capacity.h"
#include "task.h"
#include "../board/application.h"
#include "os.h"
#include "application.h"
#include "cpu-return.h"
#include "sunstone_app.h"
#include "sunstone_notify.h"
#include "sunstone_deadline.h"
#include "umem.h"
#include "a733_smp_placement.h"
#include "a733_rt_partition.h"
#include <stdatomic.h>

#define SERVICE_STACK_WORDS 1024u
#define SERVICE_PRIORITY (tskIDLE_PRIORITY + 1)

struct request {
    uint64_t bytes, base;      /* base is the address to release, or the current heap end when growing the heap */
    unsigned access, release, held, shared; /* held: memory a device class takes and gives back (os_memory_held_acquire) */
    uint32_t devices;          /* held: the devices that reach it (UMEM_DEV_*), whose address limits place it */
    int status;
    struct os_memory_prepare_times *times;
    TaskHandle_t waiter;
    struct request *next;
    atomic_int done;
};
static _Atomic(struct request *) pending;
static TaskHandle_t service;
static StaticTask_t service_tcb;
SS_LINKED_TASKS(memory, service_tcb);

static int status_of(int umem)
{
    switch (umem) {
    case UMEM_OK: return SS_MEMORY_OK;
    case UMEM_INVALID: return SS_MEMORY_INVALID;
    case UMEM_NO_SPACE: case UMEM_NO_META: return SS_MEMORY_NO_SPACE;
    case UMEM_NOT_OWNED: case UMEM_STALE: return SS_MEMORY_NOT_OWNED;
    case UMEM_BUSY: return SS_MEMORY_BUSY;
    default: return SS_MEMORY_FAILED;
    }
}
/* The waiter is read before `done` is stored: the request lives on the waiter's stack and is gone once it sees `done`. */
static int execute(struct request *r)
{
    if (r->shared)
        return r->release ? os_large_shared_release(r->base) : os_large_shared_acquire(r->bytes, &r->base);
    if (r->release) return os_large_release(r->base, r->held);
    if (r->held) return os_large_acquire_held(r->bytes, r->access, r->devices, &r->base);
    return os_large_acquire(r->bytes, r->access, r->base, &r->base, r->times);
}
static void serve(struct request *r)
{
    TaskHandle_t waiter = r->waiter;
    r->status = status_of(execute(r));
    atomic_store_explicit(&r->done, 1, memory_order_release);
    xTaskNotifyGiveIndexed(waiter, SS_NOTIFY_REQUEST_WAIT);
    if (waiter == os_application_main_task()) os_application_wake_task(waiter);
}
static void service_main(void *unused)
{
    (void)unused;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        for (struct request *r; (r = atomic_exchange(&pending, NULL));)
            while (r) { struct request *next = r->next; serve(r); r = next; }
    }
}
int os_memory_task_privileged(void (*entry)(void *)) { return entry == service_main; }
int os_memory_start(void)
{
    service = os_guarded_task_create_affinity(service_main, "memory", SERVICE_STACK_WORDS, NULL, SERVICE_PRIORITY, &service_tcb, a733_rt_effective_service_mask());
    return service != NULL;
}

/* The main task waits in its OS wait, which the supervisor counts as blocked: the service's work is bounded by the
 * memory it zeroes and waits on no device, so the wait has no timeout of its own, and a service that stopped answering
 * shows as the memory service's own failure. Other tasks sleep on their request index. */
static _Atomic(struct request *) main_request;
static int main_request_done(void)
{
    struct request *r = atomic_load(&main_request);
    return r && atomic_load_explicit(&r->done, memory_order_acquire);
}
static int post(struct request *r)
{
    if (!service || (os_stop_requested() && !(r->shared && r->release))) return SS_MEMORY_FAILED;
    r->waiter = xTaskGetCurrentTaskHandle();
    atomic_init(&r->done, 0);
    struct request *head = atomic_load(&pending);
    do r->next = head; while (!atomic_compare_exchange_weak(&pending, &head, r));
    xTaskNotifyGive(service);
    if (r->waiter == os_application_main_task()) {
        atomic_store(&main_request, r);
        while (!main_request_done()) {
            board_service_progress(OS_TASK_APPLICATION);
            if (os_application_wait_unless(OS_NO_DEADLINE_US, main_request_done) == SUNSTONE_DEADLINE_ERROR) break;
        }
        atomic_store(&main_request, NULL);
    }
    while (!atomic_load_explicit(&r->done, memory_order_acquire))
        ulTaskNotifyTakeIndexed(SS_NOTIFY_REQUEST_WAIT, pdTRUE, portMAX_DELAY);
    /* The service changed the space's entries and invalidated their TLB entries on every core; this core's later accesses
     * follow an ISB. */
    __asm__ volatile("isb" ::: "memory");
    return r->status;
}
void *os_memory_shared_acquire(size_t bytes)
{
    struct request r = {.bytes = bytes, .shared = 1};
    const int status = os_task_at_el1() ? status_of(execute(&r)) : post(&r);
    return status == SS_MEMORY_OK ? (void *)(uintptr_t)r.base : NULL;
}
void os_memory_shared_release(void *base)
{
    struct request r = {.base = (uintptr_t)base, .release = 1, .shared = 1};
    if (os_task_at_el1()) (void)execute(&r);
    else (void)post(&r);
}
int sunstone_memory_acquire_measured(uint64_t bytes, unsigned access, void **base, struct os_memory_prepare_times *times)
{
    if (!base) return SS_MEMORY_INVALID;
    struct request r = {.bytes = bytes, .access = access, .times = times};
    const int status = post(&r);
    if (status == SS_MEMORY_OK) *base = (void *)(uintptr_t)r.base;
    return status;
}
int ss_memory_acquire(uint64_t bytes, unsigned access, void **base)
{ return sunstone_memory_acquire_measured(bytes, access, base, NULL); }
int ss_memory_release(void *base)
{
    struct request r = {.base = (uintptr_t)base, .release = 1};
    return post(&r);
}
/* A device class's memory for the application (apps/os/application.h): a capture buffer, a serial ring, a USB input queue.
 * The class holds it from its open to its close, so ss_memory_release refuses it. */
int os_memory_held_acquire(uint64_t bytes, unsigned access, void **base)
{ return os_memory_device_acquire(bytes, access, 0, base); }
int os_memory_device_acquire(uint64_t bytes, unsigned access, uint32_t devices, void **base)
{
    if (!base) return SS_MEMORY_INVALID;
    struct request r = {.bytes = bytes, .access = access, .held = 1, .devices = devices};
    const int status = post(&r);
    if (status == SS_MEMORY_OK) *base = (void *)(uintptr_t)r.base;
    return status;
}
int os_memory_held_release(void *base)
{
    struct request r = {.base = (uintptr_t)base, .release = 1, .held = 1};
    return post(&r);
}
/* Grow the C library's heap with read-write memory, at its end if free or above it. The allocator lock serializes
 * calls from sbrk. The memory service runs only after the scheduler starts. */
int runtime_heap_grow(uintptr_t end, size_t bytes, uintptr_t *base)
{
    if (xTaskGetSchedulerState() != taskSCHEDULER_RUNNING || !base) return 0;
    struct request r = {.bytes = bytes, .access = SS_MEMORY_READ | SS_MEMORY_WRITE, .base = end};
    if (post(&r) != SS_MEMORY_OK) return 0;
    *base = (uintptr_t)r.base;
    return 1;
}
