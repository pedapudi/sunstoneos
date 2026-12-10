/* Exercise the production native queue constructor without starting firmware. */
#include "a733_gpu_queue.h"
#include "aarch64_device_memory.h"
#include <string.h>

#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define LEASE_BASE UINT64_C(0x70000000)
#define LEASE_BYTES (UINT64_C(64) << 20)
static struct a733_gpu_queue session;
static struct a733_gpu_reserved firmware;
static struct pvr_gpu_service service;
static struct umem ledger;
static struct device_memory_pool nc;
static _Alignas(64) unsigned char cells[8192], policy[4];
static size_t cleaned, leased;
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
    *out = (struct aarch64_translation){a, a >= 0x54000000 && a < 0x54200000 ? 0x44u : 0xffu, 3};
    return 1;
}
int aarch64_device_cache(enum aarch64_cache_op op, uintptr_t a, size_t bytes)
{
    if (op == AARCH64_CACHE_CLEAN && a == session.payload_extent.cpu) cleaned = bytes;
    return 1;
}
static int grant(uint64_t address, uint64_t *bytes, unsigned *access)
{
    ++leased;
    if (address != LEASE_BASE) return 0;
    *bytes = LEASE_BYTES; *access = SS_ACCESS_READ | SS_ACCESS_GPU_READ;
    return 1;
}
static uint64_t pte(uint64_t va, unsigned shift)
{
    const uint32_t *root = session.vm.tables.cpu;
    uint32_t pce = root[va >> 30];
    if (!(pce & 1)) return 0;
    const uint64_t *directory = (void *)((uint64_t)(pce & ~1u) << 8);
    uint64_t pde = directory[(va >> 21) & 511];
    if (!(pde & 1)) return 0;
    const uint64_t *leaf = (void *)(pde & ~UINT64_C(4095));
    return leaf[(va & 0x1fffff) >> shift];
}
int exercise(void)
{
    const struct umem_range range = {0x50000000, sizeof(policy) * UMEM_CHUNK};
    const struct umem_hooks hooks = {0};
    CHECK(umem_init(&ledger, &hooks, cells, sizeof(cells)/umem_cell_bytes(), policy, range.offset,
                    sizeof(policy), &range, 1) == UMEM_OK);
    CHECK(device_memory_pool_init_typed(&nc, 0x54000000, 0x54000000, UMEM_CHUNK,
                                        DEVICE_MEMORY_CLASS_NONE, DEVICE_MEMORY_NON_CACHEABLE));
    session.ledger = &ledger;
    firmware.nc_pool = &nc; firmware.prepared = 1; firmware.memory.phase = A733_GPU_MEMORY_OFFLINE;
    struct pvr_compute_queue *q = a733_gpu_queue_prepare(&session, &firmware, &service, 1, grant);
    CHECK(q);
    const struct gpu_queue_program program = {.code=code, .code_bytes=sizeof(code), .abi=GPU_QUEUE_ABI_GRID,
        .coefficients=3, .local_size={32,1,1}};
    struct gpu_queue_context_config c = {.program=&program, .job_us=200000, .lease_count=1,
        .lease={{.address=LEASE_BASE}}};
    c.outstanding_jobs = UINT32_MAX;
    CHECK(!pvr_compute_queue_create(q, &c) && !leased);
    c.outstanding_jobs = 1;
    /* Leave room for the payload but fewer bytes than the exact table plan requires. */
    struct umem_request req = {.bytes=range.bytes - 32*UMEM_PAGE, .owner=1, .flags=UMEM_RAW};
    struct umem_buf held = {0};
    CHECK(umem_alloc(&ledger, &req, &held) == UMEM_OK);
    const uint64_t free_before = umem_free_bytes(&ledger);
    CHECK(!pvr_compute_queue_create(q, &c) && session.requirements.table_pages > 32 && !session.payload_memory.cell);
    CHECK(umem_free_bytes(&ledger)==free_before && !session.firmware_lease.generation && !q->fast.capacity);
    CHECK(umem_free(&ledger, &held) == UMEM_OK);
    CHECK(pvr_compute_queue_create(q, &c));
    CHECK(q->phase == PVR_COMPUTE_QUEUE_CREATED && session.requirements.table_pages > 32);
    CHECK(session.program_bytes == sizeof(code) + UMEM_PAGE && session.payload_memory.cell && session.table_memory.cell);
    CHECK(session.vm.tables.bytes == (uint64_t)session.requirements.table_pages * UMEM_PAGE);
    const uint8_t *program_cpu = (void *)(session.payload_extent.cpu + session.program_offset);
    CHECK(!memcmp(code, program_cpu, sizeof(code)));
    for (size_t i=sizeof(code); i<session.program_bytes; ++i) CHECK(!program_cpu[i]);
    uint64_t last = LEASE_BASE + LEASE_BYTES - (1u << 18);
    CHECK((pte(last,18) & ~UINT64_C(4095)) == last && !pte(last + (1u<<18),18));
    const uint64_t program_gpu = A733_GPU_QUEUE_PROGRAM_GPU;
    for (size_t i=0; i<session.program_bytes; i+=UMEM_PAGE)
        CHECK((pte(program_gpu+i,12) & ~UINT64_C(4095)) == (uintptr_t)program_cpu+i);
    CHECK(!pte(program_gpu+session.program_bytes,12));
    service.epoch=1;
    CHECK(pvr_compute_queue_prepare(q, 100) && cleaned==session.program_offset+session.program_bytes);
    CHECK(!umem_check(&ledger));
    return 0;
}
