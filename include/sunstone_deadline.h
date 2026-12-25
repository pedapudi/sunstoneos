#ifndef SUNSTONE_DEADLINE_H
#define SUNSTONE_DEADLINE_H
#include <stdint.h>
/* The wait's notification index carries wake hints, never completion records: index 0 for a task that registers
 * with sunstone_deadline_register, unless sunstone_deadline_notify_index names another (the OS image gives an
 * application task SS_NOTIFY_DEADLINE), and the named index for one that registers with
 * sunstone_deadline_register_index. Every wait takes its index on its way out, so a task that also blocks on index 0
 * for its inputs registers with another index, and the producers that end its deadline waits give that index
 * (include/sunstone_notify.h). The caller must recheck its authoritative device predicate after every result,
 * including expiry: a completion can race the deadline or cancellation.
 * Register in each owning task before its first wait. A second call from the same task returns 1 with the slot it
 * already holds; a call from a task whose task-local pointer names a slot it does not own returns 0. Registered tasks
 * must not be deleted or have their handles reused. There is no allocation or registration hot path. */
/* Owner slots, one for each task that registers. In the OS image (SUNSTONE_DEADLINE_IMAGE_SLOTS) the image's own tables
 * hold them, sized by OS_DEADLINE_OWNERS (apps/os/os-services.h), because only the tables see the services that the image
 * links per application. A host-check build of the OS sources without that option sizes a static table from the same
 * count; probe and host-check builds that name no count get this small default, enough for their handful of tasks. */
#ifndef SUNSTONE_DEADLINE_SLOTS
#ifdef SUNSTONE_A733_OS
#include "os-services.h"
#define SUNSTONE_DEADLINE_SLOTS OS_DEADLINE_OWNERS
#else
#define SUNSTONE_DEADLINE_SLOTS 16u
#endif
#endif
/* The task-local pointer index that holds a registered task's slot (configNUM_THREAD_LOCAL_STORAGE_POINTERS). */
#define SUNSTONE_DEADLINE_TLS 0
/* The OS runs until it is stopped, so a driver configuration's lifetime bound, where the driver's interface has one, is
 * this value: beyond every counter value, as drivers only subtract from it or compare with it. Each wait is bounded by
 * its own operation, and a stop publishes the bound that ends it (os_stop_deadline_us, apps/os/cpu-return.h). */
#define OS_NO_DEADLINE_US (UINT64_MAX/24)
enum sunstone_deadline_result {
    SUNSTONE_DEADLINE_ERROR=-1,
    SUNSTONE_DEADLINE_NOTIFIED=0,
    SUNSTONE_DEADLINE_EXPIRED=1
};
int sunstone_deadline_register(void);
/* How many slots hold an owner (apps/os/pools.c). */
unsigned sunstone_deadline_owners(void);
/* As sunstone_deadline_register, with every wait of this task on notification index `index`. 0 for an index outside the
 * notification array, or for a task that already registered with another index. */
int sunstone_deadline_register_index(unsigned index);
int sunstone_deadline_wait_until(uint64_t absolute_us);
/* A task that needs no supervision record can wait on the supplied index
 * without registering.
 * The kernel's local timer ends the wait on secondary cores. When the
 * local path is unavailable, the task uses its notification and a tick
 * timeout. A registered task publishes and observes its existing record. */
int sunstone_deadline_task_wait_until(uint64_t absolute_us,unsigned index);
/* 1 when the calling task holds a slot (sunstone_deadline_register), else 0. */
int sunstone_deadline_registered(void);
/* Immutable owner identity and a certificate of its latest admitted wait.
 * woken_us is set on timer fire or notification return. The supervisor may
 * grant only a bounded observation interval after that time. */
struct sunstone_deadline_record {
    uint64_t sequence,deadline_us,woken_us;
    unsigned armed,failed;
};
/* A record read takes the kernel lock for a few loads. Finding another task's slot is a scan of the slots, so a reader
 * that pairs the record with its own state under the lock resolves the slot first, outside it: the owner's slot by
 * sunstone_deadline_owner_slot (a scan; a slot never changes owner once bound), or the caller's own by
 * sunstone_deadline_self_slot (its task-local pointer). sunstone_deadline_owner_record does both steps. */
struct sunstone_deadline_slot;
const struct sunstone_deadline_slot *sunstone_deadline_owner_slot(void *owner);
const struct sunstone_deadline_slot *sunstone_deadline_self_slot(void);
int sunstone_deadline_slot_record(const struct sunstone_deadline_slot *,struct sunstone_deadline_record *);
int sunstone_deadline_owner_record(void *owner,struct sunstone_deadline_record *);
void sunstone_deadline_owner_progress(void *owner);
/* Platform backend. Counter microseconds and CNTV compare share an epoch.
 * rearm only programs the comparator; irq wakes at most one expired owner.
 * program(0) disables the timer. kick requests CPU0 rearm after publication.
 * counter gives the first counter value at which now_us reaches a deadline,
 * the key of the kernel's own-CPU wait. UINT64_MAX selects CPU0's path for
 * a backend without such a key. Zero rejects a deadline outside the counter's range. */
uint64_t sunstone_deadline_now_us(void);
uint64_t sunstone_deadline_counter(uint64_t absolute_us);
void sunstone_deadline_kick(void);
void sunstone_deadline_program(uint64_t absolute_us);
void sunstone_deadline_rearm(void);
void sunstone_deadline_irq(void);
/* One device alarm per local timer. Arm or cancel (UINT64_MAX) at EL1
 * with local IRQs masked. The callback runs once in the timer ISR and
 * can rearm. Returns zero on a CPU without a local one-shot timer. */
int ss_kernel_device_alarm(uint64_t counter, void (*expire)(void *), void *cookie);
#endif
