/* QEMU's OS image has no newlib allocator. The test creates two mutex objects. */
#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include "FreeRTOS.h"
#include "task.h"
#include "sunstone_app.h"

static _Alignas(max_align_t) unsigned char arena[2048];
static size_t next;
void *mutex_test_alloc(size_t n)
{
    const size_t align = _Alignof(max_align_t);
    taskENTER_CRITICAL();
    size_t at = (next + align - 1) & ~(align - 1);
    void *p = n <= sizeof(arena) - at ? arena + at : NULL;
    if (p) next = at + n;
    taskEXIT_CRITICAL();
    return p;
}
void mutex_test_free(void *p) { (void)p; }
int *__errno(void) { static int error; return &error; }

static pthread_once_t once = PTHREAD_ONCE_INIT;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond;
static pthread_barrier_t barrier;
static pthread_rwlock_t rw;
static StaticTask_t tcb[2];
static StackType_t stacks[2][1024];
static unsigned once_calls, arrived, go, done, write_count, serial;
static unsigned failures;
#define VERIFY(expr) do { if (!(expr)) __atomic_fetch_add(&failures, 1, __ATOMIC_RELAXED); } while (0)
static void initialize(void) { ++once_calls; vTaskDelay(2); }

static _Thread_local volatile unsigned constructor_state;
static void initialize_in_task(void)
{
    VERIFY(xTaskGetCurrentTaskHandle() != NULL);
    VERIFY(constructor_state == 0);
    VERIFY(!pthread_mutex_lock(&lock));
    constructor_state = 23;
    VERIFY(!pthread_mutex_unlock(&lock));
}
static void (*const task_initializer)(void)
    __attribute__((used, section(".sunstone_task_init_array"))) = initialize_in_task;

static void worker(void *arg)
{
    (void)arg;
    VERIFY(!pthread_once(&once, initialize));
    VERIFY(!pthread_rwlock_rdlock(&rw));
    int r = pthread_barrier_wait(&barrier);
    VERIFY(r == 0 || r == PTHREAD_BARRIER_SERIAL_THREAD);
    if (r == PTHREAD_BARRIER_SERIAL_THREAD) __atomic_fetch_add(&serial, 1, __ATOMIC_RELAXED);
    VERIFY(!pthread_rwlock_unlock(&rw));
    VERIFY(!pthread_rwlock_wrlock(&rw));
    ++write_count;
    VERIFY(!pthread_rwlock_unlock(&rw));
    VERIFY(!pthread_mutex_lock(&lock));
    ++arrived;
    VERIFY(!pthread_cond_broadcast(&cond));
    while (!go) VERIFY(!pthread_cond_wait(&cond, &lock));
    ++done;
    VERIFY(!pthread_cond_signal(&cond));
    VERIFY(!pthread_mutex_unlock(&lock));
    vTaskSuspend(NULL);
}

void mesa_locks_init(void) { ss_main_task(2, 8192, SS_CORE(2)); }
void mesa_locks_main(const struct ss_grant *grant)
{
    (void)grant;
    VERIFY(constructor_state == 23);
    pthread_condattr_t a;
    VERIFY(!pthread_condattr_init(&a));
    VERIFY(!pthread_condattr_setclock(&a, CLOCK_MONOTONIC));
    VERIFY(!pthread_cond_init(&cond, &a));
    VERIFY(!pthread_rwlock_init(&rw, NULL));
    VERIFY(!pthread_barrier_init(&barrier, NULL, 2));
    VERIFY(!pthread_mutex_lock(&lock));
    VERIFY(pthread_mutex_trylock(&lock) == EBUSY);
    for (unsigned i = 0; i < 2; ++i)
        VERIFY(xTaskCreateStaticAffinitySet(worker, "mesa-worker", 1024, NULL, 3, stacks[i], &tcb[i], SS_CORE(3+i)));
    while (arrived != 2) VERIFY(!pthread_cond_wait(&cond, &lock));
    go = 1;
    VERIFY(!pthread_cond_broadcast(&cond));
    while (done != 2) VERIFY(!pthread_cond_wait(&cond, &lock));
    struct timespec deadline;
    VERIFY(!clock_gettime(CLOCK_MONOTONIC, &deadline));
    deadline.tv_nsec += 1500000;
    if (deadline.tv_nsec >= 1000000000) { ++deadline.tv_sec; deadline.tv_nsec -= 1000000000; }
    VERIFY(pthread_cond_timedwait(&cond, &lock, &deadline) == ETIMEDOUT);
    VERIFY(!pthread_mutex_unlock(&lock));
    VERIFY(!pthread_mutex_destroy(&lock));
    pthread_mutexattr_t ma;
    VERIFY(!pthread_mutexattr_init(&ma));
    VERIFY(!pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE));
    VERIFY(!pthread_mutex_init(&lock, &ma));
    VERIFY(!pthread_mutex_lock(&lock));
    VERIFY(!pthread_mutex_trylock(&lock));
    VERIFY(!pthread_mutex_unlock(&lock));
    VERIFY(!pthread_mutex_unlock(&lock));
    VERIFY(!pthread_mutex_destroy(&lock));
    VERIFY(!pthread_cond_destroy(&cond) && !pthread_barrier_destroy(&barrier) && !pthread_rwlock_destroy(&rw));
    const uint32_t result[] = {failures, once_calls, write_count, serial, done};
    ss_finish(result, sizeof(result));
}
