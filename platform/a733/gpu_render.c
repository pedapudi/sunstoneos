/* The render path of the OS GPU service: one recorded Vulkan frame in a second
 * GPU address space (include/gpu_render.h, docs/designs/gpu-graphics.md).
 *
 * The objects follow drm/imagination's: the render context (pvr_context.c),
 * the HWRT dataset (pvr_hwrt.c), two free lists (pvr_free_list.c), and the
 * geometry and fragment queues with their timelines (pvr_queue.c). The ring
 * commands are the native renderer's (drivers/gpu/pvr_render_service.c),
 * which match pvr_queue.c's. */
#include "sunstone_stack_callbacks.h"
#include "sunstone_accel_obs.h"
#include "a733_gpu_render.h"
#ifdef SUNSTONE_GPU_VULKAN
#include "a733_gpu_vulkan.h"
#endif
#include "a733_gpu_mapping.h"
#include "a733_range.h"
#include "aarch64_device_memory.h"
#include "pvr_compute_queue.h"
#include "pvr_gpu_crumb.h"
#include "pvr_gpu_events.h"
#include "pvr_gpu_service.h"
#include "pvr_internal.h"
#include "pvr_job_submit.h"
#include "pvr_render_context.h"
#include "sunstone_app.h"
#include <string.h>

#define PAGE 4096u
/* One bounded step copies or cleans at most this much: about 50 us of
 * copying, within the worker's CPU-run block (PVR_GPU_SERVICE_CPU_RUN_US). */
#define STEP_BYTES (64u * 1024u)
#define RING_BYTES 2048u
#define PROBE_HOLD_US UINT64_C(50000)
enum { IDLE, COPY, BUILD, PUBLISH, PARAMETER_PAGES, RECORDS, CLEAN, FLUSH, FORMAT_GEOMETRY, FORMAT_FRAGMENT, SUBMIT, TAIL,
       RENDER, INVALIDATE, RELEASE, UNMAP, RETIRE, FAILED };
/* Per-context storage. Ring controls and register records use the alignments
 * of the published firmware interface. Each timeline occupies a cache line. */
struct context_storage {
    _Alignas(64) unsigned char context[PVR_RENDER_CONTEXT_BYTES];
    _Alignas(64) unsigned char geom_state[PVR_RENDER_GEOM_STATE_BYTES];
    _Alignas(8) unsigned char frag_state[PVR_RENDER_FRAG_STATE_BYTES];
    _Alignas(8) unsigned char geom_control[PVR_CCCB_CONTROL_BYTES], frag_control[PVR_CCCB_CONTROL_BYTES];
    _Alignas(8) unsigned char vm[PVR_GPU_VM_CONTEXT_BYTES];
    _Alignas(64) unsigned char sync[3][64];
    _Alignas(64) unsigned char geom_ring[RING_BYTES], frag_ring[RING_BYTES];
};
enum {
    CONTEXT = offsetof(struct context_storage, context), GEOMETRY_STATE = offsetof(struct context_storage, geom_state),
    FRAGMENT_STATE = offsetof(struct context_storage, frag_state), GEOMETRY_CONTROL = offsetof(struct context_storage, geom_control),
    FRAGMENT_CONTROL = offsetof(struct context_storage, frag_control), VM_CONTEXT = offsetof(struct context_storage, vm),
    GEOMETRY_TIMELINE = offsetof(struct context_storage, sync[0]), FRAGMENT_TIMELINE = offsetof(struct context_storage, sync[1]),
    PROBE_WORD = offsetof(struct context_storage, sync[2]),
    GEOMETRY_RING = offsetof(struct context_storage, geom_ring), FRAGMENT_RING = offsetof(struct context_storage, frag_ring)
};
struct hwrt_storage {
    _Alignas(64) unsigned char common[88];
    _Alignas(64) unsigned char data[2][384];
};
/* The work lease supplies its unused tail first. Further PM pages come
 * from the ledger as needed. The first page holds the private allocation
 * record and is never put on a firmware free list. */
struct pm_block { struct umem_buf storage; struct pm_block *next; };
struct render_list {
    struct pvr_fw_object record;
    struct render_target *target;
    struct render_list *next;             /* pending firmware growth requests */
    const struct pvr_replay_free_list *config;
    uint32_t *entries, active, ready;
    uint64_t deadline;
    unsigned pending, staged;
    struct umem_buf preparing;
    struct pm_block *blocks;
    uint64_t initial_pa;
};
struct render_target {
    struct render_target *next;
    struct umem_buf metadata, mappings, tables;
    struct pvr_fw_object context, hwrt;
    struct pvr_job_sync completion;
    struct pvr_job_sync_refs submitted;
    struct render_list lists[2];          /* the local and global PM lists in a Rogue HWRT */
    struct a733_gpu_vm_memory vm;
    struct pvr_cccb geometry, fragment;
    struct gpu_render_replay request;
    struct pvr_replay_package package;
    uint64_t memory, memory_bytes, image, pm_next;
    uint32_t frame, grow_requests, grown_pages, resets, reset_value, reset_flags;
};
/* CLEANUP order is pvr_queue_cleanup_fw_context, pvr_hwrt_dataset_release
 * (pvr_hwrt.c:502), then pvr_free_list_release (pvr_free_list.c:470). */
enum { CLEAN_CONTEXT, CLEAN_HWRT, CLEAN_LIST };
static const struct { uint32_t type, index, offset; } cleanups[] = {
    {CLEAN_CONTEXT, 0, 152}, {CLEAN_CONTEXT, 0, 0},
    {CLEAN_HWRT, 0, offsetof(struct hwrt_storage, data[1])}, {CLEAN_HWRT, 0, offsetof(struct hwrt_storage, data[0])},
    {CLEAN_LIST, 0, 0}, {CLEAN_LIST, 1, 0}
};
enum { RETURN_EXECUTED = 1, RETURN_BUSY = 2 };

static struct a733_gpu_render *instance;
static uint64_t counter(void)
{ uint64_t v; __asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(v) :: "memory"); return v; }
static uint32_t us(uint64_t ticks) { return ticks / 24 > UINT32_MAX ? UINT32_MAX : (uint32_t)(ticks / 24); }
static uint64_t page_round(uint64_t n) { return (n + PAGE - 1) & ~(uint64_t)(PAGE - 1); }
static uint32_t fw(const struct a733_gpu_render *r, unsigned offset) { return r->current->context.address + offset; }
static unsigned char *object(const struct a733_gpu_render *r, unsigned offset)
{ return (unsigned char *)r->current->context.cpu + offset; }

static int acquire(struct umem *ledger, size_t bytes, unsigned devices, struct umem_buf *out)
{
    const struct umem_request request = {.bytes = bytes, .device_mask = devices, .owner = UMEM_OWNER_KERNEL,
                                         .flags = UMEM_RAW, .policy = UMEM_WB};
    return umem_alloc(ledger, &request, out) == UMEM_OK && umem_touch(ledger, out) == UMEM_OK;
}
static void sync_notify(void *service)
{
    pvr_gpu_service_notify_clients(service);
}
int a733_gpu_render_prepare(struct a733_gpu_render *r, struct a733_gpu_reserved *g, struct pvr_gpu_service *s,
                            struct pvr_compute_queue *q, uint64_t owner, struct umem *ledger)
{
    if (!r || !g || !s || !q || !owner || !ledger || r->service || instance ||
        xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED || !g->prepared || s->initialized ||
        g->config.compute_queue != q || g->config.render_queue ||
        !pvr_fw_heap_init(&r->heap, ledger, &g->memory.firmware[2])) return 0;
    r->service = s; r->queue = q; r->owner = owner; r->ledger = ledger;
    r->syncs = (struct pvr_job_sync_set){.heap = &r->heap, .queue = &s->queue, .notify = sync_notify, .context = s};
    g->config.render_queue = r;
    instance = r;
#ifdef SUNSTONE_GPU_VULKAN
    return a733_vk_attach(r);
#else
    return 1;
#endif
}
int a733_gpu_render_objects_live(const struct a733_gpu_render *r)
{
#ifdef SUNSTONE_GPU_VULKAN
    if (a733_vk_objects_live()) return 1;
#endif
    return atomic_load_explicit(&r->targets_live, memory_order_acquire) != 0;
}
int a733_gpu_render_active(const struct a733_gpu_render *r)
{
#ifdef SUNSTONE_GPU_VULKAN
    if (a733_vk_active()) return 1;
#endif
    return atomic_load_explicit(&r->state, memory_order_acquire) == A733_GPU_RENDER_RUNNING ||
           atomic_load_explicit(&r->servicing_growth, memory_order_acquire);
}
uint64_t a733_gpu_render_wake(const struct a733_gpu_render *r, uint64_t now)
{
    (void)now;
    uint64_t wake = atomic_load_explicit(&r->state, memory_order_acquire) == A733_GPU_RENDER_RUNNING ?
        r->deadline : UINT64_MAX;
    if (r->fence_wake && r->fence_wake < wake) wake = r->fence_wake;
    if (r->growth && r->growth->deadline < wake) wake = r->growth->deadline;
#ifdef SUNSTONE_GPU_VULKAN
    const uint64_t live_wake = a733_vk_wake();
    if (live_wake < wake) wake = live_wake;
#endif
    return wake;
}
uint64_t a733_gpu_render_completed(const struct a733_gpu_render *r)
{ return atomic_load_explicit(&r->completed, memory_order_acquire); }
/* Busy until a step reports that it waits for the firmware: the worker then
 * sleeps until an interrupt or the deadline. A step that waits has an
 * interrupting command outstanding (the submitted MMU flush, the kicked
 * render, or earlier commands holding the kernel queue full). */
int a733_gpu_render_busy(const struct a733_gpu_render *r)
{ return a733_gpu_render_active(r) && !r->waiting; }
void a733_gpu_render_interrupt(struct a733_gpu_render *r)
{
    atomic_store_explicit(&r->irq_counter, counter(), memory_order_relaxed);
    atomic_fetch_add_explicit(&r->interrupts, 1, memory_order_relaxed);
}

static void collect_target(struct a733_gpu_render *r)
{
    struct render_target *t = r->current;
    if (!t) return;
    r->result.frame = t->frame;
    r->result.grow_requests = t->grow_requests; r->result.grown_pages = t->grown_pages;
    r->result.resets += t->resets;
    if (t->resets) r->result.reset_value = t->reset_value;
    t->resets = 0;
    t->reset_flags = 0;
    t->reset_value = 0;
}

static void finish(struct a733_gpu_render *r, unsigned result, unsigned detail, unsigned line)
{
    if (result!=GPU_QUEUE_OK)
        os_accel_event(OS_ACCEL_REPLAY,result==GPU_QUEUE_REFUSED?OS_ACCEL_CANCEL:OS_ACCEL_FAULT,0);
    r->result.result = (uint16_t)result; r->result.detail = (uint16_t)detail; r->line = line;
    collect_target(r);
    /* A refusal leaves the device in service; only a fault ends replays. */
    atomic_store_explicit(&r->state, r->phase == FAILED ? A733_GPU_RENDER_FAILED : A733_GPU_RENDER_DONE,
                          memory_order_release);
    pvr_gpu_service_notify_clients(r->service);
}
/* A device fault: the service fails and the replay's memory stays retained. */
/* The board failure record names the faulting line. Its detail is 0x400,
 * which marks the render path among queue failures, plus the queue detail
 * and, at bits 8 to 10, a firmware reset seen during the replay (bit 10)
 * with its flags (page fault, all contexts). The value is the reset's
 * (reset_value) when one was seen, else the phase, the frame and the low
 * bytes of both timelines. */
static int fault(struct a733_gpu_render *r, unsigned detail, unsigned line)
{
    if (r->phase != FAILED) {
        uint32_t value = (uint32_t)r->phase << 28, flags = 0;
        if (r->current) {
            flags = r->current->reset_flags;
            value |= (r->current->frame & 0xfffu) << 16;
            if (flags) value = r->current->reset_value;
            else if (r->current->context.cpu) {
                value |= (__atomic_load_n((uint32_t *)object(r, GEOMETRY_TIMELINE), __ATOMIC_ACQUIRE) & 0xffu) << 8;
                value |= __atomic_load_n((uint32_t *)object(r, FRAGMENT_TIMELINE), __ATOMIC_ACQUIRE) & 0xffu;
            }
        }
        pvr_gpu_crumb_fail(PVR_GPU_CRUMB_QUEUE, 0x400u | (flags & 7u) << 8 | (detail & 0xffu), line,
                           value, PVR_GPU_CRUMB_HERE());
        r->phase = FAILED; r->error = detail;
        if (r->current && r->current->geometry.phase) (void)pvr_cccb_abort(&r->current->geometry);
        if (r->current && r->current->fragment.phase) (void)pvr_cccb_abort(&r->current->fragment);
        finish(r, GPU_QUEUE_FAULT, detail, line);
    }
    return -1;
}
/* A package the render path cannot use, found before any device access: the
 * replay ends REFUSED and the device stays in service. */
static int refuse(struct a733_gpu_render *r, unsigned detail)
{
    r->discard_detail = detail;
    r->phase = UNMAP;
    return 1;
}
void a733_gpu_render_abort(struct a733_gpu_render *r)
{
#ifdef SUNSTONE_GPU_VULKAN
    a733_vk_abort();
#endif
    if (r && atomic_load(&r->state) == A733_GPU_RENDER_RUNNING) (void)fault(r, GPU_QUEUE_SERVICE, __LINE__);
}

static int start_build(struct a733_gpu_render *r)
{
    struct umem_buf storage;
    if (!acquire(r->ledger, sizeof(struct render_target), 0, &storage)) return 0;
    struct render_target *target = (void *)(uintptr_t)storage.base;
    *target = (struct render_target){.metadata = storage, .next = r->targets, .request = r->request,
        .memory = r->next_memory, .memory_bytes = r->next_memory_bytes};
    r->targets = r->current = target;
    atomic_store_explicit(&r->targets_live, 1, memory_order_release);
    if (r->request.operation == GPU_RENDER_BUILD) r->default_target = target;
    r->copied = r->cleaned = 0;
    r->phase = COPY;
    return 1;
}
int a733_gpu_render_begin(struct a733_gpu_render *r, const struct pvr_gpu_service_message *m)
{
#ifdef SUNSTONE_GPU_VULKAN
    if (a733_vk_staged()) {
        uint64_t now, deadline;
        return r == instance && m && r->phase == IDLE && !r->targets &&
               pvr_gpu_service_now(r->service, &now) == 1 &&
               a733_deadline_after(now, m->request.timeout_us, &deadline) && a733_vk_begin(deadline);
    }
    if (a733_vk_objects_live()) return 0;
#endif
    if (r != instance || !m || r->phase != IDLE ||
        atomic_load_explicit(&r->state, memory_order_acquire) != A733_GPU_RENDER_STAGED) return 0;
    const struct gpu_render_replay c = r->request;
    const struct pvr_compute_queue *q = r->queue;
    uint64_t now, deadline;
    struct render_target *selected = NULL;
    for (struct render_target *target = r->targets; target; target = target->next)
        if (target->request.memory_lease == c.memory_lease && target->request.work_offset == c.work_offset) {
            selected = target; break;
        }
    const int create = c.operation == GPU_RENDER_BUILD || c.operation == GPU_RENDER_CREATE;
    int ok = c.operation <= GPU_RENDER_CREATE &&
        (!c.fence_probe || (c.operation == GPU_RENDER_FRAME && c.fence_probe <= 2 && c.job_us > PROBE_HOLD_US)) &&
        pvr_gpu_service_now(r->service, &now) == 1 && a733_deadline_after(now, m->request.timeout_us, &deadline);
    if (ok && create) {
        ok = (!selected || (c.operation == GPU_RENDER_BUILD && selected == r->default_target)) &&
            c.package_lease < q->lease_count && c.memory_lease < q->lease_count &&
            c.package_lease != c.memory_lease && c.package_bytes >= PVR_REPLAY_HEADER_BYTES;
        const struct gpu_queue_lease_info *src = ok ? &q->lease[c.package_lease] : NULL;
        const struct gpu_queue_lease_info *mem = ok ? &q->lease[c.memory_lease] : NULL;
        const uint64_t available = ok && c.work_offset <= mem->bytes ? mem->bytes - c.work_offset : 0;
        const uint64_t size = c.work_bytes ? c.work_bytes : available;
        ok = ok && !(c.work_offset % PAGE) && !(size % PAGE) && size <= available &&
            (src->access & SS_ACCESS_READ) && c.package_bytes <= src->bytes &&
            (mem->access & (SS_ACCESS_READ | SS_ACCESS_WRITE | SS_ACCESS_GPU_WRITE)) ==
                (SS_ACCESS_READ | SS_ACCESS_GPU_WRITE) && page_round(c.package_bytes) <= size;
        if (ok) {
            const uint64_t base = mem->address + c.work_offset;
            for (struct render_target *target = r->targets; target; target = target->next) {
                if (c.operation == GPU_RENDER_BUILD && target == r->default_target) continue;
                if (a733_extents_overlap_prechecked(base, size, target->memory, target->memory_bytes) ||
                    a733_extents_overlap_prechecked(src->address, c.package_bytes, target->memory, target->memory_bytes))
                    ok = 0;
            }
            ok = ok && a733_gpu_identity_mapped(src->address, c.package_bytes, 0xff, 0) &&
                a733_gpu_identity_mapped(base, size, 0xff, 1);
            r->source = src->address; r->source_bytes = c.package_bytes;
            r->next_memory = base; r->next_memory_bytes = size;
        }
        if (c.operation == GPU_RENDER_BUILD) selected = r->default_target;
    } else if (ok) {
        ok = selected && c.package_lease == selected->request.package_lease &&
             (c.operation != GPU_RENDER_FRAME || selected->frame < UINT32_MAX / 2);
    }
    if (ok && c.operation == GPU_RENDER_FRAME) ok = pvr_job_sync_reset(&selected->completion);
    if (!ok) {
        atomic_store_explicit(&r->state, A733_GPU_RENDER_IDLE, memory_order_release);
        return 0;
    }
    r->waiting = 0;
    atomic_store_explicit(&r->interrupts, 0, memory_order_relaxed); r->deadline = deadline; r->epoch = r->service->epoch;
    r->result = (struct gpu_render_result){0};
    r->fence_wake = r->fence_released = 0;
    r->begun = counter();
    r->current = selected;
    r->rebuild = create;
    r->discard_detail = 0;
    if (c.operation == GPU_RENDER_FRAME) {
        ++selected->frame;
        r->phase = SUBMIT;
    } else if (selected) {
        r->cleanup_index = 0; r->cleanup_sent = 0;
        r->phase = RELEASE;
    } else if (!start_build(r)) {
        atomic_store_explicit(&r->state, A733_GPU_RENDER_IDLE, memory_order_release);
        return 0;
    }
    atomic_store_explicit(&r->state, A733_GPU_RENDER_RUNNING, memory_order_release);
    return 1;
}
static void record_reset(struct render_target *target, const struct pvr_gpu_event *e)
{
    target->reset_value = e->data.reset.flags & 1 ? (uint32_t)e->data.reset.fault_address :
        e->data.reset.reason << 24 | (e->data.reset.engine & 0xffu) << 16 | (e->data.reset.job & 0xffffu);
    target->reset_flags = 4u | (e->data.reset.flags & 3u);
    if (target->resets < UINT32_MAX) ++target->resets;
}
int a733_gpu_render_event(struct a733_gpu_render *r, const unsigned char command[PVR_CCB_COMMAND_BYTES])
{
    struct pvr_gpu_event e;
    if (r != instance || pvr_gpu_event_decode(command, PVR_CCB_COMMAND_BYTES, &e) != PVR_GPU_EVENT_DECODE_OK) return 0;
#ifdef SUNSTONE_GPU_VULKAN
    if (a733_vk_objects_live()) {
        /* Live and replay spaces cannot coexist. An unrecognized live ID
         * must never be interpreted as a replay list or target pointer. */
        return a733_vk_event(&e);
    }
#endif
    if (e.kind == PVR_GPU_EVENT_RESET) {
        if (e.data.reset.flags & 2) {
            for (struct render_target *target = r->targets; target; target = target->next)
                record_reset(target, &e);
            /* If a legacy context is present, it also receives ALL_CTXS. */
            return r->service->render_only ? A733_GPU_RENDER_RESET : A733_GPU_RENDER_FOREIGN;
        }
        struct pvr_fw_object *ctx = pvr_fw_heap_find(&r->heap, PVR_FW_OBJECT_CONTEXT, e.data.reset.context);
        if (!ctx) return e.data.reset.context != 1; /* Stale ID. Context 1 belongs to compute. */
        record_reset(ctx->owner, &e);
        return 1;
    }
    if (e.kind != PVR_GPU_EVENT_GROW) return 0;
    struct pvr_fw_object *obj = pvr_fw_heap_find(&r->heap, PVR_FW_OBJECT_FREELIST, e.data.id);
    if (!obj) return 0;
    struct render_list *list = obj->owner;
    /* One request per list can be outstanding until its GROW_UPDATE. Route
     * it even between frames, when the owner has no application call. */
    if (list->pending) return 0;
    struct render_target *target = list->target;
    if (!a733_deadline_after(r->service->last_now, target->request.job_us, &list->deadline)) return 0;
    list->pending = 1;
    list->next = NULL;
    if (r->growth_tail) r->growth_tail->next = list;
    else r->growth = list;
    r->growth_tail = list;
    atomic_store_explicit(&r->servicing_growth, 1, memory_order_release);
    r->waiting = 0;
    return 1;
}

/* ---- Ring access: the rings and their controls are uncached words. ---- */
static int admitted(const struct a733_gpu_render *r)
{
    return r == instance && r->phase != FAILED && r->service->phase == PVR_GPU_SERVICE_READY &&
        r->service->epoch == r->epoch && r->service->queue.phase == PVR_CCB_ACTIVE;
}
static int now(void *context, uint64_t *out)
{ struct a733_gpu_render *r = context; return admitted(r) && pvr_gpu_service_now(r->service, out) == 1; }
static int transfer(struct a733_gpu_render *r, unsigned fragment, enum pvr_cccb_region region, uint32_t offset,
                    void *data, size_t bytes, int write)
{
    const size_t limit = region == PVR_CCCB_CONTROL ? PVR_CCCB_CONTROL_BYTES : RING_BYTES;
    if (!admitted(r) || !data || !bytes || (offset & 3) || (bytes & 3) || offset > limit || bytes > limit - offset ||
        (region != PVR_CCCB_CONTROL && region != PVR_CCCB_COMMANDS)) return 0;
    unsigned char *base = object(r, region == PVR_CCCB_CONTROL ? (fragment ? FRAGMENT_CONTROL : GEOMETRY_CONTROL) :
                                    (fragment ? FRAGMENT_RING : GEOMETRY_RING)) + offset;
    /* Plain single-copy words; the ring's RELEASE barrier orders them before
     * the write offset and the kick. */
    for (size_t i = 0; i < bytes; i += 4) {
        uint32_t v;
        if (write) { memcpy(&v, (const unsigned char *)data + i, 4); __atomic_store_n((uint32_t *)(base + i), v, __ATOMIC_RELAXED); }
        else { v = __atomic_load_n((uint32_t *)(base + i), __ATOMIC_ACQUIRE); memcpy((unsigned char *)data + i, &v, 4); }
    }
    return 1;
}
static int geometry_read(void *c, enum pvr_cccb_region g, uint32_t o, void *p, size_t n) { return transfer(c, 0, g, o, p, n, 0); }
static int geometry_write(void *c, enum pvr_cccb_region g, uint32_t o, const void *p, size_t n) { return transfer(c, 0, g, o, (void *)p, n, 1); }
static int fragment_read(void *c, enum pvr_cccb_region g, uint32_t o, void *p, size_t n) { return transfer(c, 1, g, o, p, n, 0); }
static int fragment_write(void *c, enum pvr_cccb_region g, uint32_t o, const void *p, size_t n) { return transfer(c, 1, g, o, (void *)p, n, 1); }
static int barrier(void *c, enum pvr_ccb_barrier kind)
{ (void)kind; if (!admitted(c)) return 0; __asm__ volatile("dsb sy" ::: "memory"); return 1; }

/* ---- Construction ---- */
/* The second GPU address space: each buffer at its recorded address in the
 * memory copy, 4 KiB pages. Every buffer bypasses the GPU's system-level
 * cache, as every native mapping the CPU writes or reads does
 * (platform/a733/gpu_queue.c, gpu_graphics_memory.c), because whether the
 * firmware cleans the SLC after a fragment job is not established;
 * drm/imagination bypasses it only for buffers Mesa marks so. Buffers Mesa
 * marks PM_FW_PROTECT keep that protection (pvr_mmu.c, pvr_vm_map). */
static int build(struct a733_gpu_render *r)
{
    struct render_target *target = r->current;
    const struct pvr_replay_package *p = &target->package;
    if (!pvr_fw_heap_alloc(&r->heap, &target->context, PVR_FW_OBJECT_CONTEXT, target, sizeof(struct context_storage)) ||
        !pvr_fw_heap_alloc(&r->heap, &target->hwrt, PVR_FW_OBJECT_DATA, target, sizeof(struct hwrt_storage))) return 0;
    for (unsigned i = 0; i < 2; ++i) {
        struct render_list *list = &target->lists[i];
        if (!pvr_fw_heap_alloc(&r->heap, &list->record, PVR_FW_OBJECT_FREELIST, list, PVR_REPLAY_FREE_LIST_BYTES)) return 0;
        list->target = target;
        list->config = i ? &p->global : &p->local;
    }
    if (!pvr_job_sync_create(&r->syncs, &target->completion, PVR_SYNC_BINARY, 0)) return 0;
    if (!acquire(r->ledger, (uint64_t)p->buffers * sizeof(struct pvr_gpu_mapping), 0, &target->mappings)) return 0;
    struct pvr_gpu_mapping *maps = (void *)(uintptr_t)target->mappings.base;
    for (uint32_t i = 0; i < p->buffers; ++i) {
        struct pvr_replay_buffer b = pvr_replay_buffer_at((const void *)r->current->memory, i);
        maps[i] = (struct pvr_gpu_mapping){b.address, r->current->memory + b.offset, page_round(b.bytes), 12,
            PVR_GPU_VM_SLC_BYPASS | ((b.flags & 2) ? PVR_GPU_VM_FW_PROTECT : 0)};
    }
    struct pvr_gpu_vm_requirements required;
    if (!pvr_gpu_vm_require(maps, p->buffers, &required) || !required.table_pages) return -1;
    const uint64_t tables = required.table_bytes;
    if (!acquire(r->ledger, tables + 8 * (uint64_t)required.table_pages, UMEM_DEV_GPU, &target->tables)) return 0;
    uint64_t *pages = (void *)(uintptr_t)(target->tables.base + tables);
    for (unsigned i = 0; i < required.table_pages; ++i) pages[i] = target->tables.base + i * PAGE;
    const struct pvr_gpu_vm_tables t = {(void *)(uintptr_t)target->tables.base, tables, pages, required.table_pages};
    if (!a733_gpu_vm_memory_init(&target->vm, &t, object(r, VM_CONTEXT), target->context.buffer.base + VM_CONTEXT) ||
        a733_gpu_vm_memory_build(&target->vm, maps, p->buffers) != A733_GPU_VM_MEMORY_OK ||
        a733_gpu_vm_memory_publish_begin(&target->vm) != A733_GPU_VM_MEMORY_AGAIN) return -1;
    return 1;
}
enum pm_result { PM_READY, PM_PROGRESS, PM_NO_MEMORY, PM_FAULT };
static enum pm_result pm_pages(struct a733_gpu_render *r, struct render_list *list, uint32_t pages, uint64_t *pa)
{
    struct render_target *target = list->target;
    const uint64_t bytes = (uint64_t)pages * PAGE;
    if (bytes <= target->memory + target->memory_bytes - target->pm_next) {
        *pa = target->pm_next; target->pm_next += bytes;
        return PM_READY;
    }
    if (!list->preparing.cell) {
        const struct umem_request req = {.bytes = PAGE + bytes, .device_mask = UMEM_DEV_GPU,
                                         .owner = UMEM_OWNER_KERNEL, .policy = UMEM_NC};
        int result = umem_alloc(r->ledger, &req, &list->preparing);
        if (result != UMEM_OK) return result == UMEM_NO_SPACE || result == UMEM_NO_META ? PM_NO_MEMORY : PM_FAULT;
    }
    int ready = umem_prepare_step(r->ledger, &list->preparing, STEP_BYTES);
    if (ready <= 0) return ready == 0 ? PM_PROGRESS : PM_FAULT;
    struct pm_block *block = (void *)(uintptr_t)list->preparing.base;
    *block = (struct pm_block){list->preparing, list->blocks};
    list->blocks = block;
    *pa = list->preparing.base + PAGE;
    list->preparing = (struct umem_buf){0};
    return PM_READY;
}
/* The parameter-manager pages follow the package copy. Their page numbers
 * fill the end of each free list (pvr_free_list_insert_pages_locked); the
 * firmware records, the HWRT dataset and the render context name them. */
static int records(struct a733_gpu_render *r)
{
    const struct pvr_replay_package *p = &r->current->package;
    const struct pvr_replay_free_list *lists[] = {&p->local, &p->global};
    for (unsigned l = 0; l < 2; ++l) {
        struct render_list *list = &r->current->lists[l];
        uint64_t page = list->initial_pa;
        uint32_t first;
        pvr_replay_free_list(lists[l], list->record.id, list->record.cpu, &first);
        /* The list's buffer lies in the copy (pvr_replay_parse). */
        uint32_t *entries = NULL;
        for (uint32_t i = 0; i < p->buffers && !entries; ++i) {
            struct pvr_replay_buffer b = pvr_replay_buffer_at((const void *)r->current->memory, i);
            if (lists[l]->address >= b.address && lists[l]->address - b.address < b.bytes)
                entries = (uint32_t *)(r->current->memory + b.offset + (lists[l]->address - b.address));
        }
        if (!entries) return 0;
        for (uint32_t i = 0; i < lists[l]->initial; ++i, page += PAGE) entries[first + i] = (uint32_t)(page >> 12);
        list->entries = entries;
        list->active = lists[l]->initial;
        list->ready = pvr_get32((unsigned char *)list->record.cpu + 48);
    }
    struct hwrt_storage *hwrt = r->current->hwrt.cpu;
    pvr_replay_hwrt(p, r->current->hwrt.address, r->current->lists[0].record.address,
                    r->current->lists[1].record.address, hwrt->common, hwrt->data);
    /* Linux copies the recorded static state into the first geometry core's
     * slot only (init_render_fw_objs); the second stays zero. */
    struct pvr_render_context_config c = {.bvnc = PVR_FW_A733_BVNC, .callstack = p->callstack, .priority = 1,
        .context_id = r->current->context.id, .owner_id = (uint32_t)r->owner};
    memcpy(c.switch_registers, p->switch_registers, sizeof(p->switch_registers));
    const struct pvr_compute_buffer regions[PVR_RENDER_CONTEXT_REGIONS] = {
        {object(r, CONTEXT), PVR_RENDER_CONTEXT_BYTES, fw(r, CONTEXT)},
        {object(r, GEOMETRY_STATE), PVR_RENDER_GEOM_STATE_BYTES, fw(r, GEOMETRY_STATE)},
        {object(r, FRAGMENT_STATE), PVR_RENDER_FRAG_STATE_BYTES, fw(r, FRAGMENT_STATE)},
        {object(r, GEOMETRY_CONTROL), PVR_CCCB_CONTROL_BYTES, fw(r, GEOMETRY_CONTROL)},
        {object(r, GEOMETRY_RING), RING_BYTES, fw(r, GEOMETRY_RING)},
        {object(r, FRAGMENT_CONTROL), PVR_CCCB_CONTROL_BYTES, fw(r, FRAGMENT_CONTROL)},
        {object(r, FRAGMENT_RING), RING_BYTES, fw(r, FRAGMENT_RING)},
        {object(r, VM_CONTEXT), PVR_GPU_VM_CONTEXT_BYTES, fw(r, VM_CONTEXT)}};
    if (!pvr_render_context_build(&c, regions)) return 0;
    r->current->frame = 1;
    __atomic_store_n((uint32_t *)object(r, GEOMETRY_TIMELINE), 0, __ATOMIC_RELAXED);
    __atomic_store_n((uint32_t *)object(r, FRAGMENT_TIMELINE), 0, __ATOMIC_RELAXED);
    __asm__ volatile("dsb sy" ::: "memory");
    return 1;
}

/* The frame's HWRT data: Mesa moves to the dataset's other data after each
 * frame's fragment job (pvr_arch_job_render.c, rt_data_idx), as the native
 * renderer does (pvr_render_service.c); frame 1 uses the first. */
static uint32_t frame_data(const struct a733_gpu_render *r) {
    return r->current->hwrt.address + offsetof(struct hwrt_storage, data) +
           sizeof(((struct hwrt_storage *)0)->data[0]) * ((r->current->frame - 1) & 1);
}
/* Answer one growth request: new pages from the rest of the memory lease,
 * their numbers below the list's pages in use, then the GROW_UPDATE, sent
 * without a return slot as pvr_free_list_process_grow_req sends it.
 * 1 answered, 0 waiting for a kernel-queue slot, -1 failed. */
static int grow(struct a733_gpu_render *r, uint64_t t)
{
    struct render_list *list = r->growth;
    const struct pvr_replay_free_list *f = list->config;
    if (t >= list->deadline || !list->entries) return -1;
    if (!list->staged) {
        uint32_t available = 0, start = 0;
        uint64_t page = 0;
        if (f->grow && list->active <= f->maximum && f->grow <= f->maximum - list->active) {
            enum pm_result p = pm_pages(r, list, f->grow, &page);
            if (p == PM_PROGRESS) return 1;
            if (p == PM_FAULT) return -1;
            if (p == PM_READY) available = f->grow;
        }
        const uint32_t delta = pvr_replay_grow(f, list->record.address, available, &list->active, &list->ready,
                                              &start, r->grow_response);
        for (uint32_t i = 0; i < delta; ++i, page += PAGE) list->entries[start + i] = (uint32_t)(page >> 12);
        const uintptr_t first = (uintptr_t)(list->entries + start);
        if (delta && !aarch64_device_cache(AARCH64_CACHE_CLEAN, first & ~(uintptr_t)63,
                ((first & 63) + 4 * (uint64_t)delta + 63) & ~(uint64_t)63)) return -1;
        ++list->target->grow_requests; list->target->grown_pages += delta;
        list->staged = 1;
    }
    const enum pvr_ccb_result k = pvr_ccb_submit_noreply(&r->service->queue, r->grow_response, t, list->deadline);
    if (k == PVR_CCB_AGAIN) return 0;
    if (k != PVR_CCB_OK) return -1;
    list->pending = list->staged = 0;
    r->growth = list->next;
    if (!r->growth) {
        r->growth_tail = NULL;
        atomic_store_explicit(&r->servicing_growth, 0, memory_order_release);
    }
    return 1;
}

static uint32_t cleanup_address(const struct a733_gpu_render *r)
{
    const unsigned i = r->cleanup_index;
    struct render_target *t = r->current;
    const uint32_t base = cleanups[i].type == CLEAN_CONTEXT ? t->context.address :
                          cleanups[i].type == CLEAN_HWRT ? t->hwrt.address : t->lists[cleanups[i].index].record.address;
    return base + cleanups[i].offset;
}

static int free_buf(struct umem *ledger, struct umem_buf *b)
{
    if (!b->cell) return 1;
    if (umem_free(ledger, b) != UMEM_OK) return 0;
    *b = (struct umem_buf){0};
    return 1;
}
/* All CLEANUPs plus translation invalidation, or proved device isolation,
 * precede this call. The worker alone holds the allocation handles. */
static int drop_target(struct a733_gpu_render *r, struct render_target *target)
{
    for (unsigned i = 0; i < 2; ++i) {
        struct render_list *list = &target->lists[i];
        if (!free_buf(r->ledger, &list->preparing)) return 0;
        while (list->blocks) {
            struct pm_block *block = list->blocks;
            struct pm_block *next = block->next;
            struct umem_buf storage = block->storage;
            if (umem_free(r->ledger, &storage) != UMEM_OK) return 0;
            list->blocks = next;
        }
    }
    if (!free_buf(r->ledger, &target->tables) || !free_buf(r->ledger, &target->mappings)) return 0;
    struct render_target **link = &r->targets;
    while (*link != target) link = &(*link)->next;
    struct render_target *next = target->next;
    struct umem_buf meta = target->metadata;
    if (umem_free(r->ledger, &meta) != UMEM_OK) return 0;
    *link = next;
    if (!r->targets) atomic_store_explicit(&r->targets_live, 0, memory_order_release);
    if (r->default_target == target) r->default_target = NULL;
    if (r->current == target) r->current = NULL;
    return 1;
}
int a733_gpu_render_reset_stopped(struct a733_gpu_render *r)
{
    if (r != instance) return 0;
#ifdef SUNSTONE_GPU_VULKAN
    a733_vk_account_stopped();
#endif
    if (!pvr_fw_heap_reset_stopped(&r->heap)) return 0;
#ifdef SUNSTONE_GPU_VULKAN
    if (!a733_vk_reset_stopped()) return 0;
#endif
    if (atomic_load_explicit(&r->state, memory_order_acquire) == A733_GPU_RENDER_RUNNING)
        finish(r, GPU_QUEUE_FAULT, GPU_QUEUE_RESET, __LINE__);
    r->growth = r->growth_tail = NULL;
    atomic_store_explicit(&r->servicing_growth, 0, memory_order_release);
    while (r->targets) {
        pvr_job_sync_retire(&r->targets->submitted);
        pvr_job_sync_drop(&r->targets->completion);
        if (!drop_target(r, r->targets)) return 0;
    }
    if (!pvr_job_sync_finish_stopped(&r->syncs)) return 0;
    r->fence_wake = 0;
    r->phase = IDLE;
    return 1;
}

/* Run at the comparison deadline even if the tail kick still needs ring
 * space. Only geometry waits on the CPU word, so a delayed fragment alone
 * cannot be mistaken for an exact comparison. */
static int release_probe(struct a733_gpu_render *r)
{
    r->fence_wake = 0;
    const uint32_t b = __atomic_load_n((uint32_t *)object(r, FRAGMENT_TIMELINE), __ATOMIC_ACQUIRE);
    const uint32_t a = __atomic_load_n((uint32_t *)object(r, GEOMETRY_TIMELINE), __ATOMIC_ACQUIRE);
    if (a >= r->current->frame) return 1;
    /* The firmware dependency cursor points to the first blocked command
     * (pvr_rogue_fwif_shared.h:105-130). Read before the CPU changes its word. */
    uint32_t cursor, header[PVR_CCCB_HEADER_BYTES / 4 + 2];
    if (geometry_read(r, PVR_CCCB_CONTROL, 8, &cursor, sizeof(cursor)) &&
        cursor <= RING_BYTES - sizeof(header) &&
        geometry_read(r, PVR_CCCB_COMMANDS, cursor, header, sizeof(header)))
        r->result.fence_blocked = header[0] == (PVR_CCB_MAGIC | PVR_JOB_FENCE) && header[1] == 8 &&
            header[PVR_CCCB_HEADER_BYTES / 4] == fw(r, PROBE_WORD) &&
            header[PVR_CCCB_HEADER_BYTES / 4 + 1] == 1;
    r->result.fence_geometry = a;
    r->result.fence_fragment = b;
    r->fence_released = counter();
    __atomic_store_n((uint32_t *)object(r, PROBE_WORD), 1, __ATOMIC_RELAXED);
    /* A CPU store has no GPU completion interrupt. Publish it and reschedule
     * blocked queues with an uncounted GP MTS kick (rgxfwutils.c:3905-3910,
     * 3974-3979, rgx_common.h:95). */
    r->result.fence_release_us = us(r->fence_released - r->kicked);
    return pvr_job_sync_wake_firmware(&r->service->queue);
}

static int step(struct a733_gpu_render *r);
int a733_gpu_render_poll(struct a733_gpu_render *r)
{
#ifdef SUNSTONE_GPU_VULKAN
    if (a733_vk_active()) {
        int result = a733_vk_poll();
        r->waiting = result == 0;
        return result;
    }
#endif
    const int result = step(r);
    if (r == instance) r->waiting = result == 0;
    return result;
}
/* 1: progressed, another step may follow at once; 0: waits for a firmware
 * interrupt or the deadline; -1: failed. */
static int step(struct a733_gpu_render *r)
{
    if (r != instance || !a733_gpu_render_active(r)) return 0;
    if (r->phase == FAILED) return -1;
    uint64_t t;
    /* One line per admission term, so that a failure record names it. */
    if (r->service->phase != PVR_GPU_SERVICE_READY) return fault(r, GPU_QUEUE_SERVICE, __LINE__);
    if (r->service->epoch != r->epoch) return fault(r, GPU_QUEUE_SERVICE, __LINE__);
    if (r->service->queue.phase != PVR_CCB_ACTIVE) return fault(r, GPU_QUEUE_SERVICE, __LINE__);
    if (pvr_gpu_service_now(r->service, &t) != 1) return fault(r, GPU_QUEUE_SERVICE, __LINE__);
    /* Completion that the GPU reached by the deadline counts, as a job's does. */
    if (r->phase != IDLE && t >= r->deadline && r->phase != RENDER) return fault(r, GPU_QUEUE_HANG, __LINE__);
    if (r->fence_wake && t >= r->fence_wake && t < r->deadline && !release_probe(r))
        return fault(r, GPU_QUEUE_SERVICE, __LINE__);
    if (r->growth) {
        const int g = grow(r, t);
        return g < 0 ? fault(r, GPU_QUEUE_SERVICE, __LINE__) : g;
    }
    switch (r->phase) {
    case IDLE: return 0;
    case COPY: {
        uint64_t n = r->source_bytes - r->copied;
        if (n > STEP_BYTES) n = STEP_BYTES;
        memcpy((void *)(r->current->memory + r->copied), (const void *)(r->source + r->copied), n);
        if ((r->copied += n) < r->source_bytes) return 1;
        /* Parse the copy, which only this kernel and the GPU write. */
        if (!pvr_replay_parse((const void *)r->current->memory, r->source_bytes, &r->current->package))
            return refuse(r, GPU_QUEUE_PROGRAM);
        r->current->pm_next = r->current->memory + page_round(r->source_bytes);
        const struct pvr_replay_buffer image = pvr_replay_buffer_at((const void *)r->current->memory, r->current->package.image_buffer);
        r->current->image = r->current->memory + image.offset + r->current->package.image_offset;
        r->phase = BUILD;
        return 1;
    }
    case BUILD: {
        const int ok = build(r);
        if (ok < 0) return fault(r, GPU_QUEUE_MAINTENANCE, __LINE__);
        if (!ok) return refuse(r, GPU_QUEUE_RANGE);
        r->phase = PUBLISH;
        return 1;
    }
    case PUBLISH: {
        enum a733_gpu_vm_memory_result v = a733_gpu_vm_memory_poll(&r->current->vm);
        if (v == A733_GPU_VM_MEMORY_OK) r->phase = PARAMETER_PAGES;
        else if (v != A733_GPU_VM_MEMORY_AGAIN) return fault(r, GPU_QUEUE_MAINTENANCE, __LINE__);
        return 1;
    }
    case PARAMETER_PAGES:
        for (unsigned i = 0; i < 2; ++i) {
            struct render_list *list = &r->current->lists[i];
            if (list->initial_pa) continue;
            enum pm_result p = pm_pages(r, list, list->config->initial, &list->initial_pa);
            if (p == PM_PROGRESS) return 1;
            if (p == PM_NO_MEMORY) return refuse(r, GPU_QUEUE_RANGE);
            if (p != PM_READY) return fault(r, GPU_QUEUE_MAINTENANCE, __LINE__);
        }
        r->phase = RECORDS;
        return 1;
    case RECORDS:
        if (!records(r)) return fault(r, GPU_QUEUE_PROGRAM, __LINE__);
        r->phase = CLEAN;
        return 1;
    case CLEAN: {
        /* The copy with its free-list entries reaches memory before the GPU
         * reads it. The PM pages were cleaned with the lease at context
         * creation and the CPU has not written them since. */
        const uint64_t total = page_round(r->source_bytes);
        uint64_t n = total - r->cleaned;
        if (n > STEP_BYTES) n = STEP_BYTES;
        if (!aarch64_device_cache(AARCH64_CACHE_CLEAN, r->current->memory + r->cleaned, n))
            return fault(r, GPU_QUEUE_MAINTENANCE, __LINE__);
        if ((r->cleaned += n) < total) return 1;
        /* drm/imagination flushes the MMU caches before a job whose mappings
         * changed (pvr_job.c, pvr_mmu_flush_exec). */
        if (!pvr_fw_heap_publish(&r->heap) || pvr_gpu_service_mmu_flush(r->service, 1, r->deadline) < 0) return fault(r, GPU_QUEUE_MAINTENANCE, __LINE__);
        r->phase = FLUSH;
        return 1;
    }
    case FLUSH: {
        const int f = pvr_gpu_service_mmu_flush(r->service, 0, r->deadline);
        if (f < 0) return fault(r, GPU_QUEUE_MAINTENANCE, __LINE__);
        if (!f) return 0;
        if (!pvr_fw_heap_flushed(&r->heap)) return fault(r, GPU_QUEUE_MAINTENANCE, __LINE__);
        const struct pvr_cccb_ops g = {
            SS_STACK_BIND(pvr_cccb_ops.now, now),
            SS_STACK_BIND(pvr_cccb_ops.read, geometry_read),
            SS_STACK_BIND(pvr_cccb_ops.write, geometry_write),
            SS_STACK_BIND(pvr_cccb_ops.barrier, barrier)};
        const struct pvr_cccb_ops f2 = {
            SS_STACK_BIND(pvr_cccb_ops.now, now),
            SS_STACK_BIND(pvr_cccb_ops.read, fragment_read),
            SS_STACK_BIND(pvr_cccb_ops.write, fragment_write),
            SS_STACK_BIND(pvr_cccb_ops.barrier, barrier)};
        if (!pvr_cccb_init(&r->current->geometry, &g, r, &r->service->queue, RING_BYTES, fw(r, CONTEXT), r->deadline) ||
            !pvr_cccb_init(&r->current->fragment, &f2, r, &r->service->queue, RING_BYTES, fw(r, CONTEXT) + 152, r->deadline))
            return fault(r, GPU_QUEUE_SERVICE, __LINE__);
        r->phase = FORMAT_GEOMETRY;
        return 1;
    }
    case FORMAT_GEOMETRY:
    case FORMAT_FRAGMENT: {
        enum pvr_cccb_result c = pvr_cccb_poll(r->phase == FORMAT_GEOMETRY ? &r->current->geometry : &r->current->fragment);
        if (c == PVR_CCCB_FAULT || c == PVR_CCCB_INVALID) return fault(r, GPU_QUEUE_SERVICE, __LINE__);
        if (c == PVR_CCCB_OK) ++r->phase;
        return 1;
    }
    case SUBMIT: {
        /* Geometry with its timeline update; on the fragment ring the
         * partial-render fence on geometry, the partial-render command and
         * its update; one combined kick starts both. The fragment command
         * follows with its own kick. drm/imagination sends kicks without a
         * return slot and never waits for their acceptance (pvr_queue.c,
         * pvr_cccb_send_kccb_kick): completion is the timeline update. */
        struct render_target *target = r->current;
        const uint32_t frame = target->frame;
        struct pvr_job_stage geometry = {.id = frame, .done = {fw(r, GEOMETRY_TIMELINE), frame}};
        const struct pvr_job_stage partial = {.id = frame, .done = {fw(r, FRAGMENT_TIMELINE), 2 * frame - 1}};
        if (r->request.fence_probe) {
            __atomic_store_n((uint32_t *)object(r, PROBE_WORD), 2, __ATOMIC_RELAXED);
            geometry.wait = (struct pvr_job_ufo){fw(r, PROBE_WORD), r->request.fence_probe};
        }
        const enum pvr_cccb_result k = pvr_job_kick_render_pair(&target->geometry, &target->fragment,
            target->package.geometry, target->package.partial_render, frame_data(r), &geometry, &partial, t, r->deadline);
        /* A full kernel queue frees a slot when the firmware reads it, which
         * its interrupt reports. */
        if (k == PVR_CCCB_AGAIN) return 0;
        if (k != PVR_CCCB_OK) return fault(r, GPU_QUEUE_SERVICE, __LINE__);
        os_accel_event(OS_ACCEL_REPLAY, OS_ACCEL_SUBMIT, 0);
        r->kicked = counter();
        if (r->request.fence_probe == 1) {
            uint64_t kicked_us;
            if (!pvr_gpu_service_now(r->service, &kicked_us) ||
                !a733_deadline_after(kicked_us, PROBE_HOLD_US, &r->fence_wake))
                return fault(r, GPU_QUEUE_SERVICE, __LINE__);
        }
        r->result.submit_us = us(r->kicked - r->begun);
        r->phase = TAIL;
    }
        /* fall through */
    case TAIL: {
        struct render_target *target = r->current;
        struct pvr_job_stage fragment = {.id = target->frame, .done = {fw(r, FRAGMENT_TIMELINE), 2 * target->frame}};
        if (!pvr_job_sync_bind(&r->syncs, (struct pvr_job_sync){0}, &target->completion, &fragment, &target->submitted))
            return fault(r, GPU_QUEUE_SERVICE, __LINE__);
        const enum pvr_cccb_result k = pvr_job_kick_fragment(&target->fragment, target->package.fragment,
            frame_data(r), &fragment, t, r->deadline);
        if (k == PVR_CCCB_AGAIN) {
            pvr_job_sync_retire(&target->submitted);
            return 0;
        }
        if (k != PVR_CCCB_OK) return fault(r, GPU_QUEUE_SERVICE, __LINE__);
        pvr_job_sync_accepted(&target->submitted);
        r->phase = RENDER;
        return 1;
    }
    case RENDER: {
        /* The dependent fragment timeline first; the acquire orders the
         * geometry read after it. */
        const uint32_t b = __atomic_load_n((uint32_t *)object(r, FRAGMENT_TIMELINE), __ATOMIC_ACQUIRE);
        const uint32_t a = __atomic_load_n((uint32_t *)object(r, GEOMETRY_TIMELINE), __ATOMIC_ACQUIRE);
        const uint32_t k = r->current->frame;
        r->result.geometry_timeline = a; r->result.fragment_timeline = b;
        /* The previous frame's values or this one's, the fragment never
         * ahead of its geometry. */
        if (a > k || b > 2 * k || (b + 1) / 2 > a || a < k - 1 || b < 2 * (k - 1))
            return fault(r, GPU_QUEUE_TIMELINE, __LINE__);
        if (a == k && b == 2 * k) {
            /* Counter ticks at 24 MHz: from the first kick to the last GPU
             * interrupt, and from that interrupt to this read. */
            const uint64_t read = counter(), irq = atomic_load_explicit(&r->irq_counter, memory_order_relaxed);
            r->fence_wake = 0;
            r->result.kick_to_done_us = us(read - r->kicked);
            if (r->fence_released) r->result.fence_resume_us = us(read - r->fence_released);
            r->result.kick_to_irq_us = irq >= r->kicked && irq <= read ? us(irq - r->kicked) : UINT32_MAX;
            r->result.irq_to_read_us = irq >= r->kicked && irq <= read ? us(read - irq) : UINT32_MAX;
            r->result.interrupts = atomic_load_explicit(&r->interrupts, memory_order_relaxed);
            /* The final fragment signals its Mesa binary fence and then the
             * queue timeline in the same UPDATE. Both must be visible. */
            if (!pvr_job_sync_completed(&r->current->submitted)) return fault(r, GPU_QUEUE_TIMELINE, __LINE__);
            os_accel_event(OS_ACCEL_REPLAY, OS_ACCEL_COMPLETE, 0);
            pvr_job_sync_retire(&r->current->submitted);
            if (r->syncs.joins && !pvr_job_sync_progress(&r->syncs)) return fault(r, GPU_QUEUE_SERVICE, __LINE__);
            r->phase = INVALIDATE;
            return 1;
        }
        if (t >= r->deadline) return fault(r, GPU_QUEUE_HANG, __LINE__);
        return 0;
    }
    case INVALIDATE: {
        /* The GPU wrote the image to memory past the CPU caches; drop any
         * line the CPU holds before the application reads it. */
        const uint64_t bytes = (uint64_t)r->current->package.row_pitch * r->current->package.height;
        if (!aarch64_device_cache(AARCH64_CACHE_INVALIDATE, r->current->image & ~(uint64_t)63,
                                  ((r->current->image & 63) + bytes + 63) & ~(uint64_t)63))
            return fault(r, GPU_QUEUE_MAINTENANCE, __LINE__);
        r->result.image = r->current->image;
        r->result.width = r->current->package.width; r->result.height = r->current->package.height;
        r->result.row_pitch = r->current->package.row_pitch;
        r->result.partial_renders = r->service->statistics[0];
        atomic_fetch_add_explicit(&r->completed, 1, memory_order_release);
        r->phase = IDLE;
        finish(r, GPU_QUEUE_OK, GPU_QUEUE_NO_DETAIL, __LINE__);
        return 1;
    }
    case RELEASE: {
        if (r->cleanup_index == sizeof(cleanups) / sizeof(*cleanups)) { r->phase = UNMAP; return 1; }
        struct pvr_ccb *queue = &r->service->queue;
        const uint32_t type = cleanups[r->cleanup_index].type;
        if (!r->cleanup_sent) {
            const uint32_t command[PVR_CCB_COMMAND_BYTES / 4] = {PVR_CCB_MAGIC | 106u, 0, type,
                                                                cleanup_address(r)};
            const enum pvr_ccb_result k = pvr_ccb_submit(queue, command, t, r->deadline, &r->cleanup_token);
            /* A full kernel queue frees a slot when the firmware reads it. */
            if (k == PVR_CCB_AGAIN) return 0;
            if (k != PVR_CCB_OK) return fault(r, GPU_QUEUE_SERVICE, __LINE__);
            r->cleanup_sent = 1;
            return 0;
        }
        /* The firmware writes the return and raises its interrupt; the
         * control poll of this step recorded the return. */
        uint32_t status;
        const enum pvr_ccb_result k = pvr_ccb_collect(queue, r->cleanup_token, &status);
        if (k == PVR_CCB_AGAIN) return 0;
        if (k != PVR_CCB_OK) return fault(r, GPU_QUEUE_SERVICE, __LINE__);
        r->cleanup_sent = 0;
        /* A busy object still has a command in the firmware; ask again, as
         * pvr_free_list_release does after processing the firmware's events
         * (the next step's control poll processes them). Each answer comes
         * with an interrupt, and the replay's deadline bounds the asking. */
        if (status == (RETURN_EXECUTED | RETURN_BUSY)) {
            if (r->result.release_busy < UINT32_MAX) ++r->result.release_busy;
            return 1;
        }
        if (status != RETURN_EXECUTED) return fault(r, GPU_QUEUE_SERVICE, __LINE__);
        ++r->cleanup_index;
        return 1;
    }
    case UNMAP: {
        struct render_target *target = r->current;
        struct pvr_fw_object *objects[] = {&target->context, &target->hwrt,
            &target->lists[0].record, &target->lists[1].record};
        int changed = target->completion.payload != NULL;
        pvr_job_sync_drop(&target->completion);
        if (!pvr_job_sync_collect(&r->syncs)) return fault(r, GPU_QUEUE_MAINTENANCE, __LINE__);
        for (unsigned i = 0; i < sizeof(objects) / sizeof(*objects); ++i) {
            if (!objects[i]->address) continue; /* partial construction */
            if (!pvr_fw_heap_unmap(&r->heap, objects[i])) return fault(r, GPU_QUEUE_MAINTENANCE, __LINE__);
            changed = 1;
        }
        if (changed && (!pvr_fw_heap_publish(&r->heap) || pvr_gpu_service_mmu_flush(r->service, 1, r->deadline) < 0))
            return fault(r, GPU_QUEUE_MAINTENANCE, __LINE__);
        r->phase = RETIRE;
        return 1;
    }
    case RETIRE: {
        if (r->heap.publishing) {
            const int f = pvr_gpu_service_mmu_flush(r->service, 0, r->deadline);
            if (f < 0 || (f && !pvr_fw_heap_flushed(&r->heap))) return fault(r, GPU_QUEUE_MAINTENANCE, __LINE__);
            if (!f) return 0;
        }
        if (!pvr_job_sync_collect(&r->syncs)) return fault(r, GPU_QUEUE_MAINTENANCE, __LINE__);
        collect_target(r);
        if (!drop_target(r, r->current)) return fault(r, GPU_QUEUE_MAINTENANCE, __LINE__);
        r->result.release_us = us(counter() - r->begun);
        if (r->rebuild && !r->discard_detail && start_build(r)) return 1;
        r->phase = IDLE;
        if (r->rebuild && !r->discard_detail) r->discard_detail = GPU_QUEUE_RANGE;
        finish(r, r->discard_detail ? GPU_QUEUE_REFUSED : GPU_QUEUE_OK, r->discard_detail, __LINE__);
        return 1;
    }
    default:
        return fault(r, GPU_QUEUE_SERVICE, __LINE__);
    }
}

/* ---- Application call ---- */
int gpu_render_replay(struct gpu_queue_context c, const struct gpu_render_replay *request, uint32_t ticks,
                      struct gpu_render_result *out)
{
    struct a733_gpu_render *r = instance;
    if (!r || !request || !out || ticks == GPU_QUEUE_WAIT_FOREVER ||
        xTaskGetSchedulerState() != taskSCHEDULER_RUNNING) return GPU_QUEUE_REFUSED;
    struct pvr_compute_queue *q = r->queue;
    struct pvr_gpu_service *s = r->service;
    if (c.client || c.generation != q->generation || atomic_load(&q->create_done) != 1 ||
        xTaskGetCurrentTaskHandle() != s->clients[0].task) return GPU_QUEUE_REFUSED;
    const uint64_t until = sunstone_deadline_now_us() + (uint64_t)ticks * 1000000u / configTICK_RATE_HZ;
    unsigned state = atomic_load_explicit(&r->state, memory_order_acquire);
    if (state == A733_GPU_RENDER_IDLE) {
        if (request->operation > GPU_RENDER_CREATE || !request->job_us || request->job_us > INT64_MAX) return GPU_QUEUE_REFUSED;
        r->request = *request;
        atomic_store_explicit(&r->state, A733_GPU_RENDER_STAGED, memory_order_release);
        const struct pvr_gpu_service_request m = {PVR_GPU_SERVICE_RENDER_REPLAY, request->job_us};
        if (!pvr_gpu_service_send_epoch(s, atomic_load_explicit(&s->published_epoch, memory_order_acquire), &m, 0,
                                        &r->ticket)) {
            atomic_store_explicit(&r->state, A733_GPU_RENDER_IDLE, memory_order_release);
            return GPU_QUEUE_BUSY;
        }
    }
    if (r->ticket) {
        /* The reply admits the request or refuses it; the worker sets the
         * state before replying. A call that timed out here collects it in
         * the next call. */
        struct pvr_gpu_service_reply reply;
        for (;;) {
            const uint64_t sequence = pvr_gpu_service_event_sequence(s);
            if (pvr_gpu_service_collect(s, r->ticket, &reply, 0)) break;
            if (sunstone_deadline_now_us() >= until) return GPU_QUEUE_TIMEOUT;
            if (pvr_gpu_service_wait_event(s, sequence, until) == SUNSTONE_DEADLINE_ERROR) return GPU_QUEUE_FAULT;
        }
        r->ticket = 0;
        /* A refused request never reached RUNNING: begin either did not run
         * or put the state back itself. */
        if (reply.result != PVR_GPU_SERVICE_OK) {
            unsigned staged = A733_GPU_RENDER_STAGED;
            (void)atomic_compare_exchange_strong(&r->state, &staged, A733_GPU_RENDER_IDLE);
        }
        if (reply.result != PVR_GPU_SERVICE_OK)
            return reply.result == PVR_GPU_SERVICE_FAULT ? GPU_QUEUE_FAULT :
                reply.result == PVR_GPU_SERVICE_BUSY ? GPU_QUEUE_BUSY : GPU_QUEUE_REFUSED;
    }
    for (;;) {
        const uint64_t sequence = pvr_gpu_service_event_sequence(s);
        state = atomic_load_explicit(&r->state, memory_order_acquire);
        if (state == A733_GPU_RENDER_DONE || state == A733_GPU_RENDER_FAILED) break;
        if (sunstone_deadline_now_us() >= until) return GPU_QUEUE_TIMEOUT;
        if (pvr_gpu_service_wait_event(s, sequence, until) == SUNSTONE_DEADLINE_ERROR) return GPU_QUEUE_FAULT;
    }
    *out = r->result;
    /* Collected: the next call stages another replay. A call that timed out
     * leaves DONE for the next call to collect. */
    if (state == A733_GPU_RENDER_DONE) {
        unsigned done = A733_GPU_RENDER_DONE;
        (void)atomic_compare_exchange_strong(&r->state, &done, A733_GPU_RENDER_IDLE);
    }
    return out->result;
}
