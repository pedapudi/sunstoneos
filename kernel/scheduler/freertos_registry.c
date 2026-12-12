/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../../include/sunstone_stack_callbacks.h"
#include "freertos_registry.h"

_Static_assert(ATOMIC_POINTER_LOCK_FREE == 2, "native handle-key loads required");
#define TOMBSTONE UINTPTR_MAX

static unsigned handle_hash(uintptr_t handle)
{
    /* Task control blocks are line-aligned and equally spaced in static arrays.
     * Rotate off the cache-line alignment bits before multiplying by the golden
     * ratio so the top bits see unit steps across every base address. */
    uint64_t key = (uint64_t)handle;
    uint64_t rotated = (key >> 6) | (key << 58);
    uint64_t mixed = rotated * UINT64_C(0x9e3779b97f4a7c15);
    return SS_OWNER_SHIFT ? (unsigned)(mixed >> (64u - SS_OWNER_SHIFT)) : 0;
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
    for (unsigned i = 0; i < SS_OWNER_SLOTS; ++i) {
        struct ss_owner_retirement retirement = { notify, context, i, coordinator };
        ss_owner_descriptor_init_closed(&r->descriptor[i], 0, &retirement);
        atomic_init(&r->descriptor[i].key, 0);
        r->registered[i] = r->mapped[i] = false;
    }
}

unsigned ss_kernel_handle_register(struct ss_kernel_registry *r, void *task,
                                    ss_kernel_slot_init initialize, void *context)
{
    uintptr_t handle = (uintptr_t)task;
    if (!handle || handle == TOMBSTONE || !r->next_incarnation)
        return SS_KERNEL_NO_SLOT;
    unsigned hash = handle_hash(handle), chain = SS_OWNER_SLOTS;
    /* A mapped key's chain from its home slot holds no zero key, because keys
     * never return to zero. The duplicate search can stop at the first zero. */
    for (unsigned n = 0; n < SS_OWNER_SLOTS; ++n) {
        unsigned slot = (hash + n) & (SS_OWNER_SLOTS - 1);
        uintptr_t key = atomic_load_explicit(&r->descriptor[slot].key, memory_order_acquire);
        if (key == handle) return SS_KERNEL_NO_SLOT;
        if (!key) { chain = n + 1; break; }
    }
    /* Take the first free slot on the chain. A lookup that saw a retired key
     * can briefly increment a closed slot's references before rejecting
     * admission. Skip such a slot without spinning inside administration. */
    for (unsigned n = 0; n < chain; ++n) {
        unsigned slot = (hash + n) & (SS_OWNER_SLOTS - 1);
        struct ss_owner_descriptor *d = &r->descriptor[slot];
        if (r->registered[slot] || !ss_owner_references_retired(d))
            continue;
        if (!r->next_incarnation) return SS_KERNEL_NO_SLOT;
        uint64_t incarnation = r->next_incarnation++;
        if (initialize) SS_STACK_CALL(registry.initialize, initialize)(context, slot, incarnation);
        if (!ss_owner_reopen(d, task, incarnation, true)) continue;
        r->registered[slot] = r->mapped[slot] = true;
        atomic_store_explicit(&d->key, handle, memory_order_release);
        return slot;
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
    unsigned hash = handle_hash(handle);
    for (unsigned n = 0; n < SS_OWNER_SLOTS; ++n) {
        unsigned slot = (hash + n) & (SS_OWNER_SLOTS - 1);
        struct ss_owner_descriptor *d = &r->descriptor[slot];
        uintptr_t key = atomic_load_explicit(&d->key, memory_order_acquire);
        if (!key) return false;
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
    return true;
}
