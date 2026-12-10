/* Threading ABI of the statically linked Mesa driver on SunstoneOS. */
#ifndef SUNSTONE_MESA_PTHREADTYPES_H
#define SUNSTONE_MESA_PTHREADTYPES_H

#include <stddef.h>
#include <stdint.h>

typedef struct ss_mesa_thread *pthread_t;
typedef struct { size_t stacksize; } pthread_attr_t;
typedef uintptr_t pthread_key_t;
typedef struct { struct ss_mesa_mutex *handle; } pthread_mutex_t;
typedef struct { int type; } pthread_mutexattr_t;

struct ss_mesa_waiter;
typedef struct { struct ss_mesa_waiter *head, *tail; } ss_mesa_wait_queue;
typedef struct { ss_mesa_wait_queue waiters; int clock; } pthread_cond_t;
typedef struct { int clock; } pthread_condattr_t;
typedef struct { ss_mesa_wait_queue waiters; unsigned state; } pthread_once_t;
typedef struct { ss_mesa_wait_queue waiters; unsigned readers, writers_waiting, writing; } pthread_rwlock_t;
typedef int pthread_rwlockattr_t;
typedef struct { ss_mesa_wait_queue waiters; unsigned count, arrived; } pthread_barrier_t;
typedef int pthread_barrierattr_t;
#endif
