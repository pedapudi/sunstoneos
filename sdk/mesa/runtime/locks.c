/* Synchronization for Mesa's C11-over-pthreads layer. The FreeRTOS SMP port's
 * task critical section serializes waiter registration across cores. */
#include <pthread.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include "FreeRTOS.h"
#include "semphr.h"
#include "task.h"

struct ss_mesa_mutex {
    StaticSemaphore_t storage;
    SemaphoreHandle_t lock;
    int recursive;
};

static struct ss_mesa_mutex *new_mutex(int recursive)
{
    struct ss_mesa_mutex *m = malloc(sizeof(*m));
    if (m) {
        m->recursive = recursive;
        m->lock = recursive ? xSemaphoreCreateRecursiveMutexStatic(&m->storage) :
                              xSemaphoreCreateMutexStatic(&m->storage);
    }
    return m;
}

int pthread_mutexattr_init(pthread_mutexattr_t *a) { a->type = PTHREAD_MUTEX_NORMAL; return 0; }
int pthread_mutexattr_destroy(pthread_mutexattr_t *a) { (void)a; return 0; }
int pthread_mutexattr_settype(pthread_mutexattr_t *a, int type)
{
    if (type != PTHREAD_MUTEX_NORMAL && type != PTHREAD_MUTEX_RECURSIVE) return EINVAL;
    a->type = type;
    return 0;
}

int pthread_mutex_init(pthread_mutex_t *m, const pthread_mutexattr_t *a)
{
    m->handle = new_mutex(a && a->type == PTHREAD_MUTEX_RECURSIVE);
    return m->handle ? 0 : ENOMEM;
}

int pthread_mutex_destroy(pthread_mutex_t *m)
{
    if (m->handle) {
        if (xSemaphoreGetMutexHolder(m->handle->lock)) return EBUSY;
        vSemaphoreDelete(m->handle->lock);
        free(m->handle);
        m->handle = NULL;
    }
    return 0;
}

static int take_mutex(pthread_mutex_t *m, TickType_t ticks)
{
    struct ss_mesa_mutex *p = __atomic_load_n(&m->handle, __ATOMIC_ACQUIRE);
    if (!p) {
        /* PTHREAD_MUTEX_INITIALIZER has no storage until its first user.
         * Allocate outside the scheduler lock. Only the winning object survives. */
        struct ss_mesa_mutex *candidate = new_mutex(0);
        if (!candidate) return ENOMEM;
        if (__atomic_compare_exchange_n(&m->handle, &p, candidate, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            p = candidate;
        else {
            vSemaphoreDelete(candidate->lock);
            free(candidate);
        }
    }
    BaseType_t taken = p->recursive ? xSemaphoreTakeRecursive(p->lock, ticks) : xSemaphoreTake(p->lock, ticks);
    return taken == pdTRUE ? 0 : EBUSY;
}

int pthread_mutex_lock(pthread_mutex_t *m) { return take_mutex(m, portMAX_DELAY); }
int pthread_mutex_trylock(pthread_mutex_t *m) { return take_mutex(m, 0); }
int pthread_mutex_unlock(pthread_mutex_t *m)
{
    struct ss_mesa_mutex *p = m->handle;
    if (!p || xSemaphoreGetMutexHolder(p->lock) != xTaskGetCurrentTaskHandle()) return EPERM;
    return (p->recursive ? xSemaphoreGiveRecursive(p->lock) : xSemaphoreGive(p->lock)) == pdTRUE ? 0 : EPERM;
}

/* Round a bounded relative duration up to scheduler ticks. Re-read the same
 * clock after a timeout: the first tick may occur just after the caller blocks. */
static int remaining(clockid_t clock, const struct timespec *end, TickType_t *ticks)
{
    if (!end) { *ticks = portMAX_DELAY; return 0; }
    if (end->tv_nsec < 0 || end->tv_nsec >= 1000000000L) return EINVAL;
    struct timespec now;
    if (clock_gettime(clock, &now) != 0) return errno;
    if (end->tv_sec < now.tv_sec || (end->tv_sec == now.tv_sec && end->tv_nsec <= now.tv_nsec))
        return ETIMEDOUT;
    uint64_t seconds = (uint64_t)end->tv_sec - (uint64_t)now.tv_sec;
    long ns = end->tv_nsec - now.tv_nsec;
    if (ns < 0) { --seconds; ns += 1000000000L; }
    const uint64_t max = portMAX_DELAY - 1;
    const uint64_t fraction = ((uint64_t)ns * configTICK_RATE_HZ + 999999999) / 1000000000;
    *ticks = seconds > (max - fraction) / configTICK_RATE_HZ ? (TickType_t)max :
             (TickType_t)(seconds * configTICK_RATE_HZ + fraction);
    return 0;
}

int pthread_mutex_timedlock(pthread_mutex_t *m, const struct timespec *end)
{
    int rc = take_mutex(m, 0);
    while (rc == EBUSY) {
        TickType_t ticks;
        rc = remaining(CLOCK_REALTIME, end, &ticks);
        if (!rc) rc = take_mutex(m, ticks);
    }
    return rc;
}

/* A private binary semaphore lives on each blocked caller's stack. This keeps
 * the application's task notifications available to their registered owners. */
struct ss_mesa_waiter {
    struct ss_mesa_waiter *prev, *next;
    SemaphoreHandle_t wake;
    StaticSemaphore_t storage;
    int queued;
};

/* The caller holds the scheduler lock across the predicate test and registration. */
static void enqueue(ss_mesa_wait_queue *q, struct ss_mesa_waiter *w)
{
    w->wake = xSemaphoreCreateBinaryStatic(&w->storage);
    w->next = NULL;
    w->prev = q->tail;
    w->queued = 1;
    if (q->tail) q->tail->next = w;
    else q->head = w;
    q->tail = w;
}

static void unlink_waiter(ss_mesa_wait_queue *q, struct ss_mesa_waiter *w)
{
    if (w->prev) w->prev->next = w->next;
    else q->head = w->next;
    if (w->next) w->next->prev = w->prev;
    else q->tail = w->prev;
    w->queued = 0;
}

static void wake_one(ss_mesa_wait_queue *q)
{
    struct ss_mesa_waiter *w = q->head;
    if (w) {
        unlink_waiter(q, w);
        (void)xSemaphoreGive(w->wake);
    }
}

static void wake_all(ss_mesa_wait_queue *q) { while (q->head) wake_one(q); }

static int sleep_until_signalled(ss_mesa_wait_queue *q, struct ss_mesa_waiter *w,
                                 clockid_t clock, const struct timespec *end)
{
    int rc;
    for (;;) {
        TickType_t ticks;
        rc = remaining(clock, end, &ticks);
        if (rc || xSemaphoreTake(w->wake, ticks) == pdTRUE) break;
    }
    taskENTER_CRITICAL();
    if (w->queued) unlink_waiter(q, w);
    else rc = 0; /* The signal won a race with the timeout. */
    taskEXIT_CRITICAL();
    vSemaphoreDelete(w->wake);
    return rc;
}

int pthread_condattr_init(pthread_condattr_t *a) { a->clock = CLOCK_REALTIME; return 0; }
int pthread_condattr_destroy(pthread_condattr_t *a) { (void)a; return 0; }
int pthread_condattr_setclock(pthread_condattr_t *a, clockid_t clock)
{
    if (clock != CLOCK_MONOTONIC && clock != CLOCK_REALTIME) return EINVAL;
    a->clock = clock;
    return 0;
}
int pthread_cond_init(pthread_cond_t *c, const pthread_condattr_t *a)
{
    *c = (pthread_cond_t){.clock = a ? a->clock : CLOCK_REALTIME};
    return 0;
}
int pthread_cond_destroy(pthread_cond_t *c) { return c->waiters.head ? EBUSY : 0; }
int pthread_cond_signal(pthread_cond_t *c)
{
    taskENTER_CRITICAL();
    wake_one(&c->waiters);
    taskEXIT_CRITICAL();
    return 0;
}
int pthread_cond_broadcast(pthread_cond_t *c)
{
    taskENTER_CRITICAL();
    wake_all(&c->waiters);
    taskEXIT_CRITICAL();
    return 0;
}

int pthread_cond_timedwait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *end)
{
    struct ss_mesa_waiter w;
    taskENTER_CRITICAL();
    enqueue(&c->waiters, &w);
    int rc = pthread_mutex_unlock(m);
    if (rc) unlink_waiter(&c->waiters, &w);
    taskEXIT_CRITICAL();
    if (rc) { vSemaphoreDelete(w.wake); return rc; }
    rc = sleep_until_signalled(&c->waiters, &w, c->clock, end);
    int locked = pthread_mutex_lock(m);
    return locked ? locked : rc;
}
int pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m) { return pthread_cond_timedwait(c, m, NULL); }

int pthread_once(pthread_once_t *once, void (*init)(void))
{
    enum { NEW, RUNNING, READY };
    if (__atomic_load_n(&once->state, __ATOMIC_ACQUIRE) == READY) return 0;
    taskENTER_CRITICAL();
    unsigned state = __atomic_load_n(&once->state, __ATOMIC_RELAXED);
    if (state == NEW) {
        __atomic_store_n(&once->state, RUNNING, __ATOMIC_RELAXED);
        taskEXIT_CRITICAL();
        init();
        taskENTER_CRITICAL();
        __atomic_store_n(&once->state, READY, __ATOMIC_RELEASE);
        wake_all(&once->waiters);
    } else if (state == RUNNING) {
        struct ss_mesa_waiter w;
        enqueue(&once->waiters, &w);
        taskEXIT_CRITICAL();
        return sleep_until_signalled(&once->waiters, &w, 0, NULL);
    }
    taskEXIT_CRITICAL();
    return 0;
}

int pthread_rwlock_init(pthread_rwlock_t *rw, const pthread_rwlockattr_t *a)
{
    (void)a;
    *rw = (pthread_rwlock_t){0};
    return 0;
}
int pthread_rwlock_destroy(pthread_rwlock_t *rw) { return rw->readers || rw->writing || rw->waiters.head ? EBUSY : 0; }

static int rwlock(pthread_rwlock_t *rw, int write)
{
    taskENTER_CRITICAL();
    while (rw->writing || (write && rw->readers)) {
        struct ss_mesa_waiter w;
        enqueue(&rw->waiters, &w);
        taskEXIT_CRITICAL();
        (void)sleep_until_signalled(&rw->waiters, &w, 0, NULL);
        taskENTER_CRITICAL();
    }
    if (write) rw->writing = 1;
    else ++rw->readers;
    taskEXIT_CRITICAL();
    return 0;
}
int pthread_rwlock_rdlock(pthread_rwlock_t *rw) { return rwlock(rw, 0); }
int pthread_rwlock_wrlock(pthread_rwlock_t *rw) { return rwlock(rw, 1); }
int pthread_rwlock_unlock(pthread_rwlock_t *rw)
{
    taskENTER_CRITICAL();
    int rc = 0;
    if (rw->writing) rw->writing = 0;
    else if (rw->readers) --rw->readers;
    else rc = EPERM;
    if (!rw->readers) wake_all(&rw->waiters);
    taskEXIT_CRITICAL();
    return rc;
}

int pthread_barrier_init(pthread_barrier_t *b, const pthread_barrierattr_t *a, unsigned count)
{
    (void)a;
    if (!count) return EINVAL;
    *b = (pthread_barrier_t){.count = count};
    return 0;
}
int pthread_barrier_destroy(pthread_barrier_t *b) { return b->arrived ? EBUSY : 0; }
int pthread_barrier_wait(pthread_barrier_t *b)
{
    taskENTER_CRITICAL();
    if (++b->arrived == b->count) {
        b->arrived = 0;
        wake_all(&b->waiters);
        taskEXIT_CRITICAL();
        return PTHREAD_BARRIER_SERIAL_THREAD;
    }
    struct ss_mesa_waiter w;
    enqueue(&b->waiters, &w);
    taskEXIT_CRITICAL();
    return sleep_until_signalled(&b->waiters, &w, 0, NULL);
}
