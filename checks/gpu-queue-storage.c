/* Exercise the production native queue constructor without starting firmware. */
#include "a733_gpu_queue.h"
#include "aarch64_device_memory.h"
#include "pvr_internal.h"
#include "pvr_gpu_events.h"
#include <string.h>

#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define LEASE_BASE UINT64_C(0x70000000)
#define LEASE_BYTES (UINT64_C(64) << 20)
#define EXTRA_BASE (LEASE_BASE + LEASE_BYTES)
enum { LEASES = 5, BINDINGS = 5, ARGUMENTS = 96 };
static struct a733_gpu_queue session, attached[2];
static struct pvr_fw_heap heap;
static _Alignas(PVR_MIPS_PAGE_BYTES) unsigned char mips_table[PVR_MIPS_TABLE_BYTES];
static uint64_t mips_pages[PVR_MIPS_TABLE_BYTES / PVR_MIPS_PAGE_BYTES];
static struct a733_gpu_reserved firmware;
static struct pvr_gpu_service service;
static struct umem ledger;
static struct device_memory_pool nc;
/* Only the bootstrap context acquires a lease from this pool. */
static struct device_memory_allocation nc_record;
static _Alignas(64) unsigned char cells[8192], policy[4];
static size_t cleaned, leased, dropped;
static const uint32_t code[3072] __attribute__((section("sunstone_gpu_program"),used)) =
    {[0] = 0xaa551122, [3071] = 0xbb669933};

BaseType_t xTaskGetSchedulerState(void) { return taskSCHEDULER_NOT_STARTED; }
QueueHandle_t xQueueGenericCreateStatic(UBaseType_t length, UBaseType_t item, uint8_t *storage,
                                        StaticQueue_t *state, uint8_t type)
{
    (void)length; (void)item; (void)storage; (void)type;
    return (QueueHandle_t)state;
}
int aarch64_device_translate(uintptr_t a, int write, struct aarch64_translation *out)
{
    (void)write;
    unsigned nc_policy = (a >= 0x54000000 && a < 0x54200000) ||
        (a >= EXTRA_BASE + 3 * GPU_QUEUE_LEASE_ALIGN && a < EXTRA_BASE + 4 * GPU_QUEUE_LEASE_ALIGN);
    for (unsigned i = 0; i < sizeof(attached) / sizeof(attached[0]); ++i) {
        const struct device_memory_extent *e = &attached[i].firmware_extent;
        if (a >= e->cpu && a - e->cpu < e->bytes) nc_policy = 1;
    }
    *out = (struct aarch64_translation){a, nc_policy ? 0x44u : 0xffu, 3};
    return 1;
}
int aarch64_device_cache(enum aarch64_cache_op op, uintptr_t a, size_t bytes)
{
    if (op == AARCH64_CACHE_CLEAN && a == session.payload_extent.cpu) cleaned = bytes;
    return 1;
}
static int grant(const void *context, uint64_t address, uint64_t *bytes, unsigned *access)
{
    (void)context;
    ++leased;
    if (address == LEASE_BASE) *bytes = LEASE_BYTES;
    else if (address >= EXTRA_BASE && address < EXTRA_BASE + (LEASES - 1) * GPU_QUEUE_LEASE_ALIGN)
        *bytes = GPU_QUEUE_LEASE_ALIGN;
    else return 0;
    *access = SS_ACCESS_READ | SS_ACCESS_GPU_READ |
        (address == EXTRA_BASE + 3 * GPU_QUEUE_LEASE_ALIGN ? SS_ACCESS_UNCACHED : 0u);
    return 1;
}
static int drop(const void *context, uint64_t address)
{
    (void)context;
    (void)address;
    ++dropped;
    return 1;
}
static uint64_t pte(const struct a733_gpu_queue *queue, uint64_t va, unsigned shift)
{
    const uint32_t *root = queue->vm.tables.cpu;
    uint32_t pce = root[va >> 30];
    if (!(pce & 1)) return 0;
    const uint64_t *directory = (void *)((uint64_t)(pce & ~1u) << 8);
    uint64_t pde = directory[(va >> 21) & 511];
    if (!(pde & 1)) return 0;
    const uint64_t *leaf = (void *)(pde & ~UINT64_C(4095));
    return leaf[(va & 0x1fffff) >> shift];
}
static int maintain(void *context, enum umem_op op, uint64_t base, uint64_t bytes)
{
    (void)context;
    if (op == UMEM_OP_ZERO) memset((void *)(uintptr_t)base, 0, bytes);
    return UMEM_OK;
}
static int convert(void *context, uint64_t base, unsigned policy)
{
    (void)context;
    (void)base;
    (void)policy;
    return UMEM_OK;
}

static int irq_ack(void *context) { (void)context; return 1; }

static int independent_contexts(const struct gpu_queue_program *program)
{
    for (unsigned i = 0; i < sizeof(mips_pages) / sizeof(mips_pages[0]); ++i)
        mips_pages[i] = (uintptr_t)mips_table + i * PVR_MIPS_PAGE_BYTES;
    firmware.memory.firmware[2] = (struct pvr_mips_buffer){
        .storage = {mips_table, sizeof(mips_table)}, .pages = mips_pages,
        .page_count = sizeof(mips_pages) / sizeof(mips_pages[0])};
    CHECK(pvr_fw_heap_init(&heap, &ledger, &firmware.memory.firmware[2]));
    const unsigned boot_entry = (session.component.firmware_address[0] - PVR_FW_HEAP_BASE) / PVR_MIPS_PAGE_BYTES;
    pvr_put32(mips_table + boot_entry * sizeof(uint32_t), 7);
    service.phase = PVR_GPU_SERVICE_READY;
    service.config.job_irq_ack = irq_ack;
    for (unsigned i = 0; i < sizeof(attached) / sizeof(attached[0]); ++i) {
        struct a733_gpu_queue *a = &attached[i];
        const uint64_t lease = EXTRA_BASE + i * GPU_QUEUE_LEASE_ALIGN;
        const struct gpu_queue_context_config c = {.program=program, .job_us=200000,
            .lease_count=1, .lease={{.address=lease}},
            .priority=i ? SS_ACCEL_HIGH : SS_ACCEL_LOW};
        struct pvr_compute_queue *q = a733_gpu_queue_prepare_live(a, &session, &heap);
        CHECK(q && q->service == &service);
        if (!i) {
            struct gpu_queue_context_config refused = c;
            refused.priority = (enum ss_accel_priority)-1;
            CHECK(!pvr_compute_queue_create(q, &refused) && !a->allocation.id);
            refused.priority = SS_ACCEL_LOW;
            refused.outstanding_jobs = 2;
            CHECK(!pvr_compute_queue_create(q, &refused) && !a->allocation.id);
            refused.outstanding_jobs = 0;
            refused.lease_count = 2;
            refused.lease[1].address = 0x60000000;
            const size_t prior_drops = dropped;
            const uint64_t prior_free = umem_free_bytes(&ledger);
            CHECK(!pvr_compute_queue_create(q, &refused));
            CHECK(dropped == prior_drops + 1 && !q->lease_count && a->allocation.retiring);
            CHECK(pvr_fw_heap_publish(&heap) && pvr_fw_heap_flushed(&heap));
            CHECK(!a->allocation.id && umem_free_bytes(&ledger) == prior_free);
        }
        CHECK(pvr_compute_queue_create(q, &c));
        CHECK(i ? q->fast.capacity > 1 : q->fast.capacity == 1);
        const unsigned char *context = q->firmware[0].storage.cpu;
        CHECK(pvr_get32(context) == q->firmware_address[2]);
        CHECK(pvr_get32(context + 4) == q->firmware_address[3]);
        CHECK(pvr_get32(context + 32) == (i ? 2u : 0u));
        CHECK(pvr_get32(context + 144) == PVR_FW_PROCESS_ID && PVR_FW_PROCESS_ID == 0);
        CHECK(pvr_get32(context + 136) == q->firmware_address[4]);
        CHECK(pvr_get32(context + 140) == a->allocation.id);
        CHECK(pvr_get64(q->firmware[4].storage.cpu) == a->vm.tables.physical_pages[0]);
        CHECK(pvr_fw_heap_find(&heap, PVR_FW_OBJECT_COMPUTE, a->allocation.id)->owner == q);
        CHECK(pte(a, lease, 18) && !pte(a, EXTRA_BASE + (1-i) * GPU_QUEUE_LEASE_ALIGN, 18));
        q->timeline_serial = i + 3;
        CHECK(pvr_compute_queue_prepare(q, 100));
        int published;
        do { published = pvr_compute_queue_publish(q); } while (!published);
        CHECK(published == 1);
        CHECK(pvr_get32(q->firmware[5].storage.cpu) == i + 3);
    }
    CHECK(attached[0].allocation.id != attached[1].allocation.id);
    CHECK(attached[0].component.firmware_address[3] != attached[1].component.firmware_address[3]);
    CHECK(attached[0].vm.tables.physical_pages[0] != attached[1].vm.tables.physical_pages[0]);
    CHECK(pte(&attached[0], A733_GPU_QUEUE_PROGRAM_GPU, 12) != pte(&attached[1], A733_GPU_QUEUE_PROGRAM_GPU, 12));
    CHECK(service.config.compute_queue == NULL && firmware.config.compute_queue == &session.component);
    CHECK(pvr_fw_heap_publish(&heap) && pvr_fw_heap_flushed(&heap));
    CHECK(pvr_get32(mips_table + boot_entry * sizeof(uint32_t)) == 7);
    unsigned char reset[PVR_CCB_COMMAND_BYTES] = {0};
    pvr_put32(reset, PVR_CCB_MAGIC | PVR_GPU_EVENT_RESET);
    pvr_put32(reset + 8, attached[1].allocation.id);
    CHECK(pvr_compute_queue_event(&attached[0].component, reset) == 1 && !attached[0].component.reset_pending);
    CHECK(pvr_compute_queue_event(&attached[1].component, reset) == 2 && attached[1].component.reset_pending);
    pvr_put32(reset + 24, PVR_GPU_RESET_ALL_CONTEXTS);
    CHECK(pvr_compute_queue_event(&attached[0].component, reset) == 2 && attached[0].component.reset_pending);
    CHECK(!umem_check(&ledger));
    return 0;
}

int exercise(void)
{
    const struct umem_range range = {0x50000000, sizeof(policy) * UMEM_CHUNK};
    const struct umem_hooks hooks = {.maintain=maintain, .convert_chunk=convert};
    CHECK(umem_init(&ledger, &hooks, cells, sizeof(cells)/umem_cell_bytes(), policy, range.offset,
                    sizeof(policy), &range, 1) == UMEM_OK);
    CHECK(device_memory_pool_init_typed(&nc, 0x54000000, 0x54000000, UMEM_CHUNK,
                                        DEVICE_MEMORY_CLASS_NONE, DEVICE_MEMORY_NON_CACHEABLE, &nc_record, 1));
    session.ledger = &ledger;
    firmware.nc_pool = &nc; firmware.prepared = 1; firmware.memory.phase = A733_GPU_MEMORY_OFFLINE;
    struct pvr_compute_queue *q = a733_gpu_queue_prepare(&session, &firmware, &service, 1, grant, drop);
    CHECK(q);
    const struct gpu_queue_program program = {.code=code, .code_bytes=sizeof(code), .abi=GPU_QUEUE_ABI_GRID,
        .coefficients=3, .local_size={32,1,1}};
    struct gpu_queue_lease_request requests[LEASES] = {{.address=LEASE_BASE}};
    for (unsigned i = 1; i < LEASES; ++i) requests[i].address = EXTRA_BASE + (i - 1) * GPU_QUEUE_LEASE_ALIGN;
    struct gpu_queue_context_config c = {.program=&program, .job_us=200000, .lease_count=LEASES,
        .lease_requests=requests, .max_bindings=BINDINGS, .max_argument_bytes=ARGUMENTS};
    c.outstanding_jobs = UINT32_MAX;
    CHECK(!pvr_compute_queue_create(q, &c) && !leased);
    c.outstanding_jobs = 1;
    c.max_bindings = UINT16_MAX;
    CHECK(!pvr_compute_queue_create(q, &c) && !leased);
    c.max_bindings = BINDINGS;
    /* Leave room for the payload but fewer bytes than the exact table plan requires. */
    struct umem_request req = {.bytes=range.bytes - 32*UMEM_PAGE, .owner=1, .flags=UMEM_RAW};
    struct umem_buf held = {0};
    CHECK(umem_alloc(&ledger, &req, &held) == UMEM_OK);
    const uint64_t free_before = umem_free_bytes(&ledger);
    CHECK(!pvr_compute_queue_create(q, &c) && session.requirements.table_pages > 32 && !session.payload_memory.cell);
    CHECK(umem_free_bytes(&ledger)==free_before && !session.firmware_lease.generation && !q->fast.capacity);
    CHECK(umem_free(&ledger, &held) == UMEM_OK);
    CHECK(pvr_compute_queue_create(q, &c));
    CHECK(pvr_get32((unsigned char *)q->firmware[0].storage.cpu + 32) == 1);
    CHECK(q->phase == PVR_COMPUTE_QUEUE_CREATED && session.requirements.table_pages > 32);
    CHECK(q->lease_count == LEASES && session.map_count == LEASES + 2 + PVR_PROGRAM_REGIONS);
    CHECK(q->max_bindings == BINDINGS && q->max_argument_bytes == ARGUMENTS && q->job_stride == 448);
    CHECK(session.program_bytes == sizeof(code) + UMEM_PAGE && session.payload_memory.cell && session.table_memory.cell);
    CHECK(session.vm.tables.bytes == (uint64_t)session.requirements.table_pages * UMEM_PAGE);
    const uint8_t *program_cpu = (void *)(session.payload_extent.cpu + session.program_offset);
    CHECK(!memcmp(code, program_cpu, sizeof(code)));
    for (size_t i=sizeof(code); i<session.program_bytes; ++i) CHECK(!program_cpu[i]);
    uint64_t last = LEASE_BASE + LEASE_BYTES - (1u << 18);
    CHECK((pte(&session,last,18) & ~UINT64_C(4095)) == last);
    for (unsigned i = 1; i < LEASES; ++i) {
        uint64_t va = requests[i].address;
        CHECK(q->lease[i].address == va && (pte(&session,va,18) & ~UINT64_C(4095)) == va);
    }
    CHECK(!pte(&session,EXTRA_BASE + (LEASES - 1) * GPU_QUEUE_LEASE_ALIGN,18));
    const uint64_t program_gpu = A733_GPU_QUEUE_PROGRAM_GPU;
    for (size_t i=0; i<session.program_bytes; i+=UMEM_PAGE)
        CHECK((pte(&session,program_gpu+i,12) & ~UINT64_C(4095)) == (uintptr_t)program_cpu+i);
    CHECK(!pte(&session,program_gpu+session.program_bytes,12));
    service.epoch=1;
    CHECK(pvr_compute_queue_prepare(q, 100) && cleaned==session.program_offset+session.program_bytes);
    CHECK(!umem_check(&ledger));
    return independent_contexts(&program);
}
