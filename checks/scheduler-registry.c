/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../kernel/scheduler/freertos_registry.h"
#include <assert.h>
#include <stdio.h>
#include <pthread.h>

/* Handles are addresses of these stand-ins; the registry never dereferences them. */
static _Alignas(64) unsigned char tasks[1024][64];
static struct ss_kernel_registry r;
#ifdef SS_OWNER_RUNTIME_STORAGE
/* The image layout: the kernel binds the registry to storage it maps (kernel/scheduler/freertos.c). Here 128 slots. */
_Atomic unsigned ss_owner_slots = 128;
unsigned ss_owner_slot_shift = 7;
static struct ss_owner_descriptor descriptors[2][128];
static bool registered[2][128], mapped[2][128];
static void bind(struct ss_kernel_registry *registry)
{
    const unsigned i = registry != &r; /* r, or home()'s empty registry */
    registry->descriptor = descriptors[i];
    registry->registered = registered[i];
    registry->mapped = mapped[i];
}
#define ss_kernel_registry_init(registry, backend) (bind(registry), ss_kernel_registry_init(registry, backend))
#endif
static unsigned initialized;
static void count_init(void *context, unsigned slot, uint64_t incarnation)
{ (void)context; (void)slot; (void)incarnation; ++initialized; }

static unsigned home(void *task)
{
    /* The home slot is the slot a handle takes in an empty registry. */
    static struct ss_kernel_registry empty;
    ss_kernel_registry_init(&empty, NULL);
    return ss_kernel_handle_register(&empty, task, NULL, NULL);
}
static unsigned pin_slot(void *task)
{
    struct ss_kernel_pin pin;
    if (!ss_kernel_handle_pin(&r, task, &pin)) return SS_KERNEL_NO_SLOT;
    unsigned slot = pin.slot;
    assert(pin.descriptor == &r.descriptor[slot] && r.descriptor[slot].task == task);
    ss_kernel_handle_put(&pin);
    return slot;
}
static void retire(unsigned slot)
{
    assert(ss_kernel_handle_close(&r, slot));
    assert(ss_kernel_handle_retire(&r, slot, true));
}

/* Two handles with one home slot: lookups follow the chain across a tombstone. */
static void collision_chain(void)
{
    ss_kernel_registry_init(&r, NULL);
    unsigned a = 0, b = 1;
    while (home(tasks[b]) != home(tasks[a])) ++b;
    unsigned h = home(tasks[a]);
    assert(ss_kernel_handle_register(&r, tasks[a], NULL, NULL) == h);
    unsigned sb = ss_kernel_handle_register(&r, tasks[b], NULL, NULL);
    assert(sb == ((h + 1) & (SS_OWNER_SLOTS - 1)));
    assert(pin_slot(tasks[a]) == h && pin_slot(tasks[b]) == sb);
    assert(ss_kernel_handle_register(&r, tasks[a], NULL, NULL) == SS_KERNEL_NO_SLOT);
    retire(h);
    assert(r.descriptor[h].key == UINTPTR_MAX);
    assert(pin_slot(tasks[a]) == SS_KERNEL_NO_SLOT);
    assert(pin_slot(tasks[b]) == sb);
    /* The duplicate search continues past the tombstone and finds b. */
    assert(ss_kernel_handle_register(&r, tasks[b], NULL, NULL) == SS_KERNEL_NO_SLOT);
    /* A new handle with the same home reuses the tombstoned home slot. */
    unsigned c = b + 1;
    while (home(tasks[c]) != h) ++c;
    assert(ss_kernel_handle_register(&r, tasks[c], NULL, NULL) == h);
    assert(pin_slot(tasks[c]) == h && pin_slot(tasks[b]) == sb);
}

/* A recycled address maps to a new slot while the old slot is still reserved;
 * the old slot's late retirement never removes the new key. */
static void recycled_address(void)
{
    ss_kernel_registry_init(&r, NULL);
    unsigned old = ss_kernel_handle_register(&r, tasks[7], NULL, NULL);
    assert(old == home(tasks[7]));
    assert(ss_kernel_handle_close(&r, old));
    assert(ss_kernel_handle_unmap(&r, old, true));
    unsigned again = ss_kernel_handle_register(&r, tasks[7], NULL, NULL);
    assert(again != SS_KERNEL_NO_SLOT && again != old);
    assert(ss_kernel_handle_retire(&r, old, true));
    assert(pin_slot(tasks[7]) == again);
}

/* A lookup that pinned a closed slot holds a reference; registration skips
 * that slot instead of waiting for the reference. */
static void late_reference(void)
{
    ss_kernel_registry_init(&r, NULL);
    unsigned h = ss_kernel_handle_register(&r, tasks[3], NULL, NULL);
    retire(h);
    atomic_fetch_add(&r.descriptor[h].references, 1);
    unsigned c = 4;
    while (home(tasks[c]) != h) ++c;
    initialized = 0;
    unsigned slot = ss_kernel_handle_register(&r, tasks[c], count_init, NULL);
    assert(slot == ((h + 1) & (SS_OWNER_SLOTS - 1)) && initialized == 1);
    atomic_fetch_sub(&r.descriptor[h].references, 1);
    assert(pin_slot(tasks[c]) == slot);
}

/* A reader that saw an old key, then the slot's reuse, rejects the mapping
 * and releases its reference. */
static void stale_key(void)
{
    ss_kernel_registry_init(&r, NULL);
    unsigned h = ss_kernel_handle_register(&r, tasks[9], NULL, NULL);
    r.descriptor[h].task = tasks[10]; /* the reuse a racing reader can observe */
    struct ss_kernel_pin pin;
    assert(!ss_kernel_handle_pin(&r, tasks[9], &pin) && pin.slot == SS_KERNEL_NO_SLOT);
    assert(ss_owner_references_retired(&r.descriptor[h]));
}

/* Every slot fills; lookups of absent handles end, and every handle pins. */
static void full_table(void)
{
    ss_kernel_registry_init(&r, NULL);
    unsigned used[128] = {0}, homes = 0;
    for (unsigned i = 0; i < SS_OWNER_SLOTS; ++i) {
        unsigned slot = ss_kernel_handle_register(&r, tasks[i], NULL, NULL);
        assert(slot < SS_OWNER_SLOTS && !used[slot]++);
        homes += slot == home(tasks[i]);
    }
    assert(ss_kernel_handle_register(&r, tasks[SS_OWNER_SLOTS], NULL, NULL) == SS_KERNEL_NO_SLOT);
    assert(pin_slot(tasks[SS_OWNER_SLOTS]) == SS_KERNEL_NO_SLOT);
    for (unsigned i = 0; i < SS_OWNER_SLOTS; ++i) assert(pin_slot(tasks[i]) < SS_OWNER_SLOTS);
    printf("scheduler registry: %u of %u handles in a full table sit in their home slot\n",
           homes, SS_OWNER_SLOTS);
    /* Line-spaced handles must spread: a hash of the low address bits alone
     * put 16 of these 128 in their home slot, so most lookups probed. */
    assert(homes >= SS_OWNER_SLOTS * 3 / 4);
}

/* A metadata reader can stall indefinitely without preserving a descriptor
 * reference. The writer closes, initializes and reopens this very slot while
 * the reader is stopped between its validation and the sampled loads. */
static _Atomic unsigned sample_priority, sample_execution;
static _Atomic uint64_t sample_affinity;
static const struct ss_kernel_metadata_fields sample_fields = {
    &sample_priority, &sample_affinity, &sample_execution
};
static pthread_barrier_t entered, resume;
static _Thread_local bool pause_sample;
static unsigned sample_slot;
static uint64_t old_incarnation;

void ss_kernel_test_metadata_reuse(void)
{
    if (pause_sample) {
        pthread_barrier_wait(&entered);
        pthread_barrier_wait(&resume);
    }
}

static void initialize_sample(void *context, unsigned slot, uint64_t incarnation)
{
    (void)context;
    (void)slot;
    atomic_store_explicit(&sample_priority, (unsigned)incarnation, memory_order_release);
    atomic_store_explicit(&sample_execution, (unsigned)(incarnation + 1), memory_order_release);
    atomic_store_explicit(&sample_affinity, ~incarnation, memory_order_release);
}

static void *read_retired_sample(void *unused)
{
    (void)unused;
    pause_sample = true;
    unsigned priority = 0, execution = 0;
    uint64_t affinity = 0;
    assert(!ss_kernel_read_metadata(&r.descriptor[sample_slot], old_incarnation,
                                    sample_fields, &priority, &affinity, &execution));
    assert(priority == 0 && execution == 0 && affinity == 0);
    return NULL;
}

static void metadata_across_reuse(void)
{
    ss_kernel_registry_init(&r, NULL);
    sample_slot = ss_kernel_handle_register(&r, tasks[1], initialize_sample, NULL);
    assert(sample_slot < SS_OWNER_SLOTS);
    struct ss_owner_descriptor *d = &r.descriptor[sample_slot];
    old_incarnation = atomic_load(&d->incarnation);
    assert(!pthread_barrier_init(&entered, NULL, 2));
    assert(!pthread_barrier_init(&resume, NULL, 2));
    pthread_t reader;
    assert(!pthread_create(&reader, NULL, read_retired_sample, NULL));
    pthread_barrier_wait(&entered);
    assert(!atomic_load(&d->references));
    retire(sample_slot);
    unsigned priority, execution;
    uint64_t affinity;
    assert(!ss_kernel_read_metadata(d, old_incarnation, sample_fields, &priority, &affinity, &execution));
    assert(ss_kernel_handle_register(&r, tasks[1], initialize_sample, NULL) == sample_slot);
    uint64_t next = atomic_load(&d->incarnation);
    assert(next != old_incarnation);
    assert(ss_kernel_read_metadata(d, next, sample_fields, &priority, &affinity, &execution));
    assert(priority == next && execution == next + 1 && affinity == ~next);
    pthread_barrier_wait(&resume);
    assert(!pthread_join(reader, NULL));
    pthread_barrier_destroy(&entered);
    pthread_barrier_destroy(&resume);
    retire(sample_slot);
}

static void late_pin_at_reopen(void *context, unsigned slot, uint64_t incarnation)
{
    (void)context;
    assert(incarnation == UINT64_MAX);
    atomic_fetch_add(&r.descriptor[slot].references, 1);
}

static void exhausted_incarnations(void)
{
    ss_kernel_registry_init(&r, NULL);
    unsigned slot = ss_kernel_handle_register(&r, tasks[1], NULL, NULL);
    retire(slot);
    r.next_incarnation = UINT64_MAX;
    /* A late reference consumes the last incarnation on a tombstone. The
     * search may reach a second free slot but it must never wrap to one. */
    assert(ss_kernel_handle_register(&r, tasks[1], late_pin_at_reopen, NULL) == SS_KERNEL_NO_SLOT);
    atomic_fetch_sub(&r.descriptor[slot].references, 1);
    assert(!r.next_incarnation);
    assert(ss_kernel_handle_register(&r, tasks[1], NULL, NULL) == SS_KERNEL_NO_SLOT);
}

/* A growing kernel's registry (ss_kernel_registry_extend, ss_kernel_registry_sparse): blocks of 32, 32 and 64
 * slots each take keys from zero up to half their slots, a lookup finds every key, and retired tombstones return
 * to zero at the end of their runs, so a second round finds the same room. */
#ifdef SS_OWNER_RUNTIME_STORAGE
static void sparse_blocks(void)
{
    ss_kernel_registry_init(&r, NULL);
    r.first = 32;
    ss_kernel_registry_sparse(&r);
    static unsigned slots[2][64];
    for (unsigned round = 0; round < 2; ++round) {
        unsigned count = 0, in_block[3] = {0};
        for (unsigned i = 0; i < 1024; ++i) {
            unsigned slot = ss_kernel_handle_register(&r, tasks[(i * 7 + round * 512) % 1024], NULL, NULL);
            if (slot == SS_KERNEL_NO_SLOT) continue;
            assert(count < 64);
            slots[round][count++] = slot;
            ++in_block[slot < 32 ? 0 : slot < 64 ? 1 : 2];
        }
        assert(count == 64 && in_block[0] == 16 && in_block[1] == 16 && in_block[2] == 32);
        for (unsigned i = 0; i < 64; ++i)
            assert(pin_slot(r.descriptor[slots[round][i]].task) == slots[round][i]);
        for (unsigned i = 0; i < 64; ++i) retire(slots[round][i]);
        for (unsigned i = 0; i < SS_OWNER_SLOTS; ++i) assert(!r.descriptor[i].key);
        assert(!r.used[0] && !r.used[1] && !r.used[2]);
    }
}
#endif

int main(void)
{
    assert(sizeof(struct ss_owner_descriptor) == 64 && _Alignof(struct ss_owner_descriptor) == 64);
    collision_chain();
    recycled_address();
    late_reference();
    stale_key();
    full_table();
    metadata_across_reuse();
    exhausted_incarnations();
#ifdef SS_OWNER_RUNTIME_STORAGE
    sparse_blocks();
    puts("scheduler registry, image storage: the above and half-filled growth blocks pass");
#else
    puts("scheduler registry: home slots, collision chains, tombstones, recycled addresses, "
         "stale keys and concurrent metadata reuse pass");
#endif
}
