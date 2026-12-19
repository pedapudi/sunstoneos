#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include "application.h"
#include "umem.h"
#include <assert.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The first host page holds the model's lease record. The heap only sees
 * the following, page-aligned span, as it would with the board ledger. */
struct lease {
    struct lease *next;
    size_t pages;
};
static pthread_mutex_t ledger_mu = PTHREAD_MUTEX_INITIALIZER;
static struct lease *leases;
static size_t page_budget = SIZE_MAX, pages_held;
static atomic_uint critical_enters, acquires, releases, mutex_takes, idle_yields;

/* Thread-local context model for scheduler state, ISR checks, idle-task non-blocking path and assertion trapping. */
static _Thread_local int tl_critical, tl_in_isr, tl_is_idle, tl_holds_heap_mutex, tl_expect_assert;
static _Thread_local jmp_buf tl_assert_jmp;
static atomic_int scheduler_state = taskSCHEDULER_NOT_STARTED;
static int dummy_idle_tcb, dummy_task_tcb;

struct SemaphoreHandle {
    pthread_mutex_t mu;
    atomic_uint force_busy;
};
static struct SemaphoreHandle model_mutex;
static atomic_uint mutex_created;

void shared_heap_check_assert(int cond)
{
    if (!cond) {
        if (tl_expect_assert) longjmp(tl_assert_jmp, 1);
        assert(cond);
    }
}

void shared_heap_check_isr(void)
{
    shared_heap_check_assert(!tl_in_isr);
}

void shared_heap_check_yield(void)
{
    atomic_fetch_add(&idle_yields, 1);
    if (atomic_load(&model_mutex.force_busy)) {
        atomic_store(&model_mutex.force_busy, 0);
        pthread_mutex_unlock(&model_mutex.mu);
    }
    sched_yield();
}

void shared_heap_check_enter(void)
{
    assert(!tl_critical);
    tl_critical = 1;
    atomic_fetch_add(&critical_enters, 1);
}

void shared_heap_check_exit(void)
{
    assert(tl_critical);
    tl_critical = 0;
}

BaseType_t xTaskGetSchedulerState(void)
{
    return atomic_load(&scheduler_state);
}

TaskHandle_t xTaskGetCurrentTaskHandle(void)
{
    return (TaskHandle_t)(tl_is_idle ? &dummy_idle_tcb : &dummy_task_tcb);
}

TaskHandle_t xTaskGetIdleTaskHandleForCore(BaseType_t core)
{
    (void)core;
    return (TaskHandle_t)&dummy_idle_tcb;
}

SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *storage)
{
    assert(storage && tl_critical);
    assert(atomic_exchange(&mutex_created, 1) == 0);
    pthread_mutex_init(&model_mutex.mu, NULL);
    atomic_store(&model_mutex.force_busy, 0);
    return &model_mutex;
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t sem, TickType_t ticks)
{
    assert(sem == &model_mutex && !tl_critical && !tl_in_isr && !tl_holds_heap_mutex);
    if (tl_is_idle) assert(ticks == 0);
    if (ticks == 0) {
        if (pthread_mutex_trylock(&sem->mu) != 0) return pdFALSE;
    } else {
        assert(pthread_mutex_lock(&sem->mu) == 0);
    }
    tl_holds_heap_mutex = 1;
    atomic_fetch_add(&mutex_takes, 1);
    return pdTRUE;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t sem)
{
    assert(sem == &model_mutex && !tl_critical && !tl_in_isr && tl_holds_heap_mutex);
    tl_holds_heap_mutex = 0;
    assert(pthread_mutex_unlock(&sem->mu) == 0);
    return pdTRUE;
}

void *os_memory_shared_acquire(size_t bytes)
{
    assert(!tl_critical && !tl_holds_heap_mutex && bytes && bytes % UMEM_PAGE == 0);
    pthread_mutex_lock(&ledger_mu);
    atomic_fetch_add(&acquires, 1);
    const size_t pages = bytes / UMEM_PAGE;
    if (pages > page_budget - pages_held || bytes > SIZE_MAX - UMEM_PAGE) {
        pthread_mutex_unlock(&ledger_mu);
        return NULL;
    }
    struct lease *lease = aligned_alloc(UMEM_PAGE, bytes + UMEM_PAGE);
    assert(lease);
    *lease = (struct lease){leases, pages};
    leases = lease;
    pages_held += pages;
    pthread_mutex_unlock(&ledger_mu);
    return (unsigned char *)lease + UMEM_PAGE;
}

void os_memory_shared_release(void *base)
{
    assert(!tl_critical && !tl_holds_heap_mutex && base && (uintptr_t)base % UMEM_PAGE == 0);
    pthread_mutex_lock(&ledger_mu);
    struct lease **link = &leases;
    while (*link && (unsigned char *)*link + UMEM_PAGE != base) link = &(*link)->next;
    assert(*link);
    struct lease *lease = *link;
    *link = lease->next;
    pages_held -= lease->pages;
    atomic_fetch_add(&releases, 1);
    pthread_mutex_unlock(&ledger_mu);
    free(lease);
}

size_t os_heap_in_use(void);
/* The heap's in-use count (apps/os/pools.c reads it for the leak check) is the allocated blocks' bytes: at least what was
 * asked for, rounded to the alignment, and none once every block is free. */
static size_t asked;
static void counted(void)
{
    assert(os_heap_in_use() >= asked && (asked || !os_heap_in_use()));
}

static unsigned char *allocate(size_t bytes, unsigned char value)
{
    unsigned char *p = pvPortMalloc(bytes);
    assert(p && (uintptr_t)p % _Alignof(max_align_t) == 0);
    asked += (bytes + _Alignof(max_align_t) - 1) & ~(_Alignof(max_align_t) - 1);
    counted();
    return memset(p, value, bytes);
}

static void release(void *p, size_t bytes)
{
    vPortFree(p);
    asked -= (bytes + _Alignof(max_align_t) - 1) & ~(_Alignof(max_align_t) - 1);
    counted();
}

static void verify(const unsigned char *p, size_t bytes, unsigned char value)
{
    for (size_t i = 0; i < bytes; ++i) assert(p[i] == value);
}

static void reuse(void)
{
    /* The remaining tail is too short for the replacement. Only the two
     * adjacent freed blocks can supply it without another lease. */
    const size_t head_bytes = UMEM_PAGE / 16 + 1, tail_bytes = UMEM_PAGE / 2 + 1;
    unsigned char *head = allocate(head_bytes, 0x11);
    unsigned char *left = allocate(UMEM_PAGE / 8 - 1, 0x22);
    unsigned char *right = allocate(3 * UMEM_PAGE / 16 - 1, 0x33);
    unsigned char *tail = allocate(tail_bytes, 0x44);
    assert(pages_held == 1 && atomic_load(&acquires) == 1);
    release(left, UMEM_PAGE / 8 - 1);
    release(right, 3 * UMEM_PAGE / 16 - 1);
    const size_t joined_bytes = UMEM_PAGE / 4 + 17;
    unsigned char *joined = allocate(joined_bytes, 0x55);
    assert(atomic_load(&acquires) == 1);
    verify(head, head_bytes, 0x11);
    verify(tail, tail_bytes, 0x44);
    release(tail, tail_bytes);
    verify(joined, joined_bytes, 0x55);
    release(joined, joined_bytes);
    assert(pages_held == 1 && atomic_load(&releases) == 0);
    release(head, head_bytes);
    assert(!leases && !pages_held && atomic_load(&releases) == 1);
}

static void grow_and_return(void)
{
    unsigned char *small = allocate(17, 0x66);
    const size_t big_bytes = 2 * UMEM_PAGE + 33;
    unsigned char *big = allocate(big_bytes, 0x77);
    assert(leases && leases->next && pages_held > 3);
    page_budget = pages_held;
    const unsigned attempted = atomic_load(&acquires);
    assert(pvPortMalloc(4 * UMEM_PAGE + 1) == NULL);
    assert(atomic_load(&acquires) == attempted + 1 && pages_held == page_budget);
    verify(small, 17, 0x66);
    verify(big, big_bytes, 0x77);
    release(big, big_bytes);
    assert(pages_held == 1 && leases && !leases->next);
    big = allocate(big_bytes, 0x88);
    release(small, 17);
    verify(big, big_bytes, 0x88);
    release(big, big_bytes);
    assert(!leases && !pages_held && !tl_critical && !tl_holds_heap_mutex &&
           atomic_load(&acquires) == atomic_load(&releases) + 1);
    page_budget = SIZE_MAX;
}

static void expect_refused(void (*fn)(void))
{
    tl_expect_assert = 1;
    int trapped = setjmp(tl_assert_jmp);
    if (!trapped) {
        fn();
        assert(0 && "expected heap context assertion to trip");
    }
    tl_expect_assert = 0;
}

static void call_malloc_0(void) { (void)pvPortMalloc(0); }
static void call_malloc_64(void) { (void)pvPortMalloc(64); }
static void call_free_null(void) { vPortFree(NULL); }
static void call_in_use(void) { (void)os_heap_in_use(); }

static void context_refusals(void)
{
    /* Interrupt context is refused for every heap entry point. */
    tl_in_isr = 1;
    expect_refused(call_malloc_0);
    expect_refused(call_malloc_64);
    expect_refused(call_free_null);
    expect_refused(call_in_use);
    tl_in_isr = 0;

    /* Suspended scheduler (kernel critical section, object lock, vTaskSuspendAll) is refused. */
    atomic_store(&scheduler_state, taskSCHEDULER_SUSPENDED);
    expect_refused(call_malloc_64);
    expect_refused(call_free_null);
    expect_refused(call_in_use);
    atomic_store(&scheduler_state, taskSCHEDULER_RUNNING);
}

static void idle_nonblocking_path(void)
{
    void *p = pvPortMalloc(128);
    assert(p);
    /* Hold the heap mutex to force the idle task through try-take + yield before freeing. */
    assert(pthread_mutex_lock(&model_mutex.mu) == 0);
    atomic_store(&model_mutex.force_busy, 1);
    const unsigned before_yields = atomic_load(&idle_yields);
    tl_is_idle = 1;
    vPortFree(p);
    tl_is_idle = 0;
    assert(atomic_load(&idle_yields) == before_yields + 1);
    assert(!os_heap_in_use() && !leases && !pages_held);
}

static void *worker_thread(void *arg)
{
    const unsigned id = (unsigned)(uintptr_t)arg;
    unsigned char *slots[16] = {0};
    size_t sizes[16] = {0};
    for (unsigned round = 0; round < 200; ++round) {
        const unsigned idx = (round * 7u + id * 3u) & 15u;
        if (slots[idx]) {
            verify(slots[idx], sizes[idx], (unsigned char)(id * 17u + idx));
            vPortFree(slots[idx]);
            slots[idx] = NULL;
        }
        const size_t n = 16u + ((round * 97u + id * 53u) % (UMEM_PAGE + 256u));
        slots[idx] = pvPortMalloc(n);
        assert(slots[idx] && (uintptr_t)slots[idx] % _Alignof(max_align_t) == 0);
        memset(slots[idx], (unsigned char)(id * 17u + idx), n);
        sizes[idx] = n;
        if ((round & 15u) == 0) (void)os_heap_in_use();
    }
    for (unsigned i = 0; i < 16; ++i)
        if (slots[i]) {
            verify(slots[i], sizes[i], (unsigned char)(id * 17u + i));
            vPortFree(slots[i]);
        }
    return NULL;
}

static void concurrent_workers(void)
{
    /* Warm the one-time lazy mutex creation before counting critical entries. */
    void *w = pvPortMalloc(32);
    assert(w);
    vPortFree(w);
    const unsigned critical_before = atomic_load(&critical_enters);
    const unsigned takes_before = atomic_load(&mutex_takes);
    pthread_t threads[4];
    for (unsigned i = 0; i < 4; ++i)
        assert(pthread_create(&threads[i], NULL, worker_thread, (void *)(uintptr_t)i) == 0);
    for (unsigned i = 0; i < 4; ++i)
        assert(pthread_join(threads[i], NULL) == 0);
    /* No taskENTER_CRITICAL across any scan, alloc, free or in-use read once the mutex exists. */
    assert(atomic_load(&critical_enters) == critical_before);
    assert(atomic_load(&mutex_takes) > takes_before + 1000u);
    assert(!os_heap_in_use() && !leases && !pages_held);
}

int main(void)
{
    /* Pre-scheduler boot allocations run without taking the heap mutex or taskENTER_CRITICAL. */
    vPortFree(NULL);
    assert(pvPortMalloc(0) == NULL);
    assert(pvPortMalloc(SIZE_MAX) == NULL);
    assert(!atomic_load(&acquires) && !atomic_load(&releases));
    void *boot = pvPortMalloc(64);
    assert(boot && !atomic_load(&mutex_takes) && !atomic_load(&critical_enters));
    vPortFree(boot);
    assert(!os_heap_in_use() && !leases && !pages_held);
    atomic_store(&acquires, 0);
    atomic_store(&releases, 0);

    /* Running scheduler: heap uses its own OS mutex, never taskENTER_CRITICAL across scans. */
    atomic_store(&scheduler_state, taskSCHEDULER_RUNNING);
    reuse();
    grow_and_return();
    assert(!os_heap_in_use());
    assert(atomic_load(&critical_enters) == 1u); /* one-time lazy os_mutex creation only */
    assert(atomic_load(&mutex_takes) > 0u);
    context_refusals();
    idle_nonblocking_path();
    concurrent_workers();
    puts("PASS shared heap mutex lock, concurrency, idle try-take, context refusals, coalescing and page return");
    return 0;
}
