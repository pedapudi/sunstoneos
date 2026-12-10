/* The render path of the OS GPU service: one recorded Vulkan frame in a second
 * GPU address space (include/gpu_render.h, docs/designs/gpu-graphics.md).
 *
 * The objects follow drm/imagination's: the render context (pvr_context.c),
 * the HWRT dataset (pvr_hwrt.c), two free lists (pvr_free_list.c), and the
 * geometry and fragment queues with their timelines (pvr_queue.c). The ring
 * commands are the native renderer's (drivers/gpu/pvr_render_service.c),
 * which match pvr_queue.c's. */
#include "a733_gpu_render.h"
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
/* The diagnostic word follows the geometry and fragment timeline cache lines. */
#define PROBE_WORD_OFFSET 128u
#define PROBE_HOLD_US UINT64_C(50000)
enum { IDLE, COPY, BUILD, PUBLISH, RECORDS, CLEAN, FLUSH, FORMAT_GEOMETRY, FORMAT_FRAGMENT, SUBMIT, TAIL,
       RENDER, INVALIDATE, RELEASE, UNMAP, FAILED };
/* Object offsets: context 680 bytes with geometry state 160 and fragment
 * state 32 (pvr_render_context.h), 32-byte ring controls and memory context,
 * HWRT common 88 and data 384 bytes at 64-byte alignment, 64-byte free-list
 * records, and each timeline on its own cache line. */
enum { CONTEXT = 0, GEOMETRY_STATE = 704, FRAGMENT_STATE = 864, GEOMETRY_CONTROL = 896, FRAGMENT_CONTROL = 928,
       VM_CONTEXT = 960, HWRT_COMMON = 1024, HWRT_DATA = 1152, LOCAL_LIST = 1920, GLOBAL_LIST = 1984,
       GEOMETRY_TIMELINE = 2048, FRAGMENT_TIMELINE = 2112, GEOMETRY_RING = 4096, FRAGMENT_RING = 6144 };
/* Free-list identities in the firmware's events; drm/imagination numbers its
 * firmware objects from one. */
enum { LOCAL_ID = 1, GLOBAL_ID = 2 };
/* The render context's identity in the firmware's events; the compute
 * queue's context is 1 (gpu_queue.c). */
enum { RENDER_CONTEXT_ID = 2 };
/* A target's objects are released as drm/imagination destroys them, with the
 * CLEANUP command and a wait for its return (pvr_fw_structure_cleanup): the
 * fragment and geometry contexts (pvr_queue_cleanup_fw_context), the HWRT
 * data last to first (pvr_hwrt_dataset_release), then the free lists the data
 * name (pvr_free_list_release). */
static const struct { uint32_t type, offset; } cleanups[] = {
    {0, CONTEXT + 152}, {0, CONTEXT}, {1, HWRT_DATA + 384}, {1, HWRT_DATA}, {2, LOCAL_LIST}, {2, GLOBAL_LIST}};
enum { RETURN_EXECUTED = 1, RETURN_BUSY = 2 };

static struct a733_gpu_render *instance;
static uint64_t counter(void)
{ uint64_t v; __asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(v) :: "memory"); return v; }
static uint32_t us(uint64_t ticks) { return ticks / 24 > UINT32_MAX ? UINT32_MAX : (uint32_t)(ticks / 24); }
static uint64_t page_round(uint64_t n) { return (n + PAGE - 1) & ~(uint64_t)(PAGE - 1); }
static uint32_t fw(unsigned offset) { return A733_GPU_RENDER_OBJECTS + offset; }
static unsigned char *object(const struct a733_gpu_render *r, unsigned offset)
{ return (unsigned char *)r->objects_extent.cpu + offset; }

static int acquire(struct device_memory_pool *pool, uint64_t owner, size_t bytes,
                   struct device_memory_lease *lease, struct device_memory_extent *extent)
{
    if (!device_memory_acquire(pool, owner, bytes, lease, extent)) return 0;
    device_memory_lookup(pool, *lease)->state = DEVICE_MEMORY_DEVICE;
    memset((void *)extent->cpu, 0, extent->bytes);
    return extent->cpu == extent->physical;
}
int a733_gpu_render_prepare(struct a733_gpu_render *r, struct a733_gpu_reserved *g, struct pvr_gpu_service *s,
                            struct pvr_compute_queue *q, uint64_t owner)
{
    if (!r || !g || !s || !q || !owner || r->service || instance ||
        xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED || !g->prepared || s->initialized ||
        g->config.compute_queue != q || g->config.render_queue ||
        !acquire(g->nc_pool, owner, A733_GPU_RENDER_PAGES * PAGE, &r->objects_lease, &r->objects_extent) ||
        !a733_gpu_identity_mapped(r->objects_extent.cpu, A733_GPU_RENDER_PAGES * PAGE, 0x44, 1)) return 0;
    for (unsigned i = 0; i < A733_GPU_RENDER_PAGES; ++i) r->object_pages[i] = r->objects_extent.physical + i * PAGE;
    r->object = (struct pvr_mips_object){r->object_pages, A733_GPU_RENDER_PAGES, A733_GPU_RENDER_OBJECTS,
        PVR_MIPS_UNCACHED};
    r->service = s; r->queue = q; r->firmware = g; r->owner = owner;
    g->config.render_queue = r;
    instance = r;
    return 1;
}
unsigned a733_gpu_render_objects(struct a733_gpu_render *r, struct pvr_mips_object *out, unsigned n)
{
    if (r != instance || !out || !n) return 0;
    *out = r->object;
    return 1;
}
int a733_gpu_render_active(const struct a733_gpu_render *r)
{ return atomic_load_explicit(&r->state, memory_order_acquire) == A733_GPU_RENDER_RUNNING; }
uint64_t a733_gpu_render_wake(const struct a733_gpu_render *r, uint64_t now)
{
    if (!a733_gpu_render_active(r)) return UINT64_MAX;
    /* Every wait (the MMU flush, a kernel-queue slot, the render) ends with
     * a firmware interrupt, which wakes the worker; the deadline bounds it. */
    (void)now;
    if (r->fence_wake && r->fence_wake < r->deadline) return r->fence_wake;
    return r->deadline;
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

static void finish(struct a733_gpu_render *r, unsigned result, unsigned detail, unsigned line)
{
    r->result.result = (uint16_t)result; r->result.detail = (uint16_t)detail;
    r->line = line;
    r->result.frame = r->frame;
    r->result.grow_requests = r->grow_requests; r->result.grown_pages = r->grown_pages;
    r->result.resets = r->resets; r->result.reset_value = r->reset_value; r->resets = 0;
    /* A refusal leaves the device in service; only a fault ends replays. */
    atomic_store_explicit(&r->state, result == GPU_QUEUE_FAULT ? A733_GPU_RENDER_FAILED : A733_GPU_RENDER_DONE,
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
        pvr_gpu_crumb_fail(PVR_GPU_CRUMB_QUEUE, 0x400u | (r->reset_flags & 7u) << 8 | (detail & 0xffu), line,
            r->reset_flags ? r->reset_value : (uint32_t)r->phase << 28 | (r->frame & 0xfffu) << 16 |
            (__atomic_load_n((uint32_t *)object(r, GEOMETRY_TIMELINE), __ATOMIC_ACQUIRE) & 0xffu) << 8 |
            (__atomic_load_n((uint32_t *)object(r, FRAGMENT_TIMELINE), __ATOMIC_ACQUIRE) & 0xffu),
            PVR_GPU_CRUMB_HERE());
        r->phase = FAILED; r->error = detail;
        if (r->geometry.phase) (void)pvr_cccb_abort(&r->geometry);
        if (r->fragment.phase) (void)pvr_cccb_abort(&r->fragment);
        finish(r, GPU_QUEUE_FAULT, detail, line);
    }
    return -1;
}
/* A package the render path cannot use, found before any device access: the
 * replay ends REFUSED and the device stays in service. */
static int refuse(struct a733_gpu_render *r, unsigned detail, unsigned line)
{
    r->phase = IDLE;
    finish(r, GPU_QUEUE_REFUSED, detail, line);
    return 1;
}
void a733_gpu_render_abort(struct a733_gpu_render *r)
{
    if (r && a733_gpu_render_active(r)) (void)fault(r, GPU_QUEUE_SERVICE, __LINE__);
}

int a733_gpu_render_begin(struct a733_gpu_render *r, const struct pvr_gpu_service_message *m)
{
    if (r != instance || !m || r->phase != IDLE ||
        atomic_load_explicit(&r->state, memory_order_acquire) != A733_GPU_RENDER_STAGED) return 0;
    const struct gpu_render_replay c = r->request;
    const struct pvr_compute_queue *q = r->queue;
    uint64_t now, deadline;
    int ok = c.operation <= GPU_RENDER_RELEASE &&
        (!c.fence_probe || (c.operation == GPU_RENDER_FRAME && c.fence_probe <= 2 && c.job_us > PROBE_HOLD_US)) &&
        pvr_gpu_service_now(r->service, &now) == 1 && a733_deadline_after(now, m->request.timeout_us, &deadline);
    if (ok && c.operation == GPU_RENDER_BUILD) {
        ok = c.package_lease < q->lease_count && c.memory_lease < q->lease_count &&
            c.package_lease != c.memory_lease && c.package_bytes >= PVR_REPLAY_HEADER_BYTES;
        const struct gpu_queue_lease_info *src = ok ? &q->lease[c.package_lease] : NULL;
        const struct gpu_queue_lease_info *mem = ok ? &q->lease[c.memory_lease] : NULL;
        /* The package is CPU-readable; the memory is GPU-writable and read-only
         * to the application, so only the GPU and this kernel copy write it. */
        ok = ok && (src->access & SS_ACCESS_READ) && c.package_bytes <= src->bytes &&
            (mem->access & (SS_ACCESS_READ | SS_ACCESS_WRITE | SS_ACCESS_GPU_WRITE)) ==
                (SS_ACCESS_READ | SS_ACCESS_GPU_WRITE) &&
            page_round(c.package_bytes) <= mem->bytes &&
            a733_gpu_identity_mapped(src->address, c.package_bytes, 0xff, 0) &&
            a733_gpu_identity_mapped(mem->address, mem->bytes, 0xff, 1);
        if (ok) {
            r->source = src->address; r->source_bytes = c.package_bytes;
            r->next_memory = mem->address; r->next_memory_bytes = mem->bytes;
        }
    } else if (ok && c.operation == GPU_RENDER_FRAME) {
        /* The target's commands name its memory; another lease is another target. */
        ok = r->target && c.package_lease == r->target_request.package_lease &&
            c.memory_lease == r->target_request.memory_lease && r->frame < UINT32_MAX / 2;
    } else ok = ok && r->target;
    if (!ok) {
        atomic_store_explicit(&r->state, A733_GPU_RENDER_IDLE, memory_order_release);
        return 0;
    }
    r->waiting = 0;
    atomic_store_explicit(&r->interrupts, 0, memory_order_relaxed); r->deadline = deadline; r->epoch = r->service->epoch;
    r->result = (struct gpu_render_result){0};
    r->fence_wake = r->fence_released = 0;
    r->begun = counter();
    if (c.operation == GPU_RENDER_FRAME) {
        ++r->frame;
        r->phase = SUBMIT;
    } else {
        r->rebuild = c.operation == GPU_RENDER_BUILD;
        if (r->rebuild) r->target_request = c;
        if (r->target) {
            r->cleanup_index = 0; r->cleanup_sent = 0;
            r->phase = RELEASE;
        } else {
            r->memory = r->next_memory; r->memory_bytes = r->next_memory_bytes;
            r->copied = r->cleaned = 0;
            r->phase = COPY;
        }
    }
    atomic_store_explicit(&r->state, A733_GPU_RENDER_RUNNING, memory_order_release);
    return 1;
}
/* The target's events, from the control poll. A FREELIST_GROW request for
 * one of its lists, which the next replay step answers (pvr_free_list.c).
 * A CONTEXT_RESET_NOTIFICATION naming its context, which drm/imagination
 * receives and ignores (pvr_ccb.c, process_fwccb_command): completion stays
 * the timeline values and the request's deadline, and the replay counts the
 * notification and keeps its fields for the result and the failure record.
 * A reset naming another context only goes into the record. */
int a733_gpu_render_event(struct a733_gpu_render *r, const unsigned char command[PVR_CCB_COMMAND_BYTES])
{
    struct pvr_gpu_event e;
    /* The target's objects live in the firmware from its first kick to its
     * release, between requests too; the next request's first step answers
     * a growth request that arrives between them. */
    if (r != instance || !r->target ||
        pvr_gpu_event_decode(command, PVR_CCB_COMMAND_BYTES, &e) != PVR_GPU_EVENT_DECODE_OK) return 0;
    if (e.kind == PVR_GPU_EVENT_RESET) {
        /* Reason, engine and job, or the low word of the faulting address
         * when the firmware reports a page fault. */
        r->reset_value = e.data.reset.flags & 1 ? (uint32_t)e.data.reset.fault_address :
            e.data.reset.reason << 24 | (e.data.reset.engine & 0xffu) << 16 | (e.data.reset.job & 0xffffu);
        r->reset_flags = 4u | (e.data.reset.flags & 3u);
        if (e.data.reset.context != RENDER_CONTEXT_ID && !(e.data.reset.flags & 2)) return 0;
        if (r->resets < UINT32_MAX) ++r->resets;
        return 1;
    }
    if (e.kind != PVR_GPU_EVENT_GROW || (e.data.id != LOCAL_ID && e.data.id != GLOBAL_ID)) return 0;
    r->grow_pending |= e.data.id == LOCAL_ID ? 1u : 2u;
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
    const struct pvr_replay_package *p = &r->package;
    if (!acquire(r->firmware->wb_pool, r->owner, page_round((uint64_t)p->buffers * sizeof(struct pvr_gpu_mapping)),
                 &r->maps_lease, &r->maps_extent)) return 0;
    struct pvr_gpu_mapping *maps = (struct pvr_gpu_mapping *)r->maps_extent.cpu;
    for (uint32_t i = 0; i < p->buffers; ++i) {
        struct pvr_replay_buffer b = pvr_replay_buffer_at((const void *)r->memory, i);
        maps[i] = (struct pvr_gpu_mapping){b.address, r->memory + b.offset, page_round(b.bytes), 12,
            PVR_GPU_VM_SLC_BYPASS | ((b.flags & 2) ? PVR_GPU_VM_FW_PROTECT : 0)};
    }
    if (!pvr_gpu_vm_require(maps, p->buffers, &r->requirements) || !r->requirements.table_pages) return 0;
    /* The table pages, then their physical addresses on the pages after them. */
    const uint64_t tables = r->requirements.table_bytes;
    if (!acquire(r->firmware->wb_pool, r->owner, tables + page_round(8 * (uint64_t)r->requirements.table_pages),
                 &r->table_lease, &r->table_extent)) return 0;
    uint64_t *pages = (uint64_t *)(r->table_extent.cpu + tables);
    for (unsigned i = 0; i < r->requirements.table_pages; ++i) pages[i] = r->table_extent.physical + i * PAGE;
    const struct pvr_gpu_vm_tables t = {(void *)r->table_extent.cpu, tables, pages, r->requirements.table_pages};
    return a733_gpu_vm_memory_init(&r->vm, &t, object(r, VM_CONTEXT), r->objects_extent.physical + VM_CONTEXT) &&
        a733_gpu_vm_memory_build(&r->vm, maps, p->buffers) == A733_GPU_VM_MEMORY_OK &&
        a733_gpu_vm_memory_publish_begin(&r->vm) == A733_GPU_VM_MEMORY_AGAIN;
}
/* The parameter-manager pages follow the package copy. Their page numbers
 * fill the end of each free list (pvr_free_list_insert_pages_locked); the
 * firmware records, the HWRT dataset and the render context name them. */
static int records(struct a733_gpu_render *r)
{
    const struct pvr_replay_package *p = &r->package;
    const struct pvr_replay_free_list *lists[] = {&p->local, &p->global};
    const unsigned at[] = {LOCAL_LIST, GLOBAL_LIST}, id[] = {LOCAL_ID, GLOBAL_ID};
    uint64_t page = r->pm_base;
    for (unsigned l = 0; l < 2; ++l) {
        uint32_t first;
        pvr_replay_free_list(lists[l], id[l], object(r, at[l]), &first);
        /* The list's buffer lies in the copy (pvr_replay_parse). */
        uint32_t *entries = NULL;
        for (uint32_t i = 0; i < p->buffers && !entries; ++i) {
            struct pvr_replay_buffer b = pvr_replay_buffer_at((const void *)r->memory, i);
            if (lists[l]->address >= b.address && lists[l]->address - b.address < b.bytes)
                entries = (uint32_t *)(r->memory + b.offset + (lists[l]->address - b.address));
        }
        if (!entries) return 0;
        for (uint32_t i = 0; i < lists[l]->initial; ++i, page += PAGE) entries[first + i] = (uint32_t)(page >> 12);
        r->lists[l] = (struct a733_gpu_render_list){entries, lists[l]->initial,
            pvr_get32(object(r, at[l]) + 48)};
    }
    r->pm_next = page;
    unsigned char data[2][384];
    pvr_replay_hwrt(p, fw(HWRT_COMMON), fw(LOCAL_LIST), fw(GLOBAL_LIST), object(r, HWRT_COMMON), data);
    memcpy(object(r, HWRT_DATA), data[0], 384); memcpy(object(r, HWRT_DATA + 384), data[1], 384);
    /* Linux copies the recorded static state into the first geometry core's
     * slot only (init_render_fw_objs); the second stays zero. */
    struct pvr_render_context_config c = {.bvnc = PVR_FW_A733_BVNC, .callstack = p->callstack, .priority = 1,
        .context_id = RENDER_CONTEXT_ID, .owner_id = (uint32_t)r->owner};
    memcpy(c.switch_registers, p->switch_registers, sizeof(p->switch_registers));
    const struct pvr_compute_buffer regions[PVR_RENDER_CONTEXT_REGIONS] = {
        {object(r, CONTEXT), PVR_RENDER_CONTEXT_BYTES, fw(CONTEXT)},
        {object(r, GEOMETRY_STATE), PVR_RENDER_GEOM_STATE_BYTES, fw(GEOMETRY_STATE)},
        {object(r, FRAGMENT_STATE), PVR_RENDER_FRAG_STATE_BYTES, fw(FRAGMENT_STATE)},
        {object(r, GEOMETRY_CONTROL), PVR_CCCB_CONTROL_BYTES, fw(GEOMETRY_CONTROL)},
        {object(r, GEOMETRY_RING), RING_BYTES, fw(GEOMETRY_RING)},
        {object(r, FRAGMENT_CONTROL), PVR_CCCB_CONTROL_BYTES, fw(FRAGMENT_CONTROL)},
        {object(r, FRAGMENT_RING), RING_BYTES, fw(FRAGMENT_RING)},
        {object(r, VM_CONTEXT), PVR_GPU_VM_CONTEXT_BYTES, fw(VM_CONTEXT)}};
    if (!pvr_render_context_build(&c, regions)) return 0;
    r->frame = 1; r->grow_requests = r->grown_pages = 0; r->grow_pending = 0;
    __atomic_store_n((uint32_t *)object(r, GEOMETRY_TIMELINE), 0, __ATOMIC_RELAXED);
    __atomic_store_n((uint32_t *)object(r, FRAGMENT_TIMELINE), 0, __ATOMIC_RELAXED);
    __asm__ volatile("dsb sy" ::: "memory");
    return 1;
}

/* The frame's HWRT data: Mesa moves to the dataset's other data after each
 * frame's fragment job (pvr_arch_job_render.c, rt_data_idx), as the native
 * renderer does (pvr_render_service.c); frame 1 uses the first. */
static uint32_t frame_data(const struct a733_gpu_render *r) { return fw(HWRT_DATA + 384 * ((r->frame - 1) & 1)); }
/* One frame's commands: drm/imagination writes each job's commands at SUBMIT,
 * with the frame's values on the timelines: geometry frame; fragment one less
 * than twice frame at the partial render and twice frame at the fragment
 * command (pvr_queue.c). */
static void frame_commands(struct a733_gpu_render *r)
{
    const uint32_t k = r->frame;
    pvr_replay_commands(&r->package, frame_data(r), fw(GEOMETRY_TIMELINE), k, r->geometry_command,
                        r->partial_command, r->fragment_command);
    pvr_put32(r->geometry_update, fw(GEOMETRY_TIMELINE)); pvr_put32(r->geometry_update + 4, k);
    pvr_put32(r->fragment_fence, fw(GEOMETRY_TIMELINE)); pvr_put32(r->fragment_fence + 4, k);
    pvr_put32(r->partial_update, fw(FRAGMENT_TIMELINE)); pvr_put32(r->partial_update + 4, 2 * k - 1);
    pvr_put32(r->fragment_update, fw(FRAGMENT_TIMELINE)); pvr_put32(r->fragment_update + 4, 2 * k);
}
/* Answer one growth request: new pages from the rest of the memory lease,
 * their numbers below the list's pages in use, then the GROW_UPDATE, sent
 * without a return slot as pvr_free_list_process_grow_req sends it.
 * 1 answered, 0 waiting for a kernel-queue slot, -1 failed. */
static int grow(struct a733_gpu_render *r, uint64_t t)
{
    const unsigned l = r->grow_pending & 1u ? 0 : 1;
    const struct pvr_replay_free_list *f = l ? &r->package.global : &r->package.local;
    struct a733_gpu_render_list *list = &r->lists[l];
    if (!r->grow_staged) {
        const uint64_t end = r->memory + r->memory_bytes;
        const uint64_t available = r->pm_next <= end ? (end - r->pm_next) / PAGE : 0;
        uint32_t start = 0;
        const uint32_t delta = pvr_replay_grow(f, fw(l ? GLOBAL_LIST : LOCAL_LIST),
            available > UINT32_MAX ? UINT32_MAX : (uint32_t)available, &list->active, &list->ready, &start,
            r->grow_response);
        for (uint32_t i = 0; i < delta; ++i, r->pm_next += PAGE) list->entries[start + i] = (uint32_t)(r->pm_next >> 12);
        const uintptr_t first = (uintptr_t)(list->entries + start);
        if (delta && !aarch64_device_cache(AARCH64_CACHE_CLEAN, first & ~(uintptr_t)63,
                ((first & 63) + 4 * (uint64_t)delta + 63) & ~(uint64_t)63)) return -1;
        ++r->grow_requests; r->grown_pages += delta;
        r->grow_staged = 1;
    }
    const enum pvr_ccb_result k = pvr_ccb_submit_noreply(&r->service->queue, r->grow_response, t, r->deadline);
    if (k == PVR_CCB_AGAIN) return 0;
    if (k != PVR_CCB_OK) return -1;
    r->grow_staged = 0; r->grow_pending &= ~(1u << l);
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
    if (a >= r->frame) return 1;
    /* The firmware dependency cursor points to the first blocked command
     * (pvr_rogue_fwif_shared.h:105-130). Read before the CPU changes its word. */
    uint32_t cursor, header[PVR_CCCB_HEADER_BYTES / 4 + 2];
    if (geometry_read(r, PVR_CCCB_CONTROL, 8, &cursor, sizeof(cursor)) &&
        cursor <= RING_BYTES - sizeof(header) &&
        geometry_read(r, PVR_CCCB_COMMANDS, cursor, header, sizeof(header)))
        r->result.fence_blocked = header[0] == (PVR_CCB_MAGIC | PVR_JOB_FENCE) && header[1] == 8 &&
            header[PVR_CCCB_HEADER_BYTES / 4] == fw(GEOMETRY_TIMELINE) + PROBE_WORD_OFFSET &&
            header[PVR_CCCB_HEADER_BYTES / 4 + 1] == 1;
    r->result.fence_geometry = a;
    r->result.fence_fragment = b;
    r->fence_released = counter();
    __atomic_store_n((uint32_t *)(object(r, GEOMETRY_TIMELINE) + PROBE_WORD_OFFSET), 1, __ATOMIC_RELAXED);
    /* A CPU store has no GPU completion interrupt. Publish it and reschedule
     * blocked queues with an uncounted GP MTS kick (rgxfwutils.c:3905-3910,
     * 3974-3979, rgx_common.h:95). */
    struct pvr_ccb *q = &r->service->queue;
    r->result.fence_release_us = us(r->fence_released - r->kicked);
    return q->ops.barrier(q->context, PVR_CCB_RELEASE) == 1 &&
        q->ops.kick(q->context, 0x0b00, 0) == 1 &&
        q->ops.barrier(q->context, PVR_CCB_DEVICE_COMPLETE) == 1;
}

static int step(struct a733_gpu_render *r);
int a733_gpu_render_poll(struct a733_gpu_render *r)
{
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
    if (t >= r->deadline && r->phase != RENDER) return fault(r, GPU_QUEUE_HANG, __LINE__);
    if (r->fence_wake && t >= r->fence_wake && t < r->deadline && !release_probe(r))
        return fault(r, GPU_QUEUE_SERVICE, __LINE__);
    if (r->grow_pending) {
        const int g = grow(r, t);
        return g < 0 ? fault(r, GPU_QUEUE_SERVICE, __LINE__) : g;
    }
    switch (r->phase) {
    case COPY: {
        uint64_t n = r->source_bytes - r->copied;
        if (n > STEP_BYTES) n = STEP_BYTES;
        memcpy((void *)(r->memory + r->copied), (const void *)(r->source + r->copied), n);
        if ((r->copied += n) < r->source_bytes) return 1;
        /* Parse the copy, which only this kernel and the GPU write. */
        if (!pvr_replay_parse((const void *)r->memory, r->source_bytes, &r->package))
            return refuse(r, GPU_QUEUE_PROGRAM, __LINE__);
        r->pm_pages = (uint64_t)r->package.global.initial + r->package.local.initial;
        r->pm_base = r->memory + page_round(r->source_bytes);
        if (r->pm_pages * PAGE > r->memory + r->memory_bytes - r->pm_base)
            return refuse(r, GPU_QUEUE_RANGE, __LINE__);
        const struct pvr_replay_buffer image = pvr_replay_buffer_at((const void *)r->memory, r->package.image_buffer);
        r->image = r->memory + image.offset + r->package.image_offset;
        r->phase = BUILD;
        return 1;
    }
    case BUILD:
        if (!build(r)) return fault(r, GPU_QUEUE_MAINTENANCE, __LINE__);
        r->phase = PUBLISH;
        return 1;
    case PUBLISH: {
        enum a733_gpu_vm_memory_result v = a733_gpu_vm_memory_poll(&r->vm);
        if (v == A733_GPU_VM_MEMORY_OK) r->phase = RECORDS;
        else if (v != A733_GPU_VM_MEMORY_AGAIN) return fault(r, GPU_QUEUE_MAINTENANCE, __LINE__);
        return 1;
    }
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
        if (!aarch64_device_cache(AARCH64_CACHE_CLEAN, r->memory + r->cleaned, n))
            return fault(r, GPU_QUEUE_MAINTENANCE, __LINE__);
        if ((r->cleaned += n) < total) return 1;
        /* drm/imagination flushes the MMU caches before a job whose mappings
         * changed (pvr_job.c, pvr_mmu_flush_exec). */
        if (pvr_gpu_service_mmu_flush(r->service, 1, r->deadline) < 0) return fault(r, GPU_QUEUE_MAINTENANCE, __LINE__);
        r->phase = FLUSH;
        return 1;
    }
    case FLUSH: {
        const int f = pvr_gpu_service_mmu_flush(r->service, 0, r->deadline);
        if (f < 0) return fault(r, GPU_QUEUE_MAINTENANCE, __LINE__);
        if (!f) return 0;
        const struct pvr_cccb_ops g = {now, geometry_read, geometry_write, barrier};
        const struct pvr_cccb_ops f2 = {now, fragment_read, fragment_write, barrier};
        if (!pvr_cccb_init(&r->geometry, &g, r, &r->service->queue, RING_BYTES, fw(CONTEXT), r->deadline) ||
            !pvr_cccb_init(&r->fragment, &f2, r, &r->service->queue, RING_BYTES, fw(CONTEXT) + 152, r->deadline))
            return fault(r, GPU_QUEUE_SERVICE, __LINE__);
        r->phase = FORMAT_GEOMETRY;
        return 1;
    }
    case FORMAT_GEOMETRY:
    case FORMAT_FRAGMENT: {
        enum pvr_cccb_result c = pvr_cccb_poll(r->phase == FORMAT_GEOMETRY ? &r->geometry : &r->fragment);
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
        frame_commands(r);
        const uint32_t k0 = r->frame;
        struct pvr_cccb_command geometry[] = {
            {0},
            {PVR_CCB_MAGIC | PVR_CCCB_TASK | 201, PVR_REPLAY_GEOMETRY_BYTES, k0, k0, r->geometry_command},
            {PVR_CCB_MAGIC | 213, 8, 0, 0, r->geometry_update}};
        const struct pvr_job_ufo probe = {fw(GEOMETRY_TIMELINE) + PROBE_WORD_OFFSET, r->request.fence_probe};
        if (r->request.fence_probe) {
            if (!pvr_job_sync_command(geometry, PVR_JOB_FENCE, &probe, 1)) return fault(r, GPU_QUEUE_SERVICE, __LINE__);
            __atomic_store_n((uint32_t *)(object(r, GEOMETRY_TIMELINE) + PROBE_WORD_OFFSET), 2, __ATOMIC_RELAXED);
        }
        const unsigned first_command = !r->request.fence_probe;
        const struct pvr_cccb_command partial[] = {
            {PVR_CCB_MAGIC | 215, 8, 0, 0, r->fragment_fence},
            {PVR_CCB_MAGIC | PVR_CCCB_TASK | 204, PVR_REPLAY_FRAGMENT_BYTES, k0, k0, r->partial_command},
            {PVR_CCB_MAGIC | 213, 8, 0, 0, r->partial_update}};
        const uint32_t cleanup = frame_data(r) + 320;
        const enum pvr_cccb_result k = pvr_cccb_try_kick_pair(&r->geometry, &r->fragment, geometry + first_command, 3 - first_command, partial, 3,
                                                              &cleanup, 1, t, r->deadline);
        /* A full kernel queue frees a slot when the firmware reads it, which
         * its interrupt reports. */
        if (k == PVR_CCCB_AGAIN) return 0;
        if (k != PVR_CCCB_OK) return fault(r, GPU_QUEUE_SERVICE, __LINE__);
        r->kicked = counter();
        if (r->request.fence_probe == 1) {
            uint64_t kicked_us;
            if (!pvr_gpu_service_now(r->service, &kicked_us) ||
                !a733_deadline_after(kicked_us, PROBE_HOLD_US, &r->fence_wake))
                return fault(r, GPU_QUEUE_SERVICE, __LINE__);
        }
        r->result.submit_us = us(r->kicked - r->begun);
        /* From here the firmware holds the target's objects. */
        r->target = 1;
        r->phase = TAIL;
    }
        /* fall through */
    case TAIL: {
        const struct pvr_cccb_command fragment[] = {
            {PVR_CCB_MAGIC | PVR_CCCB_TASK | 203, PVR_REPLAY_FRAGMENT_BYTES, r->frame, r->frame, r->fragment_command},
            {PVR_CCB_MAGIC | 213, 8, 0, 0, r->fragment_update}};
        const uint32_t cleanup = frame_data(r) + 320;
        const enum pvr_cccb_result k = pvr_cccb_try_kick(&r->fragment, fragment, 2, &cleanup, 1, t, r->deadline);
        if (k == PVR_CCCB_AGAIN) return 0;
        if (k != PVR_CCCB_OK) return fault(r, GPU_QUEUE_SERVICE, __LINE__);
        r->phase = RENDER;
        return 1;
    }
    case RENDER: {
        /* The dependent fragment timeline first; the acquire orders the
         * geometry read after it. */
        const uint32_t b = __atomic_load_n((uint32_t *)object(r, FRAGMENT_TIMELINE), __ATOMIC_ACQUIRE);
        const uint32_t a = __atomic_load_n((uint32_t *)object(r, GEOMETRY_TIMELINE), __ATOMIC_ACQUIRE);
        const uint32_t k = r->frame;
        r->result.geometry_timeline = a; r->result.fragment_timeline = b;
        /* The previous frame's values or this one's, the fragment never
         * ahead of its geometry. */
        if (a > k || b > 2 * k || (b + 1) / 2 > a || a + 1 < k || b + 2 < 2 * k)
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
            r->phase = INVALIDATE;
            return 1;
        }
        if (t >= r->deadline) return fault(r, GPU_QUEUE_HANG, __LINE__);
        return 0;
    }
    case INVALIDATE: {
        /* The GPU wrote the image to memory past the CPU caches; drop any
         * line the CPU holds before the application reads it. */
        const uint64_t bytes = (uint64_t)r->package.row_pitch * r->package.height;
        if (!aarch64_device_cache(AARCH64_CACHE_INVALIDATE, r->image & ~(uint64_t)63,
                                  ((r->image & 63) + bytes + 63) & ~(uint64_t)63))
            return fault(r, GPU_QUEUE_MAINTENANCE, __LINE__);
        r->result.image = r->image;
        r->result.width = r->package.width; r->result.height = r->package.height;
        r->result.row_pitch = r->package.row_pitch;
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
                                                                fw(cleanups[r->cleanup_index].offset)};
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
        /* No firmware object names the second address space now. Clear its
         * memory-context record, which points at the tables, and return the
         * tables and the mapping list to their pool; the next replay's MMU
         * flush drops what the GPU's MMU still caches. */
        memset(object(r, VM_CONTEXT), 0, PVR_GPU_VM_CONTEXT_BYTES);
        __asm__ volatile("dsb sy" ::: "memory");
        struct device_memory_lease *leases[] = {&r->table_lease, &r->maps_lease};
        for (unsigned i = 0; i < 2; ++i) {
            struct device_memory_allocation *a = device_memory_lookup(r->firmware->wb_pool, *leases[i]);
            if (!a || a->state != DEVICE_MEMORY_DEVICE) return fault(r, GPU_QUEUE_SERVICE, __LINE__);
            a->state = DEVICE_MEMORY_CPU;
            if (!device_memory_release(r->firmware->wb_pool, *leases[i])) return fault(r, GPU_QUEUE_SERVICE, __LINE__);
            *leases[i] = (struct device_memory_lease){0};
        }
        r->vm = (struct a733_gpu_vm_memory){0};
        r->geometry = (struct pvr_cccb){0}; r->fragment = (struct pvr_cccb){0};
        r->target = 0; r->frame = 0;
        r->result.release_us = us(counter() - r->begun);
        if (r->rebuild) {
            /* A BUILD replaces the target: the new one starts now. */
            r->memory = r->next_memory; r->memory_bytes = r->next_memory_bytes;
            r->copied = r->cleaned = 0;
            r->phase = COPY;
            return 1;
        }
        r->phase = IDLE;
        finish(r, GPU_QUEUE_OK, GPU_QUEUE_NO_DETAIL, __LINE__);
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
        if (request->operation > GPU_RENDER_RELEASE || !request->job_us || request->job_us > INT64_MAX) return GPU_QUEUE_REFUSED;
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
