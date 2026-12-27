/* SPDX-License-Identifier: GPL-2.0-or-later */
/* This adaptation is included by the generated tasks.c after its private TCB,
 * variables and prototypes. Stack construction, task ABI and port frame remain
 * upstream implementations. It is never compiled as a separate translation unit. */
#ifndef SS_FREERTOS_TASKS_TRANSLATION
#error "Include this adapter only from the patched FreeRTOS tasks.c"
#endif
#include <stddef.h>
#include "freertos.h"
#include "freertos_registry.h"
#include "freertos_control.h"
#include "perturb.h"
#include "notification.h"
#include "deadline.h"
#include "latency_trace.h"
#include "latency_pmu.h"
#include "latency_cause.h"
#include "bands.h"
#include "wake_hot.h"
#ifdef SUNSTONE_SYSINFO_ACCOUNT
#include "ss_account.h"
#endif

/* The private fork rejects optional configurations whose API branches have
 * not been converted. No enabled public API may fall through to legacy lists.
 * Tickless scheduling belongs to series D. Restricted creation requires MPU
 * conversion; ordinary static and dynamic tasks use the native port ABI. */
#if ( portUSING_MPU_WRAPPERS != 0 ) || \
    ( configUSE_TICKLESS_IDLE != 0 ) || ( configUSE_STATS_FORMATTING_FUNCTIONS > 0 )
#error "partitioned scheduler: optional API configuration is not converted"
#endif

_Static_assert(configNUMBER_OF_CORES > 1 && configNUMBER_OF_CORES <= 8,
               "the admitted owner fork supports two through eight CPUs");
_Static_assert(configMAX_PRIORITIES == SS_OWNER_PRIORITIES,
               "owner priorities must match FreeRTOS priorities");

#ifndef SS_OBJECT_SLOTS
#define SS_OBJECT_SLOTS 64u
#endif
#ifndef configSS_LOCAL_TIMERS
#define configSS_LOCAL_TIMERS 0
#endif
#if configSS_LOCAL_TIMERS && !defined(__aarch64__)
#error "local timers program the AArch64 generic timer"
#endif
#if defined(SUNSTONE_CPU0_ONESHOT) && !configSS_LOCAL_TIMERS
#error "the service core's one-shot timer requires the local timer backend"
#endif

static inline bool ssKernelUsesLocalTimer(unsigned cpu)
{
#ifdef SUNSTONE_CPU0_ONESHOT
    (void)cpu;
    return true;
#else
    return cpu != 0;
#endif
}

#ifndef SS_PULL_MOVES_PER_PASS
#define SS_PULL_MOVES_PER_PASS 0u /* transfers one idle-pull pass may start; 0 is unlimited */
#endif

/* The linked scheduler fixtures supply these callbacks. Weak hooks are
 * optional so each fixture can arrange just the races it exercises. */
#ifdef SS_KERNEL_TEST_ADMIN_ENTER
extern void ss_kernel_test_admission_wait(unsigned, unsigned) __attribute__((weak));
extern void ss_kernel_test_admission_resume(void) __attribute__((weak));
extern void ss_kernel_test_admin_enter(unsigned);
extern void ss_kernel_test_detach_incoming(unsigned, bool) __attribute__((weak));
extern void ss_kernel_test_wait_blocked(unsigned, uint64_t) __attribute__((weak));
extern void ss_kernel_test_selecting(unsigned, bool, bool) __attribute__((weak));
extern void ss_kernel_test_saved_frame(unsigned, unsigned) __attribute__((weak));
extern void ss_kernel_test_after_control_batch(unsigned) __attribute__((weak));
extern void ss_kernel_test_remote_suspend_mark(unsigned) __attribute__((weak));
extern void ss_kernel_test_ineligible_adopt(unsigned, bool) __attribute__((weak));
extern void ss_kernel_test_before_self_suspend(uint64_t *, uint64_t) __attribute__((weak));
extern void ss_kernel_test_self_suspend(unsigned, bool, bool, bool, bool) __attribute__((weak));
extern void ss_kernel_test_direct_suspend_mark(unsigned) __attribute__((weak));
extern void ss_kernel_test_self_delete_mark(unsigned) __attribute__((weak));
#endif
#ifdef SS_KERNEL_TEST_DEADLINES
extern void ss_kernel_test_expired(unsigned cpu, void *task, uint64_t key);
extern void ss_kernel_test_selecting_idle(unsigned) __attribute__((weak));
#endif
#ifdef SS_KERNEL_TEST_IRQ_EXIT
extern void ss_kernel_test_irq_result(unsigned kind, bool fast, uint64_t services);
#endif
#if defined(SS_KERNEL_TEST_ADMIN_ENTER) || defined(SS_SCHED_TRACE_TEST_EXIT_SUSPEND)
extern void ss_kernel_test_self_suspend_published(void) __attribute__((weak));
#endif
#ifdef SS_KERNEL_TEST_PERTURB
void ss_kernel_perturb(enum ss_kernel_perturb_site site)
{
    const volatile uint32_t *table = (const volatile uint32_t *)(uintptr_t)SS_KERNEL_TEST_PERTURB;
    uint32_t cores = table[0], turns = table[1 + site];
    if (!turns) return;
    if (cores && !(cores & (UINT32_C(1) << portGET_CORE_ID()))) return;
    for (volatile uint32_t turn = 0; turn < turns; ++turn) {}
}
#endif
#ifdef SUNSTONE_SCHED_LATENCY_TRACE
static struct { _Alignas(SS_CACHE_LINE) struct ss_sched_trace_lock value; } ssSchedTraceLocks[SS_OBJECT_SLOTS + 1];
extern uint32_t ulSunstoneTraceTaskTickets(void);
#define SS_LTRACE_BEGIN(id, site, serving, next, tickets) \
    const uint64_t ss_trace_generation = atomic_load_explicit(&ssSchedTraceLocks[id].value.generation, memory_order_acquire); \
    struct ss_sched_trace_wait ss_trace_wait = ss_sched_trace_lock_begin(&ssSchedTraceLocks[id].value, id, site, serving, next, tickets); \
    if (ss_trace_wait.holder_generation != ss_trace_generation) ss_trace_wait.flags &= ~SS_SCHED_WAIT_TICKETS
#define SS_LTRACE_GLOBAL_BEGIN(site) \
    const uint64_t ss_trace_generation = atomic_load_explicit(&ssSchedTraceLocks[0].value.generation, memory_order_acquire); \
    const uint32_t ss_trace_word = ulSunstoneTraceTaskTickets(); \
    struct ss_sched_trace_wait ss_trace_wait = ss_sched_trace_lock_begin(&ssSchedTraceLocks[0].value, 0, site, \
        ss_trace_word & UINT32_C(0xffff), ss_trace_word >> 16, 1); \
    if (ss_trace_wait.holder_generation != ss_trace_generation) ss_trace_wait.flags &= ~SS_SCHED_WAIT_TICKETS
#define SS_LTRACE_ACQUIRED(core, id) ss_sched_trace_lock_acquired(&ssSchedTraceLocks[id].value, core, &ss_trace_wait)
#define SS_LTRACE_RELEASE(id) ss_sched_trace_lock_release(&ssSchedTraceLocks[id].value)
#ifdef SUNSTONE_LATENCY_WAKE_SEGMENTS
/* Measurement build only: the wake segment record brackets each service part with the core's event counters. */
#define SS_SERVICE_TRACE_BEGIN ss_wake_seg_part_begin(ssKernelCPUId()); const uint64_t ss_service_begin = ss_sched_trace_now()
#define SS_SERVICE_TRACE_END(core, part) \
    (ss_sched_trace_service(core, part, ss_service_begin, ss_sched_trace_now()), ss_wake_seg_part_end(core, part))
#else
#define SS_SERVICE_TRACE_BEGIN const uint64_t ss_service_begin = ss_sched_trace_now()
#define SS_SERVICE_TRACE_END(core, part) ss_sched_trace_service(core, part, ss_service_begin, ss_sched_trace_now())
#endif
#define SS_LTRACE_SERVICE_PASS(c) ss_sched_trace_service_pass(c)
#define SS_LTRACE_SWITCH_BEGIN(c) ss_sched_trace_switch_begin(c)
#define SS_LTRACE_SWITCH_END(c, slot) ss_sched_trace_switch_end(c, slot)
#define SS_LTRACE_DRAIN_BEGIN(c) ss_sched_trace_drain_begin(c)
#define SS_LTRACE_DRAIN_END(c) ss_sched_trace_drain_end(c)
#define SS_LTRACE_SELF_SUSPEND_PARKED(c, slot) ss_sched_trace_self_suspend_parked(c, slot)
#define SS_LTRACE_IRQ_BEGIN(c) const bool trace_owner = ss_sched_trace_irq_begin(c, ss_sched_trace_now())
#define SS_LTRACE_IRQ_GUARD(c) do { if (trace_owner) ss_sched_trace_irq_guard(c); } while (0)
#define SS_LTRACE_IRQ_FAST(c) do { if (trace_owner) ss_sched_trace_irq_fast(c); } while (0)
#define SS_LTRACE_IRQ_STAMP(c, n) do { if (trace_owner) ss_sched_trace_irq_stamp(c, n); } while (0)
#define SS_LTRACE_IRQ_END(c, r) do { if (trace_owner) { ss_sched_trace_irq_stamp(c, 3); ss_sched_trace_irq_end(c, (unsigned)(r)); } } while (0)
#define SS_LTRACE_CMD_DECL(name, cmd, sl, fl) \
    struct ss_sched_trace_command name = { .command = (cmd), .slot = (sl), .flags = (fl), .stamp = {ss_sched_trace_now()} }
#define SS_LTRACE_CMD_FLAG(name, bit) ((name).flags |= (bit))
#define SS_LTRACE_CMD_SLOT(name, sl) ((name).slot = (sl))
#define SS_LTRACE_CMD_STAMP(name, n) ((name).stamp[n] = ss_sched_trace_now())
#define SS_LTRACE_CMD_FINISH(name) do { \
    for (unsigned ss_i = 1; ss_i < 6; ++ss_i) \
        if (!(name).stamp[ss_i]) (name).stamp[ss_i] = (name).stamp[ss_i - 1]; \
    (name).stamp[6] = ss_sched_trace_now(); \
    ss_sched_trace_command(ssKernelCPUId(), &(name)); \
} while (0)
#define SS_LTRACE_SELF_SUSPEND_OPEN(c, t) ss_sched_trace_self_suspend_open(c, &(t))
#define SS_LTRACE_MASK_NOW(var) const uint64_t var = ss_sched_trace_now()
#define SS_LTRACE_DIRECT_SUSPEND_BEGIN(c, t, mb) do { (t).stamp[3] = (mb); ss_sched_trace_direct_suspend_begin(c, &(t)); } while (0)
#define SS_LTRACE_DIRECT_SUSPEND_MARK(c) ss_sched_trace_direct_suspend_mark(c)
#define SS_LTRACE_SELF_SUSPEND_END(c, t, mb, extra) do { \
    (t).flags |= (extra); (t).stamp[3] = (mb); \
    (t).stamp[4] = (t).stamp[5] = (t).stamp[6] = ss_sched_trace_now(); \
    ss_sched_trace_command(c, &(t)); \
} while (0)
#else
#define SS_LTRACE_BEGIN(id, site, serving, next, tickets) ((void)0)
#define SS_LTRACE_GLOBAL_BEGIN(site) ((void)0)
#define SS_LTRACE_ACQUIRED(core, id) ((void)0)
#define SS_LTRACE_RELEASE(id) ((void)0)
#define SS_SERVICE_TRACE_BEGIN ((void)0)
#define SS_SERVICE_TRACE_END(core, part) ((void)0)
#define SS_LTRACE_SERVICE_PASS(c) ((void)0)
#define SS_LTRACE_SWITCH_BEGIN(c) ((void)0)
#define SS_LTRACE_SWITCH_END(c, slot) ((void)0)
#define SS_LTRACE_DRAIN_BEGIN(c) ((void)0)
#define SS_LTRACE_DRAIN_END(c) ((void)0)
#define SS_LTRACE_SELF_SUSPEND_PARKED(c, slot) ((void)0)
#define SS_LTRACE_IRQ_BEGIN(c) ((void)0)
#define SS_LTRACE_IRQ_GUARD(c) ((void)0)
#define SS_LTRACE_IRQ_FAST(c) ((void)0)
#define SS_LTRACE_IRQ_STAMP(c, n) ((void)0)
#define SS_LTRACE_IRQ_END(c, r) ((void)0)
#define SS_LTRACE_CMD_DECL(name, cmd, sl, fl) ((void)0)
#define SS_LTRACE_CMD_FLAG(name, bit) ((void)0)
#define SS_LTRACE_CMD_SLOT(name, sl) ((void)0)
#define SS_LTRACE_CMD_STAMP(name, n) ((void)0)
#define SS_LTRACE_CMD_FINISH(name) ((void)0)
#define SS_LTRACE_SELF_SUSPEND_OPEN(c, t) ((void)0)
#define SS_LTRACE_MASK_NOW(var) ((void)0)
#define SS_LTRACE_DIRECT_SUSPEND_BEGIN(c, t, mb) ((void)0)
#define SS_LTRACE_DIRECT_SUSPEND_MARK(c) ((void)0)
#define SS_LTRACE_SELF_SUSPEND_END(c, t, mb, extra) ((void)0)
#endif
#ifdef SUNSTONE_SCHED_PMU
#define SS_SPMU_BEGIN(c, direct, current) \
    const unsigned pmu_kind = (direct) ? SS_SCHED_PMU_SELECT_SELF : SS_SCHED_PMU_SELECT_OTHER; \
    (void)ss_sched_pmu_prepare(c, pmu_kind); \
    unsigned char pmu_scope; \
    (void)ss_sched_pmu_begin_scope(c, pmu_kind, (current) ? (current)->slot : UINT32_MAX, (direct) ? SS_SCHED_PMU_SELF : 0, &pmu_scope)
#define SS_SPMU_END(c) ((void)ss_sched_pmu_end_scope(c, &pmu_scope))
#else
#define SS_SPMU_BEGIN(c, direct, current) ((void)0)
#define SS_SPMU_END(c) ((void)0)
#endif
#ifdef SUNSTONE_LATENCY_CAUSE
#define SS_CAUSE_SGI_BEGIN(c) ss_latency_cause_sgi_begin(c)
#define SS_CAUSE_SGI_SENT(c) ss_latency_cause_sgi_sent(c)
#define SS_CAUSE_SGI_END(c) ss_latency_cause_sgi_end(c)
#define SS_CAUSE_MASK_TAIL_BEGIN() ss_latency_cause_mask_tail_begin()
#define SS_CAUSE_MASK_TAIL_END() ss_latency_cause_mask_tail_end()
#else
#define SS_CAUSE_SGI_BEGIN(c) ((void)0)
#define SS_CAUSE_SGI_SENT(c) ((void)0)
#define SS_CAUSE_SGI_END(c) ((void)0)
#define SS_CAUSE_MASK_TAIL_BEGIN() ((void)0)
#define SS_CAUSE_MASK_TAIL_END() ((void)0)
#endif
enum ssKernelExecution { SS_K_READY, SS_K_RUNNING, SS_K_BLOCKED, SS_K_SUSPENDED, SS_K_DEAD, SS_K_TRANSFERRING };
enum ssKernelWait { SS_K_NONE, SS_K_DELAY, SS_K_EVENT, SS_K_NOTIFICATION };
enum ssKernelOutcome { SS_K_WAITING, SS_K_EVENT_READY, SS_K_TIMED_OUT, SS_K_ABORTED };
/* Fields are grouped by the wake path that reads them, so that a wake touches
 * as few lines as possible:
 * - first line: what any wake reads or writes (owner, execution, outcome,
 *   effective priority and notification index zero);
 * - the owner hot line: the owner's queue link (32 B), wait generation,
 *   notification wait record, wait kind, owner flags (off_cpu, detach_pending,
 *   dead, suspended, has_deadline) and expiry result, all in 64 bytes;
 * - the deadline line: the deadline entry (44 B, complete on one line) and
 *   cold owner flags/accounting pointer, touched only on timed waits.
 * Cold fields fill the space between line 0 and the owner hot line. */
struct ssKernelTask {
    _Alignas(SS_CACHE_LINE) _Atomic unsigned owner;
    _Atomic unsigned execution, outcome, effective;
    struct ss_notification notification[configTASK_NOTIFICATION_ARRAY_ENTRIES];
    _Atomic unsigned base;
    _Atomic unsigned transfer_execution;
    /* Compatibility object exclusion serializes donation writers. Owners read
     * committed donation without acquiring an object lock before their FIFO. */
    _Atomic unsigned donation, mutexes, os_locks;
    /* Lending (ss_kernel_lend): lent is the highest priority among the tasks that wait for this one, 0 with none, and
     * lenders counts those tasks by the priority each lends. lend_to is the task this one waits for, of incarnation
     * lend_incarnation, and lend_level the priority it lends that task. All are written under the donation lock;
     * owners read lent as they read donation. */
    _Atomic unsigned lent;
    uint16_t lenders[configMAX_PRIORITIES];
    TaskHandle_t lend_to;
    uint64_t lend_incarnation;
    unsigned lend_level;
    _Atomic uint64_t published_wait_generation;
    struct ss_kernel_pin event_reference;
    _Atomic unsigned cleanup_shield;
    uint64_t resume_generation, abort_generation, offcpu_ack;
    uint64_t object_sequence, object_requested;
    uint64_t object_wait_generation;
    unsigned object_priority, object_requested_priority;
    /* The lock slot of the object whose event list this task waits on; set when it blocks, under that object's lock. */
    unsigned event_slot;
    bool object_detach;
    _Alignas(SS_CACHE_LINE) struct ss_owner_task ready;
    uint64_t generation;
    struct ss_notification_wait notify_wait;
    uint8_t wait_kind, notify_index;
    bool off_cpu, detach_pending, offcpu_wait, dead, suspended;
    uint8_t hot_flags; /* bit 0: has_deadline; bit 1: preemption_disabled */
    _Alignas(SS_CACHE_LINE) struct ss_deadline_entry deadline;
    /* A timed notification wait whose deadline expires before a notification
     * wins is finished by its expiry (ssKernelExpired). The owner clears
     * notify_finished at each block and sets it with the timeout value
     * before making the task ready. The task returns without masking again. */
    uint32_t notify_value;
    bool notify_finished;
    bool indefinite, unordered, cleanup_queued, resources_destroyed, cleanup_control_deferred;
    bool cleaning; /* this task is inside ssKernelCleanup; written only by the task */
#ifdef SUNSTONE_SYSINFO_ACCOUNT
    struct ss_account_task *account;
#endif
};
#define SS_TASK_HAS_DEADLINE       (1u << 0)
#define SS_TASK_PREEMPT_DISABLED   (1u << 1)
#define SS_K_SAME_LINE(a, b) (offsetof(struct ssKernelTask, a) / SS_CACHE_LINE == \
                              (offsetof(struct ssKernelTask, b) + sizeof(((struct ssKernelTask *)0)->b) - 1) / SS_CACHE_LINE)
_Static_assert(SS_K_SAME_LINE(owner, notification[0]), "a wake's first line holds owner state and notification zero");
_Static_assert(SS_K_SAME_LINE(ready, hot_flags), "owner hot fields fit on one cache line");
_Static_assert(SS_K_SAME_LINE(deadline, notify_finished), "the deadline entry and expiry result fit on one cache line");
#undef SS_K_SAME_LINE
struct ssKernelCPU {
    struct ss_owner run;
    /* A task owns at most one heap entry. Every registered task may migrate
     * here, so each heap can hold the registry's entire admitted set. */
#ifdef SS_OWNER_RUNTIME_STORAGE
    struct ss_deadline_entry **deadline_entries;
#else
    struct ss_deadline_entry *deadline_entries[SS_OWNER_SLOTS];
#endif
    struct ss_deadline_heap deadlines;
    /* Every hot owner-private flag, nesting depth, timer shadow and control
     * cursor fits on one 64-byte line (asserted below). */
    _Alignas(SS_CACHE_LINE) bool yield_tail;
    bool reschedule, irq_drained, command_finishing, control_draining, selecting;
    bool direct_suspend, explicit_yield, idle_pull_deferred, timer_deferred;
    bool slice_active, idle_marked, control_seen_dirty;
    uint8_t pull_targets_local;
    uint8_t object_mask, o_mask, control_open_mask;
    bool device_armed;
    uint16_t preempt, object_depth, critical_depth, suspend_depth, isr_depth;
    /* The per-object lock domain (SS_OBJECT_SLOTS). o_depth counts the holds of the task-side lock (critical sections
     * and suspensions), o_critical the critical sections, o_suspend the suspensions and o_isr the interrupt-side regions.
     * The interrupt-side lock is held while o_critical + o_isr is nonzero. t_slot and i_slot name the slots held. */
    uint16_t o_depth, o_critical, o_suspend, o_isr, t_slot, i_slot;
    uint16_t service_depth, object_repair_count, deadline_count;
    /* The inbox's control count when this CPU last found no control request
     * due; any CPU may store it, since each stored value was checked. */
    _Atomic uint32_t control_checked;
    /* The counter value this CPU's timer compares, UINT64_MAX when it is
     * stopped (configSS_LOCAL_TIMERS; written only by this CPU). */
    uint64_t timer_armed;
#ifdef SS_OWNER_RUNTIME_STORAGE
    uint64_t *control_seen;
#else
    uint64_t control_seen[SS_OWNER_WORDS];
#endif
    unsigned long idle_pulls;
#ifdef SS_OWNER_RUNTIME_STORAGE
    bool *command_no_wait, *command_delete;
    uint64_t *publication, *command_pending, *repair, *object_repair;
    uint64_t *command_sequence;
    struct ss_kernel_pin *command_reference, *reference;
#else
    bool command_no_wait[SS_OWNER_SLOTS], command_delete[SS_OWNER_SLOTS];
    /* Keep the tick's publication scan together. */
    _Alignas(32) uint64_t publication[SS_OWNER_WORDS];
    uint64_t command_pending[SS_OWNER_WORDS];
    uint64_t repair[SS_OWNER_WORDS], object_repair[SS_OWNER_WORDS];
    uint64_t command_sequence[SS_OWNER_SLOTS];
    struct ss_kernel_pin command_reference[SS_OWNER_SLOTS];
    struct ss_kernel_pin reference[SS_OWNER_SLOTS];
#endif
    /* CPU0's tick samples this deadline of every owner; idle peers read the pull set. */
    _Alignas(SS_CACHE_LINE) _Atomic uint64_t slice_deadline;
    /* Idle pull. pull_targets: CPUs that a ready migratable task here may move to.
     * pull_requests: idle CPUs that asked this owner for work. */
    _Atomic uint64_t pull_targets, pull_requests;
#if configSS_LOCAL_TIMERS
    uint64_t device_at;
    void (*device_expire)(void *);
    void *device_cookie;
#endif
};
_Static_assert(offsetof(struct ssKernelCPU, yield_tail) / SS_CACHE_LINE ==
               (offsetof(struct ssKernelCPU, timer_armed) + sizeof(uint64_t) - 1) / SS_CACHE_LINE,
               "the owner's hot flags, depths, masks and timer shadow share one line");
/* Bit c is set while CPU c runs only its idle task. */
static _Atomic uint64_t ssKernelIdleMask;
_Static_assert(sizeof(struct ssKernelCPU) % SS_CACHE_LINE == 0 && _Alignof(struct ssKernelCPU) == SS_CACHE_LINE,
               "owners do not share cache lines");
_Static_assert(offsetof(struct ss_owner, inbox) % SS_CACHE_LINE == 0 &&
               offsetof(struct ss_owner, detached) % SS_CACHE_LINE == 0 &&
               offsetof(struct ss_owner, inbox) / SS_CACHE_LINE != offsetof(struct ss_owner, current) / SS_CACHE_LINE,
               "remote wake words have their own lines");
/* Commands a task issued inside a critical section on one CPU: the task waits for them after it leaves the section
 * (ssKernelCommandsFinish), possibly on another CPU. They stay with the CPU that recorded them, one record per
 * target, so their memory grows with the task count and not with its square. Each record holds the earliest section
 * exit on that CPU that waits for it (first), the latest command sequence and the target's incarnation. A task waits
 * for every record of its CPU no later than its own exit: its own commands, and those of earlier exits on that CPU
 * that are not yet adopted. A record that a later section reuses changes first, which a reader checks around its
 * reads. Only tasks on the CPU write the records, with the API mask held; any CPU reads them. No lifetime pin
 * remains past the section: the record names the target by slot and incarnation. */
struct ssKernelObligations {
    uint64_t generation; /* the last section exit on this CPU that left a record */
#ifdef SS_OWNER_RUNTIME_STORAGE
    _Atomic uint64_t *pending, *deletion, *first, *sequence, *incarnation;
#else
    _Atomic uint64_t pending[SS_OWNER_WORDS], deletion[SS_OWNER_WORDS];
    _Atomic uint64_t first[SS_OWNER_SLOTS], sequence[SS_OWNER_SLOTS], incarnation[SS_OWNER_SLOTS];
#endif
};
struct ssKernelWaitSet {
    _Atomic uint64_t cpus;
#ifdef SS_OWNER_RUNTIME_STORAGE
    _Atomic uint64_t *slots[configNUMBER_OF_CORES];
#else
    _Atomic uint64_t slots[configNUMBER_OF_CORES][SS_OWNER_WORDS];
#endif
};
#ifdef SS_OWNER_RUNTIME_STORAGE
static struct ssKernelTask *ssKernelTasks;
#else
static struct ssKernelTask ssKernelTasks[SS_OWNER_SLOTS];
#endif
static struct ssKernelObligations ssKernelObligations[configNUMBER_OF_CORES];
static struct ssKernelCPU ssKernelCPUs[configNUMBER_OF_CORES];
/* True while this CPU is inside a compatibility section or an object section of either domain. */
static inline bool ssKernelHolds(const struct ssKernelCPU *cpu)
{
    return cpu->object_depth || cpu->isr_depth || cpu->o_depth || cpu->o_isr;
}
static struct ss_kernel_registry ssKernelRegistry;
static struct ss_control ssKernelControl;
/* ss_control_has_pending for CPU c, reading only c's inbox line while the control path's request count equals the one
 * last checked. A changed count reads the pending and parked words; if none is due the count is recorded. Every
 * request counted at or before that load is visible to the words read after it, so a request that the record covers
 * was not due then, and a later one changes the count. A task that migrates between reading c and storing records a
 * value that was checked. */
static SS_WAKE_COLD bool ssKernelControlPendingSlow(unsigned c, uint32_t requests)
{
    if (ss_control_has_pending(&ssKernelControl, c)) return true;
    atomic_store_explicit(&ssKernelCPUs[c].control_checked, requests, memory_order_relaxed);
    return false;
}
static inline bool ssKernelControlPending(unsigned c)
{
    uint32_t requests = atomic_load_explicit(&ssKernelCPUs[c].run.inbox.control, memory_order_acquire);
    if (__builtin_expect(requests == atomic_load_explicit(&ssKernelCPUs[c].control_checked, memory_order_relaxed), 1))
        return false;
    return ssKernelControlPendingSlow(c, requests);
}
/* Gate checkpoint using this CPU's inbox copy of gate_phase so normal wakes
 * never touch ssKernelControl's shared gate line. */
static inline bool ssKernelCheckpoint(struct ss_control *control, unsigned c)
{
    unsigned gate = atomic_load_explicit(&ssKernelCPUs[c].run.inbox.gate, memory_order_acquire);
    if (__builtin_expect(gate == SS_GATE_ACQUIRING || gate == SS_GATE_HELD, 0))
        return ss_control_checkpoint(control, c);
    return false;
}
static inline void ssKernelRepairSet(struct ssKernelCPU *cpu, unsigned slot)
{
    uint64_t bit = UINT64_C(1) << (slot % 64);
    if (!(cpu->object_repair[slot / 64] & bit)) {
        cpu->object_repair[slot / 64] |= bit;
        ++cpu->object_repair_count;
    }
}
static inline void ssKernelRepairClear(struct ssKernelCPU *cpu, unsigned slot)
{
    uint64_t bit = UINT64_C(1) << (slot % 64);
    if (cpu->object_repair[slot / 64] & bit) {
        cpu->object_repair[slot / 64] &= ~bit;
        --cpu->object_repair_count;
    }
}
static SS_WAKE_COLD bool ssKernelRepairDueSlow(const struct ssKernelCPU *cpu, unsigned c)
{
    for (unsigned w = 0; w < SS_OWNER_WORDS; ++w)
        if (cpu->object_repair[w] &&
            (cpu->object_repair[w] & ~atomic_load_explicit(&ssKernelControl.parked[c].word[w], memory_order_acquire)))
            return true;
    return false;
}
/* Object repair parked on a resource waits for its release; the parked words are read only when repair is recorded. */
static inline bool ssKernelRepairDue(const struct ssKernelCPU *cpu, unsigned c)
{
    if (__builtin_expect(!cpu->object_repair_count, 1)) return false;
    return ssKernelRepairDueSlow(cpu, c);
}
static _Atomic uint64_t ssKernelTime;
/* The platform publishes the counter value at which configINITIAL_TICK_COUNT
 * began and the counter periods per tick. A CPU with a local timer arms CNTP
 * (PPI 30) for its earliest deadline or slice; its IRQ uses
 * ss_kernel_local_timer_irq. Platforms without a counter epoch keep CPU0's
 * ticked time and releases. Keep the epoch and period that ssKernelNow reads
 * on one line. `used` prevents the optimizer from splitting the fields. */
static struct {
    _Alignas(SS_CACHE_LINE) _Atomic uint64_t epoch;
    uint64_t period, span;
} ssKernelTimebase __attribute__((used));
void ss_kernel_timebase(uint64_t epoch, uint64_t period)
{
    configASSERT(epoch && period && !atomic_load_explicit(&ssKernelTimebase.epoch, memory_order_relaxed));
    /* CPU0 publishes the epoch before any task runs:
     * no deadline holds a key in ticks once keys become counter values
     * (ssKernelCounterKeys). */
    for (unsigned c = 0; c < configNUMBER_OF_CORES; ++c) {
        configASSERT(!ssKernelCPUs[c].deadlines.count);
#if configSS_LOCAL_TIMERS
        if (ssKernelUsesLocalTimer(c)) ss_deadline_unpublish(&ssKernelCPUs[c].deadlines);
#endif
    }
    ssKernelTimebase.period = period;
    /* Ticks after the epoch whose counter value fits in 64 bits. */
    ssKernelTimebase.span = (UINT64_MAX - epoch) / period;
    atomic_store_explicit(&ssKernelTimebase.epoch, epoch, memory_order_release);
}
struct ssObjectTicket { _Atomic uint32_t next, serving; };
static struct { _Alignas(SS_CACHE_LINE) struct ssObjectTicket lock; } ssAdmin;
static struct ssKernelWaitSet ssKernelAdminWait, ssDonationWait;
static struct ssKernelWaitSet ssObjectRepairWait[SS_OBJECT_SLOTS];
#ifdef SS_OWNER_RUNTIME_STORAGE
static _Atomic uint64_t *ssKernelCleanupPending, *ssKernelCleanupCompleted;
#else
static _Atomic uint64_t ssKernelCleanupPending[SS_OWNER_WORDS];
static _Atomic uint64_t ssKernelCleanupCompleted[SS_OWNER_SLOTS];
#endif
static bool ssKernelInitialized;
/* Registered live task count. Registration is administration-serialized;
 * migration updates estimates atomically without reversing the control order.
 * The series-B placement input includes running and blocked home tasks. */
static _Atomic unsigned ssKernelLoad[configNUMBER_OF_CORES];
static unsigned ssKernelIdleNext;

static inline void ssKernelSendSGI(unsigned cpu, unsigned priority, bool band)
{
    /* The active owner observes all remaining local publications before it
     * returns. One continuation replaces per-record local SGIs and SVCs. */
    if (cpu == (unsigned)portGET_CORE_ID() && ssKernelCPUs[cpu].control_draining) return;
    if (!xSchedulerRunning) return;
    SS_CAUSE_SGI_BEGIN(cpu);
    SS_CAUSE_SGI_SENT(cpu);
#if configSS_BAND_SGIS
    if (band) vInterruptCore(ss_band(priority), (uint8_t)cpu);
    else
#else
    (void)priority; (void)band;
#endif
    portYIELD_CORE((BaseType_t)cpu);
    SS_CAUSE_SGI_END(cpu);
}
static void ssKernelSGI(void *context, unsigned cpu) { (void)context; ssKernelSendSGI(cpu, 0, false); }
/* True when PSTATE.I is set on this CPU (an exception handler, or code that masked all interrupts). */
static inline bool ssKernelIrqsDisabled(void)
{
#if defined(__aarch64__)
    /* DAIF is not readable at EL0; the interrupt and supervisor entries mark the task register as EL1. */
    if (!((ullPortGetTaskRegister() >> portTASK_REGISTER_EL1_BIT) & 1U)) return false;
    uint64_t daif;
    __asm__ volatile("mrs %0, daif" : "=r"(daif));
    return (daif & 0x80) != 0;
#else
    return false;
#endif
}
#ifdef SUNSTONE_LATENCY_BAND_SWITCH
struct ss_band_switch_core ss_band_switch[configNUMBER_OF_CORES];
unsigned ss_band_switch_shift(void) { return SS_BAND_SWITCH_SHIFT; }
unsigned ss_band_switch_on(unsigned core)
{ return core < configNUMBER_OF_CORES ? ss_band_switch[core].on : 0u; }
#endif
#if configSS_BAND_SGIS
/* The publication SGI of a task of `priority`: its band's SGI (bands.h). The
 * owner's DSB ISHST precedes it, as for ssKernelSGI. */
static void ssKernelPublishSGI(void *context, unsigned cpu, unsigned priority)
{
    (void)context;
    ssKernelSendSGI(cpu, priority, true);
}
/* One line: a publication reads the publish and context members, and the
 * 48-byte table must not straddle two lines on CPU0's release path. */
static const struct ss_owner_backend ssKernelBackend __attribute__((aligned(64))) =
    { .sgi = ssKernelSGI, .publish = ssKernelPublishSGI };
#else
static const struct ss_owner_backend ssKernelBackend __attribute__((aligned(64))) = { .sgi = ssKernelSGI };
#endif
/* The kernel backend's barrier, wait and event are the architectural defaults,
 * so callers pass NULL and never read the backend line for them. */
static bool ssKernelHandlePin(void *task, struct ss_kernel_pin *pin)
{
    return ss_kernel_handle_pin_with(&ssKernelRegistry, NULL, task, pin);
}
static unsigned ssKernelCPUId(void) { return (unsigned)portGET_CORE_ID(); }
static TaskHandle_t ssKernelCurrentSnapshot(unsigned cpu)
{
    return __atomic_load_n(&portCURRENT_TCB(cpu), __ATOMIC_ACQUIRE);
}
static uint64_t ssKernelNow(void)
{
#if configSS_LOCAL_TIMERS
    const uint64_t epoch = atomic_load_explicit(&ssKernelTimebase.epoch, memory_order_acquire);
    if (epoch) {
        /* EL0 reads the counter too (CNTKCTL_EL1.EL0PCTEN). A read the core
         * performs early can precede the epoch only on CPU0 at publication. */
        uint64_t count;
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(count) :: "memory");
        return configINITIAL_TICK_COUNT + (count > epoch ? (count - epoch) / ssKernelTimebase.period : 0);
    }
#endif
    return atomic_load_explicit(&ssKernelTime, memory_order_acquire);
}
/* Deadline keys (kernel/scheduler/deadline.h, stage D). With the counter time
 * base, a key is the counter value at which a wait ends: a tick wait's key is
 * the value at which its tick begins, and a precise wait's key is its own
 * counter value (ss_kernel_notify_take_until), so the two kinds share each
 * CPU's heap and the timer compares the key itself. Without the time base
 * (local timers off, or before the platform publishes the epoch) a key is a
 * kernel tick. */
static inline bool ssKernelCounterKeys(void)
{
#if configSS_LOCAL_TIMERS
    return atomic_load_explicit(&ssKernelTimebase.epoch, memory_order_acquire) != 0;
#else
    return false;
#endif
}
/* Now, as a key. A counter read the core performs early is an earlier now,
 * which can only postpone an expiry. */
static uint64_t ssKernelKeyNow(void)
{
#if configSS_LOCAL_TIMERS
    if (ssKernelCounterKeys()) {
        uint64_t count;
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(count) :: "memory");
        return count;
    }
#endif
    return ssKernelNow();
}
/* The key of kernel tick `tick`, UINT64_MAX (no key) for a tick beyond the
 * counter's 64-bit range. */
static uint64_t ssKernelTickKey(uint64_t tick)
{
#if configSS_LOCAL_TIMERS
    const uint64_t epoch = atomic_load_explicit(&ssKernelTimebase.epoch, memory_order_acquire);
    if (epoch) {
        if (tick < configINITIAL_TICK_COUNT) return epoch;
        if (tick - configINITIAL_TICK_COUNT >= ssKernelTimebase.span) return UINT64_MAX;
        return epoch + (tick - configINITIAL_TICK_COUNT) * ssKernelTimebase.period;
    }
#endif
    return tick;
}
#ifdef SUNSTONE_LATENCY_CAUSE
/* The CPUs whose deadlines CPU0's tick reads: all of them, or CPU0 alone when
 * the others arm their own timers. */
unsigned ss_kernel_tick_scan_mask(void)
{
#if configSS_LOCAL_TIMERS
    if (atomic_load_explicit(&ssKernelTimebase.epoch, memory_order_acquire)) return 1u;
#endif
    return (1u << configNUMBER_OF_CORES) - 1u;
}
#endif
#ifdef SUNSTONE_LATENCY
/* The counter value at which kernel tick `tick` begins, for the latency
 * diagnostic's ready stamps of deadline wakes. */
uint64_t ss_latency_tick_counter(uint64_t tick)
{
    const uint64_t epoch = atomic_load_explicit(&ssKernelTimebase.epoch, memory_order_acquire);
    configASSERT(epoch && tick >= configINITIAL_TICK_COUNT && tick - configINITIAL_TICK_COUNT < ssKernelTimebase.span);
    return epoch + (tick - configINITIAL_TICK_COUNT) * ssKernelTimebase.period;
}
#endif
static TCB_t *ssKernelSelf(void)
{
    /* One architectural snapshot binds task identity across migration; once a
     * task has been restored the TCB field is nonzero, avoiding a read of
     * xSchedulerRunning on the wake path. */
    uintptr_t tcb = (uintptr_t)(ullPortGetTaskRegister() & portTASK_REGISTER_TCB_MASK);
    if (__builtin_expect(tcb != 0, 1)) return (TCB_t *)tcb;
    return portCURRENT_TCB(ssKernelCPUId());
}
static UBaseType_t ssKernelTaskMask(void);
static BaseType_t ssKernelSchedulerState(void)
{
    if (!xSchedulerRunning) return taskSCHEDULER_NOT_STARTED;
    UBaseType_t irq = ssKernelTaskMask();
    BaseType_t state = ssKernelCPUs[ssKernelCPUId()].preempt ?
        taskSCHEDULER_SUSPENDED : taskSCHEDULER_RUNNING;
    portCLEAR_INTERRUPT_MASK(irq);
    return state;
}
static void ssKernelMissedYield(void)
{
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    ssKernelCPUs[ssKernelCPUId()].reschedule = true;
    portCLEAR_INTERRUPT_MASK(irq);
}
static struct ssKernelTask *ssKernelCurrent(void)
{
    TCB_t *t = ssKernelSelf();
    configASSERT(t && t->uxOwnerSlot < SS_OWNER_SLOTS);
    return &ssKernelTasks[t->uxOwnerSlot];
}
static bool ssKernelNeedsFrame(const struct ssKernelCPU *cpu)
{
    const struct ss_owner_task *current = cpu->run.current;
    if (!current) return true;
    /* Bootstrap and queue selection both install the embedded ready link.
     * Use it directly so the execution load need not wait for a slot lookup. */
    const struct ssKernelTask *s = (const struct ssKernelTask *)
        ((const char *)current - offsetof(struct ssKernelTask, ready));
    unsigned state = atomic_load_explicit(&s->execution, memory_order_acquire);
    return (state != SS_K_RUNNING && state != SS_K_READY) || s->detach_pending;
}
/* New task-side work waits before it owns notification or object resources.
 * Nested sections inherit the outer admission. The API mask excludes this
 * CPU's freeze ACK until its newly admitted block or lock hold is committed. */
static UBaseType_t ssKernelTaskMask(void)
{
    for (;;) {
        UBaseType_t irq = portSET_INTERRUPT_MASK();
        if (!xSchedulerRunning) return irq;
        unsigned c = ssKernelCPUId();
        struct ssKernelCPU *cpu = &ssKernelCPUs[c];
        if (cpu->preempt || ssKernelHolds(cpu) || irq <= portMAX_API_PRIORITY_MASK) return irq;
        unsigned gate = atomic_load_explicit(&ssKernelControl.gate_phase, memory_order_acquire);
        if (gate != SS_GATE_ACQUIRING && gate != SS_GATE_HELD) return irq;
        configASSERT(!ssKernelNeedsFrame(cpu));
        (void)ss_control_checkpoint(&ssKernelControl, c);
        portCLEAR_INTERRUPT_MASK(irq);
#ifdef SS_KERNEL_TEST_ADMIN_ENTER
        if (ss_kernel_test_admission_wait) ss_kernel_test_admission_wait(c, gate);
#endif
        ss_owner_wait(NULL);
#ifdef SS_KERNEL_TEST_ADMIN_ENTER
        if (ss_kernel_test_admission_resume) ss_kernel_test_admission_resume();
#endif
    }
}
static bool ssKernelCanPreempt(void)
{
    /* Boot-time controls can mark ready work before a task owns SP_EL0.
     * The first-task restore establishes that stack before ordinary yields. */
    if (!xSchedulerRunning) return false;
#if ( configUSE_TASK_PREEMPTION_DISABLE == 1 )
    TCB_t *task = ssKernelSelf();
    if (task && task->xPreemptionDisable) {
        unsigned state = atomic_load_explicit(&ssKernelTasks[task->uxOwnerSlot].execution,
                                               memory_order_acquire);
        /* Blocking, suspension and deletion still have to save their frame.
         * A voluntary yield deferred by an object hold also survives a task's
         * automatic-preemption disable setting. */
        if (state == SS_K_RUNNING || state == SS_K_READY)
            return ssKernelCPUs[ssKernelCPUId()].explicit_yield;
    }
#endif
    return true;
}
static inline __attribute__((always_inline)) void ssKernelForce(unsigned cpu)
{
    /* Controls and retirement are urgent regardless of running priority. */
    SS_CAUSE_SGI_BEGIN(cpu);
    ss_owner_barrier(NULL);
    ssKernelSGI(NULL, cpu);
    SS_CAUSE_SGI_END(cpu);
}
#if configSS_BAND_SGIS
/* CPU c, with the API mask held: its running task is now of `priority`, so
 * its open mask becomes that priority's band mask (bands.h). Every later
 * task-level exit from the API mask writes it (portmacro.h, portOPEN_MASK); a
 * change inside an interrupt requests a reschedule, so the interrupt exit
 * reaches the context restore, which writes it too. */
static inline __attribute__((always_inline)) void ssKernelBandSet(unsigned c, unsigned priority)
{
#ifdef SUNSTONE_LATENCY_BAND_SWITCH
    portSET_OPEN_MASK(c, ss_band_switch_mask(c, ss_band_mask(priority)));
#else
    portSET_OPEN_MASK(c, ss_band_mask(priority));
#endif
}
/* Signal CPU c, from c itself, for its highest pending hint at that hint's
 * band, as its publication did: a pending lower band stays held while c runs
 * a higher one. Nothing pending sends nothing. */
static inline void ssKernelSignalPending(unsigned c)
{
    int top = ss_owner_pending_top(&ssKernelCPUs[c].run);
    SS_CAUSE_SGI_BEGIN(c);
    ss_owner_barrier(NULL);
    if (top >= 0) ssKernelPublishSGI(NULL, c, (unsigned)top);
    SS_CAUSE_SGI_END(c);
}
#else
#define ssKernelBandSet(c, priority) ((void)0)
#define ssKernelSignalPending(c) ssKernelForce(c)
#endif
static void ssKernelWaitSetWakeCPU(struct ssKernelWaitSet *wait, unsigned cpu)
{
    ss_control_wake_mask(&ssKernelControl, cpu, wait->slots[cpu], wait);
}
static void ssKernelWaitSetRelease(struct ssKernelWaitSet *wait)
{
    uint64_t cpus = atomic_exchange_explicit(&wait->cpus, 0, memory_order_acquire);
    while (cpus) {
        unsigned cpu = (unsigned)__builtin_ctzll(cpus);
        cpus &= cpus - 1;
        ssKernelWaitSetWakeCPU(wait, cpu);
    }
}
static void ssKernelWaitSetPark(struct ssKernelWaitSet *wait, unsigned cpu, unsigned slot)
{
    ss_control_park_on(&ssKernelControl, cpu, slot, wait);
    atomic_fetch_or_explicit(&wait->slots[cpu][slot / 64],
                            UINT64_C(1) << (slot % 64), memory_order_release);
    atomic_fetch_or_explicit(&wait->cpus, UINT64_C(1) << cpu, memory_order_release);
    ss_owner_barrier(NULL);
}
static inline void ssTicketAcquire(struct ssObjectTicket *lock)
{
    const uint32_t ticket = atomic_fetch_add_explicit(&lock->next, 1, memory_order_relaxed);
    while (atomic_load_explicit(&lock->serving, memory_order_acquire) != ticket) ss_owner_wait(NULL);
}
static inline void ssTicketRelease(struct ssObjectTicket *lock)
{
    atomic_store_explicit(&lock->serving, atomic_load_explicit(&lock->serving, memory_order_relaxed) + 1, memory_order_release);
    ss_owner_event(NULL);
}
static bool ssTicketTryAcquire(struct ssObjectTicket *lock)
{
    uint32_t serving = atomic_load_explicit(&lock->serving, memory_order_acquire);
    return atomic_compare_exchange_strong_explicit(&lock->next, &serving,
        serving + 1, memory_order_acq_rel, memory_order_acquire);
}
static void ssTicketPark(struct ssKernelWaitSet *wait, struct ssObjectTicket *lock,
                         unsigned cpu, unsigned slot)
{
    uint64_t bit = UINT64_C(1) << cpu;
    ssKernelWaitSetPark(wait, cpu, slot);
    if (atomic_load_explicit(&lock->next, memory_order_acquire) ==
        atomic_load_explicit(&lock->serving, memory_order_acquire) &&
        (atomic_fetch_and_explicit(&wait->cpus, ~bit, memory_order_acq_rel) & bit))
        ssKernelWaitSetWakeCPU(wait, cpu);
}
static void ssKernelAdminEnter(void)
{
#ifdef SS_KERNEL_TEST_ADMIN_ENTER
    ss_kernel_test_admin_enter(ssKernelCPUId());
#endif
    ssTicketAcquire(&ssAdmin.lock);
}
static void ssKernelAdminExit(void)
{
    ssTicketRelease(&ssAdmin.lock);
    ssKernelWaitSetRelease(&ssKernelAdminWait);
}
static bool ssKernelAdminTryEnter(void)
{
#ifdef SS_KERNEL_TEST_ADMIN_ENTER
    ss_kernel_test_admin_enter(ssKernelCPUId());
#endif
    return ssTicketTryAcquire(&ssAdmin.lock);
}
static bool ssKernelApply(void *, unsigned, void *, const struct ss_control_state *);
static bool ssKernelControlPrepare(void *, unsigned, unsigned);
static bool ssKernelControlPause(void *, unsigned);
static bool ssKernelDetach(void *, unsigned, void *, struct ss_control_transfer *);
static bool ssKernelControlDeferred(void *, unsigned);
static void ssKernelAdopt(void *, unsigned, void *, const struct ss_control_transfer *);
static bool ssKernelDrained(void *, unsigned, unsigned);
static void ssKernelRetired(void *, unsigned, uint64_t);
static bool ssKernelDispatch(void *, unsigned);
static void ssKernelInspect(void *, unsigned, unsigned);
static void ssKernelExpired(void *, const struct ss_deadline_result *);
static bool ssKernelPublishReference(struct ss_kernel_pin *);
static void ssKernelSliceRefresh(unsigned, bool, bool);
#if configSS_LOCAL_TIMERS
static void ssKernelTimerRequest(unsigned, struct ssKernelCPU *);
#else
#define ssKernelTimerSync(c, cpu) ((void)(c), (void)(cpu), UINT64_MAX)
#define ssKernelTimerFinish(c, cpu, idle) ((void)(c), (void)(cpu), (void)(idle))
#define ssKernelTimerRequest(c, cpu) ((void)(c), (void)(cpu))
#endif
static void ssKernelRetirement(void *context, unsigned slot, unsigned coordinator)
{
    (void)context; (void)coordinator;
    ss_control_retirement(&ssKernelControl, slot);
}

#ifdef SS_OWNER_RUNTIME_STORAGE
/* Task storage is laid out once for the most slots the image can reach and mapped as the slot count grows
 * (apps/os/large.c), so a growth moves nothing another CPU reads. An image without that interface (the
 * standalone admission check) takes one extent for its boot count and does not grow. */
extern uint64_t os_scheduler_owner_bound(void) __attribute__((weak));
extern void *os_scheduler_owner_reserve(uint64_t bytes) __attribute__((weak));
extern int os_scheduler_owner_commit(void *memory, uint64_t bytes) __attribute__((weak));
extern void *os_scheduler_owner_memory(uint64_t bytes, uint64_t align) __attribute__((weak));

_Atomic unsigned ss_owner_slots;
unsigned ss_owner_slot_shift;
static unsigned ssKernelSlotLimit;
static bool ssKernelGrows;
static void *ssKernelOwnerBacking;

/* One pass over the layout: `reserve` slots place every array, the arrays' entries for `committed` slots are
 * mapped already and those for `commit` slots are mapped now. Boot binds the pointers once (assign). */
struct ssKernelLayout {
    unsigned char *base;
    size_t used;
    unsigned reserve, commit, committed;
    bool assign;
    int status;
};
static void *ssKernelStorageTake(struct ssKernelLayout *l, size_t reserve, size_t commit, size_t committed,
                                 size_t size, size_t alignment)
{
    const size_t pad = (0u - l->used) & (alignment - 1);
    if (l->used == SIZE_MAX || pad > SIZE_MAX - l->used || reserve > (SIZE_MAX - l->used - pad) / size) {
        l->used = SIZE_MAX;
        return NULL;
    }
    const size_t offset = l->used + pad;
    l->used = offset + reserve * size;
    if (!l->base) return NULL;
    unsigned char *at = l->base + offset;
    if (commit > committed && os_scheduler_owner_commit && !l->status)
        l->status = os_scheduler_owner_commit(at + committed * size, (commit - committed) * size);
    return at;
}

#define SS_SLOTS_OF(n) ((size_t)(n))
#define SS_WORDS_OF(n) (((size_t)(n) + 63u) / 64u)
static size_t ssKernelBindStorage(struct ssKernelLayout *l)
{
#define TAKE(count, size, alignment) \
    ssKernelStorageTake(l, count(l->reserve), count(l->commit), count(l->committed), (size), (alignment))
#define ASSIGN(member, count, alignment) do { \
        void *at_ = TAKE(count, sizeof *(member), (alignment)); \
        if (l->assign) (member) = at_; \
    } while (0)
#define BIND(member, count) ASSIGN((member), count, __alignof__(*(member)))
#define LINE(member, count) ASSIGN((member), count, SS_CACHE_LINE)
#define SS_SOURCES_OF(n) ((n) ? (size_t)SS_OWNER_SOURCES : 0u)
    BIND(ssKernelRegistry.descriptor, SS_SLOTS_OF);
    BIND(ssKernelRegistry.registered, SS_SLOTS_OF);
    BIND(ssKernelRegistry.mapped, SS_SLOTS_OF);
    BIND(ssKernelTasks, SS_SLOTS_OF);
    BIND(ssKernelControl.slot, SS_SLOTS_OF);
    LINE(ssKernelCleanupPending, SS_WORDS_OF);
    BIND(ssKernelCleanupCompleted, SS_SLOTS_OF);
    for (unsigned c = 0; c < configNUMBER_OF_CORES; ++c) {
        struct ssKernelCPU *cpu = &ssKernelCPUs[c];
        LINE(ssKernelControl.pending[c].word, SS_WORDS_OF);
        LINE(ssKernelControl.parked[c].word, SS_WORDS_OF);
        LINE(ssKernelControl.parked_on[c], SS_SLOTS_OF);
        /* A deadline heap holds at most one entry for each task. */
        LINE(cpu->deadline_entries, SS_SLOTS_OF);
        LINE(cpu->command_no_wait, SS_SLOTS_OF);
        BIND(cpu->command_delete, SS_SLOTS_OF);
        LINE(cpu->publication, SS_WORDS_OF);
        BIND(cpu->command_pending, SS_WORDS_OF);
        BIND(cpu->repair, SS_WORDS_OF);
        BIND(cpu->object_repair, SS_WORDS_OF);
        BIND(cpu->control_seen, SS_WORDS_OF);
        BIND(cpu->command_sequence, SS_SLOTS_OF);
        BIND(cpu->command_reference, SS_SLOTS_OF);
        BIND(cpu->reference, SS_SLOTS_OF);
        struct ssKernelObligations *obligations = &ssKernelObligations[c];
        LINE(obligations->pending, SS_WORDS_OF);
        BIND(obligations->deletion, SS_WORDS_OF);
        BIND(obligations->first, SS_SLOTS_OF);
        BIND(obligations->sequence, SS_SLOTS_OF);
        BIND(obligations->incarnation, SS_SLOTS_OF);
        /* The entry encoding is fixed by the reserved count (ss_kernel_admit_owner_tasks). */
        if (l->reserve > SS_OWNER_SHORT_SLOTS) LINE(cpu->run.wide_outbox, SS_SOURCES_OF);
        for (unsigned p = 0; p < SS_OWNER_PRIORITIES; ++p) {
            LINE(cpu->run.spill[p], SS_WORDS_OF);
            LINE(cpu->run.detached[p], SS_WORDS_OF);
        }
        LINE(ssKernelAdminWait.slots[c], SS_WORDS_OF);
        LINE(ssDonationWait.slots[c], SS_WORDS_OF);
        for (unsigned o = 0; o < SS_OBJECT_SLOTS; ++o)
            LINE(ssObjectRepairWait[o].slots[c], SS_WORDS_OF);
    }
#undef SS_SOURCES_OF
#undef LINE
#undef BIND
#undef ASSIGN
#undef TAKE
    return l->used;
}

/* The boot count of tasks: the linked declarations and one idle task per CPU (apps/os/image-tables.c). Slots start at
 * the power of two that holds them; the count grows by doubling (ssKernelGrow) up to a limit set by memory: every
 * array here is per slot, so the storage laid out for n slots (ssKernelBindStorage) grows linearly with n, and the
 * first power of two whose storage reaches the memory the ledger has free is a count that memory cannot hold. Only
 * that interval of addresses is reserved; pages are mapped as the count grows. The slot encoding of outbox entries
 * is sized for that limit at boot and does not change. A growing registry fills each block to half its slots
 * (ss_kernel_registry_sparse), so the boot block holds twice the boot count. */
int ss_kernel_admit_owner_tasks(unsigned count)
{
    const bool grows = os_scheduler_owner_bound && os_scheduler_owner_reserve && os_scheduler_owner_commit;
    if (ssKernelOwnerBacking || ssKernelInitialized || count < configNUMBER_OF_CORES ||
        count > SS_OWNER_HINT_SLOT_COUNT / 2u) return 0;
    if (grows) count *= 2u;
    const unsigned shift = count > 1 ? 32u - (unsigned)__builtin_clz(count - 1u) : 0;
    unsigned limit = 1u << shift;
    if (grows) {
        const uint64_t memory = os_scheduler_owner_bound();
        for (;;) {
            struct ssKernelLayout measure = { .reserve = limit };
            const size_t bytes = ssKernelBindStorage(&measure);
            if (limit >= SS_OWNER_HINT_SLOT_COUNT || bytes == SIZE_MAX || bytes >= memory) break;
            limit *= 2u;
        }
    }
    struct ssKernelLayout layout = { .reserve = limit, .commit = 1u << shift };
    size_t bytes = ssKernelBindStorage(&layout);
    if (bytes == SIZE_MAX) return 0;
    layout.base = grows ? os_scheduler_owner_reserve(bytes) :
                  os_scheduler_owner_memory ? os_scheduler_owner_memory(bytes, SS_CACHE_LINE) : NULL;
    if (!layout.base) return 0;
    layout.used = 0;
    (void)ssKernelBindStorage(&layout);
    if (layout.status) return 0;
    ssKernelOwnerBacking = layout.base;
    ssKernelSlotLimit = limit;
    ssKernelGrows = grows;
    ss_owner_slot_shift = (unsigned)__builtin_ctz(limit);
    atomic_store_explicit(&ss_owner_slots, 1u << shift, memory_order_relaxed);
    return 1;
}

/* Double the slot count when registration finds no free slot: map the new slots' storage, make their descriptors
 * closed, then store the count, under administration, so a reader that sees the count finds the slots ready. The
 * pages are zeroed before their translation is published with DSB ISH (apps/os/large.c), so a CPU that reaches them
 * through a count it read without ordering still reads zero. A task
 * caller with no API mask or lock held; one growth at a time, and a caller that finds one running sleeps until it ends,
 * as the task that grows may be waiting for this core. */
static _Atomic bool ssKernelGrowing;
static bool ssKernelGrow(unsigned seen)
{
    while (atomic_exchange_explicit(&ssKernelGrowing, true, memory_order_acquire)) vTaskDelay(1);
    const unsigned slots = SS_OWNER_SLOTS;
    bool grown = slots != seen;
    if (!grown && slots < ssKernelSlotLimit && os_scheduler_owner_commit) {
        struct ssKernelLayout layout = { .base = ssKernelOwnerBacking, .reserve = ssKernelSlotLimit,
                                         .commit = 2u * slots, .committed = slots };
        (void)ssKernelBindStorage(&layout);
        if (!layout.status) {
            UBaseType_t irq = portSET_INTERRUPT_MASK();
            ssKernelAdminEnter();
            ss_kernel_registry_extend(&ssKernelRegistry, slots, 2u * slots);
            atomic_store_explicit(&ss_owner_slots, 2u * slots, memory_order_release);
            ssKernelAdminExit();
            portCLEAR_INTERRUPT_MASK(irq);
            grown = true;
        }
    }
    atomic_store_explicit(&ssKernelGrowing, false, memory_order_release);
    return grown;
}
#endif

static void ssKernelInitialize(void)
{
    SS_KERNEL_PERTURB(SS_PERTURB_API_ENTRY);
    if (ssKernelInitialized) return; /* Boot CPU only, before scheduler start. */
    struct ss_control_ops ops = {
        .prepare = ssKernelControlPrepare,
        .pause = ssKernelControlPause,
        .apply = ssKernelApply,
        .deferred = ssKernelControlDeferred,
        .detach = ssKernelDetach,
        .adopt = ssKernelAdopt,
        .drained = ssKernelDrained,
        .retired = ssKernelRetired,
        .dispatch = ssKernelDispatch
    };
    ss_control_init(&ssKernelControl, (UINT64_C(1) << configNUMBER_OF_CORES) - 1,
                    &ssKernelBackend, &ops);
    for (unsigned c = 0; c < configNUMBER_OF_CORES; ++c)
        ss_owner_init(&ssKernelCPUs[c].run, c, &ssKernelBackend);
#ifdef SS_OWNER_RUNTIME_STORAGE
    configASSERT(ssKernelOwnerBacking);
    {
        const unsigned slots = SS_OWNER_SLOTS;
        struct ssKernelLayout layout = { .base = ssKernelOwnerBacking, .reserve = ssKernelSlotLimit,
                                         .commit = slots, .committed = slots, .assign = true };
        (void)ssKernelBindStorage(&layout);
    }
#endif
    ss_kernel_registry_init_retirement(&ssKernelRegistry, NULL,
                                       ssKernelRetirement, NULL, 0);
#ifdef SS_OWNER_RUNTIME_STORAGE
    if (ssKernelGrows) ss_kernel_registry_sparse(&ssKernelRegistry);
#endif
    for (unsigned c = 0; c < configNUMBER_OF_CORES; ++c) {
        ss_control_attach_inbox(&ssKernelControl, c, &ssKernelCPUs[c].run.inbox);
        unsigned deadlines = SS_OWNER_SLOTS;
#ifdef SS_OWNER_RUNTIME_STORAGE
        deadlines = ssKernelSlotLimit;
#endif
        ss_deadline_init(&ssKernelCPUs[c].deadlines, ssKernelCPUs[c].deadline_entries, deadlines);
        atomic_init(&ssKernelCPUs[c].slice_deadline, UINT64_MAX);
        ssKernelCPUs[c].timer_armed = UINT64_MAX;
    }
    atomic_init(&ssKernelTime, configINITIAL_TICK_COUNT);
    atomic_init(&ssAdmin.lock.next, 0);
    atomic_init(&ssAdmin.lock.serving, 0);
    ssKernelInitialized = true;
}

/* Reject duplicate/live/cleanup-pending static buffers before upstream
 * construction can overwrite their TLS and allocation ownership fields. */
static bool ssKernelStaticAvailable(StaticTask_t *buffer)
{
    ssKernelInitialize();
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    ssKernelAdminEnter();
    bool available = true;
    for (unsigned slot = 0; slot < SS_OWNER_SLOTS; ++slot)
        if (ssKernelRegistry.registered[slot] &&
            ssKernelRegistry.descriptor[slot].task == (void *)buffer) { available = false; break; }
    ssKernelAdminExit();
    portCLEAR_INTERRUPT_MASK(irq);
    return available;
}

struct ssKernelCreation {
    TCB_t *task;
    unsigned owner;
#ifdef SUNSTONE_SYSINFO_ACCOUNT
    struct ss_account_task *account;
#endif
};
static void ssKernelNotificationWake(void *context, struct ss_notification *notification, uint64_t waiters)
{
    struct ssKernelTask *s = context;
    while (waiters) {
        unsigned cpu = (unsigned)__builtin_ctzll(waiters);
        waiters &= waiters - 1;
        ss_control_wake_on(&ssKernelControl, cpu, s->ready.slot, notification);
    }
}
static void ssKernelSlotInitialize(void *opaque, unsigned slot, uint64_t incarnation)
{
    struct ssKernelCreation *creation = opaque;
    TCB_t *t = creation->task;
    struct ssKernelTask *s = &ssKernelTasks[slot];
    /* Readers can still validate the old incarnation while this slot is
     * reused. Leave its first four atomics to the individual stores below.
     * In particular no memset may race a load of execution or effective. */
    size_t tail = offsetof(struct ssKernelTask, notification);
    memset((char *)s + tail, 0, sizeof *s - tail);
#ifdef SUNSTONE_SYSINFO_ACCOUNT
    s->account = creation->account;
#endif
    s->ready = (struct ss_owner_task){ .context = t, .slot = slot,
                                      .priority = (unsigned)t->uxPriority,
                                      .affinity = (uint8_t)t->uxCoreAffinityMask };
    ss_deadline_entry_init(&s->deadline);
    for (unsigned n = 0; n < configTASK_NOTIFICATION_ARRAY_ENTRIES; ++n) {
        ss_notification_init(&s->notification[n], 0);
        s->notification[n].owner_wake = ssKernelNotificationWake;
        s->notification[n].owner_context = s;
    }
    atomic_init(&s->owner, creation->owner);
    atomic_store_explicit(&s->execution, SS_K_READY, memory_order_release);
    atomic_init(&s->transfer_execution, SS_K_READY);
    atomic_init(&s->outcome, SS_K_WAITING);
    atomic_store_explicit(&s->effective, (unsigned)t->uxPriority, memory_order_release);
    atomic_init(&s->base, (unsigned)t->uxPriority);
    atomic_init(&s->donation, 0);
    atomic_init(&s->mutexes, 0);
    atomic_init(&s->os_locks, 0);
    s->off_cpu = true;
    t->uxOwnerSlot = slot;
    ss_control_register(&ssKernelControl, slot, &ssKernelRegistry.descriptor[slot],
                        incarnation, creation->owner, (unsigned)t->uxPriority,
                        (uint64_t)t->uxCoreAffinityMask);
}
static bool ssKernelAddTask(TCB_t *t, const void *const *requested_space)
{
    ssKernelInitialize();
    t->uxOwnerSlot = SS_KERNEL_NO_SLOT;
    uint64_t mask = (uint64_t)t->uxCoreAffinityMask &
                    ((UINT64_C(1) << configNUMBER_OF_CORES) - 1);
    if (!mask) return false;
#ifdef SUNSTONE_SYSINFO_ACCOUNT
    struct ss_account_task *account = ss_account_task_create(t->pcTaskName);
    if (!account) return false;
#endif
    const bool idle = (t->uxTaskAttributes & taskATTRIBUTE_IS_IDLE) != 0;
#ifdef SS_OWNER_RUNTIME_STORAGE
retry:;
#endif
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    ssKernelAdminEnter();
#ifdef SS_OWNER_RUNTIME_STORAGE
    /* Before the scheduler starts, keep a slot for each idle task still to come. A full table, half the slots of a
     * growing one, grows (ssKernelGrow) until memory refuses. */
    const unsigned remaining_idle = configNUMBER_OF_CORES - ssKernelIdleNext, slots = SS_OWNER_SLOTS;
    if (uxCurrentNumberOfTasks >= (ssKernelGrows ? slots / 2u : slots) - (idle ? 0 : remaining_idle)) {
        ssKernelAdminExit();
        portCLEAR_INTERRUPT_MASK(irq);
        if (ssKernelGrow(slots)) goto retry;
#ifdef SUNSTONE_SYSINFO_ACCOUNT
        ss_account_task_retire(account);
#endif
        return false;
    }
#endif
    unsigned owner = (unsigned)__builtin_ctzll(mask);
    for (unsigned c = owner + 1; c < configNUMBER_OF_CORES; ++c)
        if ((mask & (UINT64_C(1) << c)) && atomic_load_explicit(&ssKernelLoad[c], memory_order_relaxed) <
            atomic_load_explicit(&ssKernelLoad[owner], memory_order_relaxed))
            owner = c;
    if (idle) {
        configASSERT(!xSchedulerRunning && ssKernelIdleNext < configNUMBER_OF_CORES);
        owner = ssKernelIdleNext++;
        t->uxCoreAffinityMask = (UBaseType_t)1 << owner;
    }
    struct ssKernelCreation creation = { .task = t, .owner = owner };
#ifdef SUNSTONE_SYSINFO_ACCOUNT
    creation.account = account;
#endif
    unsigned slot = ss_kernel_handle_register(&ssKernelRegistry, t,
                                              ssKernelSlotInitialize, &creation);
    if (slot < SS_OWNER_SLOTS) {
#ifdef SUNSTONE_SYSINFO_ACCOUNT
        ss_account_task_bind(account, slot, atomic_load_explicit(
            &ssKernelRegistry.descriptor[slot].incarnation, memory_order_relaxed),
            (unsigned)t->uxPriority, (uint64_t)t->uxCoreAffinityMask);
#endif
        atomic_fetch_add_explicit(&ssKernelLoad[owner], 1, memory_order_relaxed);
        ++uxCurrentNumberOfTasks;
        ++uxTaskNumber;
#if configUSE_TRACE_FACILITY == 1
        t->uxTCBNumber = uxTaskNumber;
#endif
        portSETUP_TCB(t);
#ifdef SUNSTONE_OS_SPACE_H
        os_space_assign(ssKernelSelf(), t, requested_space);
#else
        (void)requested_space;
        traceTASK_CREATE(t);
#endif
        tracePOST_MOVED_TASK_TO_READY_STATE(t);
    }
    ssKernelAdminExit();
#ifdef SS_OWNER_RUNTIME_STORAGE
    if (slot == SS_KERNEL_NO_SLOT && !idle) {
        portCLEAR_INTERRUPT_MASK(irq);
        if (ssKernelGrow(slots)) goto retry;
        irq = portSET_INTERRUPT_MASK();
    }
#endif
    if (slot < SS_OWNER_SLOTS) {
        if (!xSchedulerRunning || owner == ssKernelCPUId()) {
            configASSERT(ss_owner_enqueue(&ssKernelCPUs[owner].run, &ssKernelTasks[slot].ready, false));
        } else {
            struct ss_kernel_pin pin;
            configASSERT(ssKernelHandlePin(t, &pin));
            (void)ssKernelPublishReference(&pin);
        }
    }
    bool yield = false;
    if (slot < SS_OWNER_SLOTS && xSchedulerRunning) {
        struct ssKernelCPU *cpu = &ssKernelCPUs[ssKernelCPUId()];
        if (owner == ssKernelCPUId() && t->uxPriority > portCURRENT_TCB(owner)->uxPriority) {
            cpu->reschedule = true;
            yield = !cpu->preempt;
        }
        if (owner == ssKernelCPUId()) ssKernelSliceRefresh(owner, false, true);
    }
    portCLEAR_INTERRUPT_MASK(irq);
#ifdef SUNSTONE_SYSINFO_ACCOUNT
    if (slot >= SS_OWNER_SLOTS) ss_account_task_retire(account);
#endif
    if (yield && ssKernelCanPreempt()) portYIELD();
    return slot < SS_OWNER_SLOTS;
}
static void ssKernelBootstrap(void)
{
    for (unsigned c = 0; c < configNUMBER_OF_CORES; ++c) {
        TCB_t *t = xIdleTaskHandles[c];
        struct ssKernelTask *s = &ssKernelTasks[t->uxOwnerSlot];
        configASSERT(atomic_load_explicit(&s->owner, memory_order_relaxed) == c);
        configASSERT(ss_owner_remove(&ssKernelCPUs[c].run, &s->ready));
        ssKernelCPUs[c].run.current = &s->ready;
        atomic_store_explicit(&s->execution, SS_K_RUNNING, memory_order_release);
        s->off_cpu = false;
    }
}

#ifdef SUNSTONE_SYSINFO_ACCOUNT
/* In the count-only fallback a remote switch does not even fetch a task's
 * observation pointer. The IRQ path and the inventory remain available. */
static inline bool ssKernelTimesCPU(unsigned core)
{
#ifdef SUNSTONE_SYSINFO_NO_RT_TASK_TIME
    return core == 0;
#else
    (void)core;
    return true;
#endif
}
void ssKernelAccountFirst(void)
{
    unsigned c = ssKernelCPUId();
    if (!ssKernelTimesCPU(c)) return;
    struct ss_owner_task *selected = ssKernelCPUs[c].run.current;
    ss_account_switch_in_masked(c, ssKernelTasks[selected->slot].account,
                         (((TCB_t *)selected->context)->uxTaskAttributes & taskATTRIBUTE_IS_IDLE) != 0);
}

bool ss_kernel_account_metadata(unsigned slot, uint64_t incarnation, unsigned *priority,
                                uint64_t *affinity, unsigned *state)
{
    struct ssKernelTask *s = &ssKernelTasks[slot];
    struct ss_kernel_metadata_fields fields = {&s->effective, &ssKernelControl.slot[slot].affinity, &s->execution};
    return ss_kernel_read_metadata(&ssKernelRegistry.descriptor[slot], incarnation, fields, priority, affinity, state);
}
#endif

/* Upstream construction initializes TLS, allocation ownership and the port
 * frame. Its destructor also handles admission failure before slot ownership. */
static bool ssKernelAdmitInSpace(TCB_t *task, const void *const *space)
{
    if (ssKernelAddTask(task,space)) return true;
    prvDeleteTCB(task);
    return false;
}
static bool ssKernelAdmitTask(TCB_t *task)
{
    return ssKernelAdmitInSpace(task,NULL);
}
#ifdef SUNSTONE_OS_SPACE_H
/* The explicit tag and affinity travel with this construction. Allocations
 * can sleep or migrate before the scheduler commits the task to its owner. */
TaskHandle_t os_task_create_static_affinity_set(const void *space,TaskFunction_t entry,const char *name,uint32_t stack_words,
    void *arg,UBaseType_t priority,StackType_t *stack,StaticTask_t *tcb,UBaseType_t affinity)
{
    if (!ssKernelStaticAvailable(tcb)) return NULL;
    TaskHandle_t handle=NULL;
    TCB_t *task=prvCreateStaticTask(entry,name,stack_words,arg,priority,stack,tcb,&handle);
    if (!task) return NULL;
    task->uxCoreAffinityMask=affinity;
    return ssKernelAdmitInSpace(task,&space) ? handle : NULL;
}
TaskHandle_t os_task_create_static(const void *space,TaskFunction_t entry,const char *name,uint32_t stack_words,
    void *arg,UBaseType_t priority,StackType_t *stack,StaticTask_t *tcb)
{
    return os_task_create_static_affinity_set(space,entry,name,stack_words,arg,priority,stack,tcb,os_space_affinity(space));
}
#endif
static void ssKernelControlDrain(void);
static inline void ssKernelPullServe(unsigned);
static uint64_t ssKernelPullTargets(struct ssKernelCPU *, unsigned);
static inline void ssKernelPullIdle(unsigned, bool);
static void ssKernelCommandsFinish(unsigned, uint64_t);
static void ssKernelCommandsRelease(void);
static void ssKernelWait(unsigned, uint64_t, uint64_t);
static uint64_t ssKernelCommandsDetach(void);
#if configSS_BAND_SGIS
/* A publication to `owner` whose band SGI the owner's running band holds stays in the owner's inbox until that band
 * falls. If the task may run on a core that idles now, the owner takes it at once through SGI 0, which no band holds:
 * the service pass queues it, and idle pull moves it to the idle core. A task that no idle core may run keeps waiting
 * for its band, and no band mask is weakened. The owner's mask is read after the hint is visible. A band that rises
 * after the read, or an idle core that appears after this call, is not relayed: the task waits for the band as before. */
static void ssKernelRelayHeldPublication(unsigned owner, unsigned slot, unsigned priority)
{
    /* Each read waits for the one before it, so a task pinned to its owner, the common one, touches no line beyond the
     * affinity word that the publication already reads, and one that no idle core may run does not read the mask. */
    uint64_t eligible = atomic_load_explicit(&ssKernelControl.slot[slot].affinity, memory_order_acquire) &
        ~(UINT64_C(1) << owner);
    if (!eligible) return;
    eligible &= atomic_load_explicit(&ssKernelIdleMask, memory_order_acquire);
    if (!eligible) return;
    atomic_thread_fence(memory_order_seq_cst);
    if (SS_BAND_SGI_PRIORITY(ss_band(priority)) >= (unsigned)(xPortCoreStates[owner].ullOpenMask ^ 0xffU))
        ssKernelSGI(NULL, owner);
}
#endif
/* Object publications retain waiter references until the outer metadata lock
 * is released. No producer writes a foreign owner node or timeout entry. Every
 * caller holds the local API mask, which ss_owner_publish requires: one
 * writer per source outbox. */
static bool ssKernelPublishReference(struct ss_kernel_pin *pin)
{
    struct ssKernelTask *s = &ssKernelTasks[pin->slot];
    unsigned priority = atomic_load_explicit(&s->effective, memory_order_acquire);
    struct ss_control_route route;
    const unsigned self = ssKernelCPUId();
    bool local = false;
    if (ss_control_route_pin_with(&ssKernelControl, NULL, pin->slot, &route)) {
        unsigned gate = route.owner == self ?
            atomic_load_explicit(&ssKernelControl.gate_phase, memory_order_acquire) : SS_GATE_OPEN;
        if (route.owner == self && !ssKernelCPUs[route.owner].control_draining &&
            gate != SS_GATE_ACQUIRING && gate != SS_GATE_HELD)
            ssKernelInspect(NULL, pin->slot, priority), local = true;
        else {
            ss_owner_publish(&ssKernelCPUs[route.owner].run, self, pin->slot, priority);
#if configSS_BAND_SGIS
            if (route.owner != self) ssKernelRelayHeldPublication(route.owner, pin->slot, priority);
#endif
        }
        ss_control_route_put(&route);
    } else {
        /* One failed admission never waits for a moving route. Ordinary hints
         * let each owner inspect authoritative completion after adoption. */
        for (unsigned cpu = 0; cpu < configNUMBER_OF_CORES; ++cpu)
            ss_owner_publish(&ssKernelCPUs[cpu].run, self, pin->slot, priority);
    }
    ss_kernel_handle_put(pin);
    return local;
}
static void ssKernelFlush(void)
{
    struct ssKernelCPU *cpu = &ssKernelCPUs[ssKernelCPUId()];
    if (ssKernelHolds(cpu)) return;
    ssKernelCommandsRelease();
    /* Priority repair uses the control interrupt. Only a real event also
     * needs a band publication. Both share one pin until the outer unlock. */
    const unsigned words = SS_OWNER_WORDS;
    for (unsigned w = 0; w < words; ++w) {
        const uint64_t events = cpu->publication[w], repairs = cpu->repair[w];
        uint64_t bits = events | repairs;
        if (!bits) continue;
        cpu->publication[w] = cpu->repair[w] = 0;
        while (bits) {
            unsigned b = (unsigned)__builtin_ctzll(bits), slot = w * 64 + b;
            bits &= bits - 1;
            struct ss_kernel_pin pin = cpu->reference[slot];
            cpu->reference[slot] = (struct ss_kernel_pin){0};
            uint64_t bit = UINT64_C(1) << b;
            if (repairs & bit) ss_control_repair(&ssKernelControl, slot);
            if (events & bit) (void)ssKernelPublishReference(&pin);
            else ss_kernel_handle_put(&pin);
        }
    }
}
static void ssKernelDefer(struct ss_kernel_pin pin, bool repair)
{
    struct ssKernelCPU *cpu = &ssKernelCPUs[ssKernelCPUId()];
    unsigned slot = pin.slot;
    configASSERT(pin.descriptor);
    uint64_t *pending = repair ? cpu->repair : cpu->publication;
    pending[slot / 64] |= UINT64_C(1) << (slot % 64);
    if (cpu->reference[slot].descriptor) {
        /* Several event operations can coalesce before the outer lock exits.
         * The first retained reference protects every coalesced inspection. */
        ss_kernel_handle_put(&pin);
        return;
    }
    cpu->reference[slot] = pin;
}

#ifdef SUNSTONE_LATENCY
#include "sunstone_latency.h"
/* The recorder pairs an acquisition with a release per lock; lock 0 is the interrupt lock, lock 1 the task lock. */
#define SS_LAT_TIME(name) const uint64_t name = ss_latency_now()
#define SS_LAT_ACQUIRED(c, lock, site) ss_latency_lock_acquired(c, lock, lat_start, lat_taken, site)
#define SS_LAT_RELEASING(c, lock, site) ss_latency_lock_releasing(c, lock, site)
#else
#define SS_LAT_TIME(name) ((void)0)
#define SS_LAT_ACQUIRED(c, lock, site) ((void)0)
#define SS_LAT_RELEASING(c, lock, site) ((void)0)
#endif

/* ---- Global compatibility sections --------------------------------------------------------------------------------
 * The public critical sections (vTaskEnterCritical and its FromISR form) keep the two global locks of the port: lock 0
 * is the task lock, lock 1 the interrupt lock in the trace. Only the public critical sections and the timer service's
 * suspension use them. */
static BaseType_t ssKernelLockExitTail(unsigned c, struct ssKernelCPU *cpu, UBaseType_t irq, bool yield)
{
    const uint64_t exit = ssKernelCommandsDetach();
    const bool will_yield = yield && ssKernelCanPreempt();
    if (!will_yield && __builtin_expect(cpu->timer_deferred, 0) &&
        !cpu->preempt && !ssKernelHolds(cpu))
        ssKernelTimerRequest(c, cpu);
    portCLEAR_INTERRUPT_MASK(irq);
    ssKernelCommandsFinish(c, exit);
    if (will_yield) portYIELD();
    return yield ? pdTRUE : pdFALSE;
}
static inline void ssGlobalTaskAcquire(struct ssKernelCPU *cpu, unsigned c, uintptr_t site)
{
    (void)site;
    if (!cpu->object_depth) {
        ++cpu->preempt;
        SS_LTRACE_GLOBAL_BEGIN(site);
        portGET_TASK_LOCK((BaseType_t)c);
        SS_LTRACE_ACQUIRED(c, 0);
    }
}
static inline void ssGlobalTaskRelease(struct ssKernelCPU *cpu, unsigned c)
{
    SS_LTRACE_RELEASE(0);
    portRELEASE_TASK_LOCK((BaseType_t)c);
    ssKernelFlush();
    configASSERT(cpu->preempt);
    --cpu->preempt;
}
__attribute__((noinline)) void ssKernelObjectEnterFor(const void *object, uintptr_t site)
{
    (void)object;
    UBaseType_t irq = ssKernelTaskMask();
    unsigned c = ssKernelCPUId();
    struct ssKernelCPU *cpu = &ssKernelCPUs[c];
    ssGlobalTaskAcquire(cpu, c, site);
    if (!cpu->critical_depth) {
        cpu->object_mask = irq;
        portGET_ISR_LOCK((BaseType_t)c);
    }
    ++cpu->object_depth;
    ++cpu->critical_depth;
}
void ssKernelObjectExit(void)
{
    unsigned c = ssKernelCPUId();
    struct ssKernelCPU *cpu = &ssKernelCPUs[c];
    configASSERT(cpu->object_depth && cpu->critical_depth && cpu->preempt);
    --cpu->object_depth;
    if (--cpu->critical_depth) return;
    portRELEASE_ISR_LOCK((BaseType_t)c);
    if (!cpu->object_depth) ssGlobalTaskRelease(cpu, c);
    (void)ssKernelLockExitTail(c, cpu, cpu->object_mask, !cpu->preempt && cpu->reschedule);
}
UBaseType_t ssKernelObjectEnterFromISR(void)
{
    /* Also used for metadata repair from task APIs. The port's execution tag
     * selects direct privileged masking in IRQ/SVC and SVC masking at EL0. */
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    unsigned c = ssKernelCPUId();
    if (!ssKernelCPUs[c].isr_depth++) portGET_ISR_LOCK((BaseType_t)c);
    return irq;
}
void ssKernelObjectExitFromISR(UBaseType_t irq)
{
    unsigned c = ssKernelCPUId();
    struct ssKernelCPU *cpu = &ssKernelCPUs[c];
    configASSERT(cpu->isr_depth);
    if (!--cpu->isr_depth) {
        portRELEASE_ISR_LOCK((BaseType_t)c);
        ssKernelFlush();
    }
    portCLEAR_INTERRUPT_MASK(irq);
}
__attribute__((noinline)) void ssKernelObjectSuspend(void)
{
    /* Queue retry bookkeeping retains T with local preemption disabled. API
     * IRQs remain enabled outside its separate inner I-protected sections. */
    UBaseType_t irq = ssKernelTaskMask();
    unsigned c = ssKernelCPUId();
    struct ssKernelCPU *cpu = &ssKernelCPUs[c];
    ssGlobalTaskAcquire(cpu, c, (uintptr_t)__builtin_return_address(0));
    ++cpu->object_depth;
    ++cpu->suspend_depth;
    portCLEAR_INTERRUPT_MASK(irq);
}
BaseType_t ssKernelObjectResume(void)
{
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    unsigned c = ssKernelCPUId();
    struct ssKernelCPU *cpu = &ssKernelCPUs[c];
    configASSERT(cpu->suspend_depth && cpu->object_depth && !cpu->critical_depth);
    --cpu->suspend_depth;
    if (!--cpu->object_depth) ssGlobalTaskRelease(cpu, c);
    return ssKernelLockExitTail(c, cpu, irq, !cpu->preempt && cpu->reschedule);
}

/* ---- Object sections ------------------------------------------------------------------------------------------------
 * The queue, event group, stream buffer and timer sources enter and leave through these. An object hashes to one of
 * SS_OBJECT_SLOTS slots; each slot has a task-side ticket lock (held across a suspension, with the mask open) and an
 * interrupt-side ticket lock (held with the mask raised), the roles of the two global locks. Operations on objects of
 * different slots do not wait for each other. The slots need no storage in the object, so the public static
 * layouts are unchanged.
 *
 * Rules, checked by assertions. A CPU holds at most one task-side slot and at most one interrupt-side slot at a time:
 * nesting inside a section is on the same object (or one that hashes to the same slot). No object section takes a
 * global compatibility lock, so the order is global locks, then one slot, then the donation lock. The donation lock is a
 * leaf. */
/* A shared object can block several records on one CPU. The bitmaps use the
 * admitted object, CPU and registered-task declarations; they allocate no pool. */
static struct {
    _Alignas(SS_CACHE_LINE) struct ssObjectTicket task;
    _Alignas(SS_CACHE_LINE) struct ssObjectTicket isr;
} ssObjectLocks[SS_OBJECT_SLOTS];
#ifdef SUNSTONE_SCHED_LATENCY_TRACE
_Static_assert(sizeof(ssSchedTraceLocks) / sizeof(ssSchedTraceLocks[0]) ==
    1 + sizeof(ssObjectLocks) / sizeof(ssObjectLocks[0]),
    "scheduler tracing covers the global task lock and every object task lock");
#endif
/* The leaf lock of priority donation: one writer at a time to a holder's donated priority and mutex count. */
static struct { _Alignas(SS_CACHE_LINE) struct ssObjectTicket lock; } ssDonation;
static inline unsigned ssObjectSlot(const void *object)
{
#if SS_OBJECT_SLOTS == 1
    (void)object;
    return 0;
#else
    return (unsigned)((((uint64_t)(uintptr_t)object >> 4) * UINT64_C(0x9e3779b97f4a7c15)) >> 40) % SS_OBJECT_SLOTS;
#endif
}
#ifdef SS_KERNEL_TEST_ADMIN_ENTER
/* The slot of an object, so that a check can pick objects that share no lock. */
unsigned ss_kernel_test_object_slot(const void *object);
unsigned ss_kernel_test_object_slot(const void *object) { return ssObjectSlot(object); }
#endif
static inline void ssObjectTaskAcquire(struct ssKernelCPU *cpu, unsigned c, unsigned slot, uintptr_t site)
{
    (void)c; (void)site;
    if (!cpu->o_depth) {
        ++cpu->preempt;
        cpu->t_slot = slot;
        SS_LTRACE_BEGIN(slot + 1, site,
            atomic_load_explicit(&ssObjectLocks[slot].task.serving, memory_order_relaxed),
            atomic_load_explicit(&ssObjectLocks[slot].task.next, memory_order_relaxed), 1);
        SS_LAT_TIME(lat_start);
        ssTicketAcquire(&ssObjectLocks[slot].task);
        SS_LAT_TIME(lat_taken);
        SS_LTRACE_ACQUIRED(c, slot + 1);
        SS_LAT_ACQUIRED(c, 1, site);
    } else configASSERT(cpu->t_slot == slot);
}
static inline void ssObjectTaskRelease(struct ssKernelCPU *cpu, unsigned c)
{
    (void)c;
    SS_LAT_RELEASING(c, 1, 0);
    SS_LTRACE_RELEASE(cpu->t_slot + 1);
    ssTicketRelease(&ssObjectLocks[cpu->t_slot].task);
    ssKernelFlush();
    configASSERT(cpu->preempt);
    --cpu->preempt;
}
/* Take the interrupt-side lock of a slot, if this CPU does not hold it already; the mask is raised. */
static inline void ssObjectIAcquire(struct ssKernelCPU *cpu, unsigned c, unsigned slot, uintptr_t site)
{
    (void)c; (void)site;
    if (!(cpu->o_critical + cpu->o_isr)) {
        cpu->i_slot = slot;
        SS_LAT_TIME(lat_start);
        ssTicketAcquire(&ssObjectLocks[slot].isr);
        SS_LAT_TIME(lat_taken);
        SS_LAT_ACQUIRED(c, 0, site);
    } else configASSERT(cpu->i_slot == slot);
}
static bool ssObjectITryAcquire(struct ssKernelCPU *cpu, unsigned c, unsigned slot)
{
    (void)c;
    configASSERT(!(cpu->o_critical + cpu->o_isr));
    SS_LAT_TIME(lat_start);
    if (!ssTicketTryAcquire(&ssObjectLocks[slot].isr)) return false;
    SS_LAT_TIME(lat_taken);
    cpu->i_slot = slot;
    SS_LAT_ACQUIRED(c, 0, 0);
    return true;
}
static inline void ssObjectIRelease(struct ssKernelCPU *cpu, unsigned c, uintptr_t site)
{
    (void)c; (void)site;
    SS_LAT_RELEASING(c, 0, site);
    ssTicketRelease(&ssObjectLocks[cpu->i_slot].isr);
    ssKernelWaitSetRelease(&ssObjectRepairWait[cpu->i_slot]);
}
__attribute__((noinline)) void ssKernelObjectEnterOn(const void *object)
{
    UBaseType_t irq = ssKernelTaskMask();
    unsigned c = ssKernelCPUId();
    struct ssKernelCPU *cpu = &ssKernelCPUs[c];
    const unsigned slot = ssObjectSlot(object);
    const uintptr_t site = (uintptr_t)__builtin_return_address(0);
    ssObjectTaskAcquire(cpu, c, slot, site);
    if (!cpu->o_critical) cpu->o_mask = irq;
    ssObjectIAcquire(cpu, c, slot, site);
    ++cpu->o_depth;
    ++cpu->o_critical;
}
void ssKernelObjectLeave(void)
{
    unsigned c = ssKernelCPUId();
    struct ssKernelCPU *cpu = &ssKernelCPUs[c];
    configASSERT(cpu->o_depth && cpu->o_critical && cpu->preempt);
    --cpu->o_depth;
    if (--cpu->o_critical) return;
    if (!cpu->o_isr) ssObjectIRelease(cpu, c, 0);
    if (!cpu->o_depth) ssObjectTaskRelease(cpu, c);
    (void)ssKernelLockExitTail(c, cpu, cpu->o_mask, !cpu->preempt && cpu->reschedule);
}
/* The interrupt-side section of a slot. Also used by the owner to repair or time out a waiter on the slot's lists. */
static UBaseType_t ssObjectIsrEnterSlot(unsigned slot, uintptr_t site)
{
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    unsigned c = ssKernelCPUId();
    struct ssKernelCPU *cpu = &ssKernelCPUs[c];
    ssObjectIAcquire(cpu, c, slot, site);
    ++cpu->o_isr;
    return irq;
}
static void ssObjectIsrLeave(UBaseType_t irq)
{
    unsigned c = ssKernelCPUId();
    struct ssKernelCPU *cpu = &ssKernelCPUs[c];
    configASSERT(cpu->o_isr);
    if (!--cpu->o_isr && !cpu->o_critical) {
        ssObjectIRelease(cpu, c, 0);
        ssKernelFlush();
    }
    portCLEAR_INTERRUPT_MASK(irq);
}
__attribute__((noinline)) UBaseType_t ssKernelObjectEnterFromISROn(const void *object)
{
    return ssObjectIsrEnterSlot(ssObjectSlot(object), (uintptr_t)__builtin_return_address(0));
}
void ssKernelObjectLeaveFromISR(UBaseType_t irq) { ssObjectIsrLeave(irq); }
/* The interrupt-side section of the slot of the object this task last waited on: the section that excludes the waker and
 * the owner while they edit the task's event-list item. */
__attribute__((noinline)) UBaseType_t ssKernelObjectEnterWaitSlot(void)
{
    return ssObjectIsrEnterSlot(ssKernelCurrent()->event_slot, (uintptr_t)__builtin_return_address(0));
}
__attribute__((noinline)) void ssKernelObjectSuspendOn(const void *object)
{
    UBaseType_t irq = ssKernelTaskMask();
    unsigned c = ssKernelCPUId();
    struct ssKernelCPU *cpu = &ssKernelCPUs[c];
    ssObjectTaskAcquire(cpu, c, ssObjectSlot(object), (uintptr_t)__builtin_return_address(0));
    ++cpu->o_depth;
    ++cpu->o_suspend;
    portCLEAR_INTERRUPT_MASK(irq);
}
BaseType_t ssKernelObjectResumeOn(void)
{
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    unsigned c = ssKernelCPUId();
    struct ssKernelCPU *cpu = &ssKernelCPUs[c];
    configASSERT(cpu->o_suspend && cpu->o_depth && !cpu->o_critical);
    --cpu->o_suspend;
    if (!--cpu->o_depth) ssObjectTaskRelease(cpu, c);
    return ssKernelLockExitTail(c, cpu, irq, !cpu->preempt && cpu->reschedule);
}
/* The leaf lock of priority donation, taken with the mask raised. */
static UBaseType_t ssDonationEnter(void)
{
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    ssTicketAcquire(&ssDonation.lock);
    return irq;
}
static void ssDonationUnlock(void)
{
    ssTicketRelease(&ssDonation.lock);
    ssKernelWaitSetRelease(&ssDonationWait);
}
static void ssDonationLeave(UBaseType_t irq)
{
    ssDonationUnlock();
    ssKernelFlush(); /* publishes a donation repair now unless an enclosing section does it at its exit */
    portCLEAR_INTERRUPT_MASK(irq);
}

/* Owner-local state transitions. Event-list metadata alone is protected by the
 * compatibility object lock. Only the selected owner touches ready/deadlines. */
static SS_WAKE_COLD void ssKernelCancelSlow(struct ssKernelTask *s)
{
    unsigned c = ssKernelCPUId();
    configASSERT(atomic_load_explicit(&s->owner, memory_order_relaxed) == c);
    if (s->deadline.owner) {
        configASSERT(ss_deadline_cancel(&ssKernelCPUs[c].deadlines,
                                        &s->deadline, s->generation));
        ssKernelCPUs[c].deadline_count = (uint16_t)ssKernelCPUs[c].deadlines.count;
    }
    s->hot_flags &= (uint8_t)~SS_TASK_HAS_DEADLINE;
}
static inline void ssKernelCancel(struct ssKernelTask *s)
{
    if (__builtin_expect((s->hot_flags & SS_TASK_HAS_DEADLINE) != 0, 0))
        ssKernelCancelSlow(s);
}
/* Only the owner inspects its queues/current task. CPU0 samples this published
 * deadline without reading a remote task or queue. The first equal peer arms
 * a slice immediately, including local wakes that need no scheduler IRQ. */
#if configSS_LOCAL_TIMERS
#ifdef SUNSTONE_LATENCY_WAKE_SEGMENTS
#define SS_ARM_BEGIN(c) uint64_t ss_arm_stamp[2]; ss_wake_seg_arm_begin((c), ss_arm_stamp)
#define SS_ARM_END(c) ss_wake_seg_arm_end((c), ss_arm_stamp)
#else
#define SS_ARM_BEGIN(c) ((void)(c))
#define SS_ARM_END(c) ((void)0)
#endif
static inline uint64_t ssKernelLocalCompareWithEpoch(const struct ssKernelCPU *cpu, uint64_t epoch)
{
    const uint64_t slice = atomic_load_explicit(&cpu->slice_deadline, memory_order_relaxed);
    uint64_t compare = UINT64_MAX, next;
    if (slice != UINT64_MAX) {
        if (slice < configINITIAL_TICK_COUNT) compare = epoch;
        else if (slice - configINITIAL_TICK_COUNT < ssKernelTimebase.span)
            compare = epoch + (slice - configINITIAL_TICK_COUNT) * ssKernelTimebase.period;
    }
    if (ss_deadline_next(&cpu->deadlines, &next) && next < compare) compare = next;
    if (cpu->device_armed && cpu->device_at < compare) compare = cpu->device_at;
    return compare;
}

static inline void ssKernelLocalProgram(unsigned c, struct ssKernelCPU *cpu,
                                        uint64_t compare, bool enable)
{
    SS_ARM_BEGIN(c);
    if (compare == UINT64_MAX) {
        __asm__ volatile("msr cntp_ctl_el0, xzr\n isb" ::: "memory");
    } else {
        __asm__ volatile("msr cntp_cval_el0, %0" :: "r"(compare) : "memory");
        if (enable)
            __asm__ volatile("msr cntp_ctl_el0, %0" :: "r"(UINT64_C(1)) : "memory");
        __asm__ volatile("isb" ::: "memory");
    }
    SS_ARM_END(c);
    cpu->timer_armed = compare;
}

int ss_kernel_device_alarm(uint64_t counter, void (*expire)(void *), void *cookie)
{
    const unsigned c = ssKernelCPUId();
    struct ssKernelCPU *cpu = &ssKernelCPUs[c];
    if (!ssKernelUsesLocalTimer(c) || !ssKernelCounterKeys()) return 0;
    /* A leaf SVC retains its caller's EL0 tag in TPIDRRO_EL0. Read
     * the actual IRQ mask here, since this interface is EL1-only. */
    uint64_t daif;
    __asm__ volatile("mrs %0, daif" : "=r"(daif));
    configASSERT((daif & 0x80) && expire &&
                 (!cpu->device_armed || (cpu->device_cookie == cookie && cpu->device_expire == expire)));
    cpu->device_armed = counter != UINT64_MAX;
    cpu->device_at = counter;
    cpu->device_expire = expire;
    cpu->device_cookie = cookie;
    /* A later key or cancellation can leave one early interrupt. */
    if (counter < cpu->timer_armed)
        ssKernelLocalProgram(c, cpu, counter, cpu->timer_armed == UINT64_MAX);
    return 1;
}

/* Verify and synchronize hardware CNTP registers at EL1 against
 * the earliest task, slice or device deadline. Used on idle-bound paths (switching to idle,
 * returning to idle from a serviced IRQ exit, and CPU0 active idle before
 * WFI) so hardware drift cannot leave a sleeping CPU without an alarm.
 * Returns the computed compare (UINT64_MAX when idle). */
static __attribute__((noinline)) uint64_t ssKernelTimerSync(unsigned c, struct ssKernelCPU *cpu)
{
    if (!ssKernelUsesLocalTimer(c)) return UINT64_MAX;
    const uint64_t epoch = atomic_load_explicit(&ssKernelTimebase.epoch, memory_order_acquire);
    if (!epoch) return UINT64_MAX;
    configASSERT(((ullPortGetTaskRegister() >> portTASK_REGISTER_EL1_BIT) & 1U) != 0);
    const uint64_t compare = ssKernelLocalCompareWithEpoch(cpu, epoch);
    uint64_t control;
    __asm__ volatile("mrs %0, cntp_ctl_el0" : "=r"(control) :: "memory");
    if (compare == UINT64_MAX) {
        if (control & 1u) ssKernelLocalProgram(c, cpu, UINT64_MAX, false);
        else if (cpu->timer_armed != UINT64_MAX) cpu->timer_armed = UINT64_MAX;
        if (__builtin_expect(cpu->timer_deferred, 0)) cpu->timer_deferred = false;
        return UINT64_MAX;
    }
    uint64_t armed;
    __asm__ volatile("mrs %0, cntp_cval_el0" : "=r"(armed) :: "memory");
    const bool enable = (control & 3u) != 1u; /* ENABLE set and IMASK clear */
    if (armed != compare || enable) ssKernelLocalProgram(c, cpu, compare, enable);
    else if (cpu->timer_armed != compare) cpu->timer_armed = compare;
    if (__builtin_expect(cpu->timer_deferred, 0)) cpu->timer_deferred = false;
    return compare;
}

/* Non-idle EL1 timer update: uses the software shadow (cpu->timer_armed)
 * without reading CNTP_CTL_EL0/CNTP_CVAL_EL0, since only ssKernelLocalProgram
 * and ss_kernel_local_timer_irq write CNTP and idle-bound exits verify the
 * hardware registers directly before WFI. */
static __attribute__((noinline)) void ssKernelTimerArmCached(unsigned c, struct ssKernelCPU *cpu)
{
    if (!ssKernelUsesLocalTimer(c)) return;
    const uint64_t epoch = atomic_load_explicit(&ssKernelTimebase.epoch, memory_order_acquire);
    if (!epoch) return;
    const uint64_t compare = ssKernelLocalCompareWithEpoch(cpu, epoch);
    if (compare != cpu->timer_armed)
        ssKernelLocalProgram(c, cpu, compare, cpu->timer_armed == UINT64_MAX);
    if (__builtin_expect(cpu->timer_deferred, 0)) cpu->timer_deferred = false;
}

/* EL1 exit boundary helper: verifies hardware when returning to idle, and
 * takes a zero-call, zero-sysreg fast path when returning to a non-idle task
 * with no pending deadline or slice and the timer already stopped. */
static inline void ssKernelTimerFinish(unsigned c, struct ssKernelCPU *cpu, bool idle)
{
    if (__builtin_expect(idle, 0)) {
        (void)ssKernelTimerSync(c, cpu);
        return;
    }
    if (__builtin_expect(
            !cpu->deadline_count && !cpu->slice_active && !cpu->device_armed &&
            cpu->timer_armed == UINT64_MAX, 1)) {
        if (__builtin_expect(cpu->timer_deferred, 0)) cpu->timer_deferred = false;
        return;
    }
    ssKernelTimerArmCached(c, cpu);
}

/* Task-context timer update for paths that do not otherwise enter EL1. EL1
 * callers update hardware directly; EL0 cannot read or write CNTP
 * (CNTKCTL_EL1.EL0PTEN is clear), so an earlier compare (including any
 * compare while timer_armed is UINT64_MAX) forces SGI 0 whose IRQ exit
 * enforces the invariant at EL1. A later compare waits for the existing
 * alarm, whose interrupt finds nothing due and re-syncs. */
static __attribute__((noinline)) void ssKernelTimerRequest(unsigned c, struct ssKernelCPU *cpu)
{
    if (!ssKernelUsesLocalTimer(c)) return;
    const uint64_t epoch = atomic_load_explicit(&ssKernelTimebase.epoch, memory_order_acquire);
    if (!epoch) return;
    if ((ullPortGetTaskRegister() >> portTASK_REGISTER_EL1_BIT) & 1U) {
        ssKernelTimerArmCached(c, cpu);
        return;
    }
    const uint64_t compare = ssKernelLocalCompareWithEpoch(cpu, epoch);
    if (compare < cpu->timer_armed) ssKernelForce(c);
    else if (__builtin_expect(cpu->timer_deferred, 0)) cpu->timer_deferred = false;
}
/* PPI 30 on a CPU with a local timer: stop
 * the timer. The interrupt exit's service expires the due deadline or slice
 * and updates the next compare at EL1. When this CPU's preemption count or
 * control drain defers that service, timer_deferred makes the hold or drain
 * exit restore the timer (and reschedule yields when preemption is enabled). */
SS_WAKE_HOT void ss_kernel_local_timer_irq(void)
{
    const unsigned c = ssKernelCPUId();
    struct ssKernelCPU *cpu = &ssKernelCPUs[c];
    /* Overlap cache refills with the epoch check, timer stop and EOI.
     * Only the timer shadow needs a write here. IRQ exit still reads the
     * current task, gate and deadline under its usual exclusion. */
    __builtin_prefetch(&cpu->timer_armed, 1);
    __builtin_prefetch(&cpu->run.current);
    __builtin_prefetch(&cpu->run.inbox);
    __builtin_prefetch(&cpu->deadlines.root);
    configASSERT(ssKernelUsesLocalTimer(c) && ssKernelIrqsDisabled() &&
                 atomic_load_explicit(&ssKernelTimebase.epoch, memory_order_relaxed));
    __asm__ volatile("msr cntp_ctl_el0, xzr\n isb" ::: "memory");
    cpu->timer_armed = UINT64_MAX;
    if (__builtin_expect(cpu->preempt, 0)) {
        cpu->reschedule = true;
        cpu->timer_deferred = true;
    } else if (__builtin_expect(cpu->control_draining, 0)) {
        cpu->timer_deferred = true;
    }
    /* Dispatch last. A FromISR notification can unmask IRQs. */
    if (cpu->device_armed && cpu->device_at <= ssKernelKeyNow()) {
        cpu->device_armed = false;
        cpu->device_expire(cpu->device_cookie);
    }
}
#endif
static SS_WAKE_COLD void ssKernelSliceRefreshSlow(unsigned c, struct ssKernelCPU *cpu,
                                                  bool eligible, bool reset, bool arm)
{
    uint64_t previous = atomic_load_explicit(&cpu->slice_deadline, memory_order_relaxed);
    uint64_t deadline = previous;
    if (!eligible) deadline = UINT64_MAX;
    else if (reset || deadline == UINT64_MAX) {
        uint64_t now = ssKernelNow();
        configASSERT(now < UINT64_MAX - 1);
        deadline = now + 1;
    }
    if (deadline != previous) {
        atomic_store_explicit(&cpu->slice_deadline, deadline, memory_order_release);
        cpu->slice_active = deadline != UINT64_MAX;
    }
    if (arm && ssKernelUsesLocalTimer(c) && !cpu->service_depth && !cpu->selecting)
        ssKernelTimerRequest(c, cpu);
}
static inline void ssKernelSliceRefresh(unsigned c, bool reset, bool arm)
{
    struct ssKernelCPU *cpu = &ssKernelCPUs[c];
    configASSERT(c == ssKernelCPUId());
    bool eligible = false;
#if ( configUSE_TIME_SLICING == 1 )
    struct ss_owner_task *current = cpu->run.current;
    /* Only an equal-priority ready peer makes slicing eligible. Checking
     * ready_bitmap first avoids touching the TCB or ready queue lines when
     * no peer exists. */
    if (__builtin_expect(current && (cpu->run.ready_bitmap & (1u << current->priority)), 0)) {
        TCB_t *t = current->context;
        eligible = !(t->uxTaskAttributes & taskATTRIBUTE_IS_IDLE) &&
            atomic_load_explicit(&ssKernelTasks[current->slot].execution, memory_order_acquire) == SS_K_RUNNING;
#if ( configUSE_TASK_PREEMPTION_DISABLE == 1 )
        eligible = eligible && !t->xPreemptionDisable;
#endif
    }
#endif
    if (__builtin_expect(!eligible && !cpu->slice_active, 1)) {
        if (__builtin_expect(arm && ssKernelUsesLocalTimer(c) && !cpu->service_depth && !cpu->selecting, 0))
            ssKernelTimerRequest(c, cpu);
        return;
    }
    ssKernelSliceRefreshSlow(c, cpu, eligible, reset, arm);
}
static SS_WAKE_HOT void ssKernelMakeReady(struct ssKernelTask *s)
{
    unsigned c = ssKernelCPUId();
    struct ssKernelCPU *cpu = &ssKernelCPUs[c];
    configASSERT(atomic_load_explicit(&s->owner, memory_order_acquire) == c);
    ssKernelCancel(s);
    if (__builtin_expect(s->dead || s->suspended, 0)) return;
    atomic_store_explicit(&s->execution, SS_K_READY, memory_order_release);
    if (&s->ready != cpu->run.current && !s->ready.queued && !s->detach_pending &&
        (!ssKernelControlPending(c) ? ((s->ready.affinity & cpu->run.cpu_mask) != 0) :
         ((atomic_load_explicit(&ssKernelControl.slot[s->ready.slot].affinity, memory_order_acquire) & (UINT64_C(1) << c)) != 0)))
        configASSERT(ss_owner_enqueue(&cpu->run, &s->ready, false));
#ifdef SS_KERNEL_TEST_ADMIN_ENTER
    if (s->detach_pending && ss_kernel_test_detach_incoming)
        ss_kernel_test_detach_incoming(s->ready.slot, s->ready.queued);
#endif
    struct ss_owner_task *current = cpu->run.current;
    if (!current || s->ready.priority > current->priority)
        cpu->reschedule = true;
    /* The slice deadline depends on the current task's execution and on its
     * own priority's FIFO. A ready transition at another priority changes
     * neither, so only a transition at the current priority refreshes it;
     * a woken higher-priority task leaves the current task's state alone. */
    if (__builtin_expect(!current || s->ready.priority == current->priority, 0))
        ssKernelSliceRefresh(c, false, true);
}
/* Block the current task in a wait of `kind` that ends at deadline key `key`
 * when `timed`, and lasts until its event otherwise. */
static void ssKernelBlockKey(bool timed, uint64_t key, unsigned kind)
{
    unsigned c = ssKernelCPUId();
    struct ssKernelTask *s = ssKernelCurrent();
    unsigned gate = atomic_load_explicit(&ssKernelControl.gate_phase, memory_order_acquire);
    configASSERT(gate != SS_GATE_HELD &&
        (gate != SS_GATE_ACQUIRING || !(atomic_load_explicit(&ssKernelControl.gate_ack, memory_order_acquire) & (UINT64_C(1) << c))));
#if INCLUDE_xTaskAbortDelay == 1
    ((TCB_t *)s->ready.context)->ucDelayAborted = pdFALSE;
#endif
    configASSERT(!s->deadline.owner && !s->ready.queued);
    configASSERT(atomic_load_explicit(&s->owner, memory_order_relaxed) == c);
    configASSERT(s->generation != UINT64_MAX);
    ++s->generation;
    atomic_store_explicit(&s->published_wait_generation, s->generation, memory_order_release);
    s->wait_kind = kind;
    s->indefinite = !timed;
    atomic_store_explicit(&s->outcome, SS_K_WAITING, memory_order_release);
    atomic_store_explicit(&s->execution, SS_K_BLOCKED, memory_order_release);
#ifdef SS_KERNEL_TEST_ADMIN_ENTER
    if (ss_kernel_test_wait_blocked) ss_kernel_test_wait_blocked(s->ready.slot, s->generation);
#endif
    if (timed) {
        configASSERT(ss_deadline_insert(&ssKernelCPUs[c].deadlines, &s->deadline,
                                        s, s->generation, key));
        ssKernelCPUs[c].deadline_count = (uint16_t)ssKernelCPUs[c].deadlines.count;
        s->hot_flags |= SS_TASK_HAS_DEADLINE;
    }
    ssKernelCPUs[c].reschedule = true;
}
static void ssKernelBlock(TickType_t ticks, bool indefinite, unsigned kind)
{
    const bool timed = !(indefinite && ticks == portMAX_DELAY);
    uint64_t key = 0;
    if (timed) {
        uint64_t deadline;
        configASSERT(ss_deadline_after(ssKernelNow(), (uint64_t)ticks, &deadline));
        key = ssKernelTickKey(deadline);
        /* UINT64_MAX means no deadline to a transfer (ssKernelDetachMasked). */
        configASSERT(key != UINT64_MAX);
    }
    ssKernelBlockKey(timed, key, kind);
}
static SS_WAKE_COLD void ssKernelInspectForward(unsigned slot)
{
    ss_control_forward(&ssKernelControl, slot);
}
static SS_WAKE_COLD void ssKernelInspectPark(unsigned c, unsigned slot,
                                             struct ss_notification *notification)
{
    ss_control_park_on(&ssKernelControl, c, slot, notification);
    ss_notification_owner_wait(notification, c, NULL);
}
static SS_WAKE_HOT void ssKernelInspect(void *context, unsigned slot, unsigned hint_priority)
{
    (void)context; (void)hint_priority;
    struct ssKernelTask *s = &ssKernelTasks[slot];
    unsigned c = ssKernelCPUId();
    if (__builtin_expect(atomic_load_explicit(&s->owner, memory_order_acquire) != c, 0)) {
        ssKernelInspectForward(slot);
        return;
    }
    if (__builtin_expect(s->dead, 0)) return;
    unsigned state = atomic_load_explicit(&s->execution, memory_order_acquire);
    if (__builtin_expect(state == SS_K_TRANSFERRING, 0)) {
        ssKernelInspectForward(slot);
        return;
    }
    if (__builtin_expect(state == SS_K_READY, 0)) { ssKernelMakeReady(s); return; }
    if (__builtin_expect(state != SS_K_BLOCKED, 0)) return;
    bool complete = atomic_load_explicit(&s->outcome, memory_order_acquire) != SS_K_WAITING;
    if (!complete && s->wait_kind == SS_K_NOTIFICATION) {
        struct ss_notification_guard guard;
        struct ss_notification *notification = &s->notification[s->notify_index];
        if (__builtin_expect(!ss_notification_gate_try_begin(notification, NULL, &guard), 0)) {
            ssKernelInspectPark(c, slot, notification);
            return;
        }
        complete = ss_notification_wait_observe(&guard, &s->notify_wait, s->generation);
        if (complete) {
            atomic_store_explicit(&s->outcome, SS_K_EVENT_READY, memory_order_release);
            ssKernelMakeReady(s);
        }
        ss_notification_gate_end(&guard);
    } else if (complete) ssKernelMakeReady(s);
}
static SS_WAKE_COLD void ssKernelExpiredNotify(struct ssKernelTask *s)
{
#if defined(__aarch64__) && !configENABLE_MPU && configUSE_TASK_FPU_SUPPORT == portTASK_HAVE_FPU_CONTEXT_BY_DEFAULT
    /* Fetch the saved stack pointer's line while resolving the timeout. */
    const TCB_t *task = s->ready.context;
    __builtin_prefetch(task);
#endif
    struct ss_notification *n = &s->notification[s->notify_index];
    struct ss_notification_guard guard;
    const bool empty = ss_notification_expire_empty(n, &s->notify_wait, s->generation);
    if (!empty) ss_notification_gate_begin(n, NULL, &guard);
    bool won = !empty && ss_notification_wait_observe(&guard, &s->notify_wait, s->generation);
    if (!won) {
        /* The timeout is finished here. A waiting task's first accepted
         * notification would have set the latch, so a timeout has no
         * condition to consume and needs no clear or decrement arguments. */
        const struct ss_notification_finish f = empty ? (struct ss_notification_finish){.matched = true} :
            ss_notification_wait_finish(&guard, &s->notify_wait, s->generation, 0, false, true);
        configASSERT(f.matched && !f.condition);
        s->notify_value = f.value;
        s->notify_finished = true;
    }
    atomic_store_explicit(&s->outcome, won ? SS_K_EVENT_READY : SS_K_TIMED_OUT,
                           memory_order_release);
    if (!won) tracePOST_MOVED_TASK_TO_READY_STATE(s->ready.context);
    ssKernelMakeReady(s);
    if (!empty) ss_notification_gate_end(&guard);
#if defined(__aarch64__) && !configENABLE_MPU && configUSE_TASK_FPU_SUPPORT == portTASK_HAVE_FPU_CONTEXT_BY_DEFAULT
    /* Overlap the incoming stack reads with the outgoing frame save.
     * Owner exclusion keeps a queued, off-CPU task's saved SP stable.
     * Both pxPortInitialiseStack and portSAVE_CONTEXT reserve at least
     * X0-X30, PC, SPSR and Q0-Q31. No offsets or padding are assumed. */
    const struct ss_owner_task *current = ssKernelCPUs[ssKernelCPUId()].run.current;
    if (s->off_cpu && s->ready.queued && current && s->ready.priority > current->priority) {
        const size_t bytes = (31 + 2) * sizeof(uint64_t) + 32 * sizeof(__uint128_t);
        const unsigned char *sp = (const unsigned char *)task->pxTopOfStack;
        for (size_t offset = 0; offset < bytes; offset += SS_CACHE_LINE)
            __builtin_prefetch(sp + offset);
    }
#endif
}
static SS_WAKE_COLD void ssKernelExpiredEvent(struct ssKernelTask *s)
{
    UBaseType_t irq = ssObjectIsrEnterSlot(s->event_slot, (uintptr_t)__builtin_return_address(0));
    unsigned expected = SS_K_WAITING;
    if (atomic_compare_exchange_strong_explicit(&s->outcome, &expected, SS_K_TIMED_OUT,
                                                memory_order_acq_rel, memory_order_acquire)) {
        tracePOST_MOVED_TASK_TO_READY_STATE(s->ready.context);
        TCB_t *t = s->ready.context;
        if (listLIST_ITEM_CONTAINER(&t->xEventListItem)) {
            listREMOVE_ITEM(&t->xEventListItem);
            ss_kernel_handle_put(&s->event_reference);
        }
    }
    /* This entry already runs with API IRQs excluded. Restoring that mask
     * cannot enable IRQs; the lock is released before ready-link writes. */
    ssObjectIsrLeave(irq);
    ssKernelMakeReady(s);
}
static SS_WAKE_HOT void ssKernelExpired(void *context, const struct ss_deadline_result *result)
{
    (void)context;
    struct ssKernelTask *s = result->context;
    s->hot_flags &= (uint8_t)~SS_TASK_HAS_DEADLINE;
    if (__builtin_expect(s->generation != result->generation || s->dead, 0)) return;
    if (__builtin_expect(atomic_load_explicit(&s->execution, memory_order_acquire) != SS_K_BLOCKED, 0)) return;
#ifdef SS_KERNEL_TEST_DEADLINES
    ss_kernel_test_expired(ssKernelCPUId(), s->ready.context, result->deadline);
#endif
#ifdef SUNSTONE_LATENCY
    ss_latency_deadline_ready(s->ready.context,
        ssKernelCounterKeys() ? result->deadline : ss_latency_tick_counter(result->deadline));
#endif
    if (__builtin_expect(s->wait_kind == SS_K_NOTIFICATION, 0))
        ssKernelExpiredNotify(s);
    else if (__builtin_expect(s->wait_kind == SS_K_EVENT, 0))
        ssKernelExpiredEvent(s);
    else {
        atomic_store_explicit(&s->outcome, SS_K_TIMED_OUT, memory_order_release);
        tracePOST_MOVED_TASK_TO_READY_STATE(s->ready.context);
        ssKernelMakeReady(s);
    }
}
static SS_WAKE_COLD void ssKernelPullServeSlow(unsigned c, struct ssKernelCPU *cpu);
static inline void ssKernelPullServe(unsigned c)
{
#ifdef SS_KERNEL_TEST_NO_IDLE_PULL
    (void)c; /* linked fixtures of ownership transitions check placement-independent behavior */
    return;
#else
    struct ssKernelCPU *cpu = &ssKernelCPUs[c];
    if (__builtin_expect(!cpu->run.migratable_queued && !cpu->pull_targets_local, 1))
        return;
    ssKernelPullServeSlow(c, cpu);
#endif
}
static SS_WAKE_COLD void ssKernelPullIdleEnter(unsigned c, struct ssKernelCPU *cpu);
static inline void ssKernelPullIdle(unsigned c, bool idle)
{
#ifdef SS_KERNEL_TEST_NO_IDLE_PULL
    (void)c; (void)idle;
    return;
#else
    struct ssKernelCPU *cpu = &ssKernelCPUs[c];
    if (__builtin_expect(!idle, 1)) {
        if (__builtin_expect(cpu->idle_marked, 0)) {
            cpu->idle_marked = false;
            atomic_fetch_and_explicit(&ssKernelIdleMask, ~(UINT64_C(1) << c), memory_order_acq_rel);
        }
        return;
    }
    ssKernelPullIdleEnter(c, cpu);
#endif
}
static SS_WAKE_COLD void ssKernelServiceDeferredPull(unsigned c, struct ssKernelCPU *cpu)
{
    cpu->idle_pull_deferred = false;
    if (atomic_load_explicit(&ssKernelIdleMask, memory_order_acquire) & (UINT64_C(1) << c))
        ssKernelPullIdle(c, true);
}
static SS_WAKE_COLD void ssKernelServiceSliceExpired(struct ssKernelCPU *cpu)
{
    uint64_t slice = atomic_load_explicit(&cpu->slice_deadline, memory_order_relaxed);
    if (slice != UINT64_MAX && slice <= ssKernelNow()) {
        cpu->yield_tail = true;
        cpu->reschedule = true;
        atomic_store_explicit(&cpu->slice_deadline, UINT64_MAX, memory_order_release);
        cpu->slice_active = false;
    }
}
/* One maintenance pass. True when work remains: a due deadline, a hint beyond the
 * batch or one that arrived after the drain, or object repair. */
static SS_WAKE_HOT bool ssKernelServiceOnce(unsigned c, struct ssKernelCPU *cpu)
{
    SS_LTRACE_SERVICE_PASS(c);
    if (__builtin_expect(!cpu->selecting && cpu->idle_pull_deferred, 0))
        ssKernelServiceDeferredPull(c, cpu);
    if (!cpu->selecting) {
        SS_SERVICE_TRACE_BEGIN;
        ssKernelControlDrain();
        SS_SERVICE_TRACE_END(c, 0);
    }
    {
        SS_SERVICE_TRACE_BEGIN;
        /* A local timeout often has no remote hints. The check at the
         * end of this pass covers publications that race this one. */
        if (ss_owner_has_pending(&cpu->run))
            ss_owner_drain(&cpu->run, ssKernelInspect, NULL);
        SS_SERVICE_TRACE_END(c, 1);
    }
    if (!cpu->selecting) {
        SS_SERVICE_TRACE_BEGIN;
        ssKernelPullServe(c);
        SS_SERVICE_TRACE_END(c, 2);
    }
    /* Expire due deadlines during selection too so a mandatory frame save
     * wakes a due task in the same exception instead of selecting idle and
     * taking a second exception (SGI 0). Selection runs only with preempt == 0
     * and no object or notification hold on this CPU, so event-slot I locks
     * and notification gates cannot deadlock against selection. */
    if (cpu->deadline_count) {
        SS_SERVICE_TRACE_BEGIN;
        ss_deadline_expire(&cpu->deadlines, ssKernelKeyNow(), SS_DEADLINE_BATCH,
                           ssKernelExpired, NULL);
        cpu->deadline_count = (uint16_t)cpu->deadlines.count;
        SS_SERVICE_TRACE_END(c, 3);
    }
    if (!cpu->reschedule) {
        SS_SERVICE_TRACE_BEGIN;
        ssKernelSliceRefresh(c, false, false);
        SS_SERVICE_TRACE_END(c, 4);
    }
    /* The tick of a CPU with a periodic tick (CPU0 outside the one-shot build) requests this pass by setting reschedule when
     * a slice is due, so the expiry that turns that request into a rotation cannot depend on reschedule being clear. A switch
     * that something else asked for resets the slice again when it selects. */
    if (__builtin_expect(cpu->slice_active, 0))
        ssKernelServiceSliceExpired(cpu);
    uint64_t next;
    return (__builtin_expect(cpu->deadline_count != 0, 0) &&
            ss_deadline_next(&cpu->deadlines, &next) && next <= ssKernelKeyNow()) ||
        ss_owner_has_pending(&cpu->run) || ssKernelControlPending(c) || ssKernelRepairDue(cpu, c);
}
#ifdef SS_KERNEL_TEST_ADMIN_ENTER
static unsigned long ssKernelContinuations;
unsigned long ss_kernel_test_continuations(void) { return ssKernelContinuations; }
#endif
#if configSS_BAND_SGIS
/* The rest of a service pass's work that is not a hint: due deadlines,
 * controls and repairs, which SGI 0 carries. */
static bool ssKernelCommandDue(unsigned c, struct ssKernelCPU *cpu)
{
    uint64_t next;
    return (ss_deadline_next(&cpu->deadlines, &next) && next <= ssKernelKeyNow()) ||
        ssKernelControlPending(c) || ssKernelRepairDue(cpu, c);
}
#endif
static SS_WAKE_COLD void ssKernelServiceContinue(unsigned c, struct ssKernelCPU *cpu)
{
#ifdef SS_KERNEL_TEST_ADMIN_ENTER
    ++ssKernelContinuations;
#endif
#if configSS_BAND_SGIS
    /* Hints alone continue at their band, so a lower band stays held. */
    if (ssKernelCommandDue(c, cpu)) ssKernelForce(c);
    else ssKernelSignalPending(c);
#else
    (void)cpu;
    ssKernelForce(c);
#endif
}
#if defined(__aarch64__) && !defined(SUNSTONE_LATENCY_SERVICE_CYCLES)
/* Called from ssKernelOwnerIRQExit with DAIF.I set and previous PMR > API mask.
 * Avoids the task-level mask/unmask helpers and leaves PMR restoration to the
 * IRQ exit tail. */
static SS_WAKE_HOT void ssKernelServiceFromIRQ(unsigned c, struct ssKernelCPU *cpu, UBaseType_t previous)
{
#ifdef SUNSTONE_LATENCY
    const uint64_t latency_start = ss_latency_now();
#endif
    __asm__ volatile("msr icc_pmr_el1, %0\n dsb sy\n isb"
                     :: "r"((uint64_t)portMAX_API_PRIORITY_MASK) : "memory");
#ifdef SUNSTONE_LATENCY
    ss_latency_mask_open(c, latency_start, (uintptr_t)__builtin_return_address(0));
#endif
    uint8_t previous_open = cpu->control_open_mask;
    cpu->control_open_mask = (uint8_t)previous;
    if (!cpu->service_depth++) cpu->control_seen_dirty = true;
    __asm__ volatile("msr daifclr, #2" ::: "memory");
    if (__builtin_expect(ssKernelServiceOnce(c, cpu), 0))
        ssKernelServiceContinue(c, cpu);
    --cpu->service_depth;
    cpu->control_open_mask = previous_open;
    __asm__ volatile("msr daifset, #2" ::: "memory");
}
#endif
static void SS_SERVICE_DEFINITION(void)
{
    const bool disabled = ssKernelIrqsDisabled();
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    unsigned c = ssKernelCPUId();
    struct ssKernelCPU *cpu = &ssKernelCPUs[c];
    uint8_t previous_open = cpu->control_open_mask;
    cpu->control_open_mask = (uint8_t)(irq > portMAX_API_PRIORITY_MASK ? irq : previous_open);
    if (!cpu->service_depth++) cpu->control_seen_dirty = true;
#if defined(__aarch64__)
    if (disabled) __asm__ volatile("msr daifclr, #2" ::: "memory");
#endif
    if (__builtin_expect(ssKernelServiceOnce(c, cpu), 0))
        ssKernelServiceContinue(c, cpu);
    --cpu->service_depth;
    cpu->control_open_mask = previous_open;
#if defined(__aarch64__)
    if (disabled) __asm__ volatile("msr daifset, #2" ::: "memory");
#else
    (void)disabled;
#endif
    portCLEAR_INTERRUPT_MASK(irq);
}
static bool ssKernelDispatch(void *context, unsigned cpu)
{
    (void)context;
    configASSERT(cpu == ssKernelCPUId());
    ssKernelService();
    return ssKernelCPUs[cpu].reschedule;
}
static SS_WAKE_COLD void ssKernelSwitchOffcpuWake(unsigned c, struct ss_owner_task *previous,
                                                  struct ssKernelTask *s)
{
    s->offcpu_wait = false;
    ss_control_wake_on(&ssKernelControl, c, previous->slot, &s->off_cpu);
}
#ifndef SS_KERNEL_TEST_NO_IDLE_PULL
static SS_WAKE_COLD void ssKernelSwitchPullWake(unsigned c, struct ssKernelCPU *cpu)
{
    if (ssKernelPullTargets(cpu, c) & atomic_load_explicit(&ssKernelIdleMask, memory_order_acquire))
        ssKernelForce(c);
}
#endif
static SS_WAKE_COLD void ssKernelSwitchPendingSignal(unsigned c, struct ssKernelCPU *cpu)
{
    cpu->reschedule = true;
    ssKernelSignalPending(c);
}
static SS_WAKE_COLD void ssKernelSwitchDirectTail(unsigned c, struct ssKernelCPU *cpu)
{
    if (ssKernelControlPending(c) || cpu->idle_pull_deferred)
        ssKernelForce(c);
}
/* Called only after the port has saved the outgoing task frame. No global
 * scheduler lock participates in local pick, preemption or voluntary yield. */
static SS_WAKE_HOT __attribute__((noinline)) void ssKernelSwitch(unsigned c)
{
    configASSERT(c == ssKernelCPUId());
    struct ssKernelCPU *cpu = &ssKernelCPUs[c];
    const bool direct = cpu->direct_suspend;
    const bool drained = cpu->irq_drained;
    cpu->irq_drained = false;
    const bool mandatory = direct || ssKernelNeedsFrame(cpu);
#ifdef SS_KERNEL_TEST_ADMIN_ENTER
    if (ss_kernel_test_selecting) ss_kernel_test_selecting(c, mandatory, direct);
#endif
    if (cpu->preempt || (!mandatory && ssKernelCheckpoint(&ssKernelControl, c))) {
        cpu->reschedule = true;
        return;
    }
    SS_LTRACE_SWITCH_BEGIN(c);
    SS_SPMU_BEGIN(c, direct, cpu->run.current);
    struct ss_owner_task *previous = cpu->run.current;
    bool run_service = !direct && (!drained || mandatory);
#if ( configUSE_TASK_PREEMPTION_DISABLE == 1 )
    struct ss_owner_descriptor *previous_reference = NULL;
    /* Current-owner exclusion proves this task cannot retire yet, including
     * after close. Retain that existing execution lifetime only when service
     * will run and may need to inspect previous->context afterwards. */
    if (__builtin_expect(previous && run_service &&
                         (ssKernelTasks[previous->slot].hot_flags & SS_TASK_PREEMPT_DISABLED), 0)) {
        previous_reference = &ssKernelRegistry.descriptor[previous->slot];
        atomic_fetch_add_explicit(&previous_reference->references, 1, memory_order_relaxed);
    }
#endif
    bool previous_runnable = false;
    if (previous) {
        traceTASK_SWITCHED_OUT();
#if ( configGENERATE_RUN_TIME_STATS == 1 )
#ifdef portALT_GET_RUN_TIME_COUNTER_VALUE
        portALT_GET_RUN_TIME_COUNTER_VALUE(ulTotalRunTime[c]);
#else
        ulTotalRunTime[c] = portGET_RUN_TIME_COUNTER_VALUE();
#endif
        if (ulTotalRunTime[c] > ulTaskSwitchedInTime[c])
            ((TCB_t *)previous->context)->ulRunTimeCounter += ulTotalRunTime[c] - ulTaskSwitchedInTime[c];
        ulTaskSwitchedInTime[c] = ulTotalRunTime[c];
#endif
        taskCHECK_FOR_STACK_OVERFLOW();
#if ( configUSE_POSIX_ERRNO == 1 )
        ((TCB_t *)previous->context)->iTaskErrno = FreeRTOS_errno;
#endif
        struct ssKernelTask *s = &ssKernelTasks[previous->slot];
#ifdef SUNSTONE_SYSINFO_ACCOUNT
        if (ssKernelTimesCPU(c)) ss_account_switch_out_masked(c, s->account);
#endif
        s->off_cpu = true;
        ((TCB_t *)previous->context)->xTaskRunState = taskTASK_NOT_RUNNING;
        cpu->run.current = NULL;
        unsigned state = atomic_load_explicit(&s->execution, memory_order_acquire);
        if (state == SS_K_RUNNING || state == SS_K_READY) {
            previous_runnable = true;
            atomic_store_explicit(&s->execution, SS_K_READY, memory_order_release);
            if (!s->detach_pending)
                configASSERT(ss_owner_enqueue(&cpu->run, previous, !cpu->yield_tail));
        }
        if (__builtin_expect(s->offcpu_wait, 0)) {
            ssKernelSwitchOffcpuWake(c, previous, s);
            run_service = !direct;
        }
#ifdef SS_KERNEL_TEST_ADMIN_ENTER
        if (ss_kernel_test_saved_frame) {
            ss_kernel_test_saved_frame(c, previous->slot);
            run_service = !direct;
        }
#endif
    }
    bool voluntary = cpu->explicit_yield;
    cpu->yield_tail = false;
    cpu->explicit_yield = false;
    if (run_service) {
        cpu->selecting = true;
        ssKernelService();
        cpu->selecting = false;
    }
#ifdef SS_KERNEL_TEST_DEADLINES
    if (ss_kernel_test_selecting_idle && cpu->run.ready_bitmap == (UINT32_C(1) << tskIDLE_PRIORITY))
        ss_kernel_test_selecting_idle(c);
#endif
    struct ss_owner_task *selected = NULL;
#if ( configUSE_TASK_PREEMPTION_DISABLE == 1 )
    if (previous_runnable && !voluntary && !direct) {
        struct ssKernelTask *s = &ssKernelTasks[previous->slot];
        if (__builtin_expect((s->hot_flags & SS_TASK_PREEMPT_DISABLED) != 0, 0) && previous->queued &&
            atomic_load_explicit(&s->execution, memory_order_acquire) == SS_K_READY &&
            atomic_load_explicit(&s->owner, memory_order_acquire) == c) {
            configASSERT(ss_owner_remove(&cpu->run, previous));
            cpu->run.current = selected = previous;
        }
    }
#else
    (void)previous_runnable;
    (void)voluntary;
#endif
    if (!selected) selected = ss_owner_select(&cpu->run);
    configASSERT(selected); /* A pinned idle task always exists on each CPU. */
    struct ssKernelTask *s = &ssKernelTasks[selected->slot];
    configASSERT(!s->dead && !s->suspended && s->off_cpu);
    configASSERT(atomic_load_explicit(&s->owner, memory_order_acquire) == c);
    atomic_store_explicit(&s->execution, SS_K_RUNNING, memory_order_release);
    s->off_cpu = false;
    const bool idle = (((TCB_t *)selected->context)->uxTaskAttributes & taskATTRIBUTE_IS_IDLE) != 0;
    ssKernelPullIdle(c, idle);
    __atomic_store_n(&portCURRENT_TCB(c), selected->context, __ATOMIC_RELEASE);
    ssKernelBandSet(c, selected->priority);
    portCURRENT_TCB(c)->xTaskRunState = (BaseType_t)c;
    traceCURRENT_TCB_SET(c, selected->context, idle);
#ifndef SS_KERNEL_TEST_NO_IDLE_PULL
    /* The selecting pass skips the pull, and the pull takes compatibility locks the selector
     * never takes. A migratable task left waiting behind the task just selected, with an
     * allowed CPU idle, would otherwise wait for an entry that may never come: ask for one.
     * The entry serves only an idle target, so it cannot repeat without a move. */
    if (__builtin_expect(!direct && !idle && cpu->run.migratable_queued, 0))
        ssKernelSwitchPullWake(c, cpu);
#endif
#if ( configUSE_TASK_PREEMPTION_DISABLE == 1 )
    if (__builtin_expect(previous_reference != NULL, 0)) ss_owner_put(previous_reference);
#endif
    ssKernelSliceRefresh(c, true, false);
#ifdef SUNSTONE_SYSINFO_ACCOUNT
    if (ssKernelTimesCPU(c))
        ss_account_switch_in_masked(c, s->account, idle);
#endif
    traceTASK_SWITCHED_IN();
    portTASK_SWITCH_HOOK(portCURRENT_TCB(c));
#if ( configUSE_POSIX_ERRNO == 1 )
    FreeRTOS_errno = portCURRENT_TCB(c)->iTaskErrno;
#endif
#if ( configUSE_C_RUNTIME_TLS_SUPPORT == 1 )
    configSET_TLS_BLOCK(portCURRENT_TCB(c)->xTLSBlock);
#endif
    cpu->reschedule = false;
    /* A publication always sends its own SGI; this check only spares the
     * exception round trip for hints that arrived during selection. It
     * signals at the band of the highest pending hint, as the publication
     * did, so a hint of a lower band than the selected task stays held. */
    if (__builtin_expect(ss_owner_has_pending(&cpu->run), 0))
        ssKernelSwitchPendingSignal(c, cpu);
    cpu->direct_suspend = false;
    if (__builtin_expect(mandatory, 0)) {
        /* A freeze that starts after local suspension observes this CPU only
         * after its replacement task and dispatch state have been selected. */
        (void)ssKernelCheckpoint(&ssKernelControl, c);
    }
    if (__builtin_expect(direct, 0))
        ssKernelSwitchDirectTail(c, cpu);
    /* Verify hardware before entering idle; non-idle switches use the cached path. */
    ssKernelTimerFinish(c, cpu, idle);
    SS_SPMU_END(c);
    SS_LTRACE_SWITCH_END(c, selected->slot);
}
#ifdef SUNSTONE_SCHED_LATENCY_TRACE
void ss_sched_trace_wake(unsigned core, uint64_t ready, uint64_t running, unsigned busy)
{
    if (!busy) return;
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    configASSERT(core == ssKernelCPUId());
    unsigned slot = ssKernelSelf()->uxOwnerSlot;
    portCLEAR_INTERRUPT_MASK(irq);
    ss_sched_trace_wake_sample(core, ready, running, slot);
}
#endif
#if defined(SUNSTONE_LATENCY) || defined(SS_KERNEL_TEST_ADMIN_ENTER)
bool ss_latency_task_suspended(void *task)
{
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    struct ss_kernel_pin pin;
    bool suspended = false;
    if (ssKernelHandlePin(task, &pin)) {
        unsigned flags = ss_control_suspension(&ssKernelControl, pin.slot);
        suspended = (flags & (SS_CONTROL_SUSPENDED | SS_CONTROL_OFFCPU)) == SS_CONTROL_SUSPENDED &&
            atomic_load_explicit(&ssKernelTasks[pin.slot].execution, memory_order_acquire) == SS_K_SUSPENDED;
        ss_kernel_handle_put(&pin);
    }
    portCLEAR_INTERRUPT_MASK(irq);
    return suspended;
}
#endif
#ifdef SUNSTONE_OWNER_COUNTERS
/* Owner-work counters by CPU (measurement, read by linked QEMU checks). Each CPU writes its own line. */
static struct {
    _Alignas(SS_CACHE_LINE) uint64_t exit_work, exit_skipped, tick_work, service_run, skip_pending, fast_switch;
} ssOwnerCounters[configNUMBER_OF_CORES];
uint64_t ulSunstoneOwnerCounters(unsigned cpu, unsigned which)
{
    if (cpu >= configNUMBER_OF_CORES) return 0;
    const typeof(ssOwnerCounters[0]) *row = &ssOwnerCounters[cpu];
    switch (which) {
    case 0: return row->exit_work;
    case 1: return row->exit_skipped;
    case 2: return row->tick_work;
    case 3: return row->service_run;
    case 9: return row->skip_pending;
    case 10: return row->fast_switch;
    default: return 0;
    }
}
#define SS_OWNER_COUNT(field) (++ssOwnerCounters[ssKernelCPUId()].field)
/* A skipped exit that leaves a switch request pending: the outer exit must find it still set. */
#define SS_OWNER_PENDING() do { if (xPortCoreStates[ssKernelCPUId()].ullPortYieldRequired) SS_OWNER_COUNT(skip_pending); } while (0)
#else
#define SS_OWNER_COUNT(field) ((void)0)
#define SS_OWNER_PENDING() ((void)0)
#endif
void ssKernelOwnerYieldTail(void)
{
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    struct ssKernelCPU *cpu = &ssKernelCPUs[ssKernelCPUId()];
    UBaseType_t previous_open = cpu->control_open_mask;
    if (irq > portMAX_API_PRIORITY_MASK) cpu->control_open_mask = irq;
    /* The port calls this at SVC entry with the outgoing frame saved, before
     * vTaskSwitchContext. Match IRQ entry's object/timeout maintenance phase. */
    if (!cpu->direct_suspend && !ssKernelNeedsFrame(cpu) && !cpu->preempt &&
        !ss_control_checkpoint(&ssKernelControl, ssKernelCPUId()))
        ssKernelService();
    struct ssKernelTask *s = ssKernelCurrent();
    unsigned state = atomic_load_explicit(&s->execution, memory_order_acquire);
    if (state == SS_K_RUNNING || state == SS_K_READY) cpu->yield_tail = cpu->explicit_yield = true;
    cpu->reschedule = true;
    cpu->control_open_mask = previous_open;
    portCLEAR_INTERRUPT_MASK(irq);
}
void ssKernelOwnerYield(void)
{
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    struct ssKernelCPU *cpu = &ssKernelCPUs[ssKernelCPUId()];
    bool defer = cpu->preempt || ssKernelHolds(cpu);
    if (defer) cpu->yield_tail = cpu->explicit_yield = cpu->reschedule = true;
    portCLEAR_INTERRUPT_MASK(irq);
    /* The port restores only its global critical nesting count. Private
     * object holds must finish before that restoration can admit API IRQs. */
    if (defer) return;
    /* SVC saves the frame and calls OwnerYieldTail exactly once. */
    portYIELD();
}
static SS_WAKE_HOT BaseType_t ssKernelOwnerIRQExitWork(unsigned c, struct ssKernelCPU *cpu,
                                                       bool *serviced, UBaseType_t previous)
{
    (void)previous;
    if (__builtin_expect(cpu->control_draining, 0)) return pdFALSE;
    if (__builtin_expect(ssKernelNeedsFrame(cpu), 0)) {
        cpu->reschedule = true;
        return cpu->preempt ? pdFALSE : pdTRUE;
    }
    if (!cpu->preempt && !ssKernelCheckpoint(&ssKernelControl, c)) {
        SS_OWNER_COUNT(service_run);
#if defined(__aarch64__) && !defined(SUNSTONE_LATENCY_SERVICE_CYCLES)
        ssKernelServiceFromIRQ(c, cpu, previous);
#else
        ssKernelService();
#endif
        if (serviced) *serviced = true;
        if (cpu->reschedule && !cpu->preempt) {
            /* ssKernelSwitch checks the task after the frame save and
             * ignores this flag when the frame save was mandatory. */
            cpu->irq_drained = true;
            return pdTRUE;
        }
        return pdFALSE;
    }
    return cpu->reschedule && !cpu->preempt ? pdTRUE : pdFALSE;
}
#if defined(__aarch64__)
/* A local wake has already inserted its ready task. With PSTATE.I set, a
 * required switch can proceed directly to saving the outgoing frame when no
 * object, control or timer maintenance must precede selection. The selecting
 * service pass still drains incoming work. */
static SS_WAKE_COLD bool ssKernelIRQSwitchReady(unsigned c, struct ssKernelCPU *cpu)
{
    struct ss_owner_task *current = cpu->run.current;
    if (cpu->preempt || !cpu->reschedule || !current) return false;
    unsigned state = atomic_load_explicit(&ssKernelTasks[current->slot].execution,
                                          memory_order_acquire);
    if (state == SS_K_RUNNING || state == SS_K_READY) {
#if ( configUSE_TASK_PREEMPTION_DISABLE == 1 )
        if (((TCB_t *)current->context)->xPreemptionDisable) return false;
#endif
        if (!cpu->run.ready_bitmap) return false;
        unsigned priority = 31U - (unsigned)__builtin_clz(cpu->run.ready_bitmap);
        configASSERT(ss_owner_ready(&cpu->run, priority)->head);
        if (priority <= current->priority) return false;
    }
    if (ssKernelControlPending(c) || ssKernelRepairDue(cpu, c)) return false;
    uint64_t deadline;
    if ((cpu->deadline_count && ss_deadline_next(&cpu->deadlines, &deadline) && deadline <= ssKernelKeyNow()) ||
        (cpu->slice_active && atomic_load_explicit(&cpu->slice_deadline, memory_order_relaxed) <= ssKernelNow()))
        return false;
    /* A global suspension still acknowledges this owner's checkpoint. Do it
     * last so the ordinary fallback retains its existing checkpoint order. */
    return ssKernelNeedsFrame(cpu) || !ssKernelCheckpoint(&ssKernelControl, c);
}
#ifdef SS_KERNEL_TEST_IRQ_EXIT
#ifndef SUNSTONE_OWNER_COUNTERS
#error "IRQ-exit regression requires owner service counters"
#endif
/* The linked IRQ fixture supplies real local wakes and injects one pending
 * maintenance condition after MakeReady. Each static node outlives its heap
 * membership; a stale generation expires without changing a task's wait. */
static struct {
    struct ss_deadline_entry stale;
    uint64_t services;
    unsigned active, slot;
} ssKernelIRQTests[configNUMBER_OF_CORES];
bool ss_kernel_test_irq_prepare(unsigned kind)
{
    configASSERT(kind < 5);
    UBaseType_t irq = portSET_INTERRUPT_MASK_FROM_ISR();
    unsigned c = ssKernelCPUId();
    struct ssKernelCPU *cpu = &ssKernelCPUs[c];
    typeof(ssKernelIRQTests[0]) *test = &ssKernelIRQTests[c];
    configASSERT(!test->active);
    if (!ssKernelIRQSwitchReady(c, cpu)) {
        portCLEAR_INTERRUPT_MASK_FROM_ISR(irq);
        return false;
    }
    struct ssKernelTask *s = &ssKernelTasks[cpu->run.current->slot];
    if (atomic_load_explicit(&s->execution, memory_order_acquire) != SS_K_RUNNING ||
        s->wait_kind != SS_K_NONE) {
        portCLEAR_INTERRUPT_MASK_FROM_ISR(irq);
        return false;
    }
    test->slot = s->ready.slot;
    if (kind == 1) ss_control_repair(&ssKernelControl, test->slot);
    else if (kind == 2) {
        configASSERT(!test->stale.owner && cpu->deadlines.count < cpu->deadlines.capacity);
        configASSERT(s->generation != UINT64_MAX);
        ss_deadline_entry_init(&test->stale);
        configASSERT(ss_deadline_insert(&cpu->deadlines, &test->stale, s,
                                       UINT64_MAX, ssKernelKeyNow()));
        cpu->deadline_count = (uint16_t)cpu->deadlines.count;
    } else if (kind == 3) {
        atomic_store_explicit(&cpu->slice_deadline, ssKernelNow(), memory_order_release);
        cpu->slice_active = true;
    } else if (kind == 4) {
        TCB_t *t = s->ready.context;
        configASSERT(!s->event_reference.descriptor && !listLIST_ITEM_CONTAINER(&t->xEventListItem));
        s->object_requested = s->object_sequence;
        s->object_requested_priority = s->object_priority;
        ssKernelRepairSet(cpu, test->slot);
        ss_control_repair(&ssKernelControl, test->slot);
    }
    test->active = kind + 1;
    test->services = ssOwnerCounters[c].service_run;
    portCLEAR_INTERRUPT_MASK_FROM_ISR(irq);
    return true;
}
static void ssKernelIRQTestComplete(bool fast)
{
    unsigned c = ssKernelCPUId();
    typeof(ssKernelIRQTests[0]) *test = &ssKernelIRQTests[c];
    if (!test->active) return;
    unsigned kind = test->active - 1;
    configASSERT(!test->stale.owner);
    configASSERT(!(ssKernelCPUs[c].object_repair[test->slot / 64] &
                   (UINT64_C(1) << (test->slot % 64))));
    test->active = 0;
    ss_kernel_test_irq_result(kind, fast, ssOwnerCounters[c].service_run - test->services);
}
#else
#define ssKernelIRQTestComplete(fast) ((void)0)
#endif
#endif
/* Ordinary post-EOI exit owns maintenance. API-masked callers defer it; a
 * fully admitted control preparation interval uses control_draining to reject
 * nested owner selection. Both paths preserve pending work for the next
 * ordinary entry. PMR still contains the interrupted caller's mask here. */
SS_WAKE_HOT BaseType_t ssKernelOwnerIRQExit(void)
{
    const unsigned c = ssKernelCPUId();
    struct ssKernelCPU *cpu = &ssKernelCPUs[c];
    if (__builtin_expect(cpu->control_draining, 0)) return 2;
#if !defined(__aarch64__)
    /* The host fixture has no priority mask, so the exit work runs as it did before the mask guard existed. */
    return ssKernelOwnerIRQExitWork(c, cpu, NULL, 0);
#else
    uint64_t pmr;
    __asm__ volatile("mrs %0, icc_pmr_el1" : "=r"(pmr));
    if (__builtin_expect(pmr <= portMAX_API_PRIORITY_MASK, 0)) { SS_OWNER_COUNT(exit_skipped); SS_OWNER_PENDING(); return 2; } /* tells the exit path not to switch tasks */
    SS_OWNER_COUNT(exit_work);
    SS_LTRACE_IRQ_BEGIN(c);
    bool ready = __builtin_expect(cpu->reschedule && !cpu->preempt, 0) && ssKernelIRQSwitchReady(c, cpu);
    SS_LTRACE_IRQ_GUARD(c);
    if (__builtin_expect(ready, 0)) {
        SS_LTRACE_IRQ_FAST(c);
        SS_OWNER_COUNT(fast_switch);
        ssKernelIRQTestComplete(true);
        return pdTRUE;
    }
    /* Service masks local queue commits, then opens PMR and DAIF.I for each
     * bounded control batch's FIFO preparation and release. Nested API IRQs
     * publish incoming hints while that batch excludes owner reentry. */
    const UBaseType_t previous = (UBaseType_t)pmr;
    bool serviced = false;
    SS_LTRACE_IRQ_STAMP(c, 1);
    const BaseType_t result = ssKernelOwnerIRQExitWork(c, cpu, &serviced, previous);
    ssKernelIRQTestComplete(false);
    SS_LTRACE_IRQ_STAMP(c, 2);
    /* Keep IRQs masked while restoring the interrupted caller's priority.
     * IHI 0069G 12.1.6 makes PMR writes self-synchronizing in the CPU
     * interface. This restore requires no Redistributor observation. */
    __asm__ volatile("msr daifset, #2\n msr icc_pmr_el1, %0" :: "r"((uint64_t)previous) : "memory");
    if (!result) {
        if (serviced) {
            const bool idle = !cpu->run.current ||
                (((TCB_t *)cpu->run.current->context)->uxTaskAttributes & taskATTRIBUTE_IS_IDLE) != 0;
            ssKernelTimerFinish(c, cpu, idle);
        } else if (cpu->timer_armed == UINT64_MAX) {
            cpu->timer_deferred = true;
        }
    }
#ifdef SUNSTONE_LATENCY
    /* The mask was raised through portSET_INTERRUPT_MASK_FROM_ISR, which opens the latency build's masked span; this
     * restore bypasses portCLEAR_INTERRUPT_MASK_FROM_ISR, so close the span here, as that macro would. Otherwise it
     * stays open until the next instrumented clear on this core, up to a tick later on an idle core. */
    if (previous > portMAX_API_PRIORITY_MASK) ss_latency_mask_close(portGET_CORE_ID(), (uintptr_t)__builtin_return_address(0));
#endif
    SS_LTRACE_IRQ_END(c, result);
    return result;
#endif
}
/* The port's tick handler brackets the tick with these instead of an ISR
 * critical section. The tick reads published deadlines and slice deadlines,
 * advances time and sends SGIs: none of that needs the global ISR lock, and it
 * leaves no publication or command record to flush. IRQ entry has masked
 * interrupts. The preemption count still holds the tick's reschedule request
 * for the interrupt exit, as the critical section did. */
UBaseType_t ssKernelTickEnter(void)
{
    if (!xSchedulerRunning) return 0;
    configASSERT(ssKernelIrqsDisabled());
    ++ssKernelCPUs[ssKernelCPUId()].preempt;
    return 1;
}
void ssKernelTickExit(UBaseType_t entered)
{
    if (!entered) return;
    struct ssKernelCPU *cpu = &ssKernelCPUs[ssKernelCPUId()];
    configASSERT(cpu->preempt);
    --cpu->preempt;
}
static BaseType_t ssKernelTick(void)
{
    /* CPU0 alone advances stage-B time. Remote CPUs receive only due-work or
     * slice requests; CPU0 never touches a remote timeout or ready link. */
    configASSERT(ssKernelCPUId() == 0);
#if configSS_LOCAL_TIMERS
    /* With the counter time base, CPUs 1-7 arm their own timers. */
    const bool local = atomic_load_explicit(&ssKernelTimebase.epoch, memory_order_relaxed) != 0;
    const uint64_t now = local ? ssKernelNow() : atomic_fetch_add_explicit(&ssKernelTime, 1, memory_order_acq_rel) + 1;
    const unsigned cores = local ? 1u : configNUMBER_OF_CORES;
    /* Deadlines compare as keys, slices as ticks (ssKernelCounterKeys). */
    const uint64_t key_now = local ? ssKernelKeyNow() : now;
#else
    uint64_t now = atomic_fetch_add_explicit(&ssKernelTime, 1, memory_order_acq_rel) + 1;
    const unsigned cores = configNUMBER_OF_CORES;
    const uint64_t key_now = now;
#endif
    for (unsigned c = 0; c < cores; ++c) {
#ifdef SUNSTONE_LATENCY_CAUSE
        ss_latency_cause_state_begin(c);
#endif
        uint64_t next;
        enum ss_deadline_state state = ss_deadline_snapshot(&ssKernelCPUs[c].deadlines.published, &next);
#ifdef SUNSTONE_LATENCY_CAUSE
        uint64_t cause_slice = atomic_load_explicit(&ssKernelCPUs[c].slice_deadline, memory_order_acquire);
        bool cause_due = state == SS_DEADLINE_UNKNOWN || (state == SS_DEADLINE_VALUE && next <= key_now) || cause_slice <= now;
        if (cause_due) {
#else
        if (state == SS_DEADLINE_UNKNOWN || (state == SS_DEADLINE_VALUE && next <= key_now) ||
            atomic_load_explicit(&ssKernelCPUs[c].slice_deadline, memory_order_acquire) <= now) {
#endif
            if (c) ssKernelForce(c);
            else ssKernelCPUs[0].reschedule = true;
        }
#ifdef SUNSTONE_LATENCY_CAUSE
        ss_latency_cause_state_end(c, (unsigned)state, state == SS_DEADLINE_VALUE ? next : 0, cause_slice, cause_due);
#endif
    }
    SS_OWNER_COUNT(tick_work);
    /* The ordinary post-EOI exit performs maintenance with API IRQs admitted.
     * CPU0 already owns that entry; a local SGI would repeat the same work. */
    return ssKernelCPUs[0].reschedule && !ssKernelCPUs[0].preempt ? pdTRUE : pdFALSE;
}
static void ssKernelEventBlock(List_t *list, TickType_t value, TickType_t ticks,
                               bool unordered, bool indefinite)
{
    struct ssKernelTask *s = ssKernelCurrent();
    TCB_t *t = s->ready.context;
    configASSERT(!s->event_reference.descriptor);
    configASSERT(ssKernelHandlePin(t, &s->event_reference));
    s->unordered = unordered;
    /* The caller holds its object's task-side lock (a suspension or a critical section). Insert under the interrupt-side
     * lock of the same slot as well, so that an owner timing out another waiter of this list cannot edit it at the same
     * moment, and record the slot for that owner and for priority repair. */
    struct ssKernelCPU *self = &ssKernelCPUs[ssKernelCPUId()];
    configASSERT(self->o_depth);
    s->event_slot = self->t_slot;
    UBaseType_t irq = ssObjectIsrEnterSlot(self->t_slot, (uintptr_t)__builtin_return_address(0));
    if (unordered) {
        listSET_LIST_ITEM_VALUE(&t->xEventListItem, value | taskEVENT_LIST_ITEM_VALUE_IN_USE);
        vListInsertEnd(list, &t->xEventListItem);
    } else vListInsert(list, &t->xEventListItem);
    ssObjectIsrLeave(irq);
    ssKernelBlock(ticks, indefinite, SS_K_EVENT);
}
static BaseType_t ssKernelEventWake(ListItem_t *item, TickType_t value, bool unordered)
{
    TCB_t *t = listGET_LIST_ITEM_OWNER(item);
    /* The object list owns this reference before reading any TCB field. */
    struct ssKernelTask *s = &ssKernelTasks[t->uxOwnerSlot];
    configASSERT(s->event_reference.descriptor);
    unsigned expected = SS_K_WAITING;
    bool won = atomic_compare_exchange_strong_explicit(&s->outcome, &expected, SS_K_EVENT_READY,
                                                      memory_order_acq_rel, memory_order_acquire);
    listREMOVE_ITEM(item);
    if (unordered) listSET_LIST_ITEM_VALUE(item, value | taskEVENT_LIST_ITEM_VALUE_IN_USE);
    if (won) tracePOST_MOVED_TASK_TO_READY_STATE(t);
    struct ss_kernel_pin pin = s->event_reference;
    s->event_reference = (struct ss_kernel_pin){0};
    unsigned owner = atomic_load_explicit(&s->owner, memory_order_acquire);
    unsigned priority = atomic_load_explicit(&s->effective, memory_order_acquire);
    bool yield = won && owner == ssKernelCPUId() &&
                 priority > ssKernelCPUs[owner].run.current->priority;
#if ( configUSE_TASK_PREEMPTION_DISABLE == 1 )
    if (yield && ((TCB_t *)ssKernelCPUs[owner].run.current->context)->xPreemptionDisable)
        yield = false;
#endif
    if (won) ssKernelDefer(pin, false); else ss_kernel_handle_put(&pin);
    return yield ? pdTRUE : pdFALSE;
}
static inline enum ss_notification_action ssKernelNotifyAction(eNotifyAction action)
{
    _Static_assert(SS_NOTIFY_NO_ACTION < 8 && SS_NOTIFY_SET_BITS < 8 && SS_NOTIFY_INCREMENT < 8 &&
                   SS_NOTIFY_OVERWRITE < 8 && SS_NOTIFY_NO_OVERWRITE < 8,
                   "notification action encodings fit in three bits");
    configASSERT((unsigned)action < 5u);
    const uint32_t table = ((uint32_t)SS_NOTIFY_NO_ACTION << 0) |
        ((uint32_t)SS_NOTIFY_SET_BITS << 3) | ((uint32_t)SS_NOTIFY_INCREMENT << 6) |
        ((uint32_t)SS_NOTIFY_OVERWRITE << 9) | ((uint32_t)SS_NOTIFY_NO_OVERWRITE << 12);
    return (enum ss_notification_action)((table >> ((unsigned)action * 3u)) & 7u);
}
static inline void ssKernelNotifyUnmask(bool masked_by_exception, bool from_isr, UBaseType_t irq)
{
    if (masked_by_exception) return;
    if (from_isr) {
        SS_CAUSE_MASK_TAIL_BEGIN();
        portCLEAR_INTERRUPT_MASK_FROM_ISR(irq);
        SS_CAUSE_MASK_TAIL_END();
    } else portCLEAR_INTERRUPT_MASK(irq);
}
static BaseType_t ssKernelNotify(TaskHandle_t task, UBaseType_t index,
                                 uint32_t value, eNotifyAction action,
                                 uint32_t *previous, BaseType_t *woken, bool from_isr)
{
    configASSERT(index < configTASK_NOTIFICATION_ARRAY_ENTRIES);
    const enum ss_notification_action notify_action = ssKernelNotifyAction(action);
    /* An interrupt handler runs with PSTATE.I set, so no API-level interrupt can enter the section and raising the priority
     * mask would only cost two data synchronization barriers and two instruction barriers on each side. Interrupts above
     * the API mask never call the kernel. */
    const bool masked_by_exception = from_isr && ssKernelIrqsDisabled();
    UBaseType_t irq = masked_by_exception ? 0 : from_isr ? portSET_INTERRUPT_MASK_FROM_ISR() : portSET_INTERRUPT_MASK();
    struct ss_kernel_pin pin;
    if (!ssKernelHandlePin(task, &pin)) {
        ssKernelNotifyUnmask(masked_by_exception, from_isr, irq);
        return pdFAIL;
    }
    struct ssKernelTask *s = &ssKernelTasks[pin.slot];
    struct ss_notification_result result = ss_notification_apply(&s->notification[index],
                                             notify_action, value, NULL);
    if (previous) *previous = result.previous;
    if (result.completed_wait) {
        /* The notification payload transition uniquely won this wait. Record
         * the ready origin on the caller before route admission, SGI or owner
         * consumption, so remote activation time remains in the measurement. */
        tracePOST_MOVED_TASK_TO_READY_STATE(pin.descriptor->task);
        unsigned c = ssKernelCPUId();
        unsigned owner = atomic_load_explicit(&s->owner, memory_order_acquire);
        bool local_higher = owner == c &&
            atomic_load_explicit(&s->effective, memory_order_acquire) > ssKernelCPUs[c].run.current->priority;
        bool local_published = ssKernelPublishReference(&pin);
        if (woken && (local_higher || ((owner == c || local_published) && ssKernelCPUs[c].reschedule))) *woken = pdTRUE;
    } else ss_kernel_handle_put(&pin);
    ssKernelNotifyUnmask(masked_by_exception, from_isr, irq);
    return result.accepted ? pdPASS : pdFAIL;
}
static uint32_t ssKernelNotifyWait(UBaseType_t index, uint32_t clear_entry,
                                   uint32_t clear_exit, bool count, bool decrement,
                                   TickType_t ticks, bool *matched)
{
    configASSERT(index < configTASK_NOTIFICATION_ARRAY_ENTRIES);
    UBaseType_t irq = ssKernelTaskMask();
    struct ssKernelTask *s = ssKernelCurrent();
    struct ss_notification_guard guard;
    ss_notification_gate_begin(&s->notification[index], NULL, &guard);
    configASSERT(s->generation != UINT64_MAX);
    uint64_t generation = s->generation + 1;
    bool block = ss_notification_wait_enter(&guard, &s->notify_wait, generation,
                      count ? SS_NOTIFY_WAIT_COUNT : SS_NOTIFY_WAIT_STATE, clear_entry, ticks != 0);
    if (block) {
        s->notify_index = (unsigned)index;
        s->notify_finished = false;
        ssKernelBlock(ticks, true, SS_K_NOTIFICATION);
        configASSERT(s->generation == generation);
        ss_notification_gate_end(&guard);
        portCLEAR_INTERRUPT_MASK(irq);
        portYIELD();
        /* The expiry made this task ready after it set the flag, and the
         * switch that resumed it orders that store before this load. */
        if (s->notify_finished) {
            if (matched) *matched = false;
            return s->notify_value;
        }
        irq = portSET_INTERRUPT_MASK();
        ss_notification_gate_begin(&s->notification[index], NULL, &guard);
    } else s->generation = generation;
    /* A wait that did not block finishes under the gate it entered with. */
    bool timeout = !ticks || (block && atomic_load_explicit(&s->outcome, memory_order_acquire) != SS_K_EVENT_READY);
    struct ss_notification_finish result = ss_notification_wait_finish(&guard, &s->notify_wait,
                                      generation, clear_exit, decrement, timeout);
    ss_notification_gate_end(&guard);
    portCLEAR_INTERRUPT_MASK(irq);
    if (matched) *matched = result.matched && result.condition;
    return result.value;
}
/* The end of a keyed wait that its expiry did not finish: a notification
 * ended it, or was pending at entry, or a wait abort ended it. Kept out of
 * line so that the expired return stays on the lines around the yield. */
static __attribute__((noinline, cold)) int ssKernelTakeUntilNotified(struct ssKernelTask *s, UBaseType_t index,
                                                                     uint64_t generation)
{
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    struct ss_notification_guard guard;
    ss_notification_gate_begin(&s->notification[index], NULL, &guard);
    const bool timeout = atomic_load_explicit(&s->outcome, memory_order_acquire) != SS_K_EVENT_READY;
    (void)ss_notification_wait_finish(&guard, &s->notify_wait, generation, 0, false, timeout);
    ss_notification_gate_end(&guard);
    portCLEAR_INTERRUPT_MASK(irq);
    return 1;
}
/* The precise wait (runtime/deadline.c): take and clear the notification
 * count of `index`, or time out when the counter reaches `until`. The deadline
 * joins this CPU's own heap like a tick wait's, keyed by its counter value, so
 * this CPU's timer ends the wait and no other CPU takes part; an event wakes it
 * earlier, and its owner cancels the deadline as it resumes the task. Returns
 * 2 when the counter reached `until` first, 1 when a notification (or a wait
 * abort) ended the wait, and 0, taking nothing, where the path does not apply:
 * with a periodic tick, before the counter epoch, or for a deadline past the counter's
 * range. A deadline that has passed readies the task in the first service
 * pass. The expired return has the shape of vTaskDelay's: the expiry already
 * finished the wait, so after the yield the task tests one flag and returns. */
int ss_kernel_notify_take_until(UBaseType_t index, uint64_t until)
{
    UBaseType_t irq = ssKernelTaskMask();
    /* The mask keeps the task on this CPU until it blocks. */
    if (!ssKernelUsesLocalTimer(ssKernelCPUId()) || !ssKernelCounterKeys() || until == UINT64_MAX) {
        portCLEAR_INTERRUPT_MASK(irq);
        return 0;
    }
    configASSERT(index < configTASK_NOTIFICATION_ARRAY_ENTRIES);
    struct ssKernelTask *s = ssKernelCurrent();
    struct ss_notification_guard guard;
    ss_notification_gate_begin(&s->notification[index], NULL, &guard);
    configASSERT(s->generation != UINT64_MAX);
    const uint64_t generation = s->generation + 1;
    const bool block = ss_notification_wait_enter(&guard, &s->notify_wait, generation, SS_NOTIFY_WAIT_COUNT, 0, true);
    if (block) {
        s->notify_index = (unsigned)index;
        s->notify_finished = false;
        ssKernelBlockKey(true, until, SS_K_NOTIFICATION);
        configASSERT(s->generation == generation);
    } else {
        s->generation = generation;
        (void)ss_notification_wait_finish(&guard, &s->notify_wait, generation, 0, false, false);
        ss_notification_gate_end(&guard);
        portCLEAR_INTERRUPT_MASK(irq);
        return 1;
    }
    ss_notification_gate_end(&guard);
    portCLEAR_INTERRUPT_MASK(irq);
    if (block) {
        portYIELD();
        /* The expiry made this task ready after it set the flag, and the
         * switch that resumed it orders that store before this load. */
        if (__builtin_expect(s->notify_finished, 1)) return 2;
    }
    return ssKernelTakeUntilNotified(s, index, generation);
}
/* Whether a precise wait of the calling task, on the CPU it runs on now, takes
 * ss_kernel_notify_take_until's path. The caller keeps the answer valid only
 * while it cannot move, as in a critical section. */
bool ss_kernel_own_deadlines(void)
{
    return ssKernelUsesLocalTimer(ssKernelCPUId()) && ssKernelCounterKeys();
}

/* Owner callbacks retain the per-task control FIFO. Object preparation uses a
 * nonblocking I-lock attempt and a short masked list commit before applying
 * local ready/deadline changes. The control reference spans repair and ack. */
static bool ssKernelObjectPrepared(struct ssKernelTask *s,
                                    const struct ss_control_state *state,
                                    unsigned priority)
{
    bool detach = state->dead || state->suspended || state->offcpu_sequence > s->offcpu_ack ||
        (state->abort_generation != s->abort_generation && state->abort_wait_generation == s->generation);
    if (s->object_sequence == state->sequence + 1 && s->object_priority == priority &&
        s->object_detach == detach && s->object_wait_generation == s->generation)
        return true;
    s->object_requested = state->sequence + 1;
    s->object_requested_priority = priority;
    s->object_detach = detach;
    s->object_wait_generation = s->generation;
    struct ssKernelCPU *cpu = &ssKernelCPUs[ssKernelCPUId()];
    uint64_t bit = UINT64_C(1) << (s->ready.slot % 64);
    TCB_t *t = s->ready.context;
    unsigned execution = atomic_load_explicit(&s->execution, memory_order_acquire);
    /* A running current task, or a task already off CPU outside an event
     * wait, cannot insert this item concurrently. Event-blocked producers
     * retain the object's I lock even while removing their list reference. */
    bool exclusive = (cpu->run.current == &s->ready && !s->off_cpu && execution == SS_K_RUNNING) ||
        (s->off_cpu && (execution != SS_K_BLOCKED || s->wait_kind != SS_K_EVENT));
    if (exclusive &&
        !s->event_reference.descriptor && !listLIST_ITEM_CONTAINER(&t->xEventListItem)) {
        if (!(s->object_detach && s->wait_kind == SS_K_EVENT) &&
            !s->unordered && !(listGET_LIST_ITEM_VALUE(&t->xEventListItem) & taskEVENT_LIST_ITEM_VALUE_IN_USE))
            listSET_LIST_ITEM_VALUE(&t->xEventListItem, configMAX_PRIORITIES - priority);
        s->object_sequence = s->object_requested;
        s->object_priority = s->object_requested_priority;
        /* An older deferred request must not edit a later wait by this task. */
        ssKernelRepairClear(cpu, s->ready.slot);
        return true;
    }
    ssKernelRepairSet(cpu, s->ready.slot);
    return false;
}
/* The FIFO protects this record while preparation runs with API IRQs open.
 * Only the object's short list commit is masked. A busy object parks the
 * retained control until that object's release signals its owner. */
static bool ssKernelControlPrepare(void *context, unsigned c, unsigned slot)
{
    (void)context;
    struct ssKernelCPU *cpu = &ssKernelCPUs[c];
#if defined(SS_KERNEL_TEST_ADMIN_ENTER) && defined(__aarch64__)
    if (xSchedulerRunning && ((ullPortGetTaskRegister() >> portTASK_REGISTER_EL1_BIT) & 1U)) {
        uint64_t pmr, daif;
        __asm__ volatile("mrs %0, icc_pmr_el1\n mrs %1, daif" : "=r"(pmr), "=r"(daif));
        configASSERT(pmr > portMAX_API_PRIORITY_MASK && !(daif & UINT64_C(0x80)));
    }
#endif
    uint64_t bit = UINT64_C(1) << (slot % 64);
    if (!(cpu->object_repair[slot / 64] & bit)) return true;
    struct ssKernelTask *s = &ssKernelTasks[slot];
    TCB_t *t = s->ready.context;
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    if (s->object_wait_generation != s->generation) {
        ssKernelRepairClear(cpu, slot);
        s->object_sequence = 0;
        portCLEAR_INTERRUPT_MASK(irq);
        return true;
    }
    const bool waiting = s->wait_kind == SS_K_EVENT;
    if (waiting && !ssObjectITryAcquire(cpu, c, s->event_slot)) {
        portCLEAR_INTERRUPT_MASK(irq);
        ssTicketPark(&ssObjectRepairWait[s->event_slot], &ssObjectLocks[s->event_slot].isr, c, slot);
        return false;
    }
    if (waiting) ++cpu->o_isr;
    List_t *list = listLIST_ITEM_CONTAINER(&t->xEventListItem);
    if (s->object_detach && waiting) {
        if (list) {
            listREMOVE_ITEM(&t->xEventListItem);
            ss_kernel_handle_put(&s->event_reference);
        }
    } else if (!s->unordered && !(listGET_LIST_ITEM_VALUE(&t->xEventListItem) & taskEVENT_LIST_ITEM_VALUE_IN_USE)) {
        if (list) listREMOVE_ITEM(&t->xEventListItem);
        listSET_LIST_ITEM_VALUE(&t->xEventListItem, configMAX_PRIORITIES - s->object_requested_priority);
        if (list) vListInsert(list, &t->xEventListItem);
    }
    s->object_sequence = s->object_requested;
    s->object_priority = s->object_requested_priority;
    ssKernelRepairClear(cpu, slot);
    if (waiting) {
        configASSERT(cpu->o_isr == 1 && !cpu->o_critical);
        --cpu->o_isr;
        ssObjectIRelease(cpu, c, 0);
    }
    portCLEAR_INTERRUPT_MASK(irq);
    return true;
}
static bool ssKernelControlPause(void *context, unsigned c)
{
    (void)context;
    return ssKernelCPUs[c].reschedule || ss_owner_has_pending(&ssKernelCPUs[c].run);
}
/* Whether a drain on this CPU has work: an admitted control request (pending and not parked), or a gate that is being
 * acquired or is held, which the drain answers with a checkpoint. Acquire loads only; the mask is not changed. The
 * common case reads only the CPU's inbox line: the gate copy and the request count. */
static inline bool ssKernelControlDue(unsigned c)
{
    unsigned gate = atomic_load_explicit(&ssKernelCPUs[c].run.inbox.gate, memory_order_acquire);
    return gate == SS_GATE_ACQUIRING || gate == SS_GATE_HELD || ssKernelControlPending(c);
}
#ifdef SS_KERNEL_TEST_ADMIN_ENTER
static void ssKernelControlDrainTestAfter(unsigned c)
{
    for (unsigned w = 0; w < SS_OWNER_WORDS; ++w) {
        uint64_t orphan = ssKernelCPUs[c].object_repair[w] &
            ~atomic_load_explicit(&ssKernelControl.parked[c].word[w], memory_order_acquire) &
            ~atomic_load_explicit(&ssKernelControl.pending[c].word[w], memory_order_acquire);
        configASSERT(!orphan);
    }
    if (ss_kernel_test_after_control_batch) ss_kernel_test_after_control_batch(c);
}
#endif
static bool ssKernelControlGateCheck(struct ssKernelCPU *cpu, unsigned c)
{
    unsigned gate = atomic_load_explicit(&ssKernelControl.gate_phase, memory_order_acquire);
    if (xSchedulerRunning && (gate == SS_GATE_ACQUIRING || gate == SS_GATE_HELD)) {
        if (ssKernelNeedsFrame(cpu)) {
            cpu->reschedule = true;
            ssKernelForce(c);
        } else if (!cpu->preempt) (void)ss_control_checkpoint(&ssKernelControl, c);
        return true;
    }
    return false;
}
/* Most entries find no request. They test the pending words and the gate with acquire loads and return without
 * raising the mask. A request published after the test is not lost: every publication that makes a request pending and
 * not parked on a CPU signals that CPU with an SGI after the bit is visible (hint, ss_control_wake_mask), or is made by
 * the CPU's own current task as it enters the owner (ss_control_suspend_current). The SGI enters the owner at the
 * next point where the mask opens, and that entry's service drains the request. */
static SS_WAKE_COLD void ssKernelControlDrainSlow(void)
{
    const bool exception = ((ullPortGetTaskRegister() >> portTASK_REGISTER_EL1_BIT) & 1U) != 0;
    const bool disabled = ssKernelIrqsDisabled();
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    unsigned c = ssKernelCPUId();
    struct ssKernelCPU *cpu = &ssKernelCPUs[c];
    configASSERT(!cpu->critical_depth && !cpu->o_critical);
    configASSERT(!cpu->isr_depth && !cpu->o_isr);
    if (cpu->control_draining || ssKernelControlGateCheck(cpu, c)) {
        portCLEAR_INTERRUPT_MASK(irq);
        return;
    }
    UBaseType_t open = irq > portMAX_API_PRIORITY_MASK ? irq : cpu->control_open_mask;
    /* An explicit caller mask is not permission to admit interrupts. Ordinary
     * post-EOI or task-context maintenance will consume these requests. */
    if (xSchedulerRunning && open <= portMAX_API_PRIORITY_MASK) {
        portCLEAR_INTERRUPT_MASK(irq);
        return;
    }
    if (!cpu->service_depth || cpu->control_seen_dirty) {
        cpu->control_seen_dirty = false;
        __builtin_memset(cpu->control_seen, 0, SS_OWNER_WORDS * sizeof *cpu->control_seen);
    }
    cpu->control_draining = true;
    SS_LTRACE_DRAIN_BEGIN(c);
    if (xSchedulerRunning) {
        if (exception) portCLEAR_INTERRUPT_MASK_FROM_ISR(open);
        else portCLEAR_INTERRUPT_MASK(open);
    }
    SS_KERNEL_PERTURB(SS_PERTURB_CONTROL_OPEN);
    (void)ss_control_drain_excluding(&ssKernelControl, c, cpu->control_seen);
#ifdef SS_KERNEL_TEST_ADMIN_ENTER
    ssKernelControlDrainTestAfter(c);
#endif
    if (xSchedulerRunning) {
        if (exception) (void)portSET_INTERRUPT_MASK_FROM_ISR();
        else (void)portSET_INTERRUPT_MASK();
    }
    SS_LTRACE_DRAIN_END(c);
    cpu->control_draining = false;
    if (!ssKernelControlGateCheck(cpu, c) && __builtin_expect(cpu->timer_deferred, 0) &&
        !cpu->service_depth && !cpu->selecting && !cpu->preempt && !ssKernelHolds(cpu))
        ssKernelTimerRequest(c, cpu);
    /* Publications during the drain sent this CPU no SGI (ssKernelSendSGI) or had theirs returned without service
     * (ssKernelOwnerIRQExit). A service pass and a selection look again; a task's own drain asks for one SGI. */
    if (!cpu->service_depth && !cpu->selecting &&
        (ss_owner_has_pending(&cpu->run) || ssKernelControlPending(c) || cpu->reschedule))
        ssKernelServiceContinue(c, cpu);
#if defined(__aarch64__)
    if (disabled) __asm__ volatile("msr daifset, #2" ::: "memory");
#else
    (void)disabled;
#endif
    portCLEAR_INTERRUPT_MASK(irq);
}
static SS_WAKE_HOT void SS_CONTROL_DRAIN_DEFINITION(void)
{
    const unsigned c = ssKernelCPUId();
#ifdef SS_KERNEL_TEST_ADMIN_ENTER
    if (xSchedulerRunning && SS_CONTROL_EMPTY(c)) {
        SS_KERNEL_PERTURB(SS_PERTURB_CONTROL_OPEN);
        ssKernelControlDrainTestAfter(c);
        return;
    }
#else
    if (__builtin_expect(SS_CONTROL_EMPTY(c), 1)) {
        SS_KERNEL_PERTURB(SS_PERTURB_CONTROL_OPEN);
        return;
    }
#endif
    ssKernelControlDrainSlow();
}
#ifdef SS_KERNEL_TEST_ADMIN_ENTER
/* A request on this CPU whose SGI has not arrived, as between another CPU's publication and its SGI, met by a task's
 * own drain (ssKernelWait). */
void ss_kernel_test_direct_drain(void)
{
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    struct ssKernelCPU *cpu = &ssKernelCPUs[ssKernelCPUId()];
    cpu->control_draining = true;       /* drops the SGI */
    ss_control_repair(&ssKernelControl, ssKernelCurrent()->ready.slot);
    cpu->control_draining = false;
    portCLEAR_INTERRUPT_MASK(irq);
    ssKernelControlDrain();
}
#endif
static void ssKernelWait(unsigned slot, uint64_t sequence, uint64_t incarnation)
{
    while (!ss_control_applied(&ssKernelControl, slot, sequence) &&
           atomic_load_explicit(&ssKernelCleanupCompleted[slot], memory_order_acquire) < incarnation) {
        /* Re-enter this CPU's owner with API IRQs excluded, including after a
         * migrated task resumes its wait on a different CPU. Restore the
         * caller's mask before waiting for another owner's progress. */
        ssKernelControlDrain();
        bool applied = ss_control_applied(&ssKernelControl, slot, sequence) ||
            atomic_load_explicit(&ssKernelCleanupCompleted[slot], memory_order_acquire) >= incarnation;
        if (!applied) ss_owner_wait(NULL);
    }
}
static bool ssKernelApplyMasked(void *context, unsigned slot, void *task,
                           const struct ss_control_state *state)
{
    (void)context;
    struct ssKernelTask *s = &ssKernelTasks[slot];
    TCB_t *t = task;
    unsigned c = ssKernelCPUId();
    struct ssKernelCPU *cpu = &ssKernelCPUs[c];
    configASSERT(atomic_load_explicit(&s->owner, memory_order_acquire) == c);
    unsigned suspension = ss_control_suspension(&ssKernelControl, slot);
    struct ss_control_state live = *state;
    live.suspended = (suspension & SS_CONTROL_SUSPENDED) != 0;
    state = &live;
    struct ss_control_state guarded;
    bool deferred = atomic_load_explicit(&s->cleanup_shield, memory_order_acquire) &&
        (state->dead || (state->suspended && !(suspension & SS_CONTROL_SELF)) ||
         ((suspension & SS_CONTROL_REMOTE_FRAME) && !(suspension & SS_CONTROL_SELF)) ||
         (state->offcpu_sequence > s->offcpu_ack && !(suspension & SS_CONTROL_SELF_FRAME)) ||
         state->abort_generation != s->abort_generation);
    if (deferred) {
        /* Resource destruction may block or migrate. Keep its caller alive
         * and pin-admissible, but still apply donation/base-priority repair. */
        s->cleanup_control_deferred = true;
        guarded = *state;
        guarded.dead = false;
        guarded.suspended = (suspension & SS_CONTROL_SELF) && state->suspended;
        if (!(suspension & SS_CONTROL_SELF_FRAME)) guarded.offcpu_sequence = s->offcpu_ack;
        guarded.abort_generation = s->abort_generation;
        state = &guarded;
    }
    if (state->dead) configASSERT(ss_kernel_handle_close(&ssKernelRegistry, slot));
    unsigned priority = state->priority;
    unsigned donation = atomic_load_explicit(&s->donation, memory_order_acquire);
    if (donation > priority) priority = donation;
    unsigned lent = atomic_load_explicit(&s->lent, memory_order_acquire);
    if (lent > priority) priority = lent;
    if (!ssKernelObjectPrepared(s, state, priority)) return false;
    bool eligible = (state->affinity & (UINT64_C(1) << c)) != 0;
    s->detach_pending = !eligible;
    if (!eligible && s->ready.queued) configASSERT(ss_owner_remove(&cpu->run, &s->ready));
    if (state->dead || state->offcpu_sequence > s->offcpu_ack || state->suspended) {
        if (s->ready.queued) configASSERT(ss_owner_remove(&cpu->run, &s->ready));
        ssKernelCancel(s);
        s->suspended = state->suspended;
        s->dead = state->dead;
        atomic_store_explicit(&s->execution, state->dead ? SS_K_DEAD : SS_K_SUSPENDED,
                               memory_order_release);
        if (!s->off_cpu) {
            /* An exit that parks the interrupted task completes its own
             * published self-suspension; the task never returns to record it. */
            if ((suspension & SS_CONTROL_SELF) && cpu->run.current == &s->ready)
                SS_LTRACE_SELF_SUSPEND_PARKED(c, slot);
            s->offcpu_wait = true;
            ss_control_park_on(&ssKernelControl, c, slot, &s->off_cpu);
            cpu->reschedule = true;
#ifdef SS_KERNEL_TEST_ADMIN_ENTER
            if (ss_kernel_test_remote_suspend_mark) ss_kernel_test_remote_suspend_mark(c);
#endif
            return false;
        }
        /* This frame and its required queue cancellation are complete even
         * when a separate destructive request waits for cleanup's shield.
         * A remote frame source survives Resume and retains its newer cookie;
         * completing only the older self frame must not acknowledge it. */
        bool pending_remote = deferred && (suspension & SS_CONTROL_REMOTE_FRAME) &&
            !(suspension & SS_CONTROL_SELF);
        if (!pending_remote && state->offcpu_sequence > s->offcpu_ack)
            s->offcpu_ack = state->offcpu_sequence;
        unsigned completed_frame = SS_CONTROL_SELF_FRAME |
            (pending_remote ? 0u : SS_CONTROL_OFFCPU | SS_CONTROL_REMOTE_FRAME);
        atomic_fetch_and_explicit(&ssKernelControl.slot[slot].suspension,
            ~completed_frame, memory_order_release);
        if (!pending_remote) ssKernelControl.slot[slot].desired.offcpu_sequence = 0;
    }
    if (s->ready.priority != priority) {
        bool queued = s->ready.queued;
        if (queued) configASSERT(ss_owner_remove(&cpu->run, &s->ready));
        s->ready.priority = priority;
        t->uxPriority = priority;
        /* In the same masked region as the store: the next exit from the API
         * mask opens to the new band, so a lowered task never holds a
         * publication that should preempt it. */
        if (cpu->run.current == &s->ready) ssKernelBandSet(c, priority);
        if (queued && eligible) configASSERT(ss_owner_enqueue(&cpu->run, &s->ready, false));
        atomic_store_explicit(&s->effective, priority, memory_order_release);
        cpu->reschedule = true;
    }
    t->uxBasePriority = state->priority;
#if ( configUSE_TASK_PREEMPTION_DISABLE == 1 )
    bool enabling_preemption = t->xPreemptionDisable && !state->preemption_disabled;
    t->xPreemptionDisable = state->preemption_disabled ? pdTRUE : pdFALSE;
    if (state->preemption_disabled) s->hot_flags |= SS_TASK_PREEMPT_DISABLED;
    else s->hot_flags &= (uint8_t)~SS_TASK_PREEMPT_DISABLED;
    if (enabling_preemption && cpu->run.current == &s->ready && cpu->run.ready_bitmap &&
        31U - (unsigned)__builtin_clz(cpu->run.ready_bitmap) > s->ready.priority)
        cpu->reschedule = true;
#endif
    t->uxCoreAffinityMask = (UBaseType_t)state->affinity;
    if (s->ready.queued) {
        if (s->ready.affinity & ~cpu->run.cpu_mask) --cpu->run.migratable_queued;
        if ((uint8_t)state->affinity & ~cpu->run.cpu_mask) ++cpu->run.migratable_queued;
    }
    s->ready.affinity = (uint8_t)state->affinity;
    atomic_store_explicit(&s->base, state->priority, memory_order_release);
    if (state->dead || state->suspended) return !deferred;
    if (s->suspended || atomic_load_explicit(&s->execution, memory_order_acquire) == SS_K_SUSPENDED) {
        s->suspended = false;
        ssKernelMakeReady(s);
    }
    if (state->abort_generation != s->abort_generation) {
        if (s->generation == state->abort_wait_generation &&
            atomic_load_explicit(&s->execution, memory_order_acquire) == SS_K_BLOCKED) {
            bool trace_ready = atomic_load_explicit(&s->outcome, memory_order_acquire) == SS_K_WAITING;
            if (s->wait_kind == SS_K_NOTIFICATION) {
                struct ss_notification_guard guard;
                struct ss_notification *notification = &s->notification[s->notify_index];
                if (!ss_notification_gate_try_begin(notification, NULL, &guard)) {
                    ss_control_park_on(&ssKernelControl, c, slot, notification);
                    ss_notification_owner_wait(notification, c, NULL);
                    return false;
                }
                bool notified = ss_notification_wait_observe(&guard, &s->notify_wait, s->generation);
                trace_ready = trace_ready && !notified;
                if (!notified) {
                    guard.payload &= ~SS_NOTIFICATION_STATE;
                    s->notify_wait.blocked = false;
                }
                atomic_store_explicit(&s->outcome, SS_K_ABORTED, memory_order_release);
                if (trace_ready) tracePOST_MOVED_TASK_TO_READY_STATE(t);
                ss_notification_gate_end(&guard);
            } else {
                atomic_store_explicit(&s->outcome, SS_K_ABORTED, memory_order_release);
                if (trace_ready) tracePOST_MOVED_TASK_TO_READY_STATE(t);
            }
#if INCLUDE_xTaskAbortDelay == 1
            if (trace_ready && s->wait_kind == SS_K_EVENT) t->ucDelayAborted = pdTRUE;
#endif
            ssKernelMakeReady(s);
        }
        s->abort_generation = state->abort_generation;
    }
    s->resume_generation = state->resume_generation;
    ssKernelInspect(NULL, slot, priority);
    if (!eligible && !s->off_cpu) {
        s->offcpu_wait = true;
        ss_control_park_on(&ssKernelControl, c, slot, &s->off_cpu);
        cpu->reschedule = true;
        return false;
    }
    return !deferred;
}
static bool ssKernelApply(void *context, unsigned slot, void *task,
                          const struct ss_control_state *state)
{
    (void)state;
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    ss_control_refresh_suspension(&ssKernelControl, slot);
    bool result = ssKernelApplyMasked(context, slot, task, &ssKernelControl.slot[slot].desired);
    portCLEAR_INTERRUPT_MASK(irq);
    return result;
}
static bool ssKernelControlDeferred(void *context, unsigned slot)
{
    (void)context;
    unsigned c = ssKernelCPUId();
    uint64_t bit = UINT64_C(1) << (slot % 64);
    if (atomic_load_explicit(&ssKernelControl.parked[c].word[slot / 64], memory_order_acquire) & bit)
        return true;
    if (ssKernelCPUs[c].object_repair[slot / 64] & bit) return false;
    return atomic_load_explicit(&ssKernelTasks[slot].cleanup_shield, memory_order_acquire) &&
        ssKernelTasks[slot].cleanup_control_deferred;
}
static bool ssKernelDetachMasked(void *context, unsigned slot, void *task,
                            struct ss_control_transfer *transfer)
{
    (void)context; (void)task;
    struct ssKernelTask *s = &ssKernelTasks[slot];
    struct ssKernelCPU *cpu = &ssKernelCPUs[ssKernelCPUId()];
    if (!s->off_cpu) {
        s->detach_pending = s->offcpu_wait = true;
        ss_control_park_on(&ssKernelControl, ssKernelCPUId(), slot, &s->off_cpu);
        cpu->reschedule = true;
        return false;
    }
    s->detach_pending = false;
    unsigned execution = atomic_load_explicit(&s->execution, memory_order_acquire);
    configASSERT(execution != SS_K_TRANSFERRING);
    atomic_store_explicit(&s->transfer_execution, execution, memory_order_relaxed);
    atomic_store_explicit(&s->execution, SS_K_TRANSFERRING, memory_order_release);
    if (s->ready.queued) configASSERT(ss_owner_remove(&cpu->run, &s->ready));
    transfer->deadline = s->deadline.owner ? s->deadline.deadline : UINT64_MAX;
    transfer->wait_generation = s->generation;
    transfer->wait_outcome = atomic_load_explicit(&s->outcome, memory_order_acquire);
    ssKernelCancel(s);
    /* Registration takes administration before this control FIFO. Migration
     * must never reverse that order merely to update placement estimates. */
    configASSERT(atomic_load_explicit(&ssKernelLoad[transfer->old_owner], memory_order_relaxed));
    atomic_fetch_sub_explicit(&ssKernelLoad[transfer->old_owner], 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&ssKernelLoad[transfer->new_owner], 1, memory_order_relaxed);
    /* Keep source identity while neither owner may activate the task. The
     * destination publishes identity only after adopting its queue/deadline. */
    return true;
}
static bool ssKernelDetach(void *context, unsigned slot, void *task,
                           struct ss_control_transfer *transfer)
{
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    bool result = ssKernelDetachMasked(context, slot, task, transfer);
    portCLEAR_INTERRUPT_MASK(irq);
    return result;
}
static void ssKernelAdoptMasked(void *context, unsigned slot, void *task,
                           const struct ss_control_transfer *transfer)
{
    (void)context; (void)task;
    struct ssKernelTask *s = &ssKernelTasks[slot];
    unsigned c = ssKernelCPUId();
    configASSERT(s->off_cpu && c == transfer->new_owner && !s->ready.queued);
    configASSERT(atomic_load_explicit(&s->execution, memory_order_acquire) == SS_K_TRANSFERRING);
    if (transfer->deadline != UINT64_MAX) {
        configASSERT(ss_deadline_insert(&ssKernelCPUs[c].deadlines, &s->deadline,
                                        s, transfer->wait_generation, transfer->deadline));
        ssKernelCPUs[c].deadline_count = (uint16_t)ssKernelCPUs[c].deadlines.count;
        s->hot_flags |= SS_TASK_HAS_DEADLINE;
        ssKernelCPUs[c].timer_deferred = true;
    }
    atomic_store_explicit(&s->owner, c, memory_order_release);
    atomic_store_explicit(&s->execution,
        atomic_load_explicit(&s->transfer_execution, memory_order_relaxed), memory_order_release);
    ((TCB_t *)task)->uxCoreAffinityMask = (UBaseType_t)ssKernelControl.slot[slot].desired.affinity;
    s->ready.affinity = (uint8_t)((TCB_t *)task)->uxCoreAffinityMask;
    ssKernelInspect(NULL, slot, atomic_load_explicit(&s->effective, memory_order_acquire));
#ifdef SS_KERNEL_TEST_ADMIN_ENTER
    if (!(atomic_load_explicit(&ssKernelControl.slot[slot].affinity, memory_order_acquire) & (UINT64_C(1) << c)) &&
        ss_kernel_test_ineligible_adopt) ss_kernel_test_ineligible_adopt(c, s->ready.queued);
#endif
}
static void ssKernelAdopt(void *context, unsigned slot, void *task,
                          const struct ss_control_transfer *transfer)
{
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    ssKernelAdoptMasked(context, slot, task, transfer);
    portCLEAR_INTERRUPT_MASK(irq);
}
static bool ssKernelDrained(void *context, unsigned cpu, unsigned slot)
{
    (void)context;
    configASSERT(cpu == ssKernelCPUId());
    if (ss_owner_slot_pending(&ssKernelCPUs[cpu].run, slot)) return false;
    return !ssKernelCPUs[cpu].reference[slot].descriptor;
}
static void ssKernelLendRelease(struct ssKernelTask *t);
static void ssKernelRetired(void *context, unsigned slot, uint64_t incarnation)
{
    (void)context;
    if (ssKernelCPUs[ssKernelCPUId()].selecting) {
        /* Registry retirement and heap cleanup use shared administration.
         * The owner's next exception-entry checkpoint completes them. */
        ss_control_repair(&ssKernelControl, slot);
        return;
    }
    if (!ssKernelAdminTryEnter()) {
        ssTicketPark(&ssKernelAdminWait, &ssAdmin.lock, ssKernelCPUId(), slot);
        return;
    }
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    struct ssKernelTask *s = &ssKernelTasks[slot];
    bool released = false;
#ifdef SUNSTONE_CPU0_ONESHOT
    bool wake_idle = false;
#endif
    if (atomic_load_explicit(&ssKernelRegistry.descriptor[slot].incarnation,
                              memory_order_acquire) == incarnation &&
        ssKernelRegistry.registered[slot] && !s->cleanup_queued &&
        ss_kernel_handle_unmap(&ssKernelRegistry, slot, true)) {
        /* A shielded task can start a loan after a delete request. Only the
         * lender writes lend_to while alive. It cannot run again here, and
         * administration excludes another retirement of this incarnation. */
        if (s->lend_to) {
            if (!ssTicketTryAcquire(&ssDonation.lock)) {
                ssTicketPark(&ssDonationWait, &ssDonation.lock, ssKernelCPUId(), slot);
                goto out;
            }
            ssKernelLendRelease(s);
            ssDonationUnlock();
            released = true;
        }
        s->cleanup_queued = true;
        const uint64_t pending = atomic_fetch_or_explicit(&ssKernelCleanupPending[slot / 64],
            UINT64_C(1) << (slot % 64), memory_order_release);
#ifdef SUNSTONE_CPU0_ONESHOT
        wake_idle = pending == 0;
#else
        (void)pending;
#endif
    }
out:
    ssKernelAdminExit();
    if (released) ssKernelFlush();
    portCLEAR_INTERRUPT_MASK(irq);
#ifdef SUNSTONE_CPU0_ONESHOT
    if (wake_idle) ssKernelForce(0);
#endif
}

#ifdef SUNSTONE_CPU0_ONESHOT
/* Only the kernel's active idle entry may use the privileged sleep below. */
bool ss_kernel_active_idle_entry(TaskFunction_t entry)
{
    return !xSchedulerRunning && !ssKernelIdleNext && entry == prvIdleTask;
}

#ifdef SUNSTONE_LATENCY_CPU0_WFI
/* One writer with IRQs masked. Outside WFI the value is accumulated wait
 * time. During WFI it is elapsed non-wait time, so the observer can include
 * a partial interval without waking CPU0. The 24 MHz counter cannot reach
 * the tag bit during a diagnostic run. */
#define SS_WFI_ACTIVE (UINT64_C(1) << 63)
static _Alignas(SS_CACHE_LINE) _Atomic uint64_t ssKernelWfi;
uint64_t ss_latency_cpu0_wfi(uint64_t *ticks)
{
    const uint64_t state = atomic_load_explicit(&ssKernelWfi, memory_order_acquire);
    const uint64_t now = ss_latency_now();
    __asm__ volatile("isb" ::: "memory");
    if (state != atomic_load_explicit(&ssKernelWfi, memory_order_acquire)) return 0;
    *ticks = state & SS_WFI_ACTIVE ? now - (state & ~SS_WFI_ACTIVE) : state;
    return now;
}
#endif

static void ssKernelActiveIdleWait(void)
{
    /* A retirement SGI must remain pending between the last check and WFI.
     * PSTATE.I delays IRQ entry while the GIC still signals the CPU. A
     * pending IRQ wakes WFI even with PSTATE.I set. See Arm's Critical
     * Interrupt Prioritization, "Additional considerations for idle and
     * power-down code". Only completed retirements publish cleanup bits. */
    __asm__ volatile("msr daifset, #2" ::: "memory");
    struct ssKernelCPU *cpu = &ssKernelCPUs[0];
    bool yield = cpu->run.ready_bitmap != 0 || cpu->reschedule;
    bool pending = yield;
    for (unsigned w = 0; w < SS_OWNER_WORDS && !pending; ++w)
        pending = atomic_load_explicit(&ssKernelCleanupPending[w], memory_order_acquire) != 0;
    const uint64_t compare = pending ? UINT64_MAX : ssKernelTimerSync(0, cpu);
    bool due = false;
    if (compare != UINT64_MAX) {
        uint64_t now;
        __asm__ volatile("isb\n mrs %0, cntpct_el0" : "=r"(now) :: "memory");
        due = compare <= now;
    }
    if (due) {
        ssKernelService();
        (void)ssKernelTimerSync(0, cpu);
        yield = cpu->run.ready_bitmap != 0 || cpu->reschedule;
    } else if (!pending) {
#ifdef SUNSTONE_LATENCY_CPU0_WFI
        const uint64_t outside = ss_latency_now() - atomic_load_explicit(&ssKernelWfi, memory_order_relaxed);
        atomic_store_explicit(&ssKernelWfi, outside | SS_WFI_ACTIVE, memory_order_release);
#endif
        vApplicationPassiveIdleHook();
#ifdef SUNSTONE_LATENCY_CPU0_WFI
        atomic_store_explicit(&ssKernelWfi, ss_latency_now() - outside, memory_order_release);
#endif
    }
    __asm__ volatile("msr daifclr, #2" ::: "memory");
    if (yield) portYIELD();
}
#endif

static void ssKernelCleanupRelease(struct ssKernelTask *caller)
{
    if (!caller) return; /* Boot has no task that another CPU can delete. */
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    unsigned previous = atomic_fetch_sub_explicit(&caller->cleanup_shield, 1, memory_order_release);
    configASSERT(previous);
    if (previous == 1 && caller->cleanup_control_deferred) {
        caller->cleanup_control_deferred = false;
        ss_control_repair(&ssKernelControl, caller->ready.slot);
    }
    portCLEAR_INTERRUPT_MASK(irq);
}
/* Idle handles self-deletion; a nonself delete caller can complete cleanup
 * itself. Protect one claimed destructor at a time while allowing allocator
 * blocking and migration, with no administration or API mask held. */
static void ssKernelCleanup(void)
{
    struct ssKernelCPU *cpu = &ssKernelCPUs[ssKernelCPUId()];
    configASSERT(!cpu->control_draining && !cpu->selecting && !cpu->preempt &&
                 !ssKernelHolds(cpu));
    /* A destructor that leaves a critical section comes back here; the outer call claims what is left, so a task's
     * stack holds one destructor however many tasks wait for cleanup. */
    TCB_t *self = ssKernelSelf();
    struct ssKernelTask *own = self ? &ssKernelTasks[self->uxOwnerSlot] : NULL;
    if (own && own->cleaning) return;
    if (own) own->cleaning = true;
    const bool is_idle = self && (self->uxTaskAttributes & taskATTRIBUTE_IS_IDLE);
    bool stop = false;
    for (unsigned w = 0; w < SS_OWNER_WORDS && !stop; ++w) for (;;) {
        UBaseType_t irq = portSET_INTERRUPT_MASK();
        /* Let higher-priority runnable work preempt idle TCB destruction immediately. */
        if (is_idle) {
            struct ssKernelCPU *local = &ssKernelCPUs[ssKernelCPUId()];
            if ((local->run.ready_bitmap & ~(UINT32_C(1) << tskIDLE_PRIORITY)) ||
                local->reschedule) {
                portCLEAR_INTERRUPT_MASK(irq);
                stop = true;
                break;
            }
        }
        uint64_t bits = atomic_load_explicit(&ssKernelCleanupPending[w], memory_order_acquire);
        if (!bits) { portCLEAR_INTERRUPT_MASK(irq); break; }
        TCB_t *current = ssKernelSelf();
        struct ssKernelTask *caller = current ? &ssKernelTasks[current->uxOwnerSlot] : NULL;
        if (caller) atomic_fetch_add_explicit(&caller->cleanup_shield, 1, memory_order_relaxed);
        unsigned b = (unsigned)__builtin_ctzll(bits), slot = w * 64 + b;
        uint64_t bit = UINT64_C(1) << b;
        bool claimed = (atomic_fetch_and_explicit(&ssKernelCleanupPending[w], ~bit,
                                                  memory_order_acquire) & bit) != 0;
        portCLEAR_INTERRUPT_MASK(irq);
        if (!claimed) { ssKernelCleanupRelease(caller); continue; }
        struct ssKernelTask *s = &ssKernelTasks[slot];
        TCB_t *task = s->ready.context;
        uint64_t incarnation = atomic_load_explicit(
            &ssKernelRegistry.descriptor[slot].incarnation, memory_order_acquire);
        if (!s->resources_destroyed) {
#ifdef SUNSTONE_SYSINFO_ACCOUNT
            ss_account_task_retire(s->account);
#endif
            prvDeleteTCB(task);
            s->resources_destroyed = true;
        }
        irq = portSET_INTERRUPT_MASK();
        ssKernelAdminEnter();
        if (ss_kernel_handle_retire(&ssKernelRegistry, slot, true)) {
            unsigned owner = atomic_load_explicit(&s->owner, memory_order_relaxed);
            configASSERT(atomic_load_explicit(&ssKernelLoad[owner], memory_order_relaxed) && uxCurrentNumberOfTasks);
            atomic_fetch_sub_explicit(&ssKernelLoad[owner], 1, memory_order_relaxed);
            --uxCurrentNumberOfTasks;
            atomic_store_explicit(&ssKernelCleanupCompleted[slot], incarnation, memory_order_release);
        } else {
            /* Closed stale lookups can briefly retain a rejected pin. Retry
             * registry retirement without repeating resource destruction. */
            atomic_fetch_or_explicit(&ssKernelCleanupPending[w], bit, memory_order_release);
        }
        ssKernelAdminExit();
        portCLEAR_INTERRUPT_MASK(irq);
        ssKernelCleanupRelease(caller);
    }
    if (own) own->cleaning = false;
}
static void ssKernelWaitCleanup(unsigned slot, uint64_t incarnation)
{
    while (atomic_load_explicit(&ssKernelCleanupCompleted[slot], memory_order_acquire) < incarnation) {
        ssKernelControlDrain();
        ssKernelCleanup();
        if (atomic_load_explicit(&ssKernelCleanupCompleted[slot], memory_order_acquire) >= incarnation) break;
        ss_owner_wait(NULL);
    }
}

enum ssKernelCommand { SS_K_PRIORITY, SS_K_AFFINITY, SS_K_SUSPEND, SS_K_RESUME,
                       SS_K_ABORT, SS_K_DELETE, SS_K_PREEMPT, SS_K_MOVE };
struct ssKernelMutation { enum ssKernelCommand command; uint64_t argument; unsigned slot; bool changed; };
static void ssKernelSetBase(struct ss_control_state *state, unsigned priority)
{
    /* Donation repair owns effective priority while inheritance exceeds
     * the previous base. Lowering a base must not discard that donation. */
    if (state->effective_priority == state->priority || state->effective_priority < priority)
        state->effective_priority = priority;
    state->priority = priority;
}
static bool ssKernelMutateState(void *opaque, struct ss_control_state *state)
{
    struct ssKernelMutation *m = opaque;
    switch (m->command) {
    case SS_K_PRIORITY: {
        unsigned priority = (unsigned)m->argument;
        if (state->priority == priority) return false;
        ssKernelSetBase(state, priority);
        return true;
    }
    case SS_K_AFFINITY: {
        bool changed = state->affinity != m->argument;
#ifdef SUNSTONE_SYSINFO_NO_RT_TASK_TIME
        if (changed) ss_account_task_affinity(ssKernelTasks[m->slot].account,m->argument);
#endif
        state->affinity = m->argument;
        return changed;
    }
    case SS_K_SUSPEND:
        if (state->suspended) return false;
        state->suspended = true;
        return true;
    case SS_K_RESUME:
        if (!state->suspended) return false;
        state->suspended = false;
        ++state->resume_generation;
        tracePOST_MOVED_TASK_TO_READY_STATE(ssKernelTasks[m->slot].ready.context);
        return true;
    case SS_K_ABORT:
        if (atomic_load_explicit(&ssKernelTasks[m->slot].execution, memory_order_acquire) != SS_K_BLOCKED)
            return false;
        state->abort_wait_generation = atomic_load_explicit(
            &ssKernelTasks[m->slot].published_wait_generation, memory_order_acquire);
        ++state->abort_generation;
        return true;
    case SS_K_DELETE:
        state->dead = true;
        return true;
    case SS_K_MOVE:
        /* A task has one destination until the owner starts its transfer and clears it. */
        if (state->move_to_plus_one || m->argument >= configNUMBER_OF_CORES ||
            !(state->affinity & (UINT64_C(1) << m->argument))) return false;
        state->move_to_plus_one = (unsigned)m->argument + 1;
        return true;
    case SS_K_PREEMPT:
        if (state->preemption_disabled == (m->argument != 0)) return false;
        state->preemption_disabled = m->argument != 0;
        return true;
    }
    return false;
}
static bool ssKernelMutate(void *opaque, struct ss_control_state *state)
{
    struct ssKernelMutation *m = opaque;
    m->changed = ssKernelMutateState(opaque, state);
    return m->changed;
}
#ifdef SS_KERNEL_TEST_ADMIN_ENTER
/* Private linked regressions use actual owner transitions and notification
 * gates, while placing the release at a deterministic scheduling boundary. */
static struct ss_notification_guard ssKernelTestGate;
static struct ss_kernel_pin ssKernelTestGatePin;
static unsigned ssKernelTestPausedSlot = SS_OWNER_SLOTS;
static unsigned char ssKernelTestPause;
void ss_kernel_test_yield_in_object(const void *object)
{
    ssKernelObjectEnterOn(object);
    vTaskYieldWithinAPI();
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    struct ssKernelCPU *cpu = &ssKernelCPUs[ssKernelCPUId()];
    configASSERT(irq <= portMAX_API_PRIORITY_MASK && cpu->o_critical == 1 && cpu->preempt == 1);
    portCLEAR_INTERRUPT_MASK(irq);
    ssKernelObjectLeave();
}
void ss_kernel_test_pending_slice(void)
{
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    struct ssKernelCPU *cpu = &ssKernelCPUs[ssKernelCPUId()];
    configASSERT(!cpu->explicit_yield && ssKernelSelf()->xPreemptionDisable);
    cpu->yield_tail = cpu->reschedule = true;
    ssKernelForce(ssKernelCPUId());
    portCLEAR_INTERRUPT_MASK(irq);
}
void ss_kernel_test_object_admission(const void *object, unsigned kind)
{
    if (kind == 0) { ssKernelObjectEnterOn(object); ssKernelObjectLeave(); }
    else if (kind == 1) { ssKernelObjectSuspendOn(object); (void)ssKernelObjectResumeOn(); }
    else if (kind == 2) { ssKernelObjectEnterFor(NULL, 0); ssKernelObjectExit(); }
    else { ssKernelObjectSuspend(); (void)ssKernelObjectResume(); }
}
void ss_kernel_test_freeze_mark(unsigned c)
{
    configASSERT(ssKernelNeedsFrame(&ssKernelCPUs[c]) && !ssKernelCPUs[c].preempt &&
        atomic_load_explicit(&ssKernelControl.gate_phase, memory_order_acquire) == SS_GATE_OPEN);
    atomic_store_explicit(&ssKernelControl.gate_ack, ssKernelControl.active_mask & ~(UINT64_C(1) << c), memory_order_relaxed);
    ss_control_set_gate(&ssKernelControl, SS_GATE_ACQUIRING);
}
bool ss_kernel_test_current_running(void)
{ return atomic_load_explicit(&ssKernelCurrent()->execution, memory_order_acquire) == SS_K_RUNNING; }
bool ss_kernel_test_delay_aborted(void)
{ return ssKernelSelf()->ucDelayAborted != pdFALSE; }
unsigned ss_kernel_test_suspension(TaskHandle_t task)
{
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    struct ss_kernel_pin pin;
    configASSERT(ssKernelHandlePin(task, &pin));
    unsigned flags = ss_control_suspension(&ssKernelControl, pin.slot);
    ss_kernel_handle_put(&pin);
    portCLEAR_INTERRUPT_MASK(irq);
    return flags;
}
bool ss_kernel_test_frame_pending(TaskHandle_t task)
{
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    struct ss_kernel_pin pin;
    configASSERT(ssKernelHandlePin(task, &pin));
    configASSERT(atomic_load_explicit(&ssKernelTasks[pin.slot].owner, memory_order_acquire) == ssKernelCPUId());
    struct ss_control_state state;
    ss_control_snapshot(&ssKernelControl, pin.slot, &state);
    bool pending = state.offcpu_sequence > ssKernelTasks[pin.slot].offcpu_ack;
    ss_kernel_handle_put(&pin);
    portCLEAR_INTERRUPT_MASK(irq);
    return pending;
}
bool ss_kernel_test_freeze_unacked(unsigned c)
{ return !(atomic_load_explicit(&ssKernelControl.gate_ack, memory_order_acquire) & (UINT64_C(1) << c)); }
unsigned ss_kernel_test_drain_held(TaskHandle_t task)
{
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    struct ss_kernel_pin pin;
    configASSERT(ssKernelHandlePin(task, &pin));
    unsigned slot = pin.slot, priority = ssKernelTasks[slot].ready.priority;
    configASSERT(atomic_load_explicit(&ssKernelTasks[slot].owner, memory_order_acquire) == ssKernelCPUId() &&
        atomic_load_explicit(&ssKernelControl.gate_phase, memory_order_acquire) == SS_GATE_OPEN);
    ss_control_set_gate(&ssKernelControl, SS_GATE_HELD);
    struct ssKernelMutation mutation = { SS_K_PRIORITY, priority + 1, slot, false };
    ss_control_publish(&ssKernelControl, slot, ssKernelMutate, &mutation);
    configASSERT(mutation.changed);
    ss_kernel_handle_put(&pin);
    portCLEAR_INTERRUPT_MASK(irq);
    ssKernelControlDrain();
    irq = portSET_INTERRUPT_MASK();
    configASSERT(ssKernelTasks[slot].ready.priority == priority);
    ss_control_set_gate(&ssKernelControl, SS_GATE_OPEN);
    ssKernelForce(ssKernelCPUId());
    ss_owner_event(&ssKernelBackend);
    portCLEAR_INTERRUPT_MASK(irq);
    return priority;
}
void ss_kernel_test_freeze_release(TaskHandle_t outgoing)
{
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    configASSERT(ssKernelSelf() != outgoing &&
        atomic_load_explicit(&ssKernelControl.gate_phase, memory_order_acquire) == SS_GATE_ACQUIRING &&
        (atomic_load_explicit(&ssKernelControl.gate_ack, memory_order_acquire) &
         ((UINT64_C(1) << SS_CONTROL_CPUS) - 1)) == ssKernelControl.active_mask);
    ss_control_set_gate(&ssKernelControl, SS_GATE_OPEN);
    ss_owner_event(&ssKernelBackend);
    for (unsigned c = 0; c < configNUMBER_OF_CORES; ++c) ssKernelForce(c);
    portCLEAR_INTERRUPT_MASK(irq);
}
void ss_kernel_test_request(TaskHandle_t task, unsigned kind, unsigned argument)
{
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    struct ss_kernel_pin pin;
    configASSERT(ssKernelHandlePin(task, &pin));
    struct ssKernelMutation mutation = { kind == 0 ? SS_K_ABORT : kind == 1 ? SS_K_SUSPEND : kind == 2 ? SS_K_PRIORITY :
        kind == 3 ? SS_K_AFFINITY : SS_K_DELETE,
        argument, pin.slot, false };
    ss_control_publish(&ssKernelControl, pin.slot, ssKernelMutate, &mutation);
    configASSERT(mutation.changed);
    ss_kernel_handle_put(&pin);
    portCLEAR_INTERRUPT_MASK(irq);
}
void ss_kernel_test_resume_then_suspend(TaskHandle_t task, bool final_resume)
{
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    struct ss_kernel_pin pin;
    configASSERT(ssKernelHandlePin(task, &pin));
    configASSERT(ss_control_resume_isr(&ssKernelControl, pin.slot));
    struct ssKernelMutation mutation = { SS_K_SUSPEND, 0, pin.slot, false };
    ss_control_publish(&ssKernelControl, pin.slot, ssKernelMutate, &mutation);
    configASSERT(mutation.changed);
    if (final_resume) configASSERT(ss_control_resume_isr(&ssKernelControl, pin.slot));
    ss_kernel_handle_put(&pin);
    portCLEAR_INTERRUPT_MASK(irq);
}
bool ss_kernel_test_redirect_saved(unsigned slot)
{
    unsigned c = ssKernelCPUId();
    struct ssKernelTask *s = &ssKernelTasks[slot];
    struct ss_control_slot *record = &ssKernelControl.slot[slot];
    if (!s->detach_pending) return false;
    configASSERT(s->off_cpu && record->phase == 1 && record->transfer.old_owner == c);
    ss_kernel_test_request(s->ready.context, 3, 1u << c);
    struct ss_kernel_pin pin;
    configASSERT(ssKernelHandlePin(s->ready.context, &pin));
    (void)ssKernelPublishReference(&pin); /* The closed route broadcasts incoming hints. */
    ss_owner_drain(&ssKernelCPUs[c].run, ssKernelInspect, NULL);
    return true;
}
bool ss_kernel_test_route_returned(TaskHandle_t task)
{
    struct ss_kernel_pin pin;
    configASSERT(ssKernelHandlePin(task, &pin));
    uint64_t route = atomic_load_explicit(&ssKernelControl.slot[pin.slot].route_word, memory_order_acquire);
    bool returned = (route >> 8) >= 2 && (route & 0xff) == ssKernelCPUId();
    ss_kernel_handle_put(&pin);
    return returned;
}
void ss_kernel_test_dump_control(TaskHandle_t task)
{
    extern void platform_puts(const char *);
    extern void platform_hex(uint64_t);
    struct ss_kernel_pin pin;
    if (!ssKernelHandlePin(task, &pin)) return;
    unsigned slot = pin.slot;
    platform_puts("task slot="); platform_hex(slot);
    platform_puts(" owner="); platform_hex(atomic_load(&ssKernelTasks[slot].owner));
    platform_puts(" execution="); platform_hex(atomic_load(&ssKernelTasks[slot].execution));
    platform_puts(" suspension="); platform_hex(atomic_load(&ssKernelControl.slot[slot].suspension));
    platform_puts(" applied="); platform_hex(atomic_load(&ssKernelControl.slot[slot].applied));
    for (unsigned c = 0; c < configNUMBER_OF_CORES; ++c) {
        platform_puts(" pending/parked=");
        platform_hex((atomic_load(&ssKernelControl.pending[c].word[slot / 64]) >> (slot % 64)) & 1u);
        platform_hex((atomic_load(&ssKernelControl.parked[c].word[slot / 64]) >> (slot % 64)) & 1u);
    }
    platform_puts("\n");
    ss_kernel_handle_put(&pin);
}
unsigned ss_kernel_test_task_state(TaskHandle_t task)
{
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    struct ss_kernel_pin pin;
    configASSERT(ssKernelHandlePin(task, &pin));
    struct ssKernelTask *s = &ssKernelTasks[pin.slot];
    configASSERT(atomic_load_explicit(&s->owner, memory_order_acquire) == ssKernelCPUId());
    TCB_t *t = task;
    unsigned result = (atomic_load_explicit(&s->execution, memory_order_acquire) == SS_K_BLOCKED ? 1u : 0u) |
        (listLIST_ITEM_CONTAINER(&t->xEventListItem) ? 2u : 0u) |
        ((ssKernelCPUs[ssKernelCPUId()].object_repair[pin.slot / 64] >> (pin.slot % 64)) & 1u ? 4u : 0u) |
        (s->cleanup_control_deferred ? 8u : 0u) |
        ((atomic_load_explicit(&ssKernelControl.parked[ssKernelCPUId()].word[pin.slot / 64], memory_order_acquire) >> (pin.slot % 64)) & 1u ? 16u : 0u) |
        (s->off_cpu && atomic_load_explicit(&s->execution, memory_order_acquire) == SS_K_SUSPENDED &&
            (ss_control_suspension(&ssKernelControl, pin.slot) &
             (SS_CONTROL_SUSPENDED | SS_CONTROL_OFFCPU)) == SS_CONTROL_SUSPENDED ? 32u : 0u) |
        (listGET_LIST_ITEM_VALUE(&t->xEventListItem) == configMAX_PRIORITIES - s->ready.priority ? 64u : 0u) |
        (s->abort_generation ? 128u : 0u) |
        (s->ready.queued && atomic_load_explicit(&s->execution, memory_order_acquire) == SS_K_READY ? 256u : 0u);
    ss_kernel_handle_put(&pin);
    portCLEAR_INTERRUPT_MASK(irq);
    return result;
}
void ss_kernel_test_cleanup_shield(TaskHandle_t task, bool hold)
{
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    struct ss_kernel_pin pin;
    configASSERT(ssKernelHandlePin(task, &pin));
    struct ssKernelTask *s = &ssKernelTasks[pin.slot];
    if (hold) atomic_fetch_add_explicit(&s->cleanup_shield, 1, memory_order_relaxed);
    else ssKernelCleanupRelease(s);
    ss_kernel_handle_put(&pin);
    portCLEAR_INTERRUPT_MASK(irq);
}
void ss_kernel_test_gate_hold(TaskHandle_t task)
{
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    configASSERT(!ssKernelTestGatePin.descriptor &&
        ssKernelHandlePin(task, &ssKernelTestGatePin));
    struct ssKernelTask *s = &ssKernelTasks[ssKernelTestGatePin.slot];
    configASSERT(s->wait_kind == SS_K_NOTIFICATION && s->off_cpu);
    ss_notification_gate_begin(&s->notification[s->notify_index], &ssKernelBackend, &ssKernelTestGate);
    configASSERT(ss_notification_payload_state(ssKernelTestGate.payload) == SS_NOTIFY_WAITING);
    portCLEAR_INTERRUPT_MASK(irq);
}
bool ss_kernel_test_gate_complete(void)
{
    if (!ssKernelTestGatePin.descriptor) return false;
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    unsigned slot = ssKernelTestGatePin.slot, c = ssKernelCPUId();
    uint64_t bit = UINT64_C(1) << (slot % 64);
    if (!(atomic_load_explicit(&ssKernelControl.parked[c].word[slot / 64], memory_order_acquire) & bit)) {
        portCLEAR_INTERRUPT_MASK(irq); return false;
    }
    /* A real registered producer commits a received payload, completion
     * latch and owner hint before releasing this held gate. */
    ssKernelTestGate.payload = (ssKernelTestGate.payload & ~(SS_NOTIFICATION_STATE | SS_NOTIFICATION_VALUE)) |
        ((uint64_t)SS_NOTIFY_RECEIVED << 32) | SS_NOTIFICATION_COMPLETED | 1u;
    struct ss_kernel_pin pin = ssKernelTestGatePin;
    ssKernelTestGatePin = (struct ss_kernel_pin){0};
    (void)ssKernelPublishReference(&pin);
    ss_notification_gate_end(&ssKernelTestGate);
    /* Delay the released control's delivery until the real task enters its
     * next wait, a permitted ordering between separate release and IRQ CPUs. */
    ssKernelTestPausedSlot = slot;
    ss_control_park_on(&ssKernelControl, c, slot, &ssKernelTestPause);
    portCLEAR_INTERRUPT_MASK(irq);
    return true;
}
void ss_kernel_test_release_after_wait(unsigned slot)
{
    if (ssKernelTestPausedSlot != slot) return;
    ssKernelTestPausedSlot = SS_OWNER_SLOTS;
    ss_control_wake_on(&ssKernelControl, ssKernelCPUId(), slot, &ssKernelTestPause);
}
#endif
/* Idle pull (docs/designs/scheduler-partitioned.md, series D). Each owner publishes the CPUs
 * that its queued migratable tasks may move to. An owner serves the idle ones among them, and
 * an idle CPU that sees a victim with such a task asks for it with one coalesced bit and one
 * SGI. The owner moves the task through the acknowledged transfer; no CPU edits a foreign
 * queue. The scan is bounded to eight entries per priority. */
static uint64_t ssKernelPullTargets(struct ssKernelCPU *cpu, unsigned c)
{
    uint64_t targets = 0;
    uint32_t bitmap = cpu->run.ready_bitmap;
    while (bitmap) {
        const unsigned p = (unsigned)__builtin_ctz(bitmap);
        bitmap &= bitmap - 1;
        unsigned seen = 0;
        for (struct ss_owner_task *t = ss_owner_ready(&cpu->run, p)->head; t && seen < 8; t = t->next, ++seen)
            targets |= t->affinity;
    }
    return targets & ((UINT64_C(1) << configNUMBER_OF_CORES) - 1) & ~(UINT64_C(1) << c);
}
/* The first waiting task after `after` (the first one when `after` is NULL), in priority then queue order, that may run on `target`. */
static struct ss_owner_task *ssKernelPullCandidate(struct ssKernelCPU *cpu, unsigned target, const struct ss_owner_task *after)
{
    /* A task that would preempt the running one runs here at once; pull only waiting ones. */
    const unsigned running = cpu->run.current ? cpu->run.current->priority : 0;
    uint32_t bitmap = cpu->run.ready_bitmap & (running >= 31 ? ~UINT32_C(0) : ((UINT32_C(2) << running) - 1));
    while (bitmap) {
        const unsigned p = 31u - (unsigned)__builtin_clz(bitmap);
        bitmap &= ~(UINT32_C(1) << p);
        unsigned seen = 0;
        for (struct ss_owner_task *t = ss_owner_ready(&cpu->run, p)->head; t && seen < 8; t = t->next, ++seen) {
            if (after == t) after = NULL;
            else if (!after && ((t->affinity >> target) & 1u)) return t;
        }
    }
    return NULL;
}
/* Total moves started by idle pull, for the partitioned scheduler check. */
unsigned long ss_kernel_idle_pulls(void)
{
    unsigned long total = 0;
    for (unsigned c = 0; c < configNUMBER_OF_CORES; ++c)
        total += __atomic_load_n(&ssKernelCPUs[c].idle_pulls, __ATOMIC_RELAXED);
    return total;
}
static SS_WAKE_COLD void ssKernelPullServeSlow(unsigned c, struct ssKernelCPU *cpu)
{
    /* Only a core running a task can leave work waiting; a core entering idle selects at once. */
    /* A running task that is suspending, blocking or deleted leaves this core to the waiting one. */
    uint64_t targets = cpu->run.migratable_queued ? ssKernelPullTargets(cpu, c) : 0;
    const struct ss_owner_task *current = cpu->run.current;
    if (targets && !(current && !ssKernelTasks[current->slot].suspended && !ssKernelTasks[current->slot].dead &&
                     atomic_load_explicit(&ssKernelTasks[current->slot].execution, memory_order_acquire) == SS_K_RUNNING))
        targets = 0;
    if (cpu->pull_targets_local != (uint8_t)targets) {
        cpu->pull_targets_local = (uint8_t)targets;
        atomic_store_explicit(&cpu->pull_targets, targets, memory_order_release);
    }
    uint64_t requests = 0;
    if (atomic_load_explicit(&cpu->pull_requests, memory_order_relaxed))
        requests = atomic_exchange_explicit(&cpu->pull_requests, 0, memory_order_acq_rel);
    uint64_t serve = targets ? (requests | atomic_load_explicit(&ssKernelIdleMask, memory_order_acquire)) & targets : 0;
#if SS_PULL_MOVES_PER_PASS
    unsigned moved = 0;
#endif
    while (serve) {
        const unsigned target = (unsigned)__builtin_ctzll(serve);
        serve &= serve - 1;
        /* The publication refuses a task that already has a destination, from this pass or an earlier one
         * whose transfer has not started; the next waiter that can run on this core is offered instead. */
        struct ssKernelMutation move = { .command = SS_K_MOVE, .argument = target };
        for (struct ss_owner_task *candidate = ssKernelPullCandidate(cpu, target, NULL); candidate;
             candidate = ssKernelPullCandidate(cpu, target, candidate)) {
            struct ss_kernel_pin pin;
            if (!ssKernelHandlePin(candidate->context, &pin)) continue;
            move.slot = pin.slot;
            (void)ss_control_publish(&ssKernelControl, pin.slot, ssKernelMutate, &move);
            ss_kernel_handle_put(&pin);
            if (move.changed) break;
        }
        /* Publication requests the next maintenance entry. The queued task
         * remains owned here until that entry starts its acknowledged move. */
        if (move.changed) {
            __atomic_store_n(&cpu->idle_pulls, cpu->idle_pulls + 1, __ATOMIC_RELAXED);
#if SS_PULL_MOVES_PER_PASS
            /* Bound the transfer work of one pass; an idle core stays in the idle mask and the next pass serves it. */
            if (++moved >= SS_PULL_MOVES_PER_PASS) break;
#endif
        }
        if (cpu->run.ready_bitmap == 0) break;
    }
}
#ifdef SS_KERNEL_TEST_DEADLINES
/* checks/scheduler-precise-qemu.c: a CPU's deadline count and armed compare,
 * read by another CPU while that CPU is idle, and a move of a task to `cpu`
 * as an idle pull requests one. */
unsigned ss_kernel_test_deadlines(unsigned cpu)
{
    return __atomic_load_n(&ssKernelCPUs[cpu].deadlines.count, __ATOMIC_ACQUIRE);
}
uint64_t ss_kernel_test_timer_armed(unsigned cpu)
{
    return __atomic_load_n(&ssKernelCPUs[cpu].timer_armed, __ATOMIC_ACQUIRE);
}
bool ss_kernel_test_move(TaskHandle_t task, unsigned cpu)
{
    struct ss_kernel_pin pin;
    if (!ssKernelHandlePin(task, &pin)) return false;
    struct ssKernelMutation move = { .command = SS_K_MOVE, .argument = cpu, .slot = pin.slot };
    (void)ss_control_publish(&ssKernelControl, pin.slot, ssKernelMutate, &move);
    ss_kernel_handle_put(&pin);
    return move.changed;
}
#endif
static SS_WAKE_COLD void ssKernelPullIdleEnter(unsigned c, struct ssKernelCPU *cpu)
{
    const uint64_t bit = UINT64_C(1) << c;
    if (!cpu->idle_marked) {
        cpu->idle_marked = true;
        atomic_fetch_or_explicit(&ssKernelIdleMask, bit, memory_order_acq_rel);
    }
    if (cpu->direct_suspend) {
        cpu->idle_pull_deferred = true;
        return;
    }
    for (unsigned v = 0; v < configNUMBER_OF_CORES; ++v) {
        if (v == c || !(atomic_load_explicit(&ssKernelCPUs[v].pull_targets, memory_order_acquire) & bit)) continue;
        atomic_fetch_or_explicit(&ssKernelCPUs[v].pull_requests, bit, memory_order_acq_rel);
        ssKernelForce(v);
    }
}
static inline void ssKernelUnmask(bool from_isr, UBaseType_t irq)
{
    if (from_isr) portCLEAR_INTERRUPT_MASK_FROM_ISR(irq);
    else portCLEAR_INTERRUPT_MASK(irq);
}
static void ssKernelSuspendLocal(struct ssKernelCPU *cpu, struct ssKernelTask *s, unsigned flags)
{
    ssKernelCancel(s);
    s->suspended = (flags & SS_CONTROL_SUSPENDED) &&
        (!atomic_load_explicit(&s->cleanup_shield, memory_order_acquire) || (flags & SS_CONTROL_SELF));
    atomic_store_explicit(&s->execution, SS_K_SUSPENDED, memory_order_release);
    cpu->direct_suspend = cpu->reschedule = true;
}
/* The executing task already owns its TCB lifetime until its frame is saved.
 * Borrow that reference before raising the API mask. Logical publication uses
 * one atomic state/fence word and cannot block behind an interrupted FIFO. */
static bool ssKernelSuspendCurrent(TCB_t *current)
{
    unsigned slot = current->uxOwnerSlot;
    struct ssKernelTask *s = &ssKernelTasks[slot];
    SS_LTRACE_CMD_DECL(trace, SS_K_SUSPEND, slot, 1u | 4u | 16u | 64u);
    SS_LTRACE_CMD_STAMP(trace, 1);
    /* An exception exit may complete this suspension from here until the
     * mask below; the open record lets that exit's selection record it. */
    SS_LTRACE_SELF_SUSPEND_OPEN(ssKernelCPUId(), trace);
    bool changed = ss_control_suspend_current(&ssKernelControl, slot, ssKernelCPUId());
    SS_LTRACE_CMD_STAMP(trace, 2);
#if defined(SS_KERNEL_TEST_ADMIN_ENTER) || defined(SS_SCHED_TRACE_TEST_EXIT_SUSPEND)
    if (ss_kernel_test_self_suspend_published) ss_kernel_test_self_suspend_published();
#endif
    for (;;) {
        SS_LTRACE_MASK_NOW(mask_begin);
        UBaseType_t irq = portSET_INTERRUPT_MASK();
        unsigned c = ssKernelCPUId();
        struct ssKernelCPU *cpu = &ssKernelCPUs[c];
        configASSERT(cpu->run.current == &s->ready && !s->off_cpu);
        if (cpu->preempt || ssKernelHolds(cpu) || irq <= portMAX_API_PRIORITY_MASK) {
            unsigned gate = atomic_load_explicit(&ssKernelControl.gate_phase, memory_order_acquire);
            configASSERT(gate != SS_GATE_HELD && (gate != SS_GATE_ACQUIRING ||
                !(atomic_load_explicit(&ssKernelControl.gate_ack, memory_order_acquire) & (UINT64_C(1) << c))));
            unsigned flags = ss_control_suspension(&ssKernelControl, slot);
            ssKernelSuspendLocal(cpu, s, flags);
            ssKernelForce(c);
            SS_LTRACE_SELF_SUSPEND_END(c, trace, mask_begin, 8u);
            portCLEAR_INTERRUPT_MASK(irq);
            return changed;
        }
        unsigned phase = atomic_load_explicit(&ssKernelControl.gate_phase, memory_order_acquire);
        if (phase == SS_GATE_ACQUIRING || phase == SS_GATE_HELD) {
            (void)ss_control_checkpoint(&ssKernelControl, c);
            portCLEAR_INTERRUPT_MASK(irq);
            ss_owner_wait(NULL);
            continue;
        }
        unsigned suspension = ss_control_suspension(&ssKernelControl, slot);
        if (!(suspension & (SS_CONTROL_SELF | SS_CONTROL_SELF_FRAME))) {
            /* An interrupt may have fulfilled this suspend and its later
             * resume before the caller reaches its local transition. */
            SS_LTRACE_SELF_SUSPEND_END(c, trace, mask_begin, 0u);
            portCLEAR_INTERRUPT_MASK(irq);
            return changed;
        }
        SS_LTRACE_DIRECT_SUSPEND_BEGIN(c, trace, mask_begin);
#ifdef SS_KERNEL_TEST_ADMIN_ENTER
        if (ss_kernel_test_before_self_suspend) {
            const uint64_t bit = UINT64_C(1) << (slot % 64);
            const uint64_t before = cpu->object_repair[slot / 64];
            ss_kernel_test_before_self_suspend(&cpu->object_repair[slot / 64], bit);
            if (!(before & bit) && (cpu->object_repair[slot / 64] & bit))
                ++cpu->object_repair_count;
        }
#endif
        ssKernelSuspendLocal(cpu, s, suspension);
        SS_LTRACE_DIRECT_SUSPEND_MARK(c);
#ifdef SS_KERNEL_TEST_ADMIN_ENTER
        if (ss_kernel_test_self_suspend)
            ss_kernel_test_self_suspend(0,
                (cpu->object_repair[slot / 64] & (UINT64_C(1) << (slot % 64))) != 0,
                true, s->off_cpu, !(ss_control_suspension(&ssKernelControl, slot) & SS_CONTROL_OFFCPU));
        if (ss_kernel_test_direct_suspend_mark) ss_kernel_test_direct_suspend_mark(c);
#endif
        /* The saved-frame selector restores the replacement task's mask. Do
         * not open this span for a general owner pass before that selection. */
        portYIELD();
        configASSERT(atomic_load_explicit(&s->execution, memory_order_acquire) == SS_K_RUNNING);
        return changed;
    }
}
static bool ssKernelCommand(TaskHandle_t handle, enum ssKernelCommand command,
                             uint64_t argument, bool from_isr)
{
    TCB_t *current = ssKernelSelf();
    if (!handle) handle = current;
    if (xSchedulerRunning && handle == current && command == SS_K_SUSPEND && !from_isr)
        return ssKernelSuspendCurrent(current);
    UBaseType_t irq = from_isr ? portSET_INTERRUPT_MASK_FROM_ISR() : ssKernelTaskMask();
    SS_LTRACE_CMD_DECL(trace_command, command, UINT64_MAX,
        (handle == current ? 1u : 0u) | (from_isr ? 2u : 0u) | (xSchedulerRunning ? 4u : 0u));
    struct ss_kernel_pin pin;
    if (!ssKernelHandlePin(handle, &pin)) {
        SS_LTRACE_CMD_FLAG(trace_command, 32u);
        SS_LTRACE_CMD_STAMP(trace_command, 1);
        SS_LTRACE_CMD_FINISH(trace_command);
        ssKernelUnmask(from_isr, irq);
        return false;
    }
    SS_LTRACE_CMD_STAMP(trace_command, 1);
    SS_LTRACE_CMD_SLOT(trace_command, pin.slot);
    bool resume_cleanup_self = command == SS_K_RESUME &&
        atomic_load_explicit(&ssKernelTasks[pin.slot].cleanup_shield, memory_order_acquire) &&
        (ss_control_suspension(&ssKernelControl, pin.slot) & SS_CONTROL_SELF);
    if (command == SS_K_RESUME && (from_isr || resume_cleanup_self)) {
        bool resumed = ss_control_resume_isr(&ssKernelControl, pin.slot);
        struct ssKernelTask *s = &ssKernelTasks[pin.slot];
        unsigned c = ssKernelCPUId();
        struct ssKernelCPU *cpu = &ssKernelCPUs[c];
        if (resumed && atomic_load_explicit(&s->owner, memory_order_acquire) == c &&
            atomic_load_explicit(&s->effective, memory_order_acquire) > cpu->run.current->priority)
            cpu->reschedule = true;
        SS_LTRACE_CMD_STAMP(trace_command, 2);
        ss_kernel_handle_put(&pin);
        SS_LTRACE_CMD_FINISH(trace_command);
        ssKernelUnmask(from_isr, irq);
        return resumed;
    }
    struct ssKernelMutation mutation = { .command = command, .argument = argument, .slot = pin.slot };
    uint64_t sequence = ss_control_publish(&ssKernelControl, pin.slot, ssKernelMutate, &mutation);
    SS_LTRACE_CMD_STAMP(trace_command, 2);
    bool changed = mutation.changed;
    if (!xSchedulerRunning) {
        /* Boot has no running owner on another CPU and no task stack to save.
         * The boot CPU initializes every owner's queue until startup. Remove
         * changed tasks until owner maintenance applies their controls and
         * makes them ready; a bounded drain can leave other controls pending. */
        struct ssKernelTask *task = &ssKernelTasks[pin.slot];
        unsigned owner = atomic_load_explicit(&task->owner, memory_order_relaxed);
        configASSERT(task->off_cpu);
        if (changed && task->ready.queued)
            configASSERT(ss_owner_remove(&ssKernelCPUs[owner].run, &task->ready));
        ss_kernel_handle_put(&pin);
        SS_LTRACE_CMD_FINISH(trace_command);
        ssKernelUnmask(from_isr, irq);
        return changed;
    }
    bool self = handle == current;
    unsigned slot = pin.slot;
    struct ssKernelCPU *cpu = &ssKernelCPUs[ssKernelCPUId()];
    if (ssKernelHolds(cpu) || cpu->preempt) {
        SS_LTRACE_CMD_FLAG(trace_command, 8u);
        /* Logical desired state is committed now. Owner consumption and task
         * acknowledgments wait until the caller releases compatibility I. */
        if (cpu->command_reference[slot].descriptor) ss_kernel_handle_put(&pin);
        else cpu->command_reference[slot] = pin;
        cpu->command_pending[slot / 64] |= UINT64_C(1) << (slot % 64);
        cpu->command_sequence[slot] = sequence;
        cpu->command_no_wait[slot] = from_isr || self;
        cpu->command_delete[slot] |= command == SS_K_DELETE;
        if (self && changed) cpu->reschedule = true;
        SS_LTRACE_CMD_FINISH(trace_command);
        ssKernelUnmask(from_isr, irq);
        return changed;
    }
    if (command == SS_K_DELETE && self) {
        struct ssKernelTask *s = &ssKernelTasks[slot];
        unsigned gate = atomic_load_explicit(&ssKernelControl.gate_phase, memory_order_acquire);
        /* A destructor must return to release its own cleanup shield. */
        configASSERT(!atomic_load_explicit(&s->cleanup_shield, memory_order_acquire));
        configASSERT(gate != SS_GATE_HELD &&
            (gate != SS_GATE_ACQUIRING || !(atomic_load_explicit(&ssKernelControl.gate_ack, memory_order_acquire) &
                                           (UINT64_C(1) << ssKernelCPUId()))));
        ssKernelCancel(s);
        atomic_store_explicit(&s->execution, SS_K_DEAD, memory_order_release);
        cpu->reschedule = true;
#ifdef SS_KERNEL_TEST_ADMIN_ENTER
        if (ss_kernel_test_self_delete_mark) ss_kernel_test_self_delete_mark(ssKernelCPUId());
#endif
        ss_kernel_handle_put(&pin);
        SS_LTRACE_CMD_FINISH(trace_command);
        ssKernelUnmask(from_isr, irq);
        portYIELD();
        configASSERT(false); /* Deleted tasks cannot regain execution. */
        return changed;
    }
    if (atomic_load_explicit(&ssKernelTasks[slot].owner, memory_order_acquire) == ssKernelCPUId()) {
        SS_LTRACE_CMD_FLAG(trace_command, 16u);
        SS_LTRACE_CMD_STAMP(trace_command, 3);
        SS_LTRACE_CMD_STAMP(trace_command, 4);
        ssKernelSliceRefresh(ssKernelCPUId(), false, true);
        SS_LTRACE_CMD_STAMP(trace_command, 5);
    }
    uint64_t incarnation = pin.incarnation;
    /* The caller's stack can disappear at the first unmask. Retain only a
     * permanent slot/incarnation cookie across acknowledgment waits; cleanup
     * completion also satisfies a command whose target has since retired. */
    ss_kernel_handle_put(&pin);
    SS_LTRACE_CMD_FINISH(trace_command);
    ssKernelUnmask(from_isr, irq);
    if (!from_isr && changed) {
        if (self && command == SS_K_AFFINITY) portYIELD();
        /* Permanent cookies remain valid after target retirement and reuse. */
        ssKernelWait(slot, sequence, incarnation);
    }
    if (!from_isr && changed && command == SS_K_DELETE)
        ssKernelWaitCleanup(slot, incarnation);
    if (!from_isr && ssKernelCPUs[ssKernelCPUId()].reschedule && ssKernelCanPreempt()) portYIELD();
    return changed;
}
/* A record is complete when the target adopted its sequence, or, for a deletion, when the target's incarnation was
 * cleaned up; cleanup completes every command of that incarnation. */
static bool ssKernelObligationDone(unsigned slot, uint64_t sequence, uint64_t incarnation, bool deletion)
{
    return atomic_load_explicit(&ssKernelCleanupCompleted[slot], memory_order_acquire) >= incarnation ||
           (!deletion && ss_control_applied(&ssKernelControl, slot, sequence));
}
/* Record a waited command of the section that ends with exit `generation`. An outstanding record of the same
 * incarnation takes the later sequence, which completes the earlier one too; any other record is replaced, first
 * written before its fields so that a reader sees the change. */
static void ssKernelObligationRecord(struct ssKernelObligations *o, unsigned slot, uint64_t generation,
                                     uint64_t sequence, uint64_t incarnation, bool deletion)
{
    const unsigned w = slot / 64;
    const uint64_t bit = UINT64_C(1) << (slot % 64);
    if ((atomic_load_explicit(&o->pending[w], memory_order_relaxed) & bit) &&
        atomic_load_explicit(&o->incarnation[slot], memory_order_relaxed) == incarnation &&
        !ssKernelObligationDone(slot, atomic_load_explicit(&o->sequence[slot], memory_order_relaxed), incarnation,
                                (atomic_load_explicit(&o->deletion[w], memory_order_relaxed) & bit) != 0)) {
        if (sequence > atomic_load_explicit(&o->sequence[slot], memory_order_relaxed))
            atomic_store_explicit(&o->sequence[slot], sequence, memory_order_relaxed);
        if (deletion) atomic_fetch_or_explicit(&o->deletion[w], bit, memory_order_relaxed);
        return;
    }
    atomic_store_explicit(&o->first[slot], generation, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&o->sequence[slot], sequence, memory_order_relaxed);
    atomic_store_explicit(&o->incarnation[slot], incarnation, memory_order_relaxed);
    if (deletion) atomic_fetch_or_explicit(&o->deletion[w], bit, memory_order_relaxed);
    else atomic_fetch_and_explicit(&o->deletion[w], ~bit, memory_order_relaxed);
    atomic_fetch_or_explicit(&o->pending[w], bit, memory_order_release);
}
/* Leave the section's commands: release their pins, and record the waited ones on this CPU. Returns the section's
 * exit generation, or 0 when it left nothing to wait for. Complete records are dropped here, so a CPU's records
 * hold only commands that some exit may still wait for. */
static uint64_t ssKernelCommandsDetach(void)
{
    const unsigned c = ssKernelCPUId();
    struct ssKernelCPU *cpu = &ssKernelCPUs[c];
    if (cpu->control_draining || cpu->preempt || ssKernelHolds(cpu)) return 0;
    if (!ssKernelSelf()) return 0;
    struct ssKernelObligations *o = &ssKernelObligations[c];
    const uint64_t generation = o->generation + 1;
    bool left = false;
    const unsigned words = SS_OWNER_WORDS;
    for (unsigned w = 0; w < words; ++w) {
        uint64_t bits = cpu->command_pending[w];
        while (bits) {
            unsigned b = (unsigned)__builtin_ctzll(bits), slot = w * 64 + b;
            uint64_t bit = UINT64_C(1) << b;
            bits &= bits - 1;
            struct ss_kernel_pin pin = cpu->command_reference[slot];
            if (!cpu->command_no_wait[slot]) {
                ssKernelObligationRecord(o, slot, generation, cpu->command_sequence[slot], pin.incarnation,
                                         cpu->command_delete[slot]);
                left = true;
            }
            cpu->command_pending[w] &= ~bit;
            cpu->command_reference[slot] = (struct ss_kernel_pin){0};
            cpu->command_delete[slot] = false;
            ss_kernel_handle_put(&pin);
        }
    }
    if (!left) return 0;
    for (unsigned w = 0; w < words; ++w) {
        uint64_t bits = atomic_load_explicit(&o->pending[w], memory_order_relaxed);
        while (bits) {
            unsigned b = (unsigned)__builtin_ctzll(bits), slot = w * 64 + b;
            uint64_t bit = UINT64_C(1) << b;
            bits &= bits - 1;
            if (ssKernelObligationDone(slot, atomic_load_explicit(&o->sequence[slot], memory_order_relaxed),
                                       atomic_load_explicit(&o->incarnation[slot], memory_order_relaxed),
                                       (atomic_load_explicit(&o->deletion[w], memory_order_relaxed) & bit) != 0))
                atomic_fetch_and_explicit(&o->pending[w], ~bit, memory_order_relaxed);
        }
    }
    o->generation = generation;
    return generation;
}
/* An IRQ flush releases ISR and self records only: it cannot consume task obligations or wait for a task's resources
 * to be destroyed, so it is a function of its own, and an interrupt handler reaches no destructor through it. */
static void ssKernelCommandsRelease(void)
{
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    struct ssKernelCPU *cpu = &ssKernelCPUs[ssKernelCPUId()];
    if (!(cpu->control_draining || cpu->preempt || ssKernelHolds(cpu))) {
        /* Most flushes have no pending obligation; visit set bits only. */
        for (unsigned w = 0; w < SS_OWNER_WORDS; ++w) {
            uint64_t bits = cpu->command_pending[w];
            while (bits) {
                unsigned b = (unsigned)__builtin_ctzll(bits), slot = w * 64 + b;
                uint64_t bit = UINT64_C(1) << b;
                bits &= bits - 1;
                if (!cpu->command_no_wait[slot]) continue;
                struct ss_kernel_pin pin = cpu->command_reference[slot];
                cpu->command_pending[w] &= ~bit;
                cpu->command_reference[slot] = (struct ss_kernel_pin){0};
                cpu->command_delete[slot] = false;
                ss_kernel_handle_put(&pin);
            }
        }
    }
    portCLEAR_INTERRUPT_MASK(irq);
}
/* Wait, with no mask or lock held, for the records of CPU c that section exit `exit` must see adopted (struct
 * ssKernelObligations). A record read while a later exit replaced it is skipped: a record is replaced only when
 * complete, and the replacing exit is later than this one. */
static void ssKernelCommandsFinish(unsigned c, uint64_t exit)
{
    if (!exit) return;
    struct ssKernelObligations *o = &ssKernelObligations[c];
    const unsigned words = SS_OWNER_WORDS;
    for (unsigned w = 0; w < words; ++w) {
        uint64_t bits = atomic_load_explicit(&o->pending[w], memory_order_acquire);
        while (bits) {
            unsigned b = (unsigned)__builtin_ctzll(bits), slot = w * 64 + b;
            uint64_t bit = UINT64_C(1) << b;
            bits &= bits - 1;
            const uint64_t first = atomic_load_explicit(&o->first[slot], memory_order_acquire);
            if (first > exit) continue;
            const uint64_t sequence = atomic_load_explicit(&o->sequence[slot], memory_order_relaxed);
            const uint64_t incarnation = atomic_load_explicit(&o->incarnation[slot], memory_order_relaxed);
            const bool deletion = (atomic_load_explicit(&o->deletion[w], memory_order_relaxed) & bit) != 0;
            atomic_thread_fence(memory_order_acquire);
            if (atomic_load_explicit(&o->first[slot], memory_order_relaxed) != first) continue;
            ssKernelWait(slot, sequence, incarnation);
            if (deletion) ssKernelWaitCleanup(slot, incarnation);
        }
    }
}
static unsigned ssKernelPriority(TaskHandle_t handle, bool base)
{
    if (!handle) handle = ssKernelSelf();
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    struct ss_kernel_pin pin;
    if (!ssKernelHandlePin(handle, &pin)) { portCLEAR_INTERRUPT_MASK(irq); return 0; }
    struct ssKernelTask *s = &ssKernelTasks[pin.slot];
    unsigned priority = atomic_load_explicit(base ? &s->base : &s->effective, memory_order_acquire);
    if (!xSchedulerRunning) {
        struct ss_control_state desired;
        ss_control_snapshot(&ssKernelControl, pin.slot, &desired);
        priority = base ? desired.priority : desired.effective_priority;
    }
    ss_kernel_handle_put(&pin);
    portCLEAR_INTERRUPT_MASK(irq);
    return priority;
}
static bool ssKernelPin(TaskHandle_t handle, struct ss_kernel_pin *pin)
{
    if (!handle) handle = ssKernelSelf();
    return ssKernelHandlePin(handle, pin);
}
static unsigned ssKernelLogicalExecution(struct ssKernelTask *s)
{
    if (!xSchedulerRunning) {
        struct ss_control_state desired;
        ss_control_snapshot(&ssKernelControl, s->ready.slot, &desired);
        return desired.dead ? SS_K_DEAD : desired.suspended ? SS_K_SUSPENDED : SS_K_READY;
    }
    unsigned state = atomic_load_explicit(&s->execution, memory_order_acquire);
    return state == SS_K_TRANSFERRING ? atomic_load_explicit(&s->transfer_execution, memory_order_acquire) : state;
}
static eTaskState ssKernelState(TaskHandle_t handle)
{
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    struct ss_kernel_pin pin;
    if (!ssKernelHandlePin(handle, &pin)) { portCLEAR_INTERRUPT_MASK(irq); return eDeleted; }
    unsigned state = ssKernelLogicalExecution(&ssKernelTasks[pin.slot]);
    /* A suspend, resume or delete the owner has not applied yet is already the task's state,
     * as in upstream FreeRTOS, where the call completes the change. */
    struct ss_control_state desired;
    ss_control_snapshot(&ssKernelControl, pin.slot, &desired);
    if (desired.dead) state = SS_K_DEAD;
    else if (desired.suspended) state = SS_K_SUSPENDED;
    else if (state == SS_K_SUSPENDED) state = SS_K_READY;
    static const eTaskState states[] = { eReady, eRunning, eBlocked, eSuspended, eDeleted };
    ss_kernel_handle_put(&pin);
    portCLEAR_INTERRUPT_MASK(irq);
    return states[state];
}

#ifdef SUNSTONE_OS_SPACE_H
/* A stop's application step (apps/os/application.c application_quiesce_step): every application task, a tagged one
 * (include/os_space.h), is suspended wherever it stands, by the request vTaskSuspend makes, whether it runs, waits in an
 * OS call or is ready. A task that holds an OS mutex, or an OS lock it counted with os_space_lock_count (the GPU queue's
 * transport lock), is inside OS code that other OS tasks wait for (a shared
 * register lock, the IOMMU, the C library's heap): it is left to run, or resumed if the suspension caught it there, and
 * suspended on a later call once it has released them, so the stop never parks an OS lock. Returns how many tasks are
 * not yet stopped (off their cores and out of their waits), so the caller asks again until none is left; a task created
 * meanwhile is found on the next call. The caller is an OS task. */
void os_space_lock_count(int change)
{
    /* Only the task itself writes its count. */
    (void)atomic_fetch_add_explicit(&ssKernelCurrent()->os_locks, (unsigned)change, memory_order_acq_rel);
}
unsigned char os_space_application_creates(void)
{
    if (!xSchedulerRunning) return os_space_app_init_active;
    const struct ssKernelTask *s = ssKernelCurrent();
    return ((const TCB_t *)s->ready.context)->pxTaskTag && !atomic_load_explicit(&s->os_locks, memory_order_relaxed);
}
unsigned os_space_stop_application(void)
{
    unsigned pending = 0;
    for (unsigned b = 0; b < SS_OWNER_SLOTS; ++b) {
        uintptr_t handle = atomic_load_explicit(&ssKernelRegistry.descriptor[b].key, memory_order_acquire);
        if (!handle || handle == UINTPTR_MAX) continue;
        UBaseType_t irq = portSET_INTERRUPT_MASK();
        struct ss_kernel_pin pin;
        if (ssKernelHandlePin((TaskHandle_t)handle, &pin)) {
            struct ssKernelTask *s = &ssKernelTasks[pin.slot];
            unsigned flags = ss_control_suspension(&ssKernelControl, pin.slot);
            unsigned state = atomic_load_explicit(&s->execution, memory_order_acquire);
            bool stopped = (flags & (SS_CONTROL_SUSPENDED | SS_CONTROL_OFFCPU)) == SS_CONTROL_SUSPENDED &&
                state == SS_K_SUSPENDED;
            unsigned mutexes = atomic_load_explicit(&s->mutexes, memory_order_acquire) +
                atomic_load_explicit(&s->os_locks, memory_order_acquire);
            if (((TCB_t *)handle)->pxTaskTag && state != SS_K_DEAD && (!stopped || mutexes)) {
                ++pending;
                /* Keep this incarnation pinned through publication. As in
                 * ssKernelCommand, resume must reach a self-suspended destructor
                 * even while a deletion is deferred. */
                if (stopped) (void)ss_control_resume_isr(&ssKernelControl, pin.slot);
                else if (!mutexes && !(flags & SS_CONTROL_SUSPENDED)) {
                    /* A stalled owner can hold the FIFO or owe a saved frame.
                     * Neither can delay the supervisor's next deadline check. */
                    struct ssKernelMutation request = { .command = SS_K_SUSPEND, .slot = pin.slot };
                    (void)ss_control_try_publish(&ssKernelControl, pin.slot, ssKernelMutate, &request);
                }
            }
            ss_kernel_handle_put(&pin);
        }
        portCLEAR_INTERRUPT_MASK(irq);
    }
    return pending;
}
#endif

static void ssKernelGateIdentity(unsigned c, uintptr_t *holder, uint64_t *incarnation)
{
    *holder = (uintptr_t)portCURRENT_TCB(c);
    *incarnation = xSchedulerRunning ? atomic_load_explicit(
        &ssKernelRegistry.descriptor[ssKernelCurrent()->ready.slot].incarnation, memory_order_acquire) : 0;
}
static void ssKernelSuspendAll(void)
{
    ssKernelInitialize();
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    unsigned c = ssKernelCPUId();
    ++ssKernelCPUs[c].preempt;
    uintptr_t holder;
    uint64_t incarnation;
    ssKernelGateIdentity(c, &holder, &incarnation);
    portCLEAR_INTERRUPT_MASK(irq);
    ss_control_suspend_all(&ssKernelControl, c, holder, incarnation, xSchedulerRunning != pdFALSE);
}
static BaseType_t ssKernelResumeAll(void)
{
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    unsigned c = ssKernelCPUId();
    uintptr_t holder;
    uint64_t incarnation;
    ssKernelGateIdentity(c, &holder, &incarnation);
    bool yield = ss_control_resume_all(&ssKernelControl, c, holder, incarnation,
                                      xSchedulerRunning != pdFALSE);
    configASSERT(ssKernelCPUs[c].preempt);
    --ssKernelCPUs[c].preempt;
    yield |= ssKernelCPUs[c].reschedule;
    yield &= xSchedulerRunning && ssKernelCPUs[c].preempt == 0;
    return ssKernelLockExitTail(c, &ssKernelCPUs[c], irq, yield);
}
static uint32_t ssKernelNotifyClear(TaskHandle_t handle, UBaseType_t index,
                                    uint32_t bits, bool clear_state)
{
    configASSERT(index < configTASK_NOTIFICATION_ARRAY_ENTRIES);
    if (!handle) handle = ssKernelSelf();
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    struct ss_kernel_pin pin;
    if (!ssKernelHandlePin(handle, &pin)) {
        portCLEAR_INTERRUPT_MASK(irq);
        return 0;
    }
    struct ss_notification_result result = ss_notification_apply(
        &ssKernelTasks[pin.slot].notification[index],
        clear_state ? SS_NOTIFY_CLEAR_STATE : SS_NOTIFY_CLEAR_BITS, bits, NULL);
    ss_kernel_handle_put(&pin);
    portCLEAR_INTERRUPT_MASK(irq);
    return clear_state ? result.previous_state == SS_NOTIFY_RECEIVED : result.previous;
}

static BaseType_t ssKernelInherit(TaskHandle_t holder)
{
    if (!holder) return pdFALSE;
    UBaseType_t irq = ssDonationEnter();
    struct ss_kernel_pin pin;
    if (!ssKernelPin(holder, &pin)) {
        ssDonationLeave(irq);
        return pdFALSE;
    }
    struct ssKernelTask *s = &ssKernelTasks[pin.slot];
    unsigned priority = atomic_load_explicit(&ssKernelCurrent()->effective, memory_order_acquire);
    unsigned base = atomic_load_explicit(&s->base, memory_order_acquire);
    unsigned donation = atomic_load_explicit(&s->donation, memory_order_relaxed);
    if (priority > donation && priority > base) {
        atomic_store_explicit(&s->donation, priority, memory_order_release);
        ssKernelDefer(pin, true);
    } else ss_kernel_handle_put(&pin);
    ssDonationLeave(irq);
    return base < priority ? pdTRUE : pdFALSE;
}
static BaseType_t ssKernelDisinherit(TaskHandle_t holder, bool timeout, unsigned waiting)
{
    if (!holder) return pdFALSE;
    UBaseType_t irq = ssDonationEnter();
    struct ss_kernel_pin pin;
    if (!ssKernelPin(holder, &pin)) {
        ssDonationLeave(irq);
        return pdFALSE;
    }
    struct ssKernelTask *s = &ssKernelTasks[pin.slot];
    unsigned count = atomic_load_explicit(&s->mutexes, memory_order_relaxed);
    configASSERT(count);
    if (!timeout) {
        configASSERT(holder == ssKernelSelf());
        atomic_store_explicit(&s->mutexes, --count, memory_order_release);
    }
    bool change = (!timeout && !count) || (timeout && count == 1);
    unsigned donation = atomic_load_explicit(&s->donation, memory_order_relaxed);
    unsigned target = timeout ? waiting : 0;
    bool lowered = change && donation > target &&
        donation > atomic_load_explicit(&s->base, memory_order_acquire);
    if (change && donation != target) {
        atomic_store_explicit(&s->donation, target, memory_order_release);
        ssKernelDefer(pin, true);
    } else ss_kernel_handle_put(&pin);
    ssDonationLeave(irq);
    return lowered ? pdTRUE : pdFALSE;
}
static TaskHandle_t ssKernelMutexTaken(void)
{
    struct ssKernelTask *s = ssKernelCurrent();
    unsigned count = atomic_fetch_add_explicit(&s->mutexes, 1, memory_order_relaxed);
    configASSERT(count != UINT32_MAX);
    return s->ready.context;
}
/* Lending: a task that hands a request to a server task and waits for it lends the server its priority, so that a task
 * between the two cannot delay the wait without bound (docs/designs/scheduler-realtime.md, "Priorities"). The server runs
 * at the highest priority among its lenders, its base and its mutex donation, whichever is highest; lenders are counted
 * by level, so the server falls to the next lender's level when the highest one ends. Lending is the caller's: it begins
 * with ss_kernel_lend before the request is handed over and ends with ss_kernel_lend_end once the caller stops waiting,
 * whether the request completed or the caller gave up, and when the caller is deleted. A task lends to one server at a
 * time, the priority it has when it begins; a server that lends onward lends what it has then. */
static void ssKernelLendRelease(struct ssKernelTask *t)
{
    TaskHandle_t server = t->lend_to;
    if (!server) return;
    t->lend_to = NULL;
    struct ss_kernel_pin pin;
    if (!ssKernelHandlePin(server, &pin)) return;
    if (pin.incarnation != t->lend_incarnation) {
        ss_kernel_handle_put(&pin);   /* the server was deleted; its slot's counts went with it */
        return;
    }
    struct ssKernelTask *s = &ssKernelTasks[pin.slot];
    unsigned level = t->lend_level, top = atomic_load_explicit(&s->lent, memory_order_relaxed);
    configASSERT(s->lenders[level]);
    if (!--s->lenders[level] && level == top) {
        while (top && !s->lenders[top]) --top;
        atomic_store_explicit(&s->lent, top, memory_order_release);
        ssKernelDefer(pin, true);
    } else ss_kernel_handle_put(&pin);
}
void ss_kernel_lend(TaskHandle_t server)
{
    UBaseType_t irq = ssDonationEnter();
    struct ssKernelTask *self = ssKernelCurrent();
    configASSERT(!self->lend_to);
    struct ss_kernel_pin pin;
    if (server && server != self->ready.context && ssKernelHandlePin(server, &pin)) {
        struct ssKernelTask *s = &ssKernelTasks[pin.slot];
        unsigned level = atomic_load_explicit(&self->effective, memory_order_acquire);
        self->lend_to = server;
        self->lend_incarnation = pin.incarnation;
        self->lend_level = level;
        configASSERT(s->lenders[level] != UINT16_MAX);
        ++s->lenders[level];
        if (level > atomic_load_explicit(&s->lent, memory_order_relaxed)) {
            atomic_store_explicit(&s->lent, level, memory_order_release);
            ssKernelDefer(pin, true);
        } else ss_kernel_handle_put(&pin);
    }
    ssDonationLeave(irq);
}
void ss_kernel_lend_end(void)
{
    UBaseType_t irq = ssDonationEnter();
    ssKernelLendRelease(ssKernelCurrent());
    ssDonationLeave(irq);
}

#if ( configUSE_TRACE_FACILITY == 1 )
#if ( configGENERATE_RUN_TIME_STATS == 1 )
static configRUN_TIME_COUNTER_TYPE ssKernelRuntime(TaskHandle_t);
#endif
static void ssKernelInfo(TaskHandle_t handle, TaskStatus_t *status, bool stack)
{
    configASSERT(status);
    ssKernelSuspendAll();
    struct ss_kernel_pin pin;
    if (!ssKernelPin(handle, &pin)) {
        *status = (TaskStatus_t){ .eCurrentState = eDeleted };
        (void)ssKernelResumeAll();
        return;
    }
    TCB_t *t = pin.descriptor->task;
    struct ssKernelTask *s = &ssKernelTasks[pin.slot];
    struct ss_control_state desired;
    bool boot = !xSchedulerRunning;
    if (boot) ss_control_snapshot(&ssKernelControl, pin.slot, &desired);
    UBaseType_t irq = ssKernelObjectEnterFromISROn(t);
    *status = (TaskStatus_t){0};
    status->xHandle = t;
    status->pcTaskName = t->pcTaskName;
    status->uxCurrentPriority = boot ? desired.effective_priority :
        atomic_load_explicit(&s->effective, memory_order_acquire);
    status->pxStackBase = t->pxStack;
#if ( ( portSTACK_GROWTH > 0 ) || ( configRECORD_STACK_HIGH_ADDRESS == 1 ) )
    status->pxTopOfStack = (StackType_t *)t->pxTopOfStack;
    status->pxEndOfStack = t->pxEndOfStack;
#endif
    status->xTaskNumber = t->uxTCBNumber;
    status->uxCoreAffinityMask = boot ? (UBaseType_t)desired.affinity : t->uxCoreAffinityMask;
#if ( configUSE_MUTEXES == 1 )
    status->uxBasePriority = boot ? desired.priority :
        atomic_load_explicit(&s->base, memory_order_acquire);
#endif
#if ( configGENERATE_RUN_TIME_STATS == 1 )
    status->ulRunTimeCounter = ssKernelRuntime(t);
#endif
    static const eTaskState states[] = { eReady, eRunning, eBlocked, eSuspended, eDeleted };
    status->eCurrentState = states[ssKernelLogicalExecution(s)];
    ssKernelObjectLeaveFromISR(irq);
    if (stack) {
#if ( portSTACK_GROWTH > 0 )
        status->usStackHighWaterMark = prvTaskCheckFreeStackSpace((uint8_t *)t->pxEndOfStack);
#else
        status->usStackHighWaterMark = prvTaskCheckFreeStackSpace((uint8_t *)t->pxStack);
#endif
    }
    ss_kernel_handle_put(&pin);
    (void)ssKernelResumeAll();
}
static UBaseType_t ssKernelForEach(TaskStatusCallbackFunction_t callback, void *context)
{
    UBaseType_t count = 0;
    /* Caller holds the global compatibility gate. Registry descriptors are
     * permanent; each callback also has a task lifetime pin. */
    for (unsigned b = 0; b < SS_OWNER_SLOTS; ++b) {
        uintptr_t handle = atomic_load_explicit(&ssKernelRegistry.descriptor[b].key, memory_order_acquire);
        if (!handle || handle == UINTPTR_MAX) continue;
        struct ss_kernel_pin pin;
        if (!ssKernelPin((TaskHandle_t)handle, &pin)) continue;
        unsigned execution = ssKernelLogicalExecution(&ssKernelTasks[pin.slot]);
        static const eTaskState states[] = { eReady, eRunning, eBlocked, eSuspended, eDeleted };
        callback((TaskHandle_t)handle, states[execution], context);
        ++count;
        ss_kernel_handle_put(&pin);
    }
    return count;
}
#endif

static bool ssKernelIdleShouldYield(void)
{
    UBaseType_t irq = portSET_INTERRUPT_MASK();
    struct ssKernelCPU *cpu = &ssKernelCPUs[ssKernelCPUId()];
    bool ready = cpu->run.ready_bitmap != 0 || cpu->reschedule;
    portCLEAR_INTERRUPT_MASK(irq);
    return ready;
}

#if ( configGENERATE_RUN_TIME_STATS == 1 )
static configRUN_TIME_COUNTER_TYPE ssKernelRuntimeNow(void)
{
    configRUN_TIME_COUNTER_TYPE now;
#ifdef portALT_GET_RUN_TIME_COUNTER_VALUE
    portALT_GET_RUN_TIME_COUNTER_VALUE(now);
#else
    now = portGET_RUN_TIME_COUNTER_VALUE();
#endif
    return now;
}
static configRUN_TIME_COUNTER_TYPE ssKernelRuntime(TaskHandle_t handle)
{
    ssKernelSuspendAll();
    struct ss_kernel_pin pin;
    configRUN_TIME_COUNTER_TYPE result = 0;
    if (ssKernelPin(handle, &pin)) {
        struct ssKernelTask *s = &ssKernelTasks[pin.slot];
        TCB_t *t = pin.descriptor->task;
        result = t->ulRunTimeCounter;
        if (ssKernelLogicalExecution(s) == SS_K_RUNNING) {
            unsigned owner = atomic_load_explicit(&s->owner, memory_order_acquire);
            result += ssKernelRuntimeNow() - ulTaskSwitchedInTime[owner];
        }
        ss_kernel_handle_put(&pin);
    }
    (void)ssKernelResumeAll();
    return result;
}
#endif
#ifdef SUNSTONE_LATENCY_SERVICE_CYCLES
/* Measurement build only: time the bodies above (see service_cycles.h). */
static void ssKernelService(void)
{
    struct ss_service_cycles_span span;
    ss_service_cycles_begin(&span, SS_SERVICE_CYCLES_SERVICE, ssKernelCPUId());
    ssKernelServiceBody();
    ss_service_cycles_end(&span, ssKernelCPUId());
}
static void ssKernelControlDrain(void)
{
    struct ss_service_cycles_span span;
    ss_service_cycles_begin(&span, SS_SERVICE_CYCLES_DRAIN, ssKernelCPUId());
    ssKernelControlDrainBody();
    ss_service_cycles_end(&span, ssKernelCPUId());
}
#endif
