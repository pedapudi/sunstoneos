/* SPDX-License-Identifier: MIT */
#include "pvr_vk_sync.h"
#include <string.h>

struct sync_slot {
    uint64_t id;
    struct pvr_job_sync handle;
    struct pvr_vk_sync_block *block;
    enum pvr_sync_kind kind;
    unsigned binding;
};
struct pvr_vk_sync_block {
    struct pvr_vk_sync_block *next;
    struct umem_buf allocation;
    struct pvr_vk_sync_store *store;
    size_t live;
    struct sync_slot slots[];
};
#define SLOTS ((UMEM_PAGE - sizeof(struct pvr_vk_sync_block)) / sizeof(struct sync_slot))
_Static_assert(SLOTS > 0, "a metadata page holds sync handles");

/* The single GPU worker issues disjoint generations across all spaces. The
 * low part selects one candidate per page. Even a recycled page or a fresh
 * space cannot accidentally accept an old application handle. */
static uint64_t generation;

static int lost(const struct pvr_vk_sync_store *s)
{ return !s || !s->set || !s->set->heap || s->set->failed || s->set->heap->failed; }

static struct sync_slot *find(const struct pvr_vk_sync_store *s, uint64_t id)
{
    if (!id || !s) return NULL;
    for (struct pvr_vk_sync_block *b = s->blocks; b; b = b->next) {
        struct sync_slot *slot = &b->slots[id % SLOTS];
        if (slot->id == id) return slot;
    }
    return NULL;
}

struct pvr_job_sync *pvr_vk_sync_lookup(const struct pvr_vk_sync_store *s, uint64_t id)
{
    struct sync_slot *slot = find(s, id);
    return slot ? &slot->handle : NULL;
}

int pvr_vk_sync_binary_status(const struct pvr_vk_sync_store *s, uint64_t id)
{
    if (lost(s)) return SS_GPU_VK_LOST;
    if (!id) return SS_GPU_VK_OK;
    struct sync_slot *slot = find(s, id);
    if (!slot || slot->kind != PVR_SYNC_BINARY) return SS_GPU_VK_REFUSED;
    return !slot->binding && pvr_job_sync_value(slot->handle) ? SS_GPU_VK_OK : SS_GPU_VK_PENDING;
}

static void *allocate(struct pvr_vk_sync_store *s, size_t bytes, struct umem_buf *allocation)
{
    struct umem *u = s->set->heap->ledger;
    const struct umem_request request = {.bytes = bytes, .owner = UMEM_OWNER_KERNEL,
                                         .policy = UMEM_WB, .flags = UMEM_RAW};
    if (umem_alloc(u, &request, allocation) != UMEM_OK) return NULL;
    void *cpu = u->hooks.phys_to_virt ? u->hooks.phys_to_virt(u->hooks.ctx, allocation->base) :
                                       (void *)(uintptr_t)allocation->base;
    if (cpu && umem_touch(u, allocation) == UMEM_OK) return cpu;
    if (umem_free(u, allocation) != UMEM_OK) s->set->failed = 1;
    return NULL;
}

static int reclaim(struct pvr_vk_sync_store *s)
{
    struct pvr_vk_sync_block **link = &s->blocks;
    while (*link) {
        struct pvr_vk_sync_block *b = *link;
        if (b->live) { link = &b->next; continue; }
        struct pvr_vk_sync_block *next = b->next;
        struct umem_buf mem = b->allocation;
        if (umem_free(s->set->heap->ledger, &mem) != UMEM_OK) {
            s->set->failed = 1;
            return 0;
        }
        *link = next;
    }
    return 1;
}

static int allocation_failure(const struct pvr_vk_sync_store *s)
{ return lost(s) ? SS_GPU_VK_LOST : SS_GPU_VK_NO_MEMORY; }

static int create(struct pvr_vk_sync_store *s, const struct ss_gpu_vk_sync *request, uint64_t *id)
{
    if (request->timeline > 1 || (!request->timeline && request->value > 1)) return SS_GPU_VK_REFUSED;
    if (generation >= UINT64_MAX / SLOTS - 1) return SS_GPU_VK_NO_MEMORY;
    struct pvr_vk_sync_block *b = s->blocks;
    while (b && b->live == SLOTS) b = b->next;
    if (!b) {
        struct umem_buf mem;
        b = allocate(s, UMEM_PAGE, &mem);
        if (!b) return allocation_failure(s);
        memset(b, 0, UMEM_PAGE);
        b->next = s->blocks; b->allocation = mem; b->store = s;
        s->blocks = b;
    }
    struct sync_slot *slot = b->slots;
    while (slot->handle.payload) ++slot;
    slot->block = b;
    slot->kind = request->timeline ? PVR_SYNC_TIMELINE : PVR_SYNC_BINARY;
    if (!pvr_job_sync_create(s->set, &slot->handle, slot->kind, request->value)) {
        (void)reclaim(s);
        return allocation_failure(s);
    }
    ++b->live;
    *id = slot->id = ++generation * SLOTS + (uint64_t)(slot - b->slots);
    return SS_GPU_VK_OK;
}

static void release_slot(struct sync_slot *slot)
{
    pvr_job_sync_drop(&slot->handle);
    --slot->block->live;
}

static void release_binding(void *data)
{
    struct sync_slot *slot = data;
    slot->binding = 0;
    if (!slot->id) {
        struct pvr_vk_sync_store *s = slot->block->store;
        release_slot(slot);
        (void)reclaim(s);
    }
}

static int drop(struct pvr_vk_sync_store *s, struct sync_slot *slot)
{
    slot->id = 0;
    /* An unaccepted submission still owns the address used to install its
     * signal. Invalidate the public ID now and retire its slot at acceptance
     * or on proved cancellation. The GPU's references outlive the slot. */
    if (!slot->binding) release_slot(slot);
    if (!reclaim(s) || !pvr_job_sync_collect(s->set)) return SS_GPU_VK_LOST;
    return SS_GPU_VK_OK;
}

static int waits(struct pvr_vk_sync_store *s, const struct ss_gpu_vk_sync *req,
                 struct pvr_job_sync_point *out, int *ready)
{
    if (req->count > SIZE_MAX / sizeof(*req->points) || (req->count && !req->points) || req->wait_any > 1)
        return SS_GPU_VK_REFUSED;
    *ready = !req->wait_any || !req->count;
    for (size_t i = 0; i < req->count; ++i) {
        struct sync_slot *slot = find(s, req->points[i].id);
        if (!slot) return SS_GPU_VK_REFUSED;
        if (out && slot->binding) return SS_GPU_VK_PENDING;
        struct pvr_job_sync_point pt = {slot->handle, req->points[i].value};
        if (out) out[i] = pt;
        int reached = !slot->binding && pvr_job_sync_reached(pt);
        if (req->wait_any ? reached : !reached) *ready = req->wait_any;
    }
    return SS_GPU_VK_OK;
}

static int join(struct pvr_vk_sync_store *s, const struct ss_gpu_vk_sync *req, struct sync_slot *dst)
{
    if (req->wait_any || req->count > SIZE_MAX / sizeof(struct pvr_job_sync_point) ||
        (req->count && !req->points)) return SS_GPU_VK_REFUSED;
    struct pvr_job_sync_point one;
    struct umem_buf storage = {0};
    struct pvr_job_sync_point *points = &one;
    if (req->count > 1) {
        points = allocate(s, req->count * sizeof(*points), &storage);
        if (!points) return allocation_failure(s);
    }
    int ready;
    int status = waits(s, req, points, &ready);
    if (status == SS_GPU_VK_OK &&
        !pvr_job_sync_join(s->set, points, req->count, &dst->handle, req->value)) status = allocation_failure(s);
    if (storage.cell && umem_free(s->set->heap->ledger, &storage) != UMEM_OK) {
        s->set->failed = 1;
        return SS_GPU_VK_LOST;
    }
    return status;
}

int pvr_vk_sync_dispatch(struct pvr_vk_sync_store *s, const struct ss_gpu_vk_request *r, struct ss_gpu_vk_reply *reply)
{
    if (lost(s)) return SS_GPU_VK_LOST;
    if (!r || !reply) return SS_GPU_VK_REFUSED;
    if (s->set->heap->publishing) return SS_GPU_VK_PENDING;
    if (r->op == SS_GPU_VK_SYNC_CREATE) return create(s, &r->sync, &reply->id);
    if (r->op == SS_GPU_VK_SYNC_WAIT) {
        int ready;
        int status = waits(s, &r->sync, NULL, &ready);
        return status == SS_GPU_VK_OK && !ready ? SS_GPU_VK_PENDING : status;
    }
    struct sync_slot *dst = find(s, r->id);
    if (!dst) return SS_GPU_VK_REFUSED;
    if (dst->binding && r->op != SS_GPU_VK_SYNC_DROP && r->op != SS_GPU_VK_SYNC_VALUE)
        return SS_GPU_VK_PENDING;
    switch (r->op) {
    case SS_GPU_VK_SYNC_DROP: return drop(s, dst);
    case SS_GPU_VK_SYNC_RESET:
        if (dst->kind != PVR_SYNC_BINARY) return SS_GPU_VK_REFUSED;
        return pvr_job_sync_reset(&dst->handle) ? SS_GPU_VK_OK : allocation_failure(s);
    case SS_GPU_VK_SYNC_MOVE: {
        struct sync_slot *src = find(s, r->sync.source);
        if (!src || src == dst || src->kind != PVR_SYNC_BINARY || dst->kind != PVR_SYNC_BINARY)
            return SS_GPU_VK_REFUSED;
        if (src->binding) return SS_GPU_VK_PENDING;
        return pvr_job_sync_move(&dst->handle, &src->handle) ? SS_GPU_VK_OK : allocation_failure(s);
    }
    case SS_GPU_VK_SYNC_VALUE:
        reply->value = pvr_job_sync_value(dst->handle);
        return SS_GPU_VK_OK;
    case SS_GPU_VK_SYNC_SIGNAL:
        if (dst->kind == PVR_SYNC_TIMELINE && r->sync.value <= pvr_job_sync_value(dst->handle))
            return SS_GPU_VK_REFUSED;
        return pvr_job_sync_signal(s->set, &dst->handle, r->sync.value) ? SS_GPU_VK_OK : allocation_failure(s);
    case SS_GPU_VK_SYNC_JOIN: return join(s, &r->sync, dst);
    default: return SS_GPU_VK_REFUSED;
    }
}

int pvr_vk_sync_bind_after(struct pvr_vk_sync_store *s, uint64_t wait_id, uint64_t signal_id,
                           const struct pvr_job_sync_refs *previous,
                           struct pvr_job_stage *stage, struct pvr_job_sync_refs *refs)
{
    if (lost(s)) return SS_GPU_VK_LOST;
    struct sync_slot *wait = find(s, wait_id), *signal = find(s, signal_id);
    if (!stage || !refs || refs->wait.payload || refs->signal.payload ||
        (wait_id && (!wait || wait->kind != PVR_SYNC_BINARY)) ||
        (signal_id && (!signal || signal->kind != PVR_SYNC_BINARY))) return SS_GPU_VK_REFUSED;
    /* A combined kick captures both stages before publishing either. Fragment
     * can depend on the geometry signal whose generation is still private. */
    if (signal && previous && previous->destination == &signal->handle) return SS_GPU_VK_REFUSED;
    const int follows = wait && previous && previous->destination == &wait->handle;
    if ((wait && wait->binding && !follows) || (signal && signal->binding)) return SS_GPU_VK_PENDING;
    struct pvr_job_sync input = follows ? previous->signal : wait ? wait->handle : (struct pvr_job_sync){0};
    if (pvr_job_sync_bind(s->set, input,
                          signal ? &signal->handle : NULL, stage, refs)) {
        if (signal) {
            signal->binding = 1;
            refs->release_destination = release_binding;
            refs->destination_owner = signal;
        }
        return SS_GPU_VK_OK;
    }
    if (lost(s)) return SS_GPU_VK_LOST;
    if (s->set->heap->publishing || s->set->heap->end_dirty) return SS_GPU_VK_PENDING;
    return allocation_failure(s);
}

int pvr_vk_sync_bind(struct pvr_vk_sync_store *s, uint64_t wait_id, uint64_t signal_id,
                     struct pvr_job_stage *stage, struct pvr_job_sync_refs *refs)
{
    return pvr_vk_sync_bind_after(s, wait_id, signal_id, NULL, stage, refs);
}

int pvr_vk_sync_store_empty(const struct pvr_vk_sync_store *s)
{ return s && !s->blocks; }

int pvr_vk_sync_store_finish_stopped(struct pvr_vk_sync_store *s)
{
    if (!s || !s->set || !s->set->heap) return 0;
    for (struct pvr_vk_sync_block *b = s->blocks; b; b = b->next)
        for (size_t i = 0; i < SLOTS; ++i) if (b->slots[i].binding) return 0;
    for (struct pvr_vk_sync_block *b = s->blocks; b; b = b->next) {
        for (size_t i = 0; i < SLOTS; ++i) {
            pvr_job_sync_drop(&b->slots[i].handle);
            b->slots[i].id = 0;
        }
        b->live = 0;
    }
    return reclaim(s);
}
