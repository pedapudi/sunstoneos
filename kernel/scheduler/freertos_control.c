/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "freertos_control.h"
#include <stddef.h>
#include "latency_trace.h"
#include "latency_pmu.h"
#include "latency_cause.h"

#define ROUTE_CLOSED (UINT64_C(1) << 63)
#define ROUTE_COUNT (ROUTE_CLOSED - 1)
#define ROUTE_SHIFT 8u

static void lock(struct ss_control *c, struct ss_control_slot *s)
{
    uint32_t t = atomic_fetch_add_explicit(&s->tickets, 1, memory_order_relaxed);
    while (atomic_load_explicit(&s->serving, memory_order_acquire) != t)
        ss_owner_wait(c->backend);
}
static void unlock(struct ss_control *c, struct ss_control_slot *s)
{
    atomic_fetch_add_explicit(&s->serving, 1, memory_order_release);
    ss_owner_event(c->backend);
    uint64_t waiters = atomic_exchange_explicit(&s->waiters, 0, memory_order_acquire);
    unsigned slot = (unsigned)(s - c->slot);
    while (waiters) {
        unsigned cpu = (unsigned)__builtin_ctzll(waiters);
        waiters &= waiters - 1;
        ss_control_wake(c, cpu, slot);
    }
}
static bool try_lock(struct ss_control_slot *s)
{
    uint32_t serving = atomic_load_explicit(&s->serving, memory_order_acquire);
    return atomic_compare_exchange_strong_explicit(&s->tickets, &serving,
        serving + 1, memory_order_acq_rel, memory_order_acquire);
}
/* The pending bit precedes the count, so an owner whose acquire load sees the
 * count sees the bit. */
static void summarize(struct ss_control *c, unsigned cpu)
{
    if (c->inbox[cpu]) atomic_fetch_add_explicit(&c->inbox[cpu]->control, 1, memory_order_release);
}
static void hint(struct ss_control *c, unsigned cpu, unsigned slot)
{
    atomic_fetch_or_explicit(&c->pending[cpu].word[slot / 64], UINT64_C(1) << (slot % 64), memory_order_release);
    summarize(c, cpu);
#ifdef SUNSTONE_LATENCY_CAUSE
    ss_latency_cause_sgi_begin(cpu);
#endif
    ss_owner_barrier(c->backend);
    if (c->backend && c->backend->sgi) c->backend->sgi(c->backend->context, cpu);
#ifdef SUNSTONE_LATENCY_CAUSE
    ss_latency_cause_sgi_end(cpu);
#endif
}
static void all(struct ss_control *c, unsigned slot)
{
    for (unsigned cpu = 0; cpu < SS_CONTROL_CPUS; ++cpu)
        if (c->active_mask & (UINT64_C(1) << cpu)) hint(c, cpu, slot);
}
void ss_control_park(struct ss_control *c, unsigned cpu, unsigned slot)
{ ss_control_park_on(c, cpu, slot, &c->slot[slot].serving); }
void ss_control_park_on(struct ss_control *c, unsigned cpu, unsigned slot, const void *resource)
{
    uint64_t bit = UINT64_C(1) << (slot % 64);
    atomic_fetch_or_explicit(&c->pending[cpu].word[slot / 64], bit, memory_order_release);
    atomic_fetch_or_explicit(&c->parked[cpu].word[slot / 64], bit, memory_order_release);
#ifdef SS_CONTROL_PARK_TEST
    extern void ss_control_test_park(struct ss_control *, unsigned, unsigned, unsigned);
    ss_control_test_park(c, cpu, slot, 2);
#endif
    /* A release that acquires this cookie must not precede publication of
     * the parked bit. Release before registration is covered by the caller's
     * fresh resource-free check after publishing its waiter subscription. */
    atomic_store_explicit(&c->parked_on[cpu][slot], (uintptr_t)resource, memory_order_release);
}
void ss_control_wake(struct ss_control *c, unsigned cpu, unsigned slot)
{ ss_control_wake_on(c, cpu, slot, &c->slot[slot].serving); }
void ss_control_wake_on(struct ss_control *c, unsigned cpu, unsigned slot, const void *resource)
{
    uintptr_t expected = (uintptr_t)resource;
    if (!atomic_compare_exchange_strong_explicit(&c->parked_on[cpu][slot], &expected,
        0, memory_order_acq_rel, memory_order_acquire)) return;
    atomic_fetch_and_explicit(&c->parked[cpu].word[slot / 64],
                              ~(UINT64_C(1) << (slot % 64)), memory_order_release);
    hint(c, cpu, slot);
}
void ss_control_wake_mask(struct ss_control *c, unsigned cpu, _Atomic uint64_t *slots, const void *resource)
{
    bool woke = false;
    /* A waiter whose slot lies past the count read here parked after this wake began, as one that parks behind the scan does. */
    const unsigned words = SS_OWNER_WORDS;
    for (unsigned w = 0; w < words; ++w) {
        uint64_t admitted = 0, bits = atomic_exchange_explicit(&slots[w], 0, memory_order_acquire);
        while (bits) {
            unsigned b = (unsigned)__builtin_ctzll(bits), slot = w * 64 + b;
            bits &= bits - 1;
            uintptr_t expected = (uintptr_t)resource;
            if (atomic_compare_exchange_strong_explicit(&c->parked_on[cpu][slot], &expected,
                0, memory_order_acq_rel, memory_order_acquire)) admitted |= UINT64_C(1) << b;
        }
        if (!admitted) continue;
        atomic_fetch_or_explicit(&c->pending[cpu].word[w], admitted, memory_order_release);
        atomic_fetch_and_explicit(&c->parked[cpu].word[w], ~admitted, memory_order_release);
        woke = true;
    }
    if (!woke) return;
    summarize(c, cpu);
#ifdef SUNSTONE_LATENCY_CAUSE
    ss_latency_cause_sgi_begin(cpu);
#endif
    ss_owner_barrier(c->backend);
    if (c->backend && c->backend->sgi) c->backend->sgi(c->backend->context, cpu);
#ifdef SUNSTONE_LATENCY_CAUSE
    ss_latency_cause_sgi_end(cpu);
#endif
}
static void await_fifo_release(struct ss_control *c, unsigned cpu, unsigned slot)
{
    struct ss_control_slot *s = &c->slot[slot];
    uint64_t bit = UINT64_C(1) << cpu;
#ifdef SS_CONTROL_PARK_TEST
    extern void ss_control_test_park(struct ss_control *, unsigned, unsigned, unsigned);
    ss_control_test_park(c, cpu, slot, 0);
#endif
    ss_control_park(c, cpu, slot);
    atomic_fetch_or_explicit(&s->waiters, bit, memory_order_release);
#ifdef SS_CONTROL_PARK_TEST
    ss_control_test_park(c, cpu, slot, 1);
#endif
    ss_owner_barrier(c->backend);
    if (atomic_load_explicit(&s->tickets, memory_order_acquire) ==
        atomic_load_explicit(&s->serving, memory_order_acquire) &&
        (atomic_fetch_and_explicit(&s->waiters, ~bit, memory_order_acq_rel) & bit))
        ss_control_wake(c, cpu, slot);
}
bool ss_control_route_pin_with(struct ss_control *c, const struct ss_owner_backend *backend,
                                unsigned slot, struct ss_control_route *out)
{
    *out = (struct ss_control_route){0};
    struct ss_control_slot *s = &c->slot[slot];
    uint64_t word = atomic_load_explicit(&s->route_word, memory_order_acquire);
#ifdef SS_CONTROL_ROUTE_TEST
    extern void ss_control_route_test_sample(uint64_t);
    ss_control_route_test_sample(word);
#endif
    uint64_t epoch = word >> ROUTE_SHIFT;
    uint64_t previous = atomic_fetch_add_explicit(&s->route_readers[epoch & 1],
                                                 1, memory_order_acq_rel);
    ss_owner_barrier(backend);
    struct ss_control_route route = { c, epoch, slot, (unsigned)(word & 0xff) };
    if (!(previous & ROUTE_CLOSED) &&
        atomic_load_explicit(&s->route_word, memory_order_acquire) == word) {
        *out = route;
        return true;
    }
    ss_control_route_put(&route);
    return false;
}
bool ss_control_route_pin(struct ss_control *c, unsigned slot,
                           struct ss_control_route *out)
{
    return ss_control_route_pin_with(c, c->backend, slot, out);
}
void ss_control_route_put(struct ss_control_route *route)
{
    if (!route->control) return;
    struct ss_control *c = route->control;
    struct ss_control_slot *s = &c->slot[route->slot];
    uint64_t previous = atomic_fetch_sub_explicit(&s->route_readers[route->epoch & 1],
                                                 1, memory_order_release);
    /* Close and participant release use the same atomic word. Either close
     * observes zero or the final closed participant publishes this event. */
    if ((previous & ROUTE_CLOSED) && (previous & ROUTE_COUNT) == 1)
        all(c, route->slot);
    *route = (struct ss_control_route){0};
}
static uint64_t route_close(struct ss_control_slot *s)
{
    uint64_t epoch = atomic_load_explicit(&s->route_word, memory_order_acquire) >> ROUTE_SHIFT;
    atomic_fetch_or_explicit(&s->route_readers[epoch & 1], ROUTE_CLOSED, memory_order_acq_rel);
    return epoch;
}
static bool route_drained(struct ss_control_slot *s, uint64_t epoch)
{
    return atomic_load_explicit(&s->route_readers[epoch & 1], memory_order_acquire) == ROUTE_CLOSED;
}
static void route_adopt(struct ss_control_slot *s)
{
    uint64_t next = s->transfer.route_epoch + 1;
    /* Epochs must not wrap. Preserve transient rejected admissions to a closed
     * bank: resetting its count would lose their subsequent decrements. The
     * release reopening orders the intervening route before a stale reader's
     * acquiring registration, so two-bank reuse cannot validate an old word. */
    atomic_fetch_and_explicit(&s->route_readers[next & 1], ROUTE_COUNT, memory_order_release);
    atomic_store_explicit(&s->route_word,
        (next << ROUTE_SHIFT) | s->transfer.new_owner, memory_order_release);
}
void ss_control_init(struct ss_control *c, uint64_t active,
                     const struct ss_owner_backend *b, const struct ss_control_ops *ops)
{
    /* Initialize in place. A compound literal of the whole control (over
     * 40 KiB) is built on the caller's stack, and each core's stack is 32 KiB. */
    __builtin_memset(c, 0, sizeof *c);
    c->backend = b;
    c->ops = *ops;
    c->active_mask = active;
}
void ss_control_attach_inbox(struct ss_control *c, unsigned cpu, struct ss_owner_inbox *inbox)
{
    if (cpu >= SS_CONTROL_CPUS) return;
    atomic_store_explicit(&inbox->gate, atomic_load_explicit(&c->gate_phase, memory_order_relaxed),
                          memory_order_relaxed);
    c->inbox[cpu] = inbox;
}
void ss_control_set_gate(struct ss_control *c, unsigned phase)
{
    atomic_store_explicit(&c->gate_phase, phase, memory_order_release);
    for (unsigned cpu = 0; cpu < SS_CONTROL_CPUS; ++cpu)
        if (c->inbox[cpu]) atomic_store_explicit(&c->inbox[cpu]->gate, phase, memory_order_release);
}
void ss_control_register(struct ss_control *c, unsigned slot,
                         struct ss_owner_descriptor *d, uint64_t incarnation,
                         unsigned owner, unsigned priority, uint64_t affinity)
{
    struct ss_control_slot *s = &c->slot[slot];
    /* A closed, unreferenced slot can still have a retirement consumer queued
     * on this permanent FIFO. Never reset its ticket counters on reuse. */
    lock(c, s);
    s->descriptor = d;
    s->desired = (struct ss_control_state){ .incarnation = incarnation,
        .priority = priority, .effective_priority = priority, .affinity = affinity };
    atomic_store_explicit(&s->suspension, 0, memory_order_relaxed);
    atomic_store_explicit(&s->resume_pending, 0, memory_order_relaxed);
    atomic_store_explicit(&s->affinity, affinity, memory_order_release);
    s->transfer = (struct ss_control_transfer){0};
    atomic_store_explicit(&s->owner, owner, memory_order_release);
    /* Registry registration requires lifetime references and all old owner
     * hints retired. No valid routing participant survives reincarnation. */
    atomic_store_explicit(&s->route_readers[0], 0, memory_order_relaxed);
    atomic_store_explicit(&s->route_readers[1], ROUTE_CLOSED, memory_order_relaxed);
    atomic_store_explicit(&s->route_word, owner, memory_order_release);
    atomic_store_explicit(&s->applied, 0, memory_order_release);
    s->phase = 0;
    s->retained = false;
    s->old_drained = false;
    s->drain_mask = 0;
    unlock(c, s);
}
static uint64_t publish_and_unlock(struct ss_control *c, unsigned slot,
                                    ss_control_mutate mutate, void *context)
{
    struct ss_control_slot *s = &c->slot[slot];
    s->desired.suspended = (atomic_load_explicit(&s->suspension, memory_order_acquire) &
                            SS_CONTROL_SUSPENDED) != 0;
    bool was_suspended = s->desired.suspended;
    if (!s->desired.dead && mutate(context, &s->desired)) {
        if (s->desired.suspended != was_suspended) {
            if (s->desired.suspended)
                atomic_fetch_or_explicit(&s->suspension,
                    SS_CONTROL_SUSPENDED | SS_CONTROL_OFFCPU | SS_CONTROL_REMOTE_FRAME, memory_order_acq_rel);
            else
                atomic_fetch_and_explicit(&s->suspension, ~(SS_CONTROL_SUSPENDED | SS_CONTROL_SELF),
                                           memory_order_acq_rel);
        }
        if (!s->retained) {
            atomic_fetch_add_explicit(&s->descriptor->references, 1, memory_order_relaxed);
            s->retained = true;
        }
        ++s->desired.sequence;
        atomic_store_explicit(&s->affinity, s->desired.affinity, memory_order_release);
        if (!was_suspended && s->desired.suspended)
            s->desired.offcpu_sequence = s->desired.sequence;
        /* A deletion's close and logical object detach are mutation duties. */
        hint(c, s->owner, slot);
    }
    uint64_t seq = s->desired.sequence;
    unlock(c, s);
    return seq;
}
uint64_t ss_control_publish(struct ss_control *c, unsigned slot,
                            ss_control_mutate mutate, void *context)
{
    lock(c, &c->slot[slot]);
    return publish_and_unlock(c, slot, mutate, context);
}
bool ss_control_try_publish(struct ss_control *c, unsigned slot,
                            ss_control_mutate mutate, void *context)
{
    if (!try_lock(&c->slot[slot])) return false;
    (void)publish_and_unlock(c, slot, mutate, context);
    return true;
}
unsigned ss_control_suspension(const struct ss_control *c, unsigned slot)
{ return atomic_load_explicit(&c->slot[slot].suspension, memory_order_acquire); }
bool ss_control_suspend_current(struct ss_control *c, unsigned slot, unsigned cpu)
{
    struct ss_control_slot *s = &c->slot[slot];
    unsigned old = atomic_fetch_or_explicit(&s->suspension,
        SS_CONTROL_SUSPENDED | SS_CONTROL_OFFCPU | SS_CONTROL_SELF | SS_CONTROL_SELF_FRAME, memory_order_acq_rel);
    unsigned owner = atomic_load_explicit(&s->owner, memory_order_acquire);
    atomic_fetch_or_explicit(&c->pending[owner].word[slot / 64],
                            UINT64_C(1) << (slot % 64), memory_order_release);
    summarize(c, owner);
    ss_owner_barrier(c->backend);
    /* The current task immediately saves its frame. An interrupt that arrives
     * before that transition already supplies the required owner entry. */
    if (owner != cpu && c->backend && c->backend->sgi)
        c->backend->sgi(c->backend->context, owner);
    return !(old & SS_CONTROL_SUSPENDED);
}
bool ss_control_resume_isr(struct ss_control *c, unsigned slot)
{
    struct ss_control_slot *s = &c->slot[slot];
    unsigned old = atomic_fetch_and_explicit(&s->suspension,
        ~(SS_CONTROL_SUSPENDED | SS_CONTROL_SELF), memory_order_acq_rel);
    if (!(old & SS_CONTROL_SUSPENDED)) return false;
    atomic_fetch_add_explicit(&s->resume_pending, 1, memory_order_release);
    hint(c, atomic_load_explicit(&s->owner, memory_order_acquire), slot);
    return true;
}
void ss_control_refresh_suspension(struct ss_control *c, unsigned slot)
{
    struct ss_control_slot *s = &c->slot[slot];
    unsigned flags = ss_control_suspension(c, slot);
    uint64_t resumes = atomic_exchange_explicit(&s->resume_pending, 0, memory_order_acquire);
    bool suspended = (flags & SS_CONTROL_SUSPENDED) != 0;
    if (s->desired.suspended != suspended || resumes ||
        ((flags & SS_CONTROL_OFFCPU) && !s->desired.offcpu_sequence)) {
        ++s->desired.sequence;
        s->desired.suspended = suspended;
        s->desired.resume_generation += resumes;
        if (flags & SS_CONTROL_OFFCPU) s->desired.offcpu_sequence = s->desired.sequence;
    }
}
void ss_control_snapshot(struct ss_control *c, unsigned slot, struct ss_control_state *out)
{
    lock(c, &c->slot[slot]); *out = c->slot[slot].desired;
    out->suspended = (ss_control_suspension(c, slot) & SS_CONTROL_SUSPENDED) != 0;
    unlock(c, &c->slot[slot]);
}
bool ss_control_applied(const struct ss_control *c, unsigned slot, uint64_t seq)
{
    return atomic_load_explicit(&c->slot[slot].applied, memory_order_acquire) >= seq;
}
void ss_control_wait(struct ss_control *c, unsigned slot, uint64_t seq)
{
    while (!ss_control_applied(c, slot, seq)) ss_owner_wait(c->backend);
}
void ss_control_repair(struct ss_control *c, unsigned slot)
{ hint(c, atomic_load_explicit(&c->slot[slot].owner, memory_order_acquire), slot); }
void ss_control_forward(struct ss_control *c, unsigned slot)
{ ss_control_repair(c, slot); }
void ss_control_retirement(struct ss_control *c, unsigned slot) { all(c, slot); }
static unsigned destination(uint64_t mask)
{
    return mask ? (unsigned)__builtin_ctzll(mask) : SS_CONTROL_NONE;
}
static void consume(struct ss_control *c, unsigned cpu, unsigned slot)
{
    struct ss_control_slot *s = &c->slot[slot];
    bool put = false, retire = false;
    uint64_t incarnation;
#ifdef SUNSTONE_SCHED_PMU
    (void)ss_sched_pmu_prepare(cpu,SS_SCHED_PMU_CONTROL);
#endif
#ifdef SUNSTONE_SCHED_LATENCY_TRACE
    struct ss_sched_trace_record trace_record = {.slot = slot, .stamp = {ss_sched_trace_now()}};
#endif
    if (!try_lock(s)) {
        /* A record never waits behind a remote publisher. Its release wakes
         * this parked request without a self-renewing interrupt retry. */
#ifdef SUNSTONE_SCHED_LATENCY_TRACE
        trace_record.stamp[1] = ss_sched_trace_now();
        trace_record.phase = SS_SCHED_RECORD_FIFO_BUSY;
#endif
        await_fifo_release(c, cpu, slot);
#ifdef SUNSTONE_SCHED_LATENCY_TRACE
        trace_record.stamp[2] = ss_sched_trace_now();
        trace_record.stamp[3] = trace_record.stamp[4] = trace_record.stamp[2];
        ss_sched_trace_record(cpu, &trace_record);
#endif
        return;
    }
#ifdef SUNSTONE_SCHED_LATENCY_TRACE
    trace_record.stamp[1] = ss_sched_trace_now();
#endif
#ifdef SUNSTONE_SCHED_PMU
    unsigned char pmu_scope;
    (void)ss_sched_pmu_begin_scope(cpu,SS_SCHED_PMU_CONTROL,slot,0,&pmu_scope);
#endif
#ifdef SUNSTONE_SCHED_LATENCY_TRACE
    trace_record.phase = s->phase;
#endif
    incarnation = s->desired.incarnation;
    if (cpu == s->owner) ss_control_refresh_suspension(c, slot);
    if (!s->desired.dead && !s->retained && cpu == s->owner &&
        ss_owner_pin(s->descriptor, s->desired.incarnation, c->backend)) {
        s->retained = true;
    }
    if (cpu == s->owner && s->retained && c->ops.prepare &&
        !c->ops.prepare(c->ops.context, cpu, slot))
        goto out_unlock;
    if (s->phase == 3 && cpu == s->transfer.old_owner &&
        route_drained(s, s->transfer.route_epoch)) {
        if (!c->ops.drained || c->ops.drained(c->ops.context, cpu, slot)) {
            s->old_drained = true;
            hint(c, s->owner, slot);
        } else {
            /* This entry will drain the local activation batch after controls.
             * Arrange a fresh checkpoint after that work, not an early ack. */
            hint(c, cpu, slot);
        }
    }
    if (s->desired.dead && !s->retained) {
        /* A live lifetime pin can belong to the interrupted delete caller.
         * Reissuing an SGI here would prevent that caller from returning to
         * release it. Close/last-put already publishes retirement to every
         * owner, so only local activation drainage needs another checkpoint. */
        if (ss_owner_references_retired(s->descriptor)) {
            if (!c->ops.drained || c->ops.drained(c->ops.context, cpu, slot)) {
                s->drain_mask |= UINT64_C(1) << cpu;
                retire = s->drain_mask == c->active_mask;
            } else hint(c, cpu, slot);
        }
    } else if (cpu == s->owner && s->retained) {
        void *task = s->descriptor->task; /* retained reference predates close */
        if (s->phase == 2) {
            /* Detach has acknowledged the saved frame. Adopt before applying
             * even a deletion that arrived during transfer. */
            c->ops.adopt(c->ops.context, slot, task, &s->transfer);
            route_adopt(s);
            s->phase = 3; hint(c, s->transfer.old_owner, slot);
        }
        if (s->desired.dead) {
            (void)route_close(s);
            if (!c->ops.apply(c->ops.context, slot, task, &s->desired)) {
                if (!c->ops.deferred || !c->ops.deferred(c->ops.context, slot)) hint(c, cpu, slot);
                goto out_unlock;
            }
            atomic_store_explicit(&s->applied, s->desired.sequence, memory_order_release);
            s->phase = 0; s->retained = false; put = true;
            all(c, slot);
        } else {
            const unsigned want = s->desired.move_to_plus_one ? s->desired.move_to_plus_one - 1 : SS_CONTROL_NONE;
            const uint64_t eligible_mask = s->desired.affinity & c->active_mask;
            const bool pulled = want != SS_CONTROL_NONE && want != cpu && (eligible_mask & (UINT64_C(1) << want));
            if (s->desired.move_to_plus_one && s->phase == 0) s->desired.move_to_plus_one = 0;
            if (s->phase == 0 && (pulled || !(s->desired.affinity & (UINT64_C(1) << cpu)))) {
                unsigned next = pulled ? want : destination(s->desired.affinity & c->active_mask);
                if (next != SS_CONTROL_NONE) {
                    s->transfer.old_owner = cpu; s->transfer.new_owner = next;
                    s->transfer.route_epoch = route_close(s);
                    ++s->transfer.epoch; s->old_drained = false; s->phase = 1;
                }
            }
            if (s->phase == 1) {
                if (c->ops.detach(c->ops.context, slot, task, &s->transfer)) {
                    s->phase = 2; s->owner = s->transfer.new_owner;
                    hint(c, s->owner, slot);
                } else hint(c, cpu, slot);
            } else {
                bool completed = c->ops.apply(c->ops.context, slot, task, &s->desired);
                bool eligible = (s->desired.affinity & (UINT64_C(1) << cpu)) != 0;
                if (completed && eligible) {
                    /* Only the actual owner can finish a saved-frame fence.
                     * A new self publication cannot execute on that CPU while
                     * its owner commits; remote resume preserves this bit. */
                    atomic_fetch_and_explicit(&s->suspension,
                                               ~(SS_CONTROL_OFFCPU | SS_CONTROL_SELF_FRAME | SS_CONTROL_REMOTE_FRAME),
                                               memory_order_release);
                    s->desired.offcpu_sequence = 0;
                    atomic_store_explicit(&s->applied, s->desired.sequence, memory_order_release);
                }
                else if (!c->ops.deferred || !c->ops.deferred(c->ops.context, slot)) hint(c, cpu, slot);
                if (s->phase == 3) {
                    /* The acknowledgment follows old-epoch closure, reader
                     * retirement and a fresh owner drain. New-route publishers
                     * and unrelated lifetime pins do not postpone retirement. */
                    if (s->old_drained) {
                        s->phase = 0;
                        /* A move requested during the transfer is acted on at phase 0, by the next entry. */
                        if (s->desired.move_to_plus_one) hint(c, cpu, slot);
                    }
                }
                if (!s->phase && completed && eligible) { s->retained = false; put = true; }
                else if (!eligible) hint(c, cpu, slot);
            }
        }
    } else hint(c, s->owner, slot);
out_unlock:
#ifdef SUNSTONE_SCHED_PMU
    (void)ss_sched_pmu_end_scope(cpu,&pmu_scope);
#endif
#ifdef SUNSTONE_SCHED_LATENCY_TRACE
    trace_record.stamp[2] = ss_sched_trace_now();
#endif
    unlock(c, s);
#ifdef SUNSTONE_SCHED_LATENCY_TRACE
    trace_record.stamp[3] = ss_sched_trace_now();
#endif
    /* A last-put callback may publish retirement; never invoke under lock. */
    if (put) ss_owner_put(s->descriptor);
    if (retire && c->ops.retired) c->ops.retired(c->ops.context, slot, incarnation);
    /* unlock already completes the serving/applied stores and wakes FIFO
     * waiters. Only post-unlock lifetime work can require another event. */
    if (put || retire) ss_owner_event(c->backend);
#ifdef SUNSTONE_SCHED_LATENCY_TRACE
    trace_record.stamp[4] = (put || retire) ? ss_sched_trace_now() : trace_record.stamp[3];
    ss_sched_trace_record(cpu, &trace_record);
#endif
}
unsigned ss_control_drain(struct ss_control *c, unsigned cpu)
{
    uint64_t visited[SS_OWNER_WORDS];
    __builtin_memset(visited, 0, sizeof visited);
    return ss_control_drain_excluding(c, cpu, visited);
}
unsigned ss_control_drain_excluding(struct ss_control *c, unsigned cpu, uint64_t *visited)
{
    /* Visit the pending hints in slot order from the cursor, once each. The
     * pending words are read once per word. */
    unsigned visited_count = 0;
    for (unsigned w = 0; w < SS_OWNER_WORDS; ++w)
        visited_count += (unsigned)__builtin_popcountll(visited[w]);
    unsigned limit = visited_count >= SS_OWNER_BATCH ? 0 : SS_OWNER_BATCH - visited_count;
    unsigned count = 0, start = c->cursor[cpu].value;
    for (unsigned pass = 0; pass < 2 && count < limit; ++pass) {
        unsigned first = pass ? 0 : start, last = pass ? start : SS_OWNER_SLOTS;
        for (unsigned w = first / 64; w <= (last ? (last - 1) / 64 : 0) && last > first && count < limit; ++w) {
            unsigned lo = w * 64 > first ? 0 : first - w * 64;
            unsigned hi = (w + 1) * 64 < last ? 64 : last - w * 64;
            uint64_t range = (hi == 64 ? ~UINT64_C(0) : (UINT64_C(1) << hi) - 1) & ~((UINT64_C(1) << lo) - 1);
            uint64_t pending = atomic_load_explicit(&c->pending[cpu].word[w], memory_order_acquire);
            uint64_t parked = atomic_load_explicit(&c->parked[cpu].word[w], memory_order_acquire);
            uint64_t bits = pending & ~parked & range & ~visited[w];
            while (bits && count < limit) {
                unsigned b = (unsigned)__builtin_ctzll(bits), slot = w * 64 + b;
                uint64_t bit = UINT64_C(1) << b;
                bits &= bits - 1;
                if (atomic_fetch_and_explicit(&c->pending[cpu].word[w], ~bit, memory_order_acquire) & bit) {
                    visited[w] |= bit;
                    consume(c, cpu, slot); ++count;
                    c->cursor[cpu].value = (slot + 1) & (SS_OWNER_SLOTS-1);
                    __typeof__(c->ops.pause) pause = c->ops.pause;
                    if (pause && pause(c->ops.context, cpu)) return count;
                }
            }
        }
    }
    return count;
}
unsigned ss_control_drain_slot(struct ss_control *c, unsigned cpu, unsigned slot)
{
    uint64_t bit = UINT64_C(1) << (slot % 64);
    if (!(atomic_fetch_and_explicit(&c->pending[cpu].word[slot / 64], ~bit,
                                    memory_order_acquire) & bit)) return 0;
    consume(c, cpu, slot);
    return 1;
}
bool ss_control_has_pending(const struct ss_control *c, unsigned cpu)
{
    for (unsigned w = 0; w < SS_OWNER_WORDS; ++w) {
        uint64_t pending = atomic_load_explicit(&c->pending[cpu].word[w], memory_order_acquire);
        uint64_t parked = atomic_load_explicit(&c->parked[cpu].word[w], memory_order_acquire);
        if (pending & ~parked) return true;
    }
    return false;
}
bool ss_control_checkpoint(struct ss_control *c, unsigned cpu)
{
    /* The turn is read before the phase: a phase that asks for an answer then belongs to this turn or to an earlier
     * one, whose end changes the word and so drops the answer. */
    uint64_t ack = atomic_load_explicit(&c->gate_ack, memory_order_acquire);
    const uint64_t turn = ack >> SS_CONTROL_CPUS;
    unsigned phase = atomic_load_explicit(&c->gate_phase, memory_order_acquire);
    if (phase != SS_GATE_ACQUIRING && phase != SS_GATE_HELD) return false;
#ifdef SS_KERNEL_TEST_ADMIN_ENTER
    extern void ss_kernel_test_gate_answering(unsigned) __attribute__((weak));
    if (ss_kernel_test_gate_answering) ss_kernel_test_gate_answering(cpu);
#endif
    while (ack >> SS_CONTROL_CPUS == turn &&
           !atomic_compare_exchange_weak_explicit(&c->gate_ack, &ack, ack | UINT64_C(1) << cpu,
                                                  memory_order_release, memory_order_relaxed)) {}
    ss_owner_event(c->backend);
    return true;
}
void ss_control_suspend_all(struct ss_control *c, unsigned cpu, uintptr_t holder,
                            uint64_t incarnation, bool running)
{
    if (!running) { ++c->boot_depth; return; }
    if (atomic_load_explicit(&c->gate_phase, memory_order_acquire) == SS_GATE_HELD &&
        c->gate_holder == holder && c->gate_incarnation == incarnation) { ++c->gate_depth; return; }
    uint32_t ticket = atomic_fetch_add_explicit(&c->gate_tickets, 1, memory_order_relaxed);
    /* Another CPU holds the gate or is taking it, and waits for this one's answer. The interrupt does not give it here,
     * because the caller has raised its preemption count, so it is given while waiting: once per turn, as an answer
     * also wakes this wait. */
    while (atomic_load_explicit(&c->gate_serving, memory_order_acquire) != ticket) {
        if (!(atomic_load_explicit(&c->gate_ack, memory_order_acquire) & UINT64_C(1) << cpu))
            (void)ss_control_checkpoint(c, cpu);
        ss_owner_wait(c->backend);
    }
    c->gate_holder = holder; c->gate_incarnation = incarnation; c->gate_depth = 1;
    const uint64_t turn = (atomic_load_explicit(&c->gate_ack, memory_order_relaxed) >> SS_CONTROL_CPUS) + 1;
    atomic_store_explicit(&c->gate_ack, turn << SS_CONTROL_CPUS, memory_order_release);
    ss_control_set_gate(c, SS_GATE_ACQUIRING);
#ifdef SS_KERNEL_TEST_ADMIN_ENTER
    extern void ss_kernel_test_gate_acquiring(void) __attribute__((weak));
    if (ss_kernel_test_gate_acquiring) ss_kernel_test_gate_acquiring();
#endif
    for (unsigned target = 0; target < SS_CONTROL_CPUS; ++target)
        if ((c->active_mask & (UINT64_C(1) << target)) && c->backend && c->backend->sgi)
            c->backend->sgi(c->backend->context, target);
    (void)ss_control_checkpoint(c, cpu);
    while (atomic_load_explicit(&c->gate_ack, memory_order_acquire) != (turn << SS_CONTROL_CPUS | c->active_mask))
        ss_owner_wait(c->backend);
    ss_control_set_gate(c, SS_GATE_HELD);
}
bool ss_control_resume_all(struct ss_control *c, unsigned cpu, uintptr_t holder,
                           uint64_t incarnation, bool running)
{
    if (!running) { if (c->boot_depth) --c->boot_depth; return false; }
    if (atomic_load_explicit(&c->gate_phase, memory_order_acquire) != SS_GATE_HELD ||
        c->gate_holder != holder || c->gate_incarnation != incarnation) return false;
    if (--c->gate_depth) return false;
    ss_control_set_gate(c, SS_GATE_RELEASING);
    bool yielded = c->ops.dispatch && c->ops.dispatch(c->ops.context, cpu);
    for (unsigned target = 0; target < SS_CONTROL_CPUS; ++target)
        if ((c->active_mask & (UINT64_C(1) << target)) && c->backend && c->backend->sgi)
            c->backend->sgi(c->backend->context, target);
    ss_control_set_gate(c, SS_GATE_OPEN);
    atomic_fetch_add_explicit(&c->gate_serving, 1, memory_order_release);
    ss_owner_event(c->backend); return yielded;
}
