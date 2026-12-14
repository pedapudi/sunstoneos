/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../../include/sunstone_stack_callbacks.h"
#include "freertos_registry.h"

_Static_assert(ATOMIC_POINTER_LOCK_FREE == 2, "native handle-key loads required");
#define TOMBSTONE UINTPTR_MAX

static uint64_t handle_mix(uintptr_t handle)
{
    /* Task control blocks are line-aligned and equally spaced in static arrays.
     * Rotate off the cache-line alignment bits before multiplying by the golden
     * ratio so the top bits see unit steps across every base address. */
    uint64_t key = (uint64_t)handle;
    uint64_t rotated = (key >> 6) | (key << 58);
    return rotated * UINT64_C(0x9e3779b97f4a7c15);
}

/* Block b of the slots: [base, base + length), with the boot count as block 0
 * and each later block as long as all before it. A fixed table is one block, so
 * a lookup there reads no registry field besides the descriptors. */
#ifdef SS_OWNER_RUNTIME_STORAGE
#define FIRST(r) ((r)->first)
#else
#define FIRST(r) ((void)(r), SS_OWNER_SLOTS)
#endif
struct block { unsigned base, length; };
static bool next_block(const struct ss_kernel_registry *r, struct block *b)
{
    unsigned base = b->base + b->length;
    if (base >= SS_OWNER_SLOTS) return false;
    *b = (struct block){ base, base ? base : FIRST(r) };
    return true;
}
static unsigned block_index(const struct ss_kernel_registry *r, unsigned slot)
{
    return slot < FIRST(r) ? 0 : 32u - (unsigned)__builtin_clz(slot / FIRST(r));
}
static unsigned block_slot(struct block b, uint64_t mix, unsigned n)
{
    unsigned bits = (unsigned)__builtin_ctz(b.length);
    unsigned home = bits ? (unsigned)(mix >> (64u - bits)) : 0;
    return b.base + ((home + n) & (b.length - 1));
}

static void init_range(struct ss_kernel_registry *r, unsigned from, unsigned to)
{
    for (unsigned i = from; i < to; ++i) {
        struct ss_owner_retirement retirement = { r->notify, r->context, i, r->coordinator };
        ss_owner_descriptor_init_closed(&r->descriptor[i], 0, &retirement);
        atomic_init(&r->descriptor[i].key, 0);
        r->registered[i] = r->mapped[i] = false;
    }
}

void ss_kernel_registry_init(struct ss_kernel_registry *r,
                             const struct ss_owner_backend *backend)
{
    ss_kernel_registry_init_retirement(r, backend, NULL, NULL, 0);
}
void ss_kernel_registry_init_retirement(struct ss_kernel_registry *r,
    const struct ss_owner_backend *backend,
    void (*notify)(void *, unsigned, unsigned), void *context, unsigned coordinator)
{
    r->backend = backend;
    r->next_incarnation = 1;
#ifdef SS_OWNER_RUNTIME_STORAGE
    r->first = SS_OWNER_SLOTS;
#endif
    r->sparse = false;
    for (unsigned i = 0; i < sizeof r->used / sizeof r->used[0]; ++i) r->used[i] = 0;
    r->notify = notify;
    r->context = context;
    r->coordinator = coordinator;
    init_range(r, 0, FIRST(r));
}
void ss_kernel_registry_extend(struct ss_kernel_registry *r, unsigned from, unsigned to)
{
    init_range(r, from, to);
}
void ss_kernel_registry_sparse(struct ss_kernel_registry *r)
{
    r->sparse = true;
}

unsigned ss_kernel_handle_register(struct ss_kernel_registry *r, void *task,
                                    ss_kernel_slot_init initialize, void *context)
{
    uintptr_t handle = (uintptr_t)task;
    if (!handle || handle == TOMBSTONE || !r->next_incarnation)
        return SS_KERNEL_NO_SLOT;
    const uint64_t mix = handle_mix(handle);
    /* A mapped key's chain from its home slot holds no zero key, because keys
     * never return to zero. The duplicate search can stop at the first zero. */
    for (struct block b = {0, 0}; next_block(r, &b);)
        for (unsigned n = 0; n < b.length; ++n) {
            uintptr_t key = atomic_load_explicit(&r->descriptor[block_slot(b, mix, n)].key, memory_order_acquire);
            if (key == handle) return SS_KERNEL_NO_SLOT;
            if (!key) break;
        }
    /* Take the first free slot on a chain, from the first block. A lookup that
     * saw a retired key can briefly increment a closed slot's references before
     * rejecting admission. Skip such a slot without spinning inside administration. */
    for (struct block b = {0, 0}; next_block(r, &b);) {
        const unsigned index = block_index(r, b.base);
        const bool room = r->used[index] < (r->sparse ? b.length / 2u : b.length);
        for (unsigned n = 0; n < b.length; ++n) {
            unsigned slot = block_slot(b, mix, n);
            struct ss_owner_descriptor *d = &r->descriptor[slot];
            bool end = !atomic_load_explicit(&d->key, memory_order_relaxed);
            if (end && room && !r->registered[slot] && !ss_owner_references_retired(d)) {
                /* A lookup that saw this slot's key before it returned to zero
                 * still holds a reference. Make it a tombstone again and go on. */
                atomic_store_explicit(&d->key, TOMBSTONE, memory_order_relaxed);
                ++r->used[index];
                end = false;
                continue;
            }
            if (r->registered[slot] || !ss_owner_references_retired(d) || (end && !room)) {
                if (end) break;
                continue;
            }
            if (!r->next_incarnation) return SS_KERNEL_NO_SLOT;
            uint64_t incarnation = r->next_incarnation++;
            if (initialize) SS_STACK_CALL(registry.initialize, initialize)(context, slot, incarnation);
            if (!ss_owner_reopen(d, task, incarnation, true)) {
                if (end) break;
                continue;
            }
            r->registered[slot] = r->mapped[slot] = true;
            r->used[index] += end;
            atomic_store_explicit(&d->key, handle, memory_order_release);
            return slot;
        }
    }
    return SS_KERNEL_NO_SLOT;
}

bool ss_kernel_handle_pin_with(struct ss_kernel_registry *r,
                               const struct ss_owner_backend *backend, void *task,
                               struct ss_kernel_pin *out)
{
    uintptr_t handle = (uintptr_t)task;
    *out = (struct ss_kernel_pin){ .slot = SS_KERNEL_NO_SLOT };
    if (!handle || handle == TOMBSTONE) return false;
    const uint64_t mix = handle_mix(handle);
    for (struct block b = {0, 0}; next_block(r, &b);)
        for (unsigned n = 0; n < b.length; ++n) {
            unsigned slot = block_slot(b, mix, n);
            struct ss_owner_descriptor *d = &r->descriptor[slot];
            uintptr_t key = atomic_load_explicit(&d->key, memory_order_acquire);
            if (!key) break;
            if (key != handle) continue;
            uint64_t incarnation = atomic_load_explicit(&d->incarnation, memory_order_acquire);
            if (!ss_owner_pin(d, incarnation, backend)) return false;
            /* A reader can see an old key followed by the slot's reuse for another
             * handle. The pointer is inspected only after pin; retirement cannot
             * replace it while the pin remains held. A mismatching mapping never
             * touches a TCB. */
            if (d->task != task) {
                ss_owner_put(d);
                return false;
            }
            *out = (struct ss_kernel_pin){ d, slot, incarnation };
            return true;
        }
    return false;
}

bool ss_kernel_handle_pin(struct ss_kernel_registry *r, void *task,
                          struct ss_kernel_pin *out)
{
    return ss_kernel_handle_pin_with(r, r->backend, task, out);
}

void ss_kernel_handle_put(struct ss_kernel_pin *pin)
{
    if (pin->descriptor) ss_owner_put(pin->descriptor);
    *pin = (struct ss_kernel_pin){ .slot = SS_KERNEL_NO_SLOT };
}

static bool observes(const struct ss_owner_descriptor *d, uint64_t incarnation)
{
    /* When this load sees a reopened slot, the corresponding incarnation
     * store precedes it and cannot be mistaken for the preceding lifetime. */
    return atomic_load_explicit(&d->admission, memory_order_acquire) &&
           atomic_load_explicit(&d->incarnation, memory_order_acquire) == incarnation;
}

bool ss_kernel_read_metadata(const struct ss_owner_descriptor *d, uint64_t incarnation,
                             struct ss_kernel_metadata_fields fields, unsigned *priority,
                             uint64_t *affinity, unsigned *execution)
{
    if (!observes(d, incarnation)) return false;
#ifdef SS_KERNEL_TEST_METADATA_REUSE
    extern void ss_kernel_test_metadata_reuse(void);
    ss_kernel_test_metadata_reuse();
#endif
    unsigned p = atomic_load_explicit(fields.priority, memory_order_acquire);
    uint64_t a = atomic_load_explicit(fields.affinity, memory_order_acquire);
    unsigned e = atomic_load_explicit(fields.execution, memory_order_acquire);
    /* Seeing even one release-store from a later lifetime makes the old
     * close happen-before this admission check. It must see either a closed
     * slot or a newer incarnation. No retiring task waits for observation. */
    if (!observes(d, incarnation)) return false;
    *priority = p;
    *affinity = a;
    *execution = e;
    return true;
}

bool ss_kernel_handle_close(struct ss_kernel_registry *r, unsigned slot)
{
    if (slot >= SS_OWNER_SLOTS || !r->registered[slot]) return false;
    ss_owner_close(&r->descriptor[slot], r->backend);
    return true;
}

bool ss_kernel_handle_unmap(struct ss_kernel_registry *r, unsigned slot,
                             bool owners_drained)
{
    if (slot >= SS_OWNER_SLOTS || !r->registered[slot] || !owners_drained)
        return false;
    struct ss_owner_descriptor *d = &r->descriptor[slot];
    if (atomic_load_explicit(&d->admission, memory_order_acquire) ||
        !ss_owner_references_retired(d)) return false;
    if (!r->mapped[slot]) return true;
    if (atomic_load_explicit(&d->key, memory_order_relaxed) != (uintptr_t)d->task)
        return false;
    atomic_store_explicit(&d->key, TOMBSTONE, memory_order_release);
    r->mapped[slot] = false;
    return true;
}

bool ss_kernel_handle_retire(struct ss_kernel_registry *r, unsigned slot,
                             bool owners_drained)
{
    if (!ss_kernel_handle_unmap(r, slot, owners_drained)) return false;
    r->registered[slot] = false;
    /* A retired tombstone followed by zero lies on no mapped key's chain: a
     * chain holds no zero. Return it to zero, and the retired tombstones
     * before it; a lookup that misses then ends sooner. */
    const unsigned index = block_index(r, slot);
    const unsigned base = index ? FIRST(r) << (index - 1u) : 0, length = index ? base : FIRST(r);
    unsigned at = slot - base;
    while (atomic_load_explicit(&r->descriptor[base + ((at + 1u) & (length - 1u))].key,
                                memory_order_relaxed) == 0 && length > 1u) {
        struct ss_owner_descriptor *d = &r->descriptor[base + at];
        if (r->registered[base + at] || atomic_load_explicit(&d->key, memory_order_relaxed) != TOMBSTONE)
            break;
        atomic_store_explicit(&d->key, 0, memory_order_release);
        --r->used[index];
        at = (at - 1u) & (length - 1u);
    }
    return true;
}
