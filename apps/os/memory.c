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
#include <stdatomic.h>

#define SERVICE_STACK_WORDS 1024u
#define SERVICE_PRIORITY (tskIDLE_PRIORITY + 1)

struct request {
    uint64_t bytes, base;      /* base: the address to release, or for an acquire the one it must start at (0 anywhere) */
    unsigned access, release, held, shared;
    int status;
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
    if (r->held) return os_large_acquire_held(r->bytes, r->access, &r->base);
    return os_large_acquire(r->bytes, r->access, r->base, &r->base);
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
    service = os_guarded_task_create_affinity(service_main, "memory", SERVICE_STACK_WORDS, NULL, SERVICE_PRIORITY, &service_tcb, A733_SMP_SERVICE_MASK);
    return service != NULL;
}

/* The main task waits in its OS wait, which the supervisor counts as blocked until the session's end: the service's work
 * is bounded by the memory it zeroes and waits on no device, so a wait that does not end is a defect that the session's
 * deadline ends. Other tasks sleep on their request index. */
static _Atomic(struct request *) main_request;
static int main_request_done(void)
{
    struct request *r = atomic_load(&main_request);
    return r && atomic_load_explicit(&r->done, memory_order_acquire);
}
static int post(struct request *r)
{
    if (!service || (os_cpu_return_requested() && !(r->shared && r->release))) return SS_MEMORY_FAILED;
    r->waiter = xTaskGetCurrentTaskHandle();
    atomic_init(&r->done, 0);
    struct request *head = atomic_load(&pending);
    do r->next = head; while (!atomic_compare_exchange_weak(&pending, &head, r));
    xTaskNotifyGive(service);
    if (r->waiter == os_application_main_task()) {
        atomic_store(&main_request, r);
        const uint64_t limit = board.session.deadline_us;
        while (!main_request_done() && sunstone_deadline_now_us() < limit) {
            board_service_progress(OS_SERVICE_APPLICATION);
            if (os_application_wait_unless(limit, main_request_done) == SUNSTONE_DEADLINE_ERROR) break;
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
int ss_memory_acquire(uint64_t bytes, unsigned access, void **base)
{
    if (!base) return SS_MEMORY_INVALID;
    struct request r = {.bytes = bytes, .access = access};
    const int status = post(&r);
    if (status == SS_MEMORY_OK) *base = (void *)(uintptr_t)r.base;
    return status;
}
int ss_memory_release(void *base)
{
    struct request r = {.base = (uintptr_t)base, .release = 1};
    return post(&r);
}
/* A device class's memory for the application (apps/os/application.h): a capture buffer, a serial ring, a USB input queue.
 * The class holds it from its open to its close, so ss_memory_release refuses it. */
int os_memory_held_acquire(uint64_t bytes, unsigned access, void **base)
{
    if (!base) return SS_MEMORY_INVALID;
    struct request r = {.bytes = bytes, .access = access, .held = 1};
    const int status = post(&r);
    if (status == SS_MEMORY_OK) *base = (void *)(uintptr_t)r.base;
    return status;
}
int os_memory_held_release(void *base)
{
    struct request r = {.base = (uintptr_t)base, .release = 1, .held = 1};
    return post(&r);
}
/* The C library's heap beyond its linked part (runtime/newlib.c): read-write memory at end when it is free, so that the
 * heap stays one extent, else anywhere above end. Memory below end is given back: the allocator cannot use it. A task
 * calls it from sbrk, which the allocator's lock serializes; before the scheduler runs nothing can serve it. */
int runtime_heap_grow(uintptr_t end, size_t bytes, uintptr_t *base)
{
    if (xTaskGetSchedulerState() != taskSCHEDULER_RUNNING || !base) return 0;
    const unsigned access = SS_MEMORY_READ | SS_MEMORY_WRITE;
    struct request at = {.bytes = bytes, .access = access, .base = end};
    if (post(&at) == SS_MEMORY_OK) { *base = (uintptr_t)at.base; return 1; }
    struct request any = {.bytes = bytes, .access = access};
    if (post(&any) != SS_MEMORY_OK) return 0;
    if (any.base < end) { struct request back = {.base = any.base, .release = 1}; (void)post(&back); return 0; }
    *base = (uintptr_t)any.base;
    return 1;
}
