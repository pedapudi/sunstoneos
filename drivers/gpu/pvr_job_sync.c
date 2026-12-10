#include "pvr_job_sync.h"
#include <string.h>

/* A binary generation gets one word with states 0 and 1. It cannot change
 * back to 0 while a queued job can still observe it. A Vulkan timeline
 * advances on the CPU, through Mesa's null jobs (pvr_drm_job_null.c:54-110).
 * A join holds its destination and every input generation until all waits
 * pass. A later timeline signal can therefore satisfy any lower wait. */
struct pvr_sync_payload {
    struct pvr_sync_block *block;
    size_t refs, waiting;
    unsigned issued, gpu_pending;
    uint64_t value;
    enum pvr_sync_kind kind;
};
struct pvr_sync_block {
    struct pvr_sync_block *next;
    struct pvr_job_sync_set *set;
    struct umem_buf metadata;
    struct pvr_fw_object words;
    size_t live;
    struct pvr_sync_payload entries[];
};
#define ENTRIES ((UMEM_PAGE - sizeof(struct pvr_sync_block)) / sizeof(struct pvr_sync_payload))
_Static_assert(ENTRIES && ENTRIES * sizeof(uint32_t) <= PVR_MIPS_PAGE_BYTES, "sync block size");
struct pvr_sync_join {
    struct pvr_sync_join *next;
    struct umem_buf metadata;
    size_t count;
    struct pvr_job_sync_point signal, waits[];
};

/* Host metadata stays in kernel-only WB pages. Firmware maps only the words. */
static void *metadata(struct pvr_job_sync_set *s, size_t bytes, struct umem_buf *allocation)
{
    struct umem *u = s->heap->ledger;
    const struct umem_request rq = {.bytes = bytes, .owner = UMEM_OWNER_KERNEL, .policy = UMEM_WB, .flags = UMEM_RAW};
    if (umem_alloc(u, &rq, allocation) != UMEM_OK) return NULL;
    void *p = u->hooks.phys_to_virt ? u->hooks.phys_to_virt(u->hooks.ctx, allocation->base) :
                                     (void *)(uintptr_t)allocation->base;
    if (p && umem_touch(u, allocation) == UMEM_OK) return p;
    (void)umem_free(u, allocation);
    return NULL;
}

static uint32_t *word(const struct pvr_sync_payload *p)
{
    const struct pvr_sync_block *b = p->block;
    return (uint32_t *)b->words.cpu + (p - b->entries);
}

int pvr_job_sync_create(struct pvr_job_sync_set *s, struct pvr_job_sync *sync, enum pvr_sync_kind kind,
                        uint64_t initial)
{
    if (!s || s->failed || !s->heap || !s->heap->ledger || s->heap->failed || !s->queue || !s->notify ||
        !sync || sync->payload || (kind != PVR_SYNC_BINARY && kind != PVR_SYNC_TIMELINE) ||
        (kind == PVR_SYNC_BINARY && initial > 1)) return 0;
    struct pvr_sync_block *b = s->blocks;
    while (b && (b->live == ENTRIES || !b->words.buffer.cell || b->words.retiring)) b = b->next;
    if (!b) {
        struct umem_buf storage;
        b = metadata(s, UMEM_PAGE, &storage);
        if (!b) return 0;
        /* Reused allocations from the same owner may retain old data. */
        memset(b, 0, UMEM_PAGE);
        if (!pvr_fw_heap_alloc(s->heap, &b->words, PVR_FW_OBJECT_DATA, s, ENTRIES * sizeof(uint32_t))) {
            (void)umem_free(s->heap->ledger, &storage);
            return 0;
        }
        b->next = s->blocks; b->set = s; b->metadata = storage;
        s->blocks = b;
    }
    struct pvr_sync_payload *p = b->entries;
    while (p->refs) ++p;
    *p = (struct pvr_sync_payload){.block = b, .refs = 1, .kind = kind, .value = initial, .issued = initial != 0};
    if (kind == PVR_SYNC_BINARY) __atomic_store_n(word(p), (uint32_t)initial, __ATOMIC_RELEASE);
    ++b->live;
    sync->payload = p;
    return 1;
}

void pvr_job_sync_drop(struct pvr_job_sync *sync)
{
    if (sync && sync->payload) {
        struct pvr_sync_payload *p = sync->payload;
        sync->payload = NULL;
        if (--p->refs == 0) --p->block->live;
    }
}

int pvr_job_sync_reset(struct pvr_job_sync *sync)
{
    if (!sync || !sync->payload || sync->payload->kind != PVR_SYNC_BINARY || sync->payload->block->set->failed)
        return 0;
    if (sync->payload->refs == 1) {
        sync->payload->issued = 0;
        __atomic_store_n(word(sync->payload), 0, __ATOMIC_RELEASE);
        return 1;
    }
    struct pvr_job_sync fresh = {0};
    if (!pvr_job_sync_create(sync->payload->block->set, &fresh, PVR_SYNC_BINARY, 0)) return 0;
    pvr_job_sync_drop(sync);
    *sync = fresh;
    return 1;
}

int pvr_job_sync_move(struct pvr_job_sync *dst, struct pvr_job_sync *src)
{
    if (!dst || !src || dst == src || !dst->payload || !src->payload || src->payload->kind != PVR_SYNC_BINARY ||
        dst->payload->block->set != src->payload->block->set || !pvr_job_sync_reset(dst)) return 0;
    struct pvr_job_sync empty = *dst;
    *dst = *src; *src = empty;
    return 1;
}

uint64_t pvr_job_sync_value(struct pvr_job_sync sync)
{
    const struct pvr_sync_payload *p = sync.payload;
    if (p->kind == PVR_SYNC_TIMELINE) return p->value;
    return p->gpu_pending ? 0 : __atomic_load_n(word(p), __ATOMIC_ACQUIRE);
}

int pvr_job_sync_reached(struct pvr_job_sync_point pt)
{
    return pt.sync.payload && pvr_job_sync_value(pt.sync) >= (pt.sync.payload->kind == PVR_SYNC_BINARY ? 1 : pt.value);
}

static int member(struct pvr_job_sync_set *s, struct pvr_job_sync sync)
{
    return sync.payload && sync.payload->block->set == s;
}

static struct pvr_job_ufo ufo(struct pvr_job_sync sync)
{
    if (!sync.payload) return (struct pvr_job_ufo){0};
    const struct pvr_sync_block *b = sync.payload->block;
    return (struct pvr_job_ufo){b->words.address + 4u * (uint32_t)(sync.payload - b->entries), 1};
}

/* The first signal attaches to a previously submitted wait. A later signal
 * replaces the handle's payload, leaving earlier dependencies intact. Stage
 * the replacement privately until submission succeeds. */
static int next_signal(struct pvr_job_sync_set *s, struct pvr_job_sync *dst, struct pvr_job_sync *out)
{
    if (!dst || !member(s, *dst)) return 0;
    if (dst->payload->kind == PVR_SYNC_BINARY && dst->payload->issued)
        return pvr_job_sync_create(s, out, PVR_SYNC_BINARY, 0);
    *out = *dst;
    ++out->payload->refs;
    return 1;
}

static void install(struct pvr_job_sync *dst, struct pvr_job_sync signal)
{
    if (dst->payload != signal.payload) {
        ++signal.payload->refs;
        pvr_job_sync_drop(dst);
        *dst = signal;
    }
    signal.payload->issued = 1;
}

int pvr_job_sync_bind(struct pvr_job_sync_set *s, struct pvr_job_sync wait, struct pvr_job_sync *dst,
                      struct pvr_job_stage *stage, struct pvr_job_sync_refs *r)
{
    struct pvr_job_sync signal = {0};
    if (!s || !s->heap || s->failed || s->heap->failed || s->heap->publishing || s->heap->end_dirty ||
        !r || !stage || r->wait.payload || r->signal.payload ||
        (wait.payload && (!member(s, wait) || wait.payload->kind != PVR_SYNC_BINARY)) ||
        (dst && (!member(s, *dst) || dst->payload->kind != PVR_SYNC_BINARY || !next_signal(s, dst, &signal)))) return 0;
    /* A replacement allocated the first word in a new page. The caller
     * publishes the page and flushes the MMU, then binds again. */
    if (s->heap->end_dirty) { pvr_job_sync_drop(&signal); return 0; }
    if (wait.payload && pvr_job_sync_value(wait)) wait.payload = NULL;
    if (wait.payload) { ++wait.payload->refs; ++wait.payload->waiting; }
    stage->wait = ufo(wait);
    stage->signal = ufo(signal);
    *r = (struct pvr_job_sync_refs){.wait = wait, .signal = signal, .destination = dst};
    return 1;
}

static void release_destination(struct pvr_job_sync_refs *r)
{
    r->destination = NULL;
    if (r->release_destination) r->release_destination(r->destination_owner);
    r->release_destination = NULL;
    r->destination_owner = NULL;
}

void pvr_job_sync_accepted(struct pvr_job_sync_refs *r)
{
    if (r->destination) {
        install(r->destination, r->signal);
        r->signal.payload->gpu_pending = 1;
        release_destination(r);
    }
}

int pvr_job_sync_completed(struct pvr_job_sync_refs *r)
{
    struct pvr_sync_payload *p = r->signal.payload;
    if (!p) return 1;
    /* Firmware writes the external word before the private timeline (see
     * pvr_job_submit.c). Expose it to CPU predicates only after the worker
     * acquires that timeline, so a successful wait includes this retirement. */
    if (__atomic_load_n(word(p), __ATOMIC_ACQUIRE) != 1) return 0;
    p->gpu_pending = 0;
    return 1;
}

void pvr_job_sync_retire(struct pvr_job_sync_refs *r)
{
    if (r->wait.payload) --r->wait.payload->waiting;
    pvr_job_sync_drop(&r->wait);
    pvr_job_sync_drop(&r->signal);
    release_destination(r);
}

int pvr_job_sync_wake_firmware(struct pvr_ccb *q)
{
    /* rgxfwutils.c:3905-3910,3974-3979, rgx_common.h:95. */
    return q && q->phase == PVR_CCB_ACTIVE && q->ops.barrier && q->ops.kick &&
           q->ops.barrier(q->context, PVR_CCB_RELEASE) == 1 &&
           q->ops.kick(q->context, 0xb00, 0) == 1 &&
           q->ops.barrier(q->context, PVR_CCB_DEVICE_COMPLETE) == 1;
}

static int all_reached(const struct pvr_job_sync_point *waits, size_t n)
{
    for (size_t i = 0; i < n; ++i) if (!pvr_job_sync_reached(waits[i])) return 0;
    return 1;
}

static void advance(struct pvr_job_sync_point pt, int *wake)
{
    struct pvr_sync_payload *p = pt.sync.payload;
    if (p->kind == PVR_SYNC_TIMELINE) {
        if (pt.value > p->value) p->value = pt.value;
    } else {
        __atomic_store_n(word(p), 1, __ATOMIC_RELEASE);
        if (p->waiting) *wake = 1;
    }
}

static int release_join(struct pvr_job_sync_set *s, struct pvr_sync_join *j)
{
    for (size_t i = 0; i < j->count; ++i) pvr_job_sync_drop(&j->waits[i].sync);
    pvr_job_sync_drop(&j->signal.sync);
    struct umem_buf storage = j->metadata;
    if (umem_free(s->heap->ledger, &storage) == UMEM_OK) return 1;
    s->failed = 1;
    return 0;
}

static int progress(struct pvr_job_sync_set *s, int wake)
{
    /* Iterate on events only. A completed join can release another queue's
     * earlier wait-before-signal or a chain deeper than the worker's stack. */
    int advanced;
    do {
        advanced = 0;
        struct pvr_sync_join **link = &s->joins;
        while (*link) {
            struct pvr_sync_join *j = *link;
            if (!all_reached(j->waits, j->count)) { link = &j->next; continue; }
            advance(j->signal, &wake);
            struct pvr_sync_join *next = j->next;
            if (!release_join(s, j)) { s->notify(s->context); return 0; }
            *link = next;
            advanced = 1;
        }
    } while (advanced && s->joins);
    if (wake && !pvr_job_sync_wake_firmware(s->queue)) s->failed = 1;
    s->notify(s->context);
    return !s->failed;
}
int pvr_job_sync_progress(struct pvr_job_sync_set *s)
{
    return s && s->heap && !s->heap->failed && !s->failed && s->notify && progress(s, 0);
}

int pvr_job_sync_signal(struct pvr_job_sync_set *s, struct pvr_job_sync *dst, uint64_t value)
{
    if (!s || s->failed || !s->heap || s->heap->failed || !dst || !member(s, *dst) ||
        (dst->payload->kind == PVR_SYNC_TIMELINE && value <= dst->payload->value)) return 0;
    struct pvr_job_sync_point signal = {.value = value};
    if (!next_signal(s, dst, &signal.sync)) return 0;
    install(dst, signal.sync);
    int wake = 0;
    advance(signal, &wake);
    pvr_job_sync_drop(&signal.sync);
    return progress(s, wake);
}

int pvr_job_sync_join(struct pvr_job_sync_set *s, const struct pvr_job_sync_point *waits, size_t n,
                      struct pvr_job_sync *dst, uint64_t value)
{
    if (!s || s->failed || !s->heap || s->heap->failed || !dst || !member(s, *dst) || (n && !waits) ||
        n > (SIZE_MAX - sizeof(struct pvr_sync_join)) / sizeof(*waits)) return 0;
    for (size_t i = 0; i < n; ++i) if (!member(s, waits[i].sync)) return 0;
    struct pvr_job_sync_point signal = {.value = value};
    if (!next_signal(s, dst, &signal.sync)) return 0;
    if (all_reached(waits, n)) {
        install(dst, signal.sync);
        int wake = 0;
        advance(signal, &wake);
        pvr_job_sync_drop(&signal.sync);
        return progress(s, wake);
    }
    struct umem_buf storage;
    struct pvr_sync_join *j = metadata(s, sizeof(*j) + n * sizeof(*waits), &storage);
    if (!j) { pvr_job_sync_drop(&signal.sync); return 0; }
    j->metadata = storage; j->count = n; j->signal = signal;
    for (size_t i = 0; i < n; ++i) {
        j->waits[i] = waits[i]; ++waits[i].sync.payload->refs;
    }
    install(dst, signal.sync);
    j->next = s->joins; s->joins = j;
    return 1;
}

int pvr_job_sync_collect(struct pvr_job_sync_set *s)
{
    if (!s || s->failed || !s->heap || s->heap->failed || s->heap->publishing) return 0;
    struct pvr_sync_block **link = &s->blocks;
    while (*link) {
        struct pvr_sync_block *b = *link;
        if (b->live) { link = &b->next; continue; }
        if (b->words.buffer.cell) {
            if (!b->words.retiring && !pvr_fw_heap_unmap(s->heap, &b->words)) return 0;
            link = &b->next;
        } else {
            struct umem_buf storage = b->metadata;
            struct pvr_sync_block *next = b->next;
            if (umem_free(s->heap->ledger, &storage) != UMEM_OK) { s->failed = 1; return 0; }
            *link = next;
        }
    }
    return 1;
}

int pvr_job_sync_finish_stopped(struct pvr_job_sync_set *s)
{
    if (!s || !s->heap || !s->heap->ledger) return 0;
    for (struct pvr_sync_block *b = s->blocks; b; b = b->next)
        if (b->words.buffer.cell) return 0;
    while (s->joins) {
        struct pvr_sync_join *j = s->joins;
        struct pvr_sync_join *next = j->next;
        if (!release_join(s, j)) return 0;
        s->joins = next;
    }
    while (s->blocks) {
        struct pvr_sync_block *b = s->blocks, *next = b->next;
        struct umem_buf storage = b->metadata;
        if (umem_free(s->heap->ledger, &storage) != UMEM_OK) { s->failed = 1; return 0; }
        s->blocks = next;
    }
    s->failed = 0;
    return 1;
}
