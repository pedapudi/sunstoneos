/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../../include/sunstone_stack_callbacks.h"
#include "owner.h"
#include "latency_cause.h"
#include "perturb.h"
#include <stddef.h>

_Static_assert(ATOMIC_LLONG_LOCK_FREE == 2, "native 64-bit atomics required");
#if defined(__aarch64__) && !defined(__ARM_FEATURE_ATOMICS)
#error "Owner publication requires native LSE atomics"
#endif
void ss_owner_barrier(const struct ss_owner_backend *b)
{
    if (b && b->barrier) { SS_STACK_CALL(owner.backend.barrier, b->barrier)(b->context); return; }
#if defined(__aarch64__)
    __asm__ volatile("dmb ish" ::: "memory");
#else
    atomic_thread_fence(memory_order_seq_cst);
#endif
}
void ss_owner_wait(const struct ss_owner_backend *b)
{
#ifdef SS_LATENCY_OPS
    extern uint64_t ss_ops_wait[8];
    ss_ops_wait[ss_ops_core()]++; /* host model: a masked span that waits is not an uncontended path */
#endif
    if (b && b->wait) { SS_STACK_CALL(owner.backend.wait, b->wait)(b->context); return; }
#if defined(__aarch64__)
    __asm__ volatile("wfe" ::: "memory");
#else
    atomic_signal_fence(memory_order_seq_cst);
#endif
}
void ss_owner_event(const struct ss_owner_backend *b)
{
    if (b && b->event) { SS_STACK_CALL(owner.backend.event, b->event)(b->context); return; }
#if defined(__aarch64__)
    __asm__ volatile("dsb ishst\nsev" ::: "memory");
#endif
}
void ss_owner_init(struct ss_owner *o, unsigned cpu,
                   const struct ss_owner_backend *backend)
{
    *o = (struct ss_owner){0};
    o->cpu_mask = cpu < SS_OWNER_SOURCES ? (uint8_t)(1u << cpu) : 0u;
    o->inbox.cpu = cpu; o->inbox.backend = backend;
}
SS_WAKE_HOT bool ss_owner_enqueue(struct ss_owner *o, struct ss_owner_task *t, bool front)
{
    if (!t || t->queued || t == o->current || t->priority >= SS_OWNER_PRIORITIES || t->slot >= SS_OWNER_SLOTS)
        return false;
    struct ss_owner_fifo *q = ss_owner_ready(o, t->priority);
    t->previous = front ? NULL : q->tail;
    t->next = front ? q->head : NULL;
    if (front) {
        if (q->head) q->head->previous = t; else q->tail = t;
        q->head = t;
    } else {
        if (q->tail) q->tail->next = t; else q->head = t;
        q->tail = t;
    }
    t->queued = true; o->ready_bitmap |= 1u << t->priority;
    if (t->affinity & ~o->cpu_mask) ++o->migratable_queued;
    return true;
}
SS_WAKE_HOT bool ss_owner_remove(struct ss_owner *o, struct ss_owner_task *t)
{
    if (!t || !t->queued || t->priority >= SS_OWNER_PRIORITIES) return false;
    struct ss_owner_fifo *q = ss_owner_ready(o, t->priority);
    if (t->previous) t->previous->next = t->next; else q->head = t->next;
    if (t->next) t->next->previous = t->previous; else q->tail = t->previous;
    t->previous = t->next = NULL; t->queued = false;
    if (t->affinity & ~o->cpu_mask) --o->migratable_queued;
    if (!q->head) o->ready_bitmap &= ~(1u << t->priority);
    return true;
}
SS_WAKE_HOT struct ss_owner_task *ss_owner_select(struct ss_owner *o)
{
    if (o->current) return o->current;
    if (!o->ready_bitmap) return NULL;
    unsigned p = 31u - (unsigned)__builtin_clz(o->ready_bitmap);
    struct ss_owner_task *t = ss_owner_ready(o, p)->head;
    ss_owner_remove(o, t); o->current = t; return t;
}
static void requeue(struct ss_owner *o, bool front)
{
    struct ss_owner_task *t = o->current;
    o->current = NULL;
    if (t) (void)ss_owner_enqueue(o, t, front);
}
void ss_owner_preempt(struct ss_owner *o) { requeue(o, true); }
struct ss_owner_task *ss_owner_yield(struct ss_owner *o)
{ requeue(o, false); return ss_owner_select(o); }
/* Signal the owner for hints of `priority`: the band SGI where the backend
 * has one, which a target running a higher band holds until its band falls. */
static void signal(struct ss_owner *o, unsigned priority)
{
#ifdef SUNSTONE_LATENCY_CAUSE
    ss_latency_cause_sgi_begin(o->inbox.cpu);
#endif
#if defined(__aarch64__)
    __asm__ volatile("dsb ishst" ::: "memory");
#endif
    const struct ss_owner_backend *b = o->inbox.backend;
    if (b && b->publish) SS_STACK_CALL(owner.backend.publish, b->publish)(b->context, o->inbox.cpu, priority);
    else if (b && b->sgi) SS_STACK_CALL(owner.backend.sgi, b->sgi)(b->context, o->inbox.cpu);
#ifdef SUNSTONE_LATENCY_CAUSE
    ss_latency_cause_sgi_end(o->inbox.cpu);
#endif
}
static void hint_store(struct ss_owner *o, unsigned source, unsigned i, ss_owner_hint_t entry)
{
#ifdef SS_OWNER_RUNTIME_STORAGE
    if (SS_OWNER_SLOT_MASK >= SS_OWNER_SHORT_SLOTS) {
        atomic_store_explicit(&o->wide_outbox[source].entry[i], entry, memory_order_relaxed);
        return;
    }
#endif
    atomic_store_explicit(&o->outbox[source].entry[i], (ss_owner_entry_t)entry, memory_order_relaxed);
}
static ss_owner_hint_t hint_load(const struct ss_owner *o, unsigned source, unsigned i)
{
#ifdef SS_OWNER_RUNTIME_STORAGE
    if (SS_OWNER_SLOT_MASK >= SS_OWNER_SHORT_SLOTS)
        return atomic_load_explicit(&o->wide_outbox[source].entry[i], memory_order_relaxed);
#endif
    return atomic_load_explicit(&o->outbox[source].entry[i], memory_order_relaxed);
}
void ss_owner_publish(struct ss_owner *o, unsigned source, unsigned slot, unsigned priority)
{
    if (source >= SS_OWNER_SOURCES || slot >= SS_OWNER_SLOTS || priority >= SS_OWNER_PRIORITIES)
        return;
    struct ss_owner_inbox *in = &o->inbox;
    /* This source is the only writer of published[source] and limit[source]. */
    uint16_t n = atomic_load_explicit(&in->published[source], memory_order_relaxed);
    uint16_t limit = atomic_load_explicit(&in->limit[source], memory_order_relaxed);
    if ((uint16_t)(n - limit) >= SS_OWNER_RING) {
        /* Pairs with the owner's release of consumed[source], which follows
         * its reads of the entries below it, so entry n % SS_OWNER_RING is
         * free once n - consumed[source] < SS_OWNER_RING. */
        limit = atomic_load_explicit(&o->consumed[source], memory_order_acquire);
        atomic_store_explicit(&in->limit[source], limit, memory_order_relaxed);
    }
    if ((uint16_t)(n - limit) < SS_OWNER_RING) {
        hint_store(o, source, n % SS_OWNER_RING,
                   (ss_owner_hint_t)(slot | priority << SS_OWNER_SHIFT));
        atomic_store_explicit(&in->published[source], (uint16_t)(n + 1), memory_order_release);
    } else {
        /* The owner has not taken the last SS_OWNER_RING hints. The bit
         * precedes the count, so an owner that sees the count sees the bit. */
        atomic_fetch_or_explicit(&o->spill[priority][slot / 64],
                                 UINT64_C(1) << (slot % 64), memory_order_release);
        atomic_fetch_add_explicit(&in->spilled, 1, memory_order_release);
    }
    SS_KERNEL_PERTURB(SS_PERTURB_OWNER_PUBLISH);
    /* The backend completes DSB ISHST before the SGI write, so the owner's
     * exception entry, which takes the SGI, finds the hint. An SGI that is
     * already pending at the GIC is taken after this hint is visible too. */
    signal(o, priority);
}
#ifdef SS_OWNER_TEST_STATS
/* Host fixtures count inbox loads, outbox entry loads and spill exchanges;
 * production emits no hook. */
extern void ss_owner_test_scan(unsigned kind);
#define SCAN_STAT(kind) ss_owner_test_scan(kind)
#else
#define SCAN_STAT(kind) ((void)0)
#endif
static inline void detach(struct ss_owner *o, ss_owner_hint_t entry)
{
    unsigned slot = entry & SS_OWNER_SLOT_MASK, priority = entry >> SS_OWNER_SHIFT;
    o->detached[priority][slot / 64] |= UINT64_C(1) << (slot % 64);
    o->detached_bitmap |= 1u << priority;
}
static SS_WAKE_COLD void merge_spilled(struct ss_owner *o, uint32_t spilled)
{
    o->spilled_seen = spilled;
    for (unsigned p = 0; p < SS_OWNER_PRIORITIES; ++p)
        for (unsigned w = 0; w < SS_OWNER_WORDS; ++w)
            if (atomic_load_explicit(&o->spill[p][w], memory_order_relaxed)) {
                SCAN_STAT(2);
                uint64_t bits = atomic_exchange_explicit(&o->spill[p][w], 0,
                                                         memory_order_acquire);
                if (bits) {
                    o->detached[p][w] |= bits;
                    o->detached_bitmap |= 1u << p;
                }
            }
}
static inline bool inbox_published_changed(const struct ss_owner *o)
{
#if defined(__aarch64__) && !defined(SS_OWNER_TEST_STATS)
    /* Eight 16-bit counters occupy 16 aligned bytes; two 64-bit acquire loads
     * check all eight sources at once on AArch64 without tearing. */
    _Static_assert(SS_OWNER_SOURCES == 8u, "packed 16-byte inbox check expects 8 sources");
    const uint64_t *pub = (const uint64_t *)(const void *)o->inbox.published;
    const uint64_t *tak = (const uint64_t *)(const void *)o->taken;
    uint64_t p0, p1;
    __asm__ volatile("ldar %0, [%1]" : "=r"(p0) : "r"(pub) : "memory");
    __asm__ volatile("ldar %0, [%1]" : "=r"(p1) : "r"(pub + 1) : "memory");
    return ((p0 ^ tak[0]) | (p1 ^ tak[1])) != 0;
#else
    for (unsigned s = 0; s < SS_OWNER_SOURCES; ++s) {
        SCAN_STAT(0);
        if (atomic_load_explicit(&o->inbox.published[s], memory_order_acquire) != o->taken[s])
            return true;
    }
    return false;
#endif
}
static SS_WAKE_HOT void merge_sources(struct ss_owner *o)
{
    struct ss_owner_inbox *in = &o->inbox;
    for (unsigned s = 0; s < SS_OWNER_SOURCES; ++s) {
        SCAN_STAT(0);
        uint16_t n = atomic_load_explicit(&in->published[s], memory_order_acquire);
        uint16_t t = o->taken[s];
        if (n == t) continue;
        for (; t != n; ++t) {
            SCAN_STAT(1);
            detach(o, hint_load(o, s, t % SS_OWNER_RING));
        }
        o->taken[s] = n;
        atomic_store_explicit(&o->consumed[s], n, memory_order_release);
    }
}
static inline void merge(struct ss_owner *o)
{
#if defined(__aarch64__) && !defined(SS_OWNER_TEST_STATS)
    if (__builtin_expect(inbox_published_changed(o), 0))
        merge_sources(o);
#else
    merge_sources(o);
#endif
    SCAN_STAT(0);
    uint32_t spilled = atomic_load_explicit(&o->inbox.spilled, memory_order_acquire);
    if (__builtin_expect(spilled != o->spilled_seen, 0))
        merge_spilled(o, spilled);
}
static bool detached_present(const struct ss_owner *o, unsigned p)
{
    uint64_t present = 0;
    for (unsigned w = 0; w < SS_OWNER_WORDS; ++w) present |= o->detached[p][w];
    return present != 0;
}
static inline uint32_t detached_priorities(const struct ss_owner *o)
{
    return o->detached_bitmap;
}
static unsigned first_bit(uint64_t bits)
{ return (unsigned)__builtin_ctzll(bits); }
static SS_WAKE_HOT unsigned next_slot(struct ss_owner *o, unsigned p)
{
    unsigned c = o->cursor[p], w = c / 64, b = c % 64;
    uint64_t bits = o->detached[p][w] & (UINT64_MAX << b);
    for (unsigned i = 0; i < SS_OWNER_WORDS && !bits; ++i) {
        if (++w == SS_OWNER_WORDS) w = 0;
        bits = o->detached[p][w];
    }
    unsigned slot = w * 64 + first_bit(bits);
    o->detached[p][w] &= ~(UINT64_C(1) << (slot % 64));
    o->cursor[p] = (slot + 1) & (SS_OWNER_SLOTS - 1);
    if (!detached_present(o, p)) o->detached_bitmap &= ~(1u << p);
    return slot;
}
/* Fast path for the common single-hint cross-core wake: when no detached bits
 * or spilled hints exist and exactly one source published one entry, consume
 * and return it directly without touching detached[] or cursor[]. */
static inline bool take_single_hint(struct ss_owner *o, unsigned *slot_out, unsigned *prio_out)
{
#if defined(__aarch64__) && !defined(SS_OWNER_TEST_STATS)
    if (o->detached_bitmap) return false;
    const uint64_t *pub = (const uint64_t *)(const void *)o->inbox.published;
    const uint64_t *tak = (const uint64_t *)(const void *)o->taken;
    uint64_t p0, p1;
    __asm__ volatile("ldar %0, [%1]" : "=r"(p0) : "r"(pub) : "memory");
    __asm__ volatile("ldar %0, [%1]" : "=r"(p1) : "r"(pub + 1) : "memory");
    uint64_t d0 = p0 ^ tak[0], d1 = p1 ^ tak[1];
    if (!(d0 | d1)) return false;
    /* Exactly one 64-bit half changed and within it only one 16-bit lane changed. */
    if (d0 && d1) return false;
    uint64_t diff = d0 ? d0 : d1;
    unsigned lane = (unsigned)__builtin_ctzll(diff) >> 4;
    if (diff & ~(UINT64_C(0xffff) << (lane * 16))) return false;
    unsigned s = (d0 ? 0u : 4u) + lane;
    uint16_t t = o->taken[s];
    uint16_t n = (uint16_t)((d0 ? p0 : p1) >> (lane * 16));
    if ((uint16_t)(n - t) != 1u) return false;
    uint32_t spilled = atomic_load_explicit(&o->inbox.spilled, memory_order_acquire);
    if (__builtin_expect(spilled != o->spilled_seen, 0)) return false;
    ss_owner_hint_t entry = hint_load(o, s, t % SS_OWNER_RING);
    o->taken[s] = n;
    atomic_store_explicit(&o->consumed[s], n, memory_order_release);
    *slot_out = entry & SS_OWNER_SLOT_MASK;
    *prio_out = entry >> SS_OWNER_SHIFT;
    return true;
#else
    (void)o; (void)slot_out; (void)prio_out;
    return false;
#endif
}
SS_WAKE_HOT unsigned ss_owner_drain(struct ss_owner *o, ss_owner_inspect inspect, void *ctx)
{
    unsigned count = 0;
    unsigned single_slot, single_prio;
    if (take_single_hint(o, &single_slot, &single_prio)) {
        SS_KERNEL_PERTURB(SS_PERTURB_OWNER_DRAIN);
        SS_STACK_CALL(owner.inspect, inspect)(ctx, single_slot, single_prio);
        count = 1;
    } else {
        merge(o);
        SS_KERNEL_PERTURB(SS_PERTURB_OWNER_DRAIN);
    }
    for (; count < SS_OWNER_BATCH; ++count) {
        /* The cursor keeps a priority's sweep fair: a slot published again
         * behind it waits for the sweep to wrap. */
        if (count) merge(o);
        uint32_t priorities = detached_priorities(o);
        if (!priorities) break;
        unsigned p = 31u - (unsigned)__builtin_clz(priorities);
        SS_STACK_CALL(owner.inspect, inspect)(ctx, next_slot(o, p), p);
    }
    return count;
}
static inline bool unmerged(const struct ss_owner *o)
{
    if (inbox_published_changed(o)) return true;
    return atomic_load_explicit(&o->inbox.spilled, memory_order_acquire) != o->spilled_seen;
}
SS_WAKE_HOT bool ss_owner_has_pending(const struct ss_owner *o)
{
    return o->detached_bitmap != 0 || unmerged(o);
}
bool ss_owner_slot_pending(const struct ss_owner *o, unsigned slot)
{
    if (slot >= SS_OWNER_SLOTS) return false;
    uint64_t bit = UINT64_C(1) << (slot % 64);
    for (unsigned p = 0; p < SS_OWNER_PRIORITIES; ++p)
        if ((o->detached[p][slot / 64] & bit) ||
            (atomic_load_explicit(&o->spill[p][slot / 64], memory_order_acquire) & bit))
            return true;
    for (unsigned s = 0; s < SS_OWNER_SOURCES; ++s) {
        uint16_t n = atomic_load_explicit(&o->inbox.published[s], memory_order_acquire);
        for (uint16_t t = o->taken[s]; t != n; ++t)
            if ((hint_load(o, s, t % SS_OWNER_RING) & SS_OWNER_SLOT_MASK) == slot) return true;
    }
    return false;
}
int ss_owner_pending_top(const struct ss_owner *o)
{
    int top = -1;
    for (unsigned p = SS_OWNER_PRIORITIES; p-- > 0;) {
        if (detached_present(o, p)) { top = (int)p; break; }
        uint64_t present = 0;
        for (unsigned w = 0; w < SS_OWNER_WORDS; ++w)
            present |= atomic_load_explicit(&o->spill[p][w], memory_order_acquire);
        if (present) { top = (int)p; break; }
    }
    for (unsigned s = 0; s < SS_OWNER_SOURCES; ++s) {
        uint16_t n = atomic_load_explicit(&o->inbox.published[s], memory_order_acquire);
        for (uint16_t t = o->taken[s]; t != n; ++t) {
            int p = (int)(hint_load(o, s, t % SS_OWNER_RING) >> SS_OWNER_SHIFT);
            if (p > top) top = p;
        }
    }
    return top;
}
/* A continuation of hints signals at the band of the highest pending one, so
 * a target running a higher band keeps holding hints it could not run. */
void ss_owner_continue(struct ss_owner *o)
{
    int top = ss_owner_pending_top(o);
    if (top >= 0) signal(o, (unsigned)top);
}
static void descriptor_init(struct ss_owner_descriptor *d, void *task,
                            uint64_t i, bool admitted,
                            const struct ss_owner_retirement *retirement)
{
    atomic_init(&d->references, 0); atomic_init(&d->incarnation, i);
    d->task = task;
    d->retirement = retirement ? *retirement : (struct ss_owner_retirement){0};
    atomic_init(&d->admission, admitted);
}
void ss_owner_descriptor_init(struct ss_owner_descriptor *d, void *task, uint64_t i)
{ descriptor_init(d, task, i, true, NULL); }
void ss_owner_descriptor_init_closed(struct ss_owner_descriptor *d, uint64_t i,
                                     const struct ss_owner_retirement *retirement)
{ descriptor_init(d, NULL, i, false, retirement); }
static void notify_retirement(const struct ss_owner_descriptor *d)
{
    if (d->retirement.notify)
        SS_STACK_CALL(owner.retirement.notify, d->retirement.notify)(
            d->retirement.context, d->retirement.slot, d->retirement.retirement_owner);
}
bool ss_owner_pin(struct ss_owner_descriptor *d, uint64_t incarnation,
                  const struct ss_owner_backend *backend)
{
    atomic_fetch_add_explicit(&d->references, 1, memory_order_acq_rel);
    ss_owner_barrier(backend);
    if (atomic_load_explicit(&d->admission, memory_order_acquire) &&
        atomic_load_explicit(&d->incarnation, memory_order_acquire) == incarnation)
        return true;
    ss_owner_put(d); return false;
}
void ss_owner_put(struct ss_owner_descriptor *d)
{
    if (atomic_fetch_sub_explicit(&d->references, 1, memory_order_release) != 1)
        return;
    /* Pair with close's admission-store/DMB/reference-load. Without this
     * store-to-load barrier both sides can miss the last retirement event. */
    ss_owner_barrier(NULL);
    if (!atomic_load_explicit(&d->admission, memory_order_acquire)) notify_retirement(d);
}
void ss_owner_close(struct ss_owner_descriptor *d, const struct ss_owner_backend *b)
{
    atomic_store_explicit(&d->admission, 0, memory_order_release);
    ss_owner_barrier(b);
    if (ss_owner_references_retired(d)) notify_retirement(d);
}
bool ss_owner_references_retired(const struct ss_owner_descriptor *d)
{ return atomic_load_explicit(&d->references, memory_order_acquire) == 0; }
bool ss_owner_reopen(struct ss_owner_descriptor *d, void *task, uint64_t i,
                     bool owners_drained)
{
    if (!owners_drained || atomic_load_explicit(&d->admission, memory_order_acquire)
        || !ss_owner_references_retired(d)) return false;
    d->task = task;
    /* A metadata reader that recognizes this incarnation must also see the
     * slot initialization, even if its admission load raced the reopen. */
    atomic_store_explicit(&d->incarnation, i, memory_order_release);
    atomic_store_explicit(&d->admission, 1, memory_order_release);
    return true;
}
