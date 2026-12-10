/* Mesa's joinable C11 workers on the partitioned FreeRTOS scheduler. */
#include <pthread.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <reent.h>
#include <stdlib.h>
#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include "sunstone_app.h"

struct ss_mesa_thread {
    StaticTask_t task;
    StaticSemaphore_t completion;
    void *(*start)(void *);
    void *arg, *result;
    StackType_t *stack;
};

struct key {
    pthread_key_t id;
    void (*destroy)(void *);
    struct key *next;
};
struct value {
    pthread_key_t id;
    void *data;
    struct value *next;
};
static pthread_mutex_t keys_lock = PTHREAD_MUTEX_INITIALIZER;
static struct key *keys;
static pthread_key_t next_key;
static _Thread_local struct value *values;
static _Thread_local pthread_t worker;

static struct key *find_key(pthread_key_t id)
{
    for (struct key *k = keys; k; k = k->next)
        if (k->id == id) return k;
    return NULL;
}

int pthread_key_create(pthread_key_t *out, void (*destroy)(void *))
{
    if (!out) return EINVAL;
    struct key *k = malloc(sizeof(*k));
    if (!k) return ENOMEM;
    int error = pthread_mutex_lock(&keys_lock);
    if (!error) {
        if (next_key == UINTPTR_MAX) error = EAGAIN;
        else {
            *k = (struct key){++next_key, destroy, keys};
            keys = k;
            *out = k->id;
        }
        pthread_mutex_unlock(&keys_lock);
    }
    if (error) free(k);
    return error;
}

int pthread_key_delete(pthread_key_t id)
{
    int error = pthread_mutex_lock(&keys_lock);
    if (error) return error;
    struct key **link = &keys;
    while (*link && (*link)->id != id) link = &(*link)->next;
    struct key *k = *link;
    if (k) *link = k->next;
    pthread_mutex_unlock(&keys_lock);
    if (!k) return EINVAL;
    free(k);
    return 0;
}

void *pthread_getspecific(pthread_key_t id)
{
    /* POSIX requires a valid key. Deleted keys are never issued again. */
    for (struct value *v = values; v; v = v->next)
        if (v->id == id) return v->data;
    return NULL;
}

int pthread_setspecific(pthread_key_t id, const void *data)
{
    int error = pthread_mutex_lock(&keys_lock);
    if (error) return error;
    if (!find_key(id)) error = EINVAL;
    pthread_mutex_unlock(&keys_lock);
    if (error) return error;
    for (struct value *v = values; v; v = v->next)
        if (v->id == id) { v->data = (void *)data; return 0; }
    if (!data) return 0;
    struct value *v = malloc(sizeof(*v));
    if (!v) return ENOMEM;
    *v = (struct value){id, (void *)data, values};
    values = v;
    return 0;
}

static void destroy_values(void)
{
    for (unsigned pass = 0; pass < PTHREAD_DESTRUCTOR_ITERATIONS; ++pass) {
        int called = 0;
        for (struct value *v = values; v; v = v->next) {
            if (!v->data) continue;
            int error = pthread_mutex_lock(&keys_lock);
            configASSERT(!error);
            const struct key *k = find_key(v->id);
            void (*destroy)(void *) = k ? k->destroy : NULL;
            pthread_mutex_unlock(&keys_lock);
            void *data = v->data;
            v->data = NULL;
            if (destroy) { destroy(data); called = 1; }
        }
        if (!called) break;
    }
    while (values) {
        struct value *v = values;
        values = v->next;
        free(v);
    }
}

pthread_t pthread_self(void)
{
    /* task is the first member, so the FreeRTOS handle also identifies the
     * thread. External application tasks have valid, distinct identities. */
    return (pthread_t)xTaskGetCurrentTaskHandle();
}

int pthread_equal(pthread_t a, pthread_t b) { return a == b; }

void pthread_exit(void *result)
{
    destroy_values();
    /* newlib may hold allocations from the application's private heap. The
     * kernel can finish deletion under another address space. Reclaim them
     * here and leave an empty reentrancy record for the kernel's cleanup. */
    struct _reent *reent = __getreent();
    _reclaim_reent(reent);
    _REENT_INIT_PTR(reent);
    if (!worker) {
        vTaskDelete(NULL);
    } else {
        worker->result = result;
        xSemaphoreGive((SemaphoreHandle_t)&worker->completion);
    }
    /* Only the joiner frees the running worker's stack. */
    for (;;) vTaskSuspend(NULL);
}

static void start(void *arg)
{
    worker = arg;
    pthread_exit(worker->start(worker->arg));
}

/* Another core may traverse this task's TCB or a waiter on its stack
 * under another address space. The linked heap is mapped in every space.
 * The ledger extensions that newlib uses after it fills are private. */
extern char __heap_start[], __heap_end[];
static int shared_heap(const void *p, size_t n)
{
    uintptr_t addr = (uintptr_t)p, end = (uintptr_t)__heap_end;
    return addr >= (uintptr_t)__heap_start && addr <= end && n <= end - addr;
}

int pthread_create(pthread_t *out, const pthread_attr_t *attr, void *(*routine)(void *), void *arg)
{
    if (!out || !routine) return EINVAL;
    size_t n = attr ? attr->stacksize : 0;
#ifdef SUNSTONE_MESA_THREAD_STACK_BYTES
    if (!n) n = SUNSTONE_MESA_THREAD_STACK_BYTES;
#endif
    if (!n || !configSS_PARTITIONED_SCHEDULER) return EAGAIN;
    if (n < configMINIMAL_STACK_SIZE * sizeof(StackType_t) || n % portBYTE_ALIGNMENT ||
        n / sizeof(StackType_t) > UINT32_MAX) return EINVAL;

    pthread_t t = malloc(sizeof(*t));
    if (!t) return ENOMEM;
    StackType_t *stack = malloc(n);
    if (!stack || !shared_heap(t, sizeof(*t)) || !shared_heap(stack, n)) {
        free(stack); free(t); return ENOMEM;
    }
    t->stack = stack; t->start = routine; t->arg = arg;
    xSemaphoreCreateBinaryStatic(&t->completion);
    /* An SDK worker takes its caller's affinity. The application reserves a
     * worker at the OS's default application priority (ss_main_task). */
    if (!ss_task_create_static_affinity_set(start, "mesa", n / sizeof(*stack), t, 2, stack,
                                            &t->task, vTaskCoreAffinityGet(NULL))) {
        vSemaphoreDelete((SemaphoreHandle_t)&t->completion);
        free(stack); free(t); return EAGAIN;
    }
    *out = t;
    return 0;
}

int pthread_join(pthread_t t, void **result)
{
    if (!t) return EINVAL;
    if (pthread_equal(t, pthread_self())) return EDEADLK;
    /* Mesa joins each created worker once. In the partitioned kernel delete
     * from another task waits for the retirement and newlib cleanup of this
     * incarnation (freertos.c, ssKernelCommand and ssKernelWaitCleanup). */
    if (xSemaphoreTake((SemaphoreHandle_t)&t->completion, portMAX_DELAY) != pdTRUE)
        return EAGAIN;
    vTaskDelete((TaskHandle_t)&t->task);
    if (result) *result = t->result;
    vSemaphoreDelete((SemaphoreHandle_t)&t->completion);
    free(t->stack);
    free(t);
    return 0;
}

int pthread_detach(pthread_t t)
{
    (void)t;
    return ENOTSUP;
}

int pthread_getcpuclockid(pthread_t t, clockid_t *clock)
{
    (void)t; (void)clock;
    return ENOTSUP;
}
