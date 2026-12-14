/* Retained native compute queue backing and immutable GPU address space. */
#include "sunstone_stack_callbacks.h"
#include "a733_gpu_queue.h"
#include "a733_range.h"
#include "a733_gpu_mapping.h"
#include "pvr_compute_context.h"
#include "a733_gpu_backend.h"
#include "aarch64_device_memory.h"
#include <string.h>

extern unsigned char __device_pool_start[], __device_pool_end[], __uncached_pool_start[], __uncached_pool_end[];
enum { NEW, ACQUIRED, BUILT, BOUND, FAILED, REBUILDING };
#define PAGE 4096u
/* Mesa pvr_device.c:835-842 reserves one maximum instruction for USC prefetch.
 * rogue_hw_defs.h:47 gives its size. The PDS USC instruction offset is 32 bits. */
#define USC_PREFETCH_BYTES 32u
#define USC_HEAP_BYTES (UINT64_C(1) << 32)
#define BLOCK GPU_QUEUE_LEASE_ALIGN
#define LEASE_ADDRESS_BYTES (UINT64_C(1) << 36)
static const uint32_t context_bytes[PVR_COMPUTE_QUEUE_OBJECTS] = {232, 4, 32, PAGE, 32, 64};
/* Firmware PDS and USC heap bases, programmed by the firmware's system
 * initialization, and the general heap of the pinned native profile. */
static const uint64_t heap_base[3] = {UINT64_C(0xda00000000), UINT64_C(0xe000000000), UINT64_C(0x8000000000)};
static size_t rounded(size_t n) { return (n + PAGE - 1) & ~(size_t)(PAGE - 1); }
static uint64_t program_address(unsigned i)
{ return heap_base[i < 2 ? 1 : i < PVR_PROGRAM_CDM_RESUME ? 0 : 2] + 0x10000 + i * 0x50000u; }

size_t a733_gpu_queue_uncached_bytes(void)
{
    /* The primary queue can hold one context. In the uncached case the
     * job span replaces one of the fixed-size firmware object pages. */
    return (PVR_COMPUTE_QUEUE_OBJECTS - 1) * PAGE +
        rounded(program_address(PVR_PROGRAM_PDS_TERMINATE) - A733_GPU_QUEUE_JOB_GPU);
}

static int private_image(uintptr_t cpu, size_t bytes)
{
    return cpu >= UINT32_C(0x41000000) && cpu < (uintptr_t)__device_pool_start &&
        bytes <= (uintptr_t)__device_pool_start - cpu && a733_gpu_identity_mapped(cpu, bytes, 0xff, 1);
}
static struct pvr_mips_buffer child(struct device_memory_extent parent, size_t off, size_t bytes, uint64_t *pages)
{
    for (unsigned i = 0; i < bytes / PAGE; ++i) pages[i] = parent.physical + off + i * PAGE;
    return (struct pvr_mips_buffer){{(void *)(parent.cpu + off), bytes}, pages, (uint32_t)(bytes / PAGE)};
}
static int acquire(struct device_memory_pool *pool, uint64_t owner, size_t bytes,
                   struct device_memory_lease *token, struct device_memory_extent *extent)
{
    if (!device_memory_acquire(pool, owner, bytes, token, extent)) return 0;
    memset((void *)extent->cpu, 0, extent->bytes);
    return extent->cpu == extent->physical;
}
static int acquire_wb(struct a733_gpu_queue *s, size_t bytes, struct umem_buf *buf,
                      struct device_memory_lease *token, struct device_memory_extent *extent)
{
    if (!s->ledger) return acquire(s->firmware->wb_pool, s->owner, bytes, token, extent);
    struct umem_request request = {.bytes=bytes, .policy=UMEM_WB, .owner=UMEM_OWNER_KERNEL,
        .device_mask=UMEM_DEV_GPU, .flags=UMEM_RAW};
    if (umem_alloc(s->ledger, &request, buf) != UMEM_OK || umem_touch(s->ledger, buf) != UMEM_OK) return 0;
    *extent = (struct device_memory_extent){buf->base, buf->base, buf->bytes};
    memset((void *)extent->cpu, 0, extent->bytes);
    return 1;
}
static struct pvr_compute_queue *failed(struct a733_gpu_queue *s, struct a733_gpu_reserved *g)
{
    if (s->payload_memory.generation) umem_handoff(s->ledger, &s->payload_memory, UMEM_CPU, UMEM_RETAINED, NULL, 0);
    if (s->table_memory.generation) umem_handoff(s->ledger, &s->table_memory, UMEM_CPU, UMEM_RETAINED, NULL, 0);
    if (s->payload_lease.generation) device_memory_retain(g->wb_pool, s->payload_lease);
    if (s->table_lease.generation) device_memory_retain(g->wb_pool, s->table_lease);
    if (s->firmware_lease.generation) device_memory_retain(g->nc_pool, s->firmware_lease);
    s->stage = FAILED;
    return NULL;
}
static int drop_leases(struct a733_gpu_queue *s)
{
    struct pvr_compute_queue *q = &s->component;
    while (q->lease_count) {
        const uint64_t address = q->lease[q->lease_count - 1].address;
        if (s->lease_drop && !SS_STACK_CALL(a733_gpu_queue.lease_drop, s->lease_drop)(s, address)) return 0;
        --q->lease_count;
    }
    return 1;
}
/* No table root or firmware address has been published while CREATE runs.
 * A memory shortage can release its private operands and retry the request. */
static int cancel_create(struct a733_gpu_queue *s)
{
    if (!drop_leases(s) ||
        (s->payload_memory.generation && umem_free(s->ledger, &s->payload_memory) != UMEM_OK) ||
        (s->table_memory.generation && umem_free(s->ledger, &s->table_memory) != UMEM_OK) ||
        (s->payload_lease.generation && !device_memory_release(s->firmware->wb_pool, s->payload_lease)) ||
        (s->table_lease.generation && !device_memory_release(s->firmware->wb_pool, s->table_lease)) ||
        (s->firmware_lease.generation && !device_memory_release(s->firmware->nc_pool, s->firmware_lease))) {
        failed(s, s->firmware);
        return 0;
    }
    if (s->allocation.id && !pvr_fw_heap_unmap(s->heap, &s->allocation)) {
        failed(s, s->firmware);
        return 0;
    }
    s->payload_memory = s->table_memory = (struct umem_buf){0};
    s->payload_lease = s->table_lease = s->firmware_lease = (struct device_memory_lease){0};
    s->component.fast.entry = NULL;
    s->component.fast.capacity = 0;
    s->component.lease = NULL;
    s->component.lease_count = 0;
    s->maps = NULL;
    s->payload_pages = NULL;
    s->map_count = 0;
    return 0;
}
/* The context-switch programs prove nothing beyond this construction. */
static int admit_programs(void *ctx, const struct pvr_compute_program_config *p)
{
    struct a733_gpu_queue *s = ctx;
    return s && p == &s->programs && (s->stage == ACQUIRED || s->stage == REBUILDING);
}

struct pvr_compute_queue *a733_gpu_queue_prepare(struct a733_gpu_queue *s, struct a733_gpu_reserved *g,
    struct pvr_gpu_service *service, uint32_t owner,
    int (*lease_of)(const void *, uint64_t, uint64_t *, unsigned *),
    int (*lease_drop)(const void *, uint64_t))
{
    if (!s || !g || !service || !owner || s->stage || !lease_of ||
        (uintptr_t)s % _Alignof(struct a733_gpu_queue) ||
        xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED ||
        !private_image((uintptr_t)s, sizeof(*s)) || !private_image((uintptr_t)service, sizeof(*service)) ||
        !a733_extents_disjoint_prechecked((uintptr_t)s, sizeof(*s), (uintptr_t)g, sizeof(*g)) ||
        !a733_extents_disjoint_prechecked((uintptr_t)s, sizeof(*s), (uintptr_t)service, sizeof(*service)) ||
        !g->prepared || g->memory.phase != A733_GPU_MEMORY_OFFLINE || g->config.compute ||
        g->config.compute_queue || g->config.graphics || g->config.free_lists.count || service->initialized) return NULL;
    s->firmware = g; s->owner = owner;
    s->lease_of = lease_of;
    s->lease_drop = lease_drop;
    struct pvr_compute_queue *q = &s->component;
    q->owner = s;
    for (unsigned i = 0; i < PVR_COMPUTE_QUEUE_OBJECTS; ++i)
        q->firmware_address[i] = 0xc0800000u + i * 0x10000u;
    if (!pvr_compute_queue_bind(q, service, &g->config)) return failed(s, g);
    g->config.queue_owner = s;
    s->stage = BOUND;
    return q;
}

struct pvr_compute_queue *a733_gpu_queue_prepare_live(struct a733_gpu_queue *s,
    const struct a733_gpu_queue *primary, struct pvr_fw_heap *heap)
{
    if (!s || !primary || s == primary || s->stage || !primary->ledger || !primary->lease_of ||
        !primary->firmware || primary->firmware->config.compute_queue != &primary->component ||
        !primary->component.service || primary->component.service->phase != PVR_GPU_SERVICE_READY ||
        !heap || heap->ledger != primary->ledger || heap->table != &primary->firmware->memory.firmware[2])
        return NULL;
    s->firmware = primary->firmware;
    s->ledger = primary->ledger;
    s->owner = primary->owner;
    s->lease_of = primary->lease_of;
    s->lease_drop = primary->lease_drop;
    s->heap = heap;
    s->component.service = primary->component.service;
    s->component.transport_owner = primary->firmware->config.compute_queue;
    s->component.owner = s;
    s->component.phase = PVR_COMPUTE_QUEUE_BOUND;
    s->stage = BOUND;
    return &s->component;
}

struct pvr_compute_queue *a733_gpu_queue_alloc_live(struct a733_gpu_queue *primary, struct pvr_fw_heap *heap)
{
    struct umem *ledger = primary->ledger;
    const struct umem_request request = {.bytes=sizeof(*primary), .policy=UMEM_WB,
        .owner=UMEM_OWNER_KERNEL, .flags=UMEM_RAW};
    struct umem_buf buffer;
    if (!ledger || umem_alloc(ledger, &request, &buffer) != UMEM_OK) return NULL;
    if (umem_touch(ledger, &buffer) != UMEM_OK) {
        (void)umem_free(ledger, &buffer);
        return NULL;
    }
    struct a733_gpu_queue *s = (void *)(uintptr_t)buffer.base;
    memset(s, 0, sizeof(*s));
    struct pvr_compute_queue *q = a733_gpu_queue_prepare_live(s, primary, heap);
    if (!q) {
        (void)umem_free(ledger, &buffer);
        return NULL;
    }
    s->host_memory = buffer;
    q->clients = &s->live_client;
    q->client_count = q->client_capacity = 1;
    s->live_client.task = primary->component.clients[0].task;
    s->live_client.completions = xQueueCreateStatic(1, sizeof(struct gpu_queue_record),
        s->live_client.completion_storage, &s->live_client.completion_state);
    if (!s->live_client.completions) {
        (void)umem_free(ledger, &buffer);
        return NULL;
    }
    atomic_store(&s->live_client.slot_state, PVR_COMPUTE_QUEUE_CLOSED);
    q->create_done = 1;
    return q;
}

int a733_gpu_queue_free_live(struct a733_gpu_queue *s)
{
    if (!s || !s->host_memory.cell || s->allocation.id || s->component.lease_count ||
        s->payload_memory.cell || s->table_memory.cell) return 0;
    struct umem_buf b = s->host_memory;
    return umem_free(s->ledger, &b) == UMEM_OK;
}

int a733_gpu_queue_release_live(struct a733_gpu_queue *s)
{
    if (!s || !s->heap || s->allocation.id || s->component.fast.used ||
        atomic_load(&s->component.fast.enabled)) return 0;
    (void)cancel_create(s);
    return !s->component.lease_count && !s->payload_memory.cell && !s->table_memory.cell;
}

static int build_context(struct a733_gpu_queue *s)
{
    struct pvr_compute_buffer contexts[5];
    for (unsigned i = 0; i < 5; ++i)
        contexts[i] = (struct pvr_compute_buffer){s->component.firmware[i].storage.cpu, context_bytes[i],
                                                s->component.firmware_address[i]};
    if (!pvr_compute_programs_build(&s->programs, &s->program_result)) return 0;
    static const unsigned priority[]={1,0,2};
    struct pvr_compute_config c = {.bvnc=PVR_FW_A733_BVNC, .priority=priority[s->component.priority],
        .context_id=s->heap ? s->allocation.id : 1, .owner_id=s->owner};
    memcpy(c.switch_registers, s->program_result.switch_registers, sizeof(c.switch_registers));
    if (!pvr_compute_context_build(&c, contexts)) return 0;
    s->component.resume = s->program_result.cdm_resume_address;
    return 1;
}

static size_t job_span_bytes(unsigned prefix, unsigned capacity, unsigned stride)
{
    /* Reserve the 64-byte CDMCTRL_GUARD_SIZE_DEFAULT after the last slot's
     * 60-byte CDM stream so STREAM_LINK / STREAM_TERMINATE never land inside
     * the final guard bytes of the last mapped page. */
    const size_t slots = prefix + (size_t)capacity * stride;
    const size_t guard = prefix + (size_t)(capacity - 1) * stride + PVR_COMPUTE_QUEUE_CDM + 60u + 64u;
    return rounded(slots > guard ? slots : guard);
}

static unsigned job_capacity(const struct pvr_compute_queue *q,
    const struct gpu_queue_context_config *c, unsigned stride)
{
    const unsigned direct = q->service->config.job_irq_ack != NULL;
    const unsigned prefix = c->payload_cache == GPU_QUEUE_PAYLOAD_UNCACHED ? 64 : 0;
    unsigned capacity = c->outstanding_jobs;
    if (!capacity) {
        capacity = direct ? (PAGE - prefix) / stride : 1;
        if (!capacity) capacity = 1; /* A slot larger than one page needs one extent. */
    }
    /* The terminator is the first PDS mapping after the job span. */
    const uint64_t end = program_address(PVR_PROGRAM_PDS_TERMINATE);
    const uint64_t bytes = end - A733_GPU_QUEUE_JOB_GPU;
    return (!direct && capacity > 1) || capacity > (bytes - prefix) / stride ||
        job_span_bytes(prefix, capacity, stride) > bytes ? 0 : capacity;
}

/* Each direct job needs one GPU-visible slot and a CPU-only record with
 * the ranges it owns until collection. The worker transport needs the
 * submitted binding and argument arrays for each registered caller. */
static int acquire_context(struct a733_gpu_queue *s, const struct gpu_queue_context_config *c,
    unsigned capacity, unsigned stride, size_t program_bytes, unsigned max_bindings, unsigned max_argument_bytes)
{
    struct a733_gpu_reserved *g = s->firmware;
    struct pvr_compute_queue *q = &s->component;
    const unsigned prefix = c->payload_cache == GPU_QUEUE_PAYLOAD_UNCACHED ? 64 : 0;
    size_t images = 0;
    for (unsigned i = 0; i < PVR_PROGRAM_REGIONS; ++i) images += rounded(pvr_compute_program_bytes[i]);
    const size_t job_bytes = job_span_bytes(prefix, capacity, stride);
    const size_t program_offset = prefix ? 0 : job_bytes;
    const size_t records_offset = program_offset + program_bytes + images;
    const size_t leases_offset = records_offset + capacity * sizeof(*q->fast.entry);
    const size_t maps_offset = leases_offset + c->lease_count * sizeof(*q->lease);
    const unsigned map_count = c->lease_count + 2 + PVR_PROGRAM_REGIONS;
    const size_t pages_offset = maps_offset + map_count * sizeof(*s->maps);
    const size_t bindings_offset = pages_offset + images / PAGE * sizeof(*s->payload_pages);
    const size_t bindings_bytes = max_bindings * sizeof(struct gpu_queue_binding);
    const unsigned client_slots = q->service->config.job_irq_ack ? 0 : q->client_count;
    const size_t args_offset = bindings_offset + (capacity + client_slots) * bindings_bytes;
    const size_t payload_bytes = rounded(args_offset + client_slots * max_argument_bytes);
    const size_t firmware_bytes = (PVR_COMPUTE_QUEUE_OBJECTS - (prefix != 0)) * PAGE + (prefix ? job_bytes : 0);
    if (!acquire_wb(s, payload_bytes, &s->payload_memory, &s->payload_lease, &s->payload_extent))
        return cancel_create(s);
    if (s->heap) {
        if (!pvr_fw_heap_alloc(s->heap, &s->allocation, PVR_FW_OBJECT_COMPUTE, q, firmware_bytes))
            return cancel_create(s);
        s->firmware_extent = (struct device_memory_extent){
            (uintptr_t)s->allocation.cpu, s->allocation.buffer.base, s->allocation.buffer.bytes};
    } else if (!acquire(g->nc_pool, s->owner, firmware_bytes, &s->firmware_lease, &s->firmware_extent)) {
        return cancel_create(s);
    }
    s->job_bytes = job_bytes; s->program_offset = program_offset; s->program_bytes = program_bytes;
    q->fast.entry = (void *)(s->payload_extent.cpu + records_offset);
    q->fast.capacity = capacity;
    q->admitted_jobs = capacity;
    q->lease = (void *)(s->payload_extent.cpu + leases_offset);
    s->maps = (void *)(s->payload_extent.cpu + maps_offset);
    s->payload_pages = (void *)(s->payload_extent.cpu + pages_offset);
    s->map_count = map_count;
    q->job_stride = stride;
    q->max_bindings = max_bindings;
    q->max_argument_bytes = max_argument_bytes;
    uintptr_t binding_base = s->payload_extent.cpu + bindings_offset;
    for (unsigned i = 0; i < capacity; ++i)
        q->fast.entry[i].binding = (void *)(binding_base + i * bindings_bytes);
    binding_base += capacity * bindings_bytes;
    for (unsigned i = 0; i < client_slots; ++i) {
        struct pvr_compute_queue_client_view view;
        (void)pvr_compute_queue_client_view(q, i, &view);
        view.slot->binding_data = (void *)(binding_base + i * bindings_bytes);
        view.slot->argument_data = (void *)(s->payload_extent.cpu + args_offset + i * max_argument_bytes);
    }
    for (unsigned i = 0; i < PVR_COMPUTE_QUEUE_OBJECTS; ++i) {
        q->firmware[i] = child(s->firmware_extent, i * PAGE, PAGE, s->firmware_pages + i);
        if (s->heap) q->firmware_address[i] = s->allocation.address + i * PAGE;
        q->objects[i] = (struct pvr_mips_object){q->firmware[i].pages, 1, q->firmware_address[i], PVR_MIPS_UNCACHED};
    }
    q->job_cpu = (unsigned char *)(prefix ? q->firmware[5].storage.cpu : (void *)s->payload_extent.cpu) + prefix;
    q->job_gpu = A733_GPU_QUEUE_JOB_GPU + prefix;
    q->payload_cache = c->payload_cache;
    return 1;
}

static int request_span(const struct gpu_queue_lease_request *requests, unsigned count)
{
    const size_t bytes = count * sizeof(*requests);
    if ((uintptr_t)requests % _Alignof(struct gpu_queue_lease_request) ||
        !a733_span_excl_nonempty(requests, bytes)) return 0;
    const uintptr_t last = (uintptr_t)requests + bytes - 1;
    for (uintptr_t address = (uintptr_t)requests;; address = (address & ~(uintptr_t)(PAGE - 1)) + PAGE) {
        struct aarch64_translation translation;
        if (!aarch64_device_translate(address, 0, &translation)) return 0;
        if (address / PAGE == last / PAGE) return 1;
    }
}

int a733_gpu_queue_create(struct a733_gpu_queue *s, const struct gpu_queue_context_config *c, uint32_t code_bytes)
{
    if (!s || s->stage != BOUND || s->component.phase != PVR_COMPUTE_QUEUE_BOUND || s->allocation.id ||
        !c || !c->program ||
        !c->lease_count || c->lease_count > LEASE_ADDRESS_BYTES / BLOCK ||
        (!c->lease_requests && c->lease_count > GPU_QUEUE_INLINE_LEASES) ||
        (!c->max_bindings && c->max_argument_bytes) || c->reserved || c->priority > GPU_QUEUE_PRIORITY_HIGH ||
        c->payload_cache > GPU_QUEUE_PAYLOAD_UNCACHED ||
        (c->payload_cache && !s->component.service->config.job_irq_ack)) return 0;
    struct pvr_compute_queue *q = &s->component;
    const int inline_program = c->program->abi == GPU_QUEUE_ABI_GRID_INLINE;
    const unsigned inline_bindings = 1 + GPU_QUEUE_INLINE_BYTES / 8;
    const unsigned max_bindings = c->max_bindings ? c->max_bindings :
        (inline_program ? inline_bindings : GPU_QUEUE_INLINE_BINDINGS);
    const unsigned max_arguments = c->max_bindings ? c->max_argument_bytes :
        (inline_program ? GPU_QUEUE_INLINE_BYTES : GPU_QUEUE_INLINE_ARGUMENT_BYTES);
    if (inline_program && (max_bindings > inline_bindings || max_arguments > GPU_QUEUE_INLINE_BYTES)) return 0;
    const unsigned arg_block = inline_program ? 0 : 8 * (max_bindings - 1) + max_arguments;
    const unsigned slot_bytes = PVR_COMPUTE_QUEUE_ARGUMENTS + arg_block;
    /* Keep the original one-page default depth for callers using inline
     * descriptors. Explicit declarations pack slots on cache-line boundaries. */
    const unsigned stride = c->max_bindings ? (slot_bytes + 63) & ~63u : 512u;
    const unsigned capacity = job_capacity(q, c, stride);
    const size_t program_bytes = rounded((uint64_t)code_bytes + USC_PREFETCH_BYTES);
    if (!capacity || !code_bytes || (code_bytes & 3) ||
        program_bytes > USC_HEAP_BYTES - (A733_GPU_QUEUE_PROGRAM_GPU - heap_base[1])) return 0;
    const struct gpu_queue_lease_request *requests = c->lease_requests ? c->lease_requests : c->lease;
    if (c->lease_requests && !request_span(requests, c->lease_count)) return 0;
    for (unsigned i = 0; i < c->lease_count; ++i) {
        const struct gpu_queue_lease_request *r = &requests[i];
        if (!r->address || ((r->address | r->bytes) & (BLOCK - 1)) ||
            r->address >= LEASE_ADDRESS_BYTES || r->bytes > LEASE_ADDRESS_BYTES - r->address) return 0;
    }
    if (!acquire_context(s, c, capacity, stride, program_bytes, max_bindings, max_arguments)) return 0;
    unsigned count = 0;
    for (unsigned i = 0; i < c->lease_count; ++i) {
        const struct gpu_queue_lease_request *r = &requests[i];
        /* The memory is the application's, taken with a GPU bit (os_large_gpu_lease): the ledger keeps it apart from
         * every other extent, the image and the pools, and records the lease so that no release gives it back for the
         * rest of the boot. */
        uint64_t held; unsigned a;
        if (!SS_STACK_CALL(a733_gpu_queue.lease_of, s->lease_of)(s, r->address, &held, &a)) return cancel_create(s);
        q->lease[i].address = r->address;
        q->lease_count = i + 1;
        uint64_t bytes = held;
        if (r->bytes) { if (r->bytes > held) return cancel_create(s); bytes = r->bytes; }
        const uint64_t address = r->address;
        if (!bytes || (bytes & (BLOCK - 1)) || bytes > LEASE_ADDRESS_BYTES - address ||
            !(a & SS_ACCESS_READ) || !(a & (SS_ACCESS_GPU_READ | SS_ACCESS_GPU_WRITE)) ||
            ((a & SS_ACCESS_WRITE) && (a & SS_ACCESS_GPU_WRITE) && !(a & SS_ACCESS_UNCACHED)) ||
            (a & ~(SS_ACCESS_READ | SS_ACCESS_WRITE | SS_ACCESS_GPU_READ |
                   SS_ACCESS_GPU_WRITE | SS_ACCESS_UNCACHED))) return cancel_create(s);
        for (unsigned j = 0; j < i; ++j)
            if (!a733_extents_disjoint_checked(address, bytes, q->lease[j].address, q->lease[j].bytes)) return cancel_create(s);
        /* Write-back GPU output has no CPU write translation: the ledger mapped it read-only in the kernel's table
         * (apps/os/large.c space_map), so no CPU store leaves a dirty line over it. The ledger zeroes it before that. */
        const unsigned mair = (a & SS_ACCESS_UNCACHED) ? 0x44u : 0xffu;
        if (!a733_gpu_identity_mapped(address, bytes, mair, !!(a & SS_ACCESS_WRITE))) return cancel_create(s);
        q->lease[i] = (struct gpu_queue_lease_info){address, bytes, a, 0};
        unsigned flags = (a & SS_ACCESS_GPU_WRITE) ? 0 : PVR_GPU_VM_READ_ONLY;
        /* Lease ownership changes at a job boundary. The firmware publishes
         * its memory caches per job (pvr_drm.h:521-527), with CPU cache
         * maintenance on submit and collection in pvr_compute_queue.c. */
#ifdef SUNSTONE_GPU_SLC_COHERENCE
        /* The coherence fixture declares the bypass controls first. */
        if (i < 2) flags |= PVR_GPU_VM_SLC_BYPASS;
#endif
        /* BRN 71317 forbids data pages larger than 256 KiB on this BVNC. */
        s->maps[count++] = (struct pvr_gpu_mapping){address, address, bytes, 18, flags};
    }
    q->priority = c->priority;
    struct pvr_compute_program_config *p = &s->programs;
    *p = (struct pvr_compute_program_config){.bvnc=PVR_FW_A733_BVNC,
        .pds={heap_base[0],UINT64_C(1)<<32}, .usc={heap_base[1],USC_HEAP_BYTES},
        .general={heap_base[2],UINT64_C(0x2000000000)}, .excluded_count=7, .execution_cores=1,
        .admission_token=s->ledger ? s->payload_memory.generation : s->payload_lease.generation, .admission_context=s, .admit=SS_STACK_BIND(pvr_compute_program_config.admit, admit_programs)};
    for (unsigned i=0; i<5; ++i)
        p->excluded[i]=(struct pvr_compute_program_span){q->firmware[i].storage.cpu,context_bytes[i],q->firmware_address[i]};
    unsigned char *payload=(unsigned char *)s->payload_extent.cpu;
    p->excluded[5] = (struct pvr_compute_program_span){
        q->payload_cache ? q->firmware[5].storage.cpu : payload, s->job_bytes, A733_GPU_QUEUE_JOB_GPU};
    p->excluded[6] = (struct pvr_compute_program_span){
        payload + s->program_offset, s->program_bytes, A733_GPU_QUEUE_PROGRAM_GPU};
    s->maps[count++] = (struct pvr_gpu_mapping){A733_GPU_QUEUE_JOB_GPU,
        q->payload_cache ? s->firmware_pages[5] : s->payload_extent.physical, s->job_bytes, 12,
        PVR_GPU_VM_READ_ONLY | PVR_GPU_VM_SLC_BYPASS};
    s->maps[count++] = (struct pvr_gpu_mapping){A733_GPU_QUEUE_PROGRAM_GPU,
        s->payload_extent.physical + s->program_offset, s->program_bytes, 12, PVR_GPU_VM_READ_ONLY};
    const size_t image_offset = s->program_offset + s->program_bytes;
    size_t off = image_offset;
    for (unsigned i = 0; i < PVR_PROGRAM_REGIONS; ++i) {
        const size_t n = pvr_compute_program_bytes[i];
        const size_t span = rounded(n);
        q->publish[i] = child(s->payload_extent, off, span,
            s->payload_pages + (off - image_offset) / PAGE);
        p->buffers[i] = (struct pvr_compute_program_span){q->publish[i].storage.cpu, n, program_address(i)};
        s->maps[count++] = (struct pvr_gpu_mapping){program_address(i), s->payload_extent.physical + off, span, 12,
            i < PVR_PROGRAM_SHARED_A ? PVR_GPU_VM_READ_ONLY : PVR_GPU_VM_SLC_BYPASS};
        off += span;
    }
    for (unsigned i=1; i<count; ++i) {
        struct pvr_gpu_mapping m=s->maps[i]; unsigned j=i;
        while (j && s->maps[j-1].address>m.address) { s->maps[j]=s->maps[j-1]; --j; }
        s->maps[j]=m;
    }
    if (!pvr_gpu_vm_require(s->maps, count, &s->requirements)) return cancel_create(s);
    const size_t table_bytes = s->requirements.table_bytes;
    const unsigned pages = s->requirements.table_pages;
    if (!acquire_wb(s, table_bytes + rounded((size_t)pages * sizeof(uint64_t)),
                    &s->table_memory, &s->table_lease, &s->table_extent)) return cancel_create(s);
    uint64_t *physical = (void *)(s->table_extent.cpu + table_bytes);
    for (unsigned i=0; i<pages; ++i) physical[i]=s->table_extent.physical + (size_t)i * PAGE;
    const struct pvr_gpu_vm_tables tables={(void *)s->table_extent.cpu, table_bytes, physical, pages};
    s->stage=ACQUIRED;
    if (!a733_gpu_vm_memory_init(&s->vm,&tables,q->firmware[4].storage.cpu,s->firmware_pages[4]) ||
        a733_gpu_vm_memory_build(&s->vm,s->maps,count)!=A733_GPU_VM_MEMORY_OK || !build_context(s))
        return failed(s,s->firmware),0;
    if (!s->ledger) {
        device_memory_lookup(s->firmware->wb_pool, s->payload_lease)->state = DEVICE_MEMORY_DEVICE;
        device_memory_lookup(s->firmware->wb_pool, s->table_lease)->state = DEVICE_MEMORY_DEVICE;
    }
    if (!s->heap) device_memory_lookup(s->firmware->nc_pool, s->firmware_lease)->state = DEVICE_MEMORY_DEVICE;
    s->stage=BUILT;
    return 1;
}
static int held(struct device_memory_pool *pool, struct device_memory_lease lease,
                const struct device_memory_extent *expected)
{
    struct device_memory_extent actual;
    enum device_memory_state state;
    return device_memory_describe(pool, lease, &actual, &state) && state == DEVICE_MEMORY_DEVICE &&
        actual.cpu == expected->cpu && actual.physical == expected->physical && actual.bytes == expected->bytes;
}

static int wb_held(const struct a733_gpu_queue *s, const struct umem_buf *buf, struct device_memory_lease token,
                   const struct device_memory_extent *expected)
{
    if (!s->ledger) return held(s->firmware->wb_pool, token, expected);
    struct umem_extent extent;
    int state;
    return umem_describe(s->ledger, buf, &extent, &state) == UMEM_OK && state == UMEM_CPU &&
        extent.owner == UMEM_OWNER_KERNEL && extent.policy == UMEM_WB &&
        extent.base == expected->cpu && extent.base == expected->physical && extent.bytes == expected->bytes;
}

int a733_gpu_queue_reopen(struct a733_gpu_queue *s)
{
    struct pvr_compute_queue *q=s ? &s->component : NULL;
    struct pvr_gpu_service *g=q ? q->service : NULL;
    int recovering=q && atomic_load(&q->recovering);
    if (!g || s->stage!=BUILT ||
        (recovering ? g->phase!=PVR_GPU_SERVICE_RECOVERING : g->phase!=PVR_GPU_SERVICE_STOPPED) ||
        q->phase!=PVR_COMPUTE_QUEUE_READY || q->final_close || q->owed || atomic_load(&q->lost) ||
        (!recovering && (!pvr_compute_queue_clients_closed(q) ||
                       !pvr_compute_queue_clients_idle(q))) ||
        s->vm.phase!=A733_GPU_VM_MEMORY_PUBLISHED ||
        !a733_gpu_backend_stopped(g->config.context,g) ||
        s->firmware->memory.phase!=A733_GPU_MEMORY_OFFLINE ||
        !wb_held(s,&s->payload_memory,s->payload_lease,&s->payload_extent) ||
        !wb_held(s,&s->table_memory,s->table_lease,&s->table_extent) ||
        !held(s->firmware->nc_pool,s->firmware_lease,&s->firmware_extent)) return 0;
    uint64_t now;
    if (pvr_gpu_service_now(g,&now)!=1 || now>=g->deadline) return -1;
    memset(s->vm.context_cpu,0,PVR_GPU_VM_CONTEXT_BYTES);
    memcpy(s->vm.context_cpu,s->vm.tables.physical_pages,8);
    const uint32_t marker=UINT32_MAX;
    memcpy((unsigned char *)s->vm.context_cpu+8,&marker,4);
    s->stage=REBUILDING;
    if (!build_context(s) || pvr_gpu_service_now(g,&now)!=1 || now>=g->deadline)
        return failed(s,s->firmware),-1;
    q->client=(struct pvr_cccb){0};
    q->phase=PVR_COMPUTE_QUEUE_CREATED; q->held=0;
    s->stage=BUILT;
    return 1;
}
