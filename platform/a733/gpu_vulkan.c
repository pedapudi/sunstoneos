/* SPDX-License-Identifier: MIT
 * Worker side of the Mesa PowerVR winsys. One live MMU catalogue belongs to
 * each device, one job owns each copied submission and its binary payload
 * generations, and only the GPU service advances rings or edits mappings.
 */
#include "a733_gpu_vulkan.h"
#include "a733_gpu_render.h"
#include "a733_gpu_vulkan_engine.h"
#include "a733_gpu_vulkan_space.h"
#include "a733_gpu_vulkan_target.h"
#include "pvr_gpu_events.h"
#include "pvr_gpu_service.h"
#include "pvr_internal.h"
#include "pvr_vk_sync.h"
#include "sunstone_deadline.h"
#include "sunstone_gpu_vulkan.h"
#include "sunstone_accel_obs.h"
#include <stdlib.h>
#include <string.h>

extern uint16_t os_large_application_owner(void);
extern int os_gpu_vulkan_admit(void);
/* The bound of one request the OS's GPU owner gives (apps/os/gpu.c): 0 when the GPU cannot take requests from this
 * task. A wait's own bound is the caller's timeout (ss_gpu_vk_wait). */
extern uint64_t os_gpu_vulkan_deadline(void);

struct space {
    struct space *next;
    uint64_t id;
    struct umem_buf storage;
    struct pvr_fw_object context;
    struct a733_vk_vm vm;
    struct a733_vk_targets objects;
    struct a733_vk_engines engines;
    struct pvr_vk_sync_store sync;
};
struct dispatch_stream {
    uint32_t bytes, flags;
    unsigned char data[PVR_JOB_TRANSFER_BYTES];
};
_Static_assert(PVR_JOB_COMPUTE_BYTES <= PVR_JOB_TRANSFER_BYTES, "dispatch stream workspace");
struct job {
    struct job *next, *running_next;
    struct space *space;
    struct a733_vk_target *target;
    struct a733_vk_engine *engine;
    struct umem_buf storage;
    struct pvr_job_sync_refs refs[2];
    struct pvr_job_stage geom, partial, frag, dispatch;
    unsigned char geometry[PVR_JOB_GEOMETRY_BYTES], pr[PVR_JOB_FRAGMENT_BYTES], fragment[PVR_JOB_FRAGMENT_BYTES];
    uint32_t index, has_fragment, kicked_pair, kicked_tail, geometry_reached;
    uint64_t queued, kicked, deadline;
    size_t dispatch_count, dispatch_index;
    uint32_t dispatch_pending;
    unsigned char commands[];
};
enum { VK_CONTEXT_LOST = -2 }; /* A dead handle, with the service still usable. */
enum rpc_state { RPC_IDLE, RPC_STAGED, RPC_ACTIVE, RPC_DONE };
enum rpc_phase { START, OBJECT, REBIND, FINISH, END_UNMAP, END_SPACE, DEFER_DROP, PM_CREATE,
                 ENGINE_CLEANUP, END_ENGINE };
static struct {
    struct a733_gpu_render *r;
    struct space *spaces, *space;
    struct a733_vk_engine *engine;
    struct job *jobs, *tail, *running;
    uint64_t next_id, lost_through, deadline, epoch, request_until, capacity;
    atomic_uint_fast64_t progress, dispatch_kicks;
    atomic_uint rpc, background, live, lost;
    enum rpc_phase phase;
    unsigned flushing;
    int status;
    uint32_t submit_us, kick_to_done_us;
    struct ss_gpu_vk_request request;
    struct ss_gpu_vk_reply reply;
    uint64_t predicate_generation;
    /* The registered caller fills the snapshot before RPC_STAGED.
     * Accepted snapshots belong to the worker until it replies. */
    unsigned char raw_geom[PVR_JOB_GEOMETRY_BYTES], raw_pr[PVR_JOB_FRAGMENT_BYTES], raw_frag[PVR_JOB_FRAGMENT_BYTES];
    struct ss_gpu_vk_point *points;
    struct dispatch_stream *streams;
    /* The caller alone collects its transport reply, even after timeout. */
    uint64_t request_ticket, request_epoch;
    unsigned abandoned;
} vk;

static void *meta(size_t size, struct umem_buf *storage)
{
    const struct umem_request req = {.bytes = size, .owner = UMEM_OWNER_KERNEL, .policy = UMEM_WB, .flags = UMEM_RAW};
    if (umem_alloc(vk.r->ledger, &req, storage)) return 0;
    if (umem_touch(vk.r->ledger, storage)) { (void)umem_free(vk.r->ledger, storage); return 0; }
    const struct umem_hooks *hooks = &vk.r->ledger->hooks;
    void *p = hooks->phys_to_virt ? hooks->phys_to_virt(hooks->ctx, storage->base) : (void *)(uintptr_t)storage->base;
    if (!p) { (void)umem_free(vk.r->ledger, storage); return NULL; }
    return memset(p, 0, size);
}
static int release(struct umem_buf b) { return umem_free(vk.r->ledger, &b) == UMEM_OK; }
static struct space *lookup(uint64_t id)
{
    for (struct space *s = vk.spaces; s; s = s->next) if (s->id == id) return s;
    return NULL;
}
int a733_vk_attach(struct a733_gpu_render *r)
{
    if (!r || !r->ledger || vk.r) return 0;
    vk.capacity = r->ledger->usable_bytes;
    vk.r = r;
    return 1;
}
int a733_vk_staged(void) { return atomic_load(&vk.rpc) == RPC_STAGED; }
int a733_vk_objects_live(void) { return atomic_load(&vk.live); }
int a733_vk_active(void) { return atomic_load(&vk.rpc) == RPC_ACTIVE || atomic_load(&vk.background); }
uint64_t a733_vk_wake(void)
{
    uint64_t until = atomic_load(&vk.rpc) == RPC_ACTIVE ? vk.deadline : UINT64_MAX;
    for (const struct job *j = vk.jobs; j; j = j->next)
        if (j->deadline < until) until = j->deadline;
    for (struct space *s = vk.spaces; s; s = s->next) {
        const uint64_t growth = a733_vk_objects_wake(&s->objects);
        if (growth < until) until = growth;
    }
    return until;
}
static void background(void)
{
    unsigned active = vk.jobs != NULL;
    for (struct space *s = vk.spaces; s && !active; s = s->next) active = s->objects.growth != NULL;
    atomic_store(&vk.background, active);
}
int a733_vk_begin(uint64_t deadline)
{
    if (atomic_load(&vk.lost) || atomic_load(&vk.rpc) != RPC_STAGED || !deadline) return 0;
    vk.deadline = deadline < vk.request_until ? deadline : vk.request_until;
    vk.epoch = vk.r->service->epoch;
    vk.phase = START;
    vk.status = SS_GPU_VK_OK;
    vk.space = NULL;
    vk.engine = NULL;
    vk.reply = (struct ss_gpu_vk_reply){0};
    atomic_store(&vk.rpc, RPC_ACTIVE);
    vk.r->waiting = 0;
    return 1;
}
static void changed(void)
{
    atomic_fetch_add_explicit(&vk.progress, 1, memory_order_release);
    pvr_gpu_service_notify_clients(vk.r->service);
}
static void free_snapshot(void)
{
    free(vk.points); vk.points = NULL;
    free(vk.streams); vk.streams = NULL;
}
static void answer(int status)
{
    free_snapshot();
    vk.status = status;
    vk.predicate_generation = atomic_load(&vk.progress);
    vk.reply.submit_us = vk.submit_us;
    vk.reply.kick_to_done_us = vk.kick_to_done_us;
    atomic_store_explicit(&vk.rpc, RPC_DONE, memory_order_release);
    pvr_gpu_service_notify_clients(vk.r->service);
}
static int lost(void)
{
    /* A CPU wait may be between its last predicate reply and arming its
     * notification. Include loss in that same generation counter. */
    if (!atomic_exchange(&vk.lost, 1)) changed();
    if (atomic_load(&vk.rpc) == RPC_ACTIVE) answer(SS_GPU_VK_LOST);
    return -1;
}
void a733_vk_abort(void) { if (vk.r && (a733_vk_objects_live() || a733_vk_active() || a733_vk_staged())) (void)lost(); }

/* Every retiring MIPS mapping and every removed GPU mapping remains owned
 * across the single full flush issued here. */
static int need_flush(void);
static int flush(uint64_t deadline)
{
    if (!vk.flushing) {
        if (!pvr_fw_heap_publish(&vk.r->heap) || pvr_gpu_service_mmu_flush(vk.r->service, 1, deadline) < 0)
            return SS_GPU_VK_LOST;
        vk.flushing = 1;
    }
    const int done = pvr_gpu_service_mmu_flush(vk.r->service, 0, deadline);
    if (done < 0) return SS_GPU_VK_LOST;
    if (!done) return SS_GPU_VK_PENDING;
    vk.flushing = 0;
    if (!pvr_fw_heap_flushed(&vk.r->heap)) return SS_GPU_VK_LOST;
    /* REBIND reserved an otherwise empty block for a new binary payload.
     * Its first reference is installed on the immediate retry. */
    if (vk.phase != REBIND) {
        if (!pvr_job_sync_collect(&vk.r->syncs)) return SS_GPU_VK_LOST;
        /* Collect can mark a newly empty block for unmapping. Complete that
         * invalidation too, before disposing the last owning address space. */
        if (need_flush()) return SS_GPU_VK_PENDING;
    }
    return SS_GPU_VK_OK;
}
static int need_flush(void)
{
    if (vk.r->heap.end_dirty) return 1;
    for (struct pvr_fw_object *o = vk.r->heap.objects; o; o = o->next) if (o->retiring) return 1;
    return 0;
}
static int new_space(void)
{
    const uint16_t owner = os_large_application_owner();
    if (!owner || vk.next_id == UINT64_MAX) return SS_GPU_VK_REFUSED;
    struct umem_buf record;
    struct space *s = meta(sizeof(*s), &record);
    if (!s) return SS_GPU_VK_NO_MEMORY;
    s->storage = record;
    if (!pvr_fw_heap_alloc(&vk.r->heap, &s->context, PVR_FW_OBJECT_DATA, s, PVR_GPU_VM_CONTEXT_BYTES))
        return release(record) ? SS_GPU_VK_NO_MEMORY : SS_GPU_VK_LOST;
    s->id = ++vk.next_id;
    s->next = vk.spaces;
    vk.spaces = vk.space = s;
    atomic_store(&vk.live, 1);
    s->sync.set = &vk.r->syncs;
    s->objects = (struct a733_vk_targets){.service=vk.r->service, .heap=&vk.r->heap, .vm=&s->vm,
                                          .vm_record=&s->context};
    s->engines = (struct a733_vk_engines){.service=vk.r->service, .heap=&vk.r->heap, .vm=&s->vm,
                                          .vm_record=&s->context};
    int status = a733_vk_vm_init(&s->vm, vk.r->ledger, owner, s->context.cpu);
    if (status != SS_GPU_VK_OK) {
        if (status == SS_GPU_VK_LOST || !pvr_fw_heap_unmap(&vk.r->heap, &s->context)) return SS_GPU_VK_LOST;
        vk.phase = END_SPACE;
        vk.status = status;
    } else {
        vk.reply.id = s->id;
        vk.phase = FINISH;
    }
    return SS_GPU_VK_OK;
}
static int free_space(struct space *s)
{
    struct space **link = &vk.spaces;
    while (*link != s) link = &(*link)->next;
    *link = s->next;
    atomic_store(&vk.live, vk.spaces != NULL);
    vk.space = NULL;
    return release(s->storage);
}

static void enqueue(struct job *j)
{
    if (vk.tail) vk.tail->next = j; else vk.jobs = j;
    vk.tail = j;
    os_accel_event(OS_ACCEL_VULKAN, OS_ACCEL_SUBMIT, 0);
    background();
}

static int submit(struct space *s, uint64_t now)
{
    const struct ss_gpu_vk_render *req = &vk.request.render;
    struct a733_vk_target *t = a733_vk_target_lookup(&s->objects, vk.request.id);
    if (t && t->resets) return VK_CONTEXT_LOST;
    if (!t || req->data_index > 1 || (req->geom.flags & ~7u) ||
        !(req->partial.flags & PVR_JOB_PARTIAL_RENDER) || (req->fragment.flags & PVR_JOB_PARTIAL_RENDER) ||
        (!req->fragment.bytes && (req->frag_wait || req->frag_signal))) return SS_GPU_VK_REFUSED;
    struct umem_buf record;
    struct job *j = meta(sizeof(*j), &record);
    if (!j) return SS_GPU_VK_NO_MEMORY;
    j->storage = record; j->space = s; j->target = t; j->index = req->data_index;
    j->has_fragment = req->fragment.bytes != 0; j->queued = now; j->deadline = vk.deadline;
    int status = SS_GPU_VK_REFUSED;
    if (pvr_job_stream_decode(PVR_JOB_GEOMETRY, req->geom.flags, req->geom.data, req->geom.bytes,
                              j->geometry, sizeof(j->geometry)) &&
        pvr_job_stream_decode(PVR_JOB_FRAGMENT, req->partial.flags, req->partial.data, req->partial.bytes,
                              j->pr, sizeof(j->pr)) &&
        (!j->has_fragment || pvr_job_stream_decode(PVR_JOB_FRAGMENT, req->fragment.flags, req->fragment.data,
                              req->fragment.bytes, j->fragment, sizeof(j->fragment)))) {
        status = pvr_vk_sync_bind(&s->sync, req->geom_wait, req->geom_signal, &j->geom, &j->refs[0]);
        if (status == SS_GPU_VK_OK && j->has_fragment)
            status = pvr_vk_sync_bind_after(&s->sync, req->frag_wait, req->frag_signal, &j->refs[0],
                                            &j->frag, &j->refs[1]);
    }
    if (status == SS_GPU_VK_OK && !a733_vk_target_hwrt_accept(t, j->index, j->has_fragment)) status = SS_GPU_VK_REFUSED;
    if (status != SS_GPU_VK_OK) {
        pvr_job_sync_retire(&j->refs[0]); pvr_job_sync_retire(&j->refs[1]);
        return release(record) ? status : SS_GPU_VK_LOST;
    }
    /* Committing to the service queue publishes the signal generations.
     * Subsequent JOIN/RESET/DROP operations can run before the HW kick. */
    pvr_job_sync_accepted(&j->refs[0]); pvr_job_sync_accepted(&j->refs[1]);
    enqueue(j);
    return SS_GPU_VK_OK;
}

static size_t dispatch_bytes(const struct a733_vk_engine *e)
{
    return e->kind == PVR_JOB_COMPUTE ? PVR_JOB_COMPUTE_BYTES : PVR_JOB_TRANSFER_BYTES;
}

static int submit_dispatch(struct space *s)
{
    const struct ss_gpu_vk_dispatch *req = &vk.request.dispatch;
    struct a733_vk_engine *e = a733_vk_engine_lookup(&s->engines, vk.request.id);
    if (!e) return SS_GPU_VK_REFUSED;
    if (e->resets) return VK_CONTEXT_LOST;
    const size_t bytes = dispatch_bytes(e);
    struct umem_buf record;
    struct job *j = meta(sizeof(*j) + req->count * bytes, &record);
    if (!j) return SS_GPU_VK_NO_MEMORY;
    j->storage = record;
    j->space = s;
    j->engine = e;
    j->deadline = vk.deadline;
    j->dispatch_count = req->count;
    /* Decode the immutable snapshot directly into its retained firmware
     * records. Publish the signal only after every record has passed. */
    for (size_t i = 0; i < req->count; ++i) {
        const struct dispatch_stream *stream = &vk.streams[i];
        if (!pvr_job_stream_decode(e->kind, stream->flags, stream->data, stream->bytes,
                                   j->commands + i * bytes, bytes))
            return release(record) ? SS_GPU_VK_REFUSED : SS_GPU_VK_LOST;
    }
    const int status = pvr_vk_sync_bind(&s->sync, req->wait, req->signal, &j->dispatch, &j->refs[0]);
    if (status != SS_GPU_VK_OK) return release(record) ? status : SS_GPU_VK_LOST;
    pvr_job_sync_accepted(&j->refs[0]);
    enqueue(j);
    return SS_GPU_VK_OK;
}

/* A logical Mesa queue and a dataset's shared region-header/PM backing each
 * carry state across submissions. Preserve both orders when selecting a
 * ready job from another queue to fulfil a wait-before-signal. */
static int earlier_on_queue(const struct job *j)
{
    for (const struct job *i = vk.jobs; i != j; i = i->next) {
        if (i->space != j->space) continue;
        if (j->engine && i->engine == j->engine) return 1;
        if (i->target && j->target && (i->target->callstack == j->target->callstack ||
            i->target->lists[0] == j->target->lists[0])) return 1;
    }
    return 0;
}
static int tail_ready(const struct job *j)
{
    return !j->refs[1].wait.payload || j->refs[1].wait.payload == j->refs[0].signal.payload ||
           pvr_job_sync_value(j->refs[1].wait);
}
static int ready(const struct job *j)
{
    return j->kicked_pair ? tail_ready(j) : !j->refs[0].wait.payload || pvr_job_sync_value(j->refs[0].wait);
}
static uint32_t duration(uint64_t a, uint64_t b) { return b - a > UINT32_MAX ? UINT32_MAX : (uint32_t)(b - a); }
static int prepare_timelines(struct job *j)
{
    struct a733_vk_target *t = j->target;
    uint32_t seq = t->sequence, frag = __atomic_load_n(t->timeline_cpu[1], __ATOMIC_ACQUIRE);
    if (__atomic_load_n(t->timeline_cpu[0], __ATOMIC_ACQUIRE) != seq) return 0;
    if (seq == UINT32_MAX || frag > UINT32_MAX - 1u - j->has_fragment) {
        /* The last kick on both rings retired. The upcoming doorbell
         * publishes both zero stores. External generations are separate. */
        __atomic_store_n(t->timeline_cpu[0], 0, __ATOMIC_RELEASE);
        __atomic_store_n(t->timeline_cpu[1], 0, __ATOMIC_RELEASE);
        t->sequence = seq = frag = 0;
    }
    j->geom.id = j->partial.id = j->frag.id = seq + 1;
    j->geom.done = (struct pvr_job_ufo){t->timeline_fw[0], seq + 1};
    j->partial.done = (struct pvr_job_ufo){t->timeline_fw[1], frag + 1};
    if (j->has_fragment) j->frag.done = (struct pvr_job_ufo){t->timeline_fw[1], frag + 2};
    return 1;
}
static int retire(struct job *j)
{
    for (unsigned i = 0; i < 2; ++i) {
        if (!pvr_job_sync_completed(&j->refs[i])) return lost();
        pvr_job_sync_retire(&j->refs[i]);
    }
    struct job **link = &vk.jobs;
    struct job *previous = NULL;
    while (*link != j) { previous = *link; link = &previous->next; }
    *link = j->next;
    if (j == vk.tail) vk.tail = previous;
    link = &vk.running;
    while (*link != j) link = &(*link)->running_next;
    *link = j->running_next;
    os_accel_event(OS_ACCEL_VULKAN, OS_ACCEL_COMPLETE, 0);
    atomic_fetch_add(&vk.r->completed, 1);
    if (!release(j->storage) || !pvr_job_sync_progress(&vk.r->syncs)) return lost();
    background();
    changed();
    return 1;
}

static int kick_dispatch(struct job *j, uint64_t now)
{
    struct a733_vk_engine *e = j->engine;
    const size_t bytes = dispatch_bytes(e);
    size_t max = j->dispatch_count - j->dispatch_index;
    if (e->kind == PVR_JOB_TRANSFER) max = 1;
    if (max > UINT32_MAX - e->sequence) max = UINT32_MAX - e->sequence;

    uint32_t count = 0;
    while (count < max) {
        const size_t index = j->dispatch_index + count;
        const uint32_t sequence = e->sequence + count + 1;
        struct pvr_job_stage stage = {.id = sequence, .done = {e->timeline_fw, sequence}};
        if (!index) stage.wait = j->dispatch.wait;
        if (index + 1 == j->dispatch_count) stage.signal = j->dispatch.signal;
        enum pvr_cccb_result result = pvr_job_append_dispatch(&e->ring, e->kind,
            j->commands + index * bytes, &stage, now, j->deadline);
        if (result == PVR_CCCB_AGAIN) break;
        if (result != PVR_CCCB_OK) return lost();
        ++count;
    }
    if (!count) return 0;
    enum pvr_cccb_result result = pvr_cccb_try_publish(&e->ring, now, j->deadline);
    if (result == PVR_CCCB_AGAIN) return 0;
    if (result == PVR_CCCB_INVALID) return lost();
    /* A failed publish can leave the device using the whole prefix. Keep
     * its timeline interval and retain the records through isolation. */
    e->sequence += count;
    j->dispatch_pending = count;
    if (result != PVR_CCCB_OK) return lost();
    atomic_fetch_add_explicit(&vk.dispatch_kicks, 1, memory_order_relaxed);
    return 1;
}

static int run_dispatch(struct job *j, uint64_t now)
{
    struct a733_vk_engine *e = j->engine;
    if (e->resets) return lost();
    const uint32_t done = __atomic_load_n(e->timeline_cpu, __ATOMIC_ACQUIRE);
    if (j->dispatch_pending) {
        const uint32_t previous = e->sequence - j->dispatch_pending;
        if (done < previous || done > e->sequence) return lost();
        const uint32_t count = done - previous;
        if (!count) return now >= j->deadline ? A733_GPU_RENDER_HANG : 0;
        j->dispatch_index += count;
        j->dispatch_pending -= count;
        if (j->dispatch_index == j->dispatch_count) {
            atomic_fetch_add(&vk.r->completed, count - 1); /* retire counts the last UPDATE */
            return retire(j);
        }
        atomic_fetch_add(&vk.r->completed, count);
        return 1;
    }
    if (now >= j->deadline || done != e->sequence) return lost();
    if (done == UINT32_MAX) {
        /* All published UPDATEs have retired. A fresh private timeline
         * starts at zero before staging any new work. */
        __atomic_store_n(e->timeline_cpu, 0, __ATOMIC_RELEASE);
        e->sequence = 0;
    }
    return kick_dispatch(j, now);
}

static int is_compute(const struct job *j)
{
    return j->engine && j->engine->kind == PVR_JOB_COMPUTE;
}

/* Only compute contexts have independent, preemptible work here. Keep the
 * submission in queue order through its last UPDATE, including across ring
 * refills, so earlier_on_queue excludes a second kick on the same engine. */
static int run_job(uint64_t now, int draining)
{
    struct job *j;
    for (j = vk.running; j; j = j->running_next) {
        if (draining && (j->space != vk.space || (vk.engine && j->engine != vk.engine))) continue;
        if (!j->dispatch_pending) break;
    }
    if (!j) {
        if (draining || (vk.running && !is_compute(vk.running))) return 0;
        for (j = vk.jobs; j; j = j->next)
            if (!j->dispatch_pending && ready(j) && !earlier_on_queue(j)) break;
        /* Drain active compute for the first eligible draw or transfer.
         * Letting later compute pass it could keep the device busy forever. */
        if (!j || (vk.running && !is_compute(j))) return 0;
        j->running_next = vk.running;
        vk.running = j;
        if (j->target && !j->kicked_pair && !prepare_timelines(j)) return lost();
    }
    if (j->engine) return run_dispatch(j, now);
    struct a733_vk_target *t = j->target;
    if (t->resets || (now >= j->deadline && (!j->kicked_pair || (j->has_fragment && !j->kicked_tail)))) return lost();
    if (!j->kicked_pair) {
        enum pvr_cccb_result kick = pvr_job_kick_render_pair(&t->geom, &t->frag, j->geometry, j->pr,
            t->data_fw[j->index], &j->geom, &j->partial, now, j->deadline);
        if (kick == PVR_CCCB_AGAIN) return 0;
        if (kick != PVR_CCCB_OK) return lost();
        j->kicked_pair = 1;
        j->kicked = now;
        ++t->sequence;
    }
    if (j->has_fragment && !j->kicked_tail && tail_ready(j)) {
        enum pvr_cccb_result kick = pvr_job_kick_fragment(&t->frag, j->fragment, t->data_fw[j->index],
                                                          &j->frag, now, j->deadline);
        if (kick != PVR_CCCB_OK && kick != PVR_CCCB_AGAIN) return lost();
        j->kicked_tail = kick == PVR_CCCB_OK;
    }
    const uint32_t done = j->has_fragment ? j->frag.done.value : j->partial.done.value;
    const uint32_t f = __atomic_load_n(t->timeline_cpu[1], __ATOMIC_ACQUIRE);
    const uint32_t g = __atomic_load_n(t->timeline_cpu[0], __ATOMIC_ACQUIRE);
    if (f > (j->kicked_tail ? done : j->partial.done.value) || f < j->partial.done.value - 1 ||
        g > j->geom.done.value || g < j->geom.done.value - 1) return lost();
    if (f != done) {
        if (now >= j->deadline) return lost();
        if (!j->geometry_reached && g == j->geom.done.value) {
            if (!pvr_job_sync_completed(&j->refs[0])) return lost();
            j->geometry_reached = 1;
            if (!pvr_job_sync_progress(&vk.r->syncs)) return lost();
            changed();
            if (!j->kicked_tail && tail_ready(j)) return 1;
        }
        /* The partial-render command has consumed its geometry dependency.
         * A final fragment waiting on another queue leaves no HW command
         * outstanding. Keep its data and generation refs while that other
         * queue produces the signal. */
        if (!j->kicked_tail && !tail_ready(j) && f == j->partial.done.value) {
            if (g != j->geom.done.value) return lost();
            vk.running = NULL;
            return 1;
        }
        return 0;
    }
    if (g != j->geom.done.value) return lost();
    vk.submit_us = duration(j->queued, j->kicked);
    vk.kick_to_done_us = duration(j->kicked, now);
    return retire(j);
}

static int space_jobs(struct space *s, struct a733_vk_target *target, struct a733_vk_engine *engine)
{
    for (const struct job *j = vk.jobs; j; j = j->next)
        if (j->space == s && (!target || j->target == target) && (!engine || j->engine == engine)) return 1;
    return 0;
}
static int running_in(struct space *s, struct a733_vk_engine *engine)
{
    for (const struct job *j = vk.running; j; j = j->running_next)
        if (j->space == s && (!engine || j->engine == engine)) return 1;
    return 0;
}
/* START consumes exactly one request. FINISH publishes any firmware objects
 * allocated or retired by it. UNMAP and DROP keep their records until the
 * same flush returns. */
static int request(uint64_t now)
{
    const struct ss_gpu_vk_request *q = &vk.request;
    struct space *s = lookup(q->space);
    vk.space = s;
    if (q->op == SS_GPU_VK_SPACE_CREATE) return q->space ? SS_GPU_VK_REFUSED : new_space();
    if (!s) return q->space && q->space <= vk.lost_through ? VK_CONTEXT_LOST : SS_GPU_VK_REFUSED;
    switch (q->op) {
    case SS_GPU_VK_SPACE_DROP:
        if (space_jobs(s, NULL, NULL) || !a733_vk_objects_empty(&s->objects) || s->engines.head || s->vm.maps || s->vm.pm_objects ||
            !pvr_vk_sync_store_empty(&s->sync)) return SS_GPU_VK_REFUSED;
        if (!pvr_fw_heap_unmap(&vk.r->heap, &s->context)) return SS_GPU_VK_LOST;
        vk.phase = END_SPACE;
        return SS_GPU_VK_OK;
    case SS_GPU_VK_PM_BO_CREATE:
        vk.phase = PM_CREATE;
        return SS_GPU_VK_PENDING;
    case SS_GPU_VK_PM_BO_DROP:
        return a733_vk_vm_pm_drop(&s->vm, q->id);
    case SS_GPU_VK_MAP: {
        const int status = a733_vk_vm_map(&s->vm, &q->map);
        if (status == SS_GPU_VK_OK) vk.phase = FINISH;
        return status;
    }
    case SS_GPU_VK_UNMAP: {
        if (running_in(s, NULL)) { vk.phase = DEFER_DROP; return SS_GPU_VK_PENDING; }
        /* A shader can refer to any live BO in this space. Keep the whole
         * mapping generation intact while its submissions await a producer. */
        if (space_jobs(s, NULL, NULL)) return SS_GPU_VK_REFUSED;
        const int status = a733_vk_vm_unmap_begin(&s->vm, &q->map);
        if (status == SS_GPU_VK_OK) vk.phase = END_UNMAP;
        return status;
    }
    case SS_GPU_VK_TARGET_DROP: {
        struct a733_vk_target *t = a733_vk_target_lookup(&s->objects, q->id);
        if (t && space_jobs(s, t, NULL)) {
            if (vk.running && vk.running->target == t) { vk.phase = DEFER_DROP; return SS_GPU_VK_PENDING; }
            return SS_GPU_VK_REFUSED;
        }
        /* fall through */
    }
    case SS_GPU_VK_TARGET_CREATE:
    case SS_GPU_VK_LIST_CREATE:
    case SS_GPU_VK_LIST_DROP: {
        int status = a733_vk_objects_begin(&s->objects, q, &vk.reply, now, vk.deadline);
        if (status == SS_GPU_VK_PENDING) vk.phase = OBJECT;
        return status;
    }
    case SS_GPU_VK_ENGINE_CREATE: {
        int status = a733_vk_engine_create(&s->engines, &q->engine, &vk.engine, vk.deadline);
        if (status == SS_GPU_VK_OK) {
            vk.reply.id = vk.engine->fw.id;
            vk.phase = FINISH;
        } else if (status != SS_GPU_VK_LOST && vk.engine) {
            vk.status = status;
            vk.phase = END_ENGINE;
            return SS_GPU_VK_PENDING;
        }
        return status;
    }
    case SS_GPU_VK_ENGINE_DROP:
        vk.engine = a733_vk_engine_lookup(&s->engines, q->id);
        if (!vk.engine) return SS_GPU_VK_REFUSED;
        if (space_jobs(s, NULL, vk.engine)) {
            if (!running_in(s, vk.engine)) return SS_GPU_VK_REFUSED;
            vk.phase = DEFER_DROP;
        } else {
            vk.phase = ENGINE_CLEANUP;
        }
        return SS_GPU_VK_PENDING;
    case SS_GPU_VK_RENDER:
    case SS_GPU_VK_ENGINE_SUBMIT: {
        int status = q->op == SS_GPU_VK_RENDER ? submit(s, now) : submit_dispatch(s);
        if (status == SS_GPU_VK_PENDING && need_flush()) vk.phase = REBIND;
        return status;
    }
    case SS_GPU_VK_SYNC_CREATE: case SS_GPU_VK_SYNC_DROP: case SS_GPU_VK_SYNC_RESET:
    case SS_GPU_VK_SYNC_MOVE: case SS_GPU_VK_SYNC_VALUE: case SS_GPU_VK_SYNC_SIGNAL:
    case SS_GPU_VK_SYNC_WAIT: case SS_GPU_VK_SYNC_JOIN: {
        int status = pvr_vk_sync_dispatch(&s->sync, q, &vk.reply);
        if (status == SS_GPU_VK_OK && q->op != SS_GPU_VK_SYNC_WAIT && q->op != SS_GPU_VK_SYNC_VALUE) {
            changed();
            if (need_flush()) vk.phase = FINISH;
        } else if (status == SS_GPU_VK_PENDING && q->op != SS_GPU_VK_SYNC_WAIT && need_flush()) {
            vk.phase = REBIND;
        }
        return status;
    }
    default: return SS_GPU_VK_REFUSED;
    }
}

static int serve(uint64_t now)
{
    int status;
    switch (vk.phase) {
    case DEFER_DROP:
        /* A running job can still issue DMA. A queued wait on another
         * queue's semaphore must leave the owner free to submit its
         * producer. Vulkan requires the caller to keep referenced BOs live. */
        if (running_in(vk.space, vk.engine)) return run_job(now, 1);
        vk.phase = START;
        return 1;
    case START:
        status = request(now);
        if (vk.phase != START && (status == SS_GPU_VK_OK || status == SS_GPU_VK_PENDING)) return 1;
        break;
    case PM_CREATE:
        status = a733_vk_vm_pm_create(&vk.space->vm, vk.request.map.bytes, &vk.reply.id);
        if (status == SS_GPU_VK_PENDING) return 1;
        break;
    case ENGINE_CLEANUP: {
        int waiting = 0;
        status = a733_vk_engine_cleanup(&vk.space->engines, vk.engine, now, vk.deadline, &waiting);
        if (status == SS_GPU_VK_PENDING) return !waiting;
        if (status == SS_GPU_VK_OK) { vk.phase = END_ENGINE; return 1; }
        break;
    }
    case OBJECT:
        status = a733_vk_objects_step(&vk.space->objects, now, vk.deadline);
        if (status == SS_GPU_VK_PENDING) return !vk.space->objects.waiting;
        break;
    default:
        status = flush(vk.deadline);
        if (status == SS_GPU_VK_PENDING) return !vk.flushing;
        if (status != SS_GPU_VK_OK) break;
        if (vk.phase == REBIND) { vk.phase = START; return 1; }
        if (vk.phase == END_UNMAP) status = a733_vk_vm_unmap_end(&vk.space->vm);
        if (vk.phase == END_ENGINE) {
            status = a733_vk_engine_release(&vk.space->engines, vk.engine) ? vk.status : SS_GPU_VK_LOST;
            vk.engine = NULL;
        }
        if (vk.phase == END_SPACE) {
            if ((vk.space->vm.space.ledger && a733_vk_vm_finish(&vk.space->vm) != SS_GPU_VK_OK) ||
                !free_space(vk.space)) status = SS_GPU_VK_LOST;
            else status = vk.status;
        }
        break;
    }
    if (status == SS_GPU_VK_LOST) return lost();
    answer(status == VK_CONTEXT_LOST ? SS_GPU_VK_LOST : status);
    return 1;
}
int a733_vk_poll(void)
{
    if (!a733_vk_active()) return 0;
    struct pvr_gpu_service *s = vk.r->service;
    uint64_t now;
    if (atomic_load(&vk.lost) || s->phase != PVR_GPU_SERVICE_READY || s->epoch != vk.epoch ||
        s->queue.phase != PVR_CCB_ACTIVE || !pvr_gpu_service_now(s, &now)) return lost();
    for (struct space *sp = vk.spaces; sp; sp = sp->next) {
        if (!sp->objects.growth) continue;
        int status = a733_vk_objects_grow(&sp->objects, now);
        if (status == SS_GPU_VK_LOST) return lost();
        background();
        return status != SS_GPU_VK_PENDING || !sp->objects.grow_waiting;
    }
    /* Charge completed work before answering a waiter observing its signal. */
    for (struct job *j = vk.running; j; j = j->running_next) {
        if (!j->dispatch_pending) continue;
        int result = run_dispatch(j, now);
        if (result) return result;
    }
    if (vk.running && vk.running->kicked_pair && (!vk.running->has_fragment || vk.running->kicked_tail)) {
        struct job *j = vk.running;
        uint32_t expected = j->has_fragment ? j->frag.done.value : j->partial.done.value;
        if (__atomic_load_n(j->target->timeline_cpu[1], __ATOMIC_ACQUIRE) >= expected) return run_job(now, 0);
    }
    if (atomic_load(&vk.rpc) == RPC_ACTIVE) {
        if (now >= vk.deadline) return lost();
        return serve(now);
    }
    for (const struct job *j = vk.jobs; j; j = j->next)
        if (now >= j->deadline) return lost();
    return run_job(now, 0);
}
int a733_vk_event(const struct pvr_gpu_event *event)
{
    if (!vk.spaces) return A733_GPU_RENDER_FOREIGN;
    if (event->kind == PVR_GPU_EVENT_RESET) {
        const uint32_t id = event->data.reset.context;
        if (event->data.reset.flags & 2) return A733_GPU_RENDER_RESET;
        /* pvr_rogue_fwif.h:1342–1362 identifies the affected context but
         * supplies no proof that its DMA or CCCB accesses have stopped.
         * Preserve a queued context's backing through GPU isolation. An
         * idle context can report loss and still perform normal CLEANUP. */
        for (struct space *s = vk.spaces; s; s = s->next) {
            struct a733_vk_target *target = a733_vk_target_lookup(&s->objects, id);
            struct a733_vk_engine *engine = a733_vk_engine_lookup(&s->engines, id);
            if (target || engine) {
                if (target) target->resets = 1;
                else engine->resets = 1;
                return space_jobs(s, target, engine) ? A733_GPU_RENDER_RESET : A733_GPU_RENDER_HANDLED;
            }
        }
        /* Context 1 is the legacy compute queue. Other missing IDs are
         * isolated retired objects and cannot identify a live queue. */
        return id == 1 ? A733_GPU_RENDER_FOREIGN : A733_GPU_RENDER_HANDLED;
    }

    /* The application window bounds firmware work even between requests. */
    const uint64_t end = vk.deadline;
    for (struct space *s = vk.spaces; s; s = s->next) {
        int found = a733_vk_objects_event(&s->objects, event, end);
        if (!found) continue;
        if (found < 0) { (void)lost(); atomic_store(&vk.background, 1); }
        else background();
        vk.r->waiting = 0;
        return A733_GPU_RENDER_HANDLED;
    }
    return A733_GPU_RENDER_FOREIGN;
}

/* Linux pvr_queue.c:799–810 accounts fences completed during a reset.
 * The verified stop freezes every active timeline. Do not signal joins
 * or stage more work on the stopped queues. */
static void account_stopped(struct job *j)
{
    uint32_t done = 0;
    if (j->engine && j->dispatch_pending) {
        const uint32_t last = j->engine->sequence;
        const uint32_t first = last - j->dispatch_pending;
        const uint32_t observed = __atomic_load_n(j->engine->timeline_cpu, __ATOMIC_ACQUIRE);
        if (observed > first && observed <= last) done = observed - first;
        j->dispatch_pending = 0;
    } else if (j->target && j->kicked_pair && (!j->has_fragment || j->kicked_tail)) {
        const uint32_t frag = j->has_fragment ? j->frag.done.value : j->partial.done.value;
        done = __atomic_load_n(j->target->timeline_cpu[1], __ATOMIC_ACQUIRE) == frag &&
               __atomic_load_n(j->target->timeline_cpu[0], __ATOMIC_ACQUIRE) == j->geom.done.value;
        j->kicked_pair = 0;
    }
    if (done) {
        atomic_fetch_add(&vk.r->completed, done);
        /* A dispatch submission can span several firmware commands and
         * batches. dispatch_index advances only when run_dispatch observes
         * completions, so the submission is complete when these finish its last. */
        if (!j->engine || j->dispatch_index + done == j->dispatch_count)
            os_accel_event(OS_ACCEL_VULKAN, OS_ACCEL_COMPLETE, 0);
    }
}

void a733_vk_account_stopped(void)
{
    for (struct job *j = vk.running; j; j = j->running_next) account_stopped(j);
}

int a733_vk_reset_stopped(void)
{
    a733_vk_abort();
    if (vk.jobs) os_accel_event(OS_ACCEL_VULKAN, OS_ACCEL_ABORT, 0);
    if (vk.spaces) vk.lost_through = vk.next_id;
    while (vk.jobs) {
        struct job *j = vk.jobs;
        vk.jobs = j->next;
        pvr_job_sync_retire(&j->refs[0]); pvr_job_sync_retire(&j->refs[1]);
        if (!release(j->storage)) return 0;
    }
    vk.running = vk.tail = NULL;
    while (vk.spaces) {
        struct space *s = vk.spaces;
        if (!pvr_vk_sync_store_finish_stopped(&s->sync) || !a733_vk_objects_reset_stopped(&s->objects) ||
            !a733_vk_engine_reset_stopped(&s->engines) || a733_vk_vm_reset_stopped(&s->vm) != SS_GPU_VK_OK || !free_space(s)) return 0;
    }
    vk.flushing = 0;
    background();
    atomic_store(&vk.lost, 0);
    changed();
    return 1;
}

/* App side. All pointers to mutable application data stop here. The worker
 * owns only the request snapshot and the streams copied into the retained job. */
static int snapshot_stream(struct ss_gpu_vk_stream *stream, unsigned char *to, size_t capacity)
{
    if (!stream->bytes) { stream->data = NULL; return 1; }
    if (stream->bytes > capacity || !stream->data) return 0;
    memcpy(to, stream->data, stream->bytes);
    stream->data = to;
    return 1;
}
static int snapshot(const struct ss_gpu_vk_request *in)
{
    vk.request = *in;
    if (in->op == SS_GPU_VK_RENDER) {
        struct ss_gpu_vk_render *r = &vk.request.render;
        if (!snapshot_stream(&r->geom, vk.raw_geom, sizeof(vk.raw_geom)) ||
            !snapshot_stream(&r->partial, vk.raw_pr, sizeof(vk.raw_pr)) ||
            !snapshot_stream(&r->fragment, vk.raw_frag, sizeof(vk.raw_frag))) return SS_GPU_VK_REFUSED;
    }
    if (in->op == SS_GPU_VK_ENGINE_SUBMIT) {
        const size_t count = in->dispatch.count;
        const struct ss_gpu_vk_stream *src = in->dispatch.streams;
        if (!src || !count || count > (SIZE_MAX - sizeof(struct job)) / sizeof(*vk.streams))
            return SS_GPU_VK_REFUSED;
        vk.streams = malloc(count * sizeof(*vk.streams));
        if (!vk.streams) return SS_GPU_VK_NO_MEMORY;
        for (size_t i = 0; i < count; ++i) {
            struct dispatch_stream *dst = &vk.streams[i];
            if (!src[i].data || !src[i].bytes || src[i].bytes > sizeof(dst->data)) return SS_GPU_VK_REFUSED;
            *dst = (struct dispatch_stream){.bytes=src[i].bytes,.flags=src[i].flags};
            memcpy(dst->data, src[i].data, dst->bytes);
        }
        vk.request.dispatch.streams = NULL;
    }
    if (in->op == SS_GPU_VK_SYNC_JOIN || in->op == SS_GPU_VK_SYNC_WAIT) {
        size_t n = in->sync.count;
        if (n > SIZE_MAX / sizeof(*vk.points) || (n && !in->sync.points)) return SS_GPU_VK_REFUSED;
        if (n) {
            vk.points = malloc(n * sizeof(*vk.points));
            if (!vk.points) return SS_GPU_VK_NO_MEMORY;
            memcpy(vk.points, in->sync.points, n * sizeof(*vk.points));
        }
        vk.request.sync.points = vk.points;
    }
    return SS_GPU_VK_OK;
}
static void drop_snapshot(void)
{
    free_snapshot();
    vk.abandoned = 0;
    atomic_store(&vk.rpc, RPC_IDLE);
}

static int wait_rpc(uint64_t end, struct ss_gpu_vk_reply *out)
{
    struct pvr_gpu_service *s = vk.r->service;
    for (;;) {
        uint64_t seq = pvr_gpu_service_event_sequence(s);
        struct pvr_gpu_service_reply reply;
        if (vk.request_ticket && pvr_gpu_service_collect(s, vk.request_ticket, &reply, 0)) {
            vk.request_ticket = 0;
            if (reply.result != PVR_GPU_SERVICE_OK) {
                /* A refused admission leaves the snapshot with the caller. */
                drop_snapshot();
                return reply.result == PVR_GPU_SERVICE_FAULT || reply.phase == PVR_GPU_SERVICE_RECOVERING ||
                       reply.epoch != vk.request_epoch || atomic_load(&vk.lost) ? SS_GPU_VK_LOST : SS_GPU_VK_REFUSED;
            }
        }
        if (!vk.request_ticket && atomic_load_explicit(&vk.rpc, memory_order_acquire) == RPC_DONE) {
            if (out) *out = vk.reply;
            int status = vk.status;
            drop_snapshot();
            return status;
        }
        if (sunstone_deadline_now_us() >= end ||
            pvr_gpu_service_wait_event(s, seq, end) == SUNSTONE_DEADLINE_ERROR) {
            /* Keep the transport ticket while the worker can own the snapshot. */
            vk.abandoned = 1;
            atomic_store(&vk.lost, 1);
            xTaskNotifyGive(s->worker);
            return SS_GPU_VK_LOST;
        }
    }
}
int a733_vk_reap_abandoned(uint64_t deadline)
{
    if (!vk.abandoned) return 1;
    if (xTaskGetCurrentTaskHandle() != vk.r->service->clients[0].task) return 0;
    (void)wait_rpc(deadline, NULL);
    return !vk.abandoned;
}

int ss_gpu_vk_call(const struct ss_gpu_vk_request *in, struct ss_gpu_vk_reply *out)
{
    if (!in || !out || !vk.r || xTaskGetSchedulerState() != taskSCHEDULER_RUNNING ||
        xTaskGetCurrentTaskHandle() != vk.r->service->clients[0].task || (unsigned)in->op > SS_GPU_VK_ENGINE_SUBMIT)
        return SS_GPU_VK_REFUSED;
    *out = (struct ss_gpu_vk_reply){0};
    if (vk.abandoned && !a733_vk_reap_abandoned(os_gpu_vulkan_deadline())) return SS_GPU_VK_LOST;
    if (in->op == SS_GPU_VK_QUERY) {
        out->id = PVR_FW_A733_BVNC; out->value = vk.capacity;
        out->dispatch_kicks = atomic_load_explicit(&vk.dispatch_kicks, memory_order_relaxed);
        return SS_GPU_VK_OK;
    }
    if (in->op == SS_GPU_VK_SPACE_CREATE || in->op == SS_GPU_VK_RENDER || in->op == SS_GPU_VK_ENGINE_SUBMIT) {
        int status = os_gpu_vulkan_admit();
        if (status != SS_GPU_VK_OK) return status;
    }
    if (atomic_load(&vk.lost)) return SS_GPU_VK_LOST;
    if (atomic_load(&vk.rpc) != RPC_IDLE) return SS_GPU_VK_LOST;
    const uint64_t end = os_gpu_vulkan_deadline(), now = sunstone_deadline_now_us();
    if (end <= now) return SS_GPU_VK_TIMEOUT;
    int status = snapshot(in);
    if (status != SS_GPU_VK_OK) { drop_snapshot(); return status; }
    struct pvr_gpu_service *s = vk.r->service;
    const struct pvr_gpu_service_request m = {PVR_GPU_SERVICE_RENDER_REPLAY, end - now};
    vk.request_epoch = atomic_load_explicit(&s->published_epoch, memory_order_acquire);
    vk.request_until = end;
    atomic_store(&vk.rpc, RPC_STAGED);
    if (!pvr_gpu_service_send_epoch(s, vk.request_epoch, &m, 0, &vk.request_ticket)) {
        drop_snapshot();
        return SS_GPU_VK_REFUSED;
    }
    return wait_rpc(end, out);
}
int ss_gpu_vk_wait(const struct ss_gpu_vk_request *q, uint64_t absolute_timeout_ns)
{
    if (!q || q->op != SS_GPU_VK_SYNC_WAIT) return SS_GPU_VK_REFUSED;
    uint64_t end = absolute_timeout_ns / 1000 + (absolute_timeout_ns % 1000 != 0);
    for (;;) {
        struct ss_gpu_vk_reply reply;
        int status = ss_gpu_vk_call(q, &reply);
        if (status != SS_GPU_VK_PENDING) return status;
        if (sunstone_deadline_now_us() >= end) return SS_GPU_VK_TIMEOUT;
        struct pvr_gpu_service *s = vk.r->service;
        const uint64_t seq = pvr_gpu_service_event_sequence(s);
        if (atomic_load(&vk.lost)) return SS_GPU_VK_LOST;
        if (vk.predicate_generation != atomic_load_explicit(&vk.progress, memory_order_acquire)) continue;
        if (pvr_gpu_service_wait_event(s, seq, end) == SUNSTONE_DEADLINE_ERROR) return SS_GPU_VK_LOST;
    }
}
