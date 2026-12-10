/* Drive the native render worker with two leases and a firmware model that
 * walks the published MIPS table, reads each kicked ring and applies UPDATE.
 * Parameter memory, VM tables, firmware objects and their ownership are real. */
#include "../platform/a733/gpu_render.c"

static struct a733_gpu_render renderer;
static struct a733_gpu_reserved firmware;
static uint64_t work_bytes;
static struct pvr_gpu_service service;
static struct pvr_compute_queue queue;
static struct umem ledger;
static uint8_t policy[16];
static _Alignas(16) uint8_t cells[16384];
static _Alignas(PAGE) uint32_t cpu_table[PVR_MIPS_TABLE_BYTES / 4], published[PVR_MIPS_TABLE_BYTES / 4];
static uint64_t table_pages[4];
static struct pvr_mips_buffer table;
static unsigned fail_line, cleanups_seen, growth_responses, retry_grow;

#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define CHECK_FW(x) do { if (!(x)) { fail_line = __LINE__; return PVR_CCB_INVALID; } } while (0)

BaseType_t xTaskGetSchedulerState(void) { return taskSCHEDULER_NOT_STARTED; }

static int maintain(void *context, enum umem_op op, uint64_t address, uint64_t bytes)
{
    (void)context;
    if (op == UMEM_OP_ZERO) memset((void *)(uintptr_t)address, 0, bytes);
    if (op == UMEM_OP_CLEAN && address >= (uintptr_t)cpu_table && address + bytes <= (uintptr_t)(cpu_table + 4096))
        memcpy((uint8_t *)published + address - (uintptr_t)cpu_table, (void *)(uintptr_t)address, bytes);
    return 0;
}
static int convert(void *context, uint64_t chunk, unsigned type)
{ (void)context; (void)chunk; (void)type; return 0; }
int aarch64_device_translate(uintptr_t cpu, int write, struct aarch64_translation *out)
{
    (void)write;
    unsigned attr = 0xff;
    if (cpu >= 0x50000000 && cpu < 0x52000000 && policy[(cpu - 0x50000000) / UMEM_CHUNK] == UMEM_NC) attr = 0x44;
    *out = (struct aarch64_translation){cpu, attr, 3};
    return 1;
}
int aarch64_device_cache(enum aarch64_cache_op op, uintptr_t at, size_t n)
{ (void)op; (void)at; (void)n; return 1; }
int pvr_gpu_service_now(struct pvr_gpu_service *svc, uint64_t *now)
{ *now = ++svc->last_now; return 1; }
int pvr_gpu_service_mmu_flush(struct pvr_gpu_service *svc, int begin, uint64_t deadline)
{ (void)svc; (void)deadline; return !begin; }
void pvr_gpu_service_notify_clients(struct pvr_gpu_service *svc) { (void)svc; }

static unsigned char *lookup(uint32_t address)
{
    if (address < PVR_FW_HEAP_BASE || address >= PVR_FW_HEAP_END) return NULL;
    uint32_t entry = published[(address - PVR_FW_HEAP_BASE) / PAGE];
    return (entry & 2) ? (void *)(uintptr_t)(((uint64_t)(entry & ~63u) << 6) + (address % PAGE)) : NULL;
}
/* Control read_offset, header type/size, and UFO addr/value follow the
 * firmware ABI. The model completes tasks immediately and advances UPDATE. */
static int consume(const unsigned char *kick)
{
    unsigned char *context = lookup(pvr_get32(kick));
    if (!context) return 0;
    unsigned char *control = lookup(pvr_get32(context)), *ring = lookup(pvr_get32(context + 4));
    if (!control || !ring) return 0;
    uint32_t pos = pvr_get32(control + 4), end = pvr_get32(kick + 4), mask = pvr_get32(kick + 8);
    while (pos != end) {
        const unsigned char *cmd = ring + pos;
        const uint32_t type = pvr_get32(cmd), bytes = pvr_get32(cmd + 4);
        if (bytes > mask || pos + PVR_CCCB_HEADER_BYTES + bytes > mask + 1) return 0;
        if (type == (PVR_CCB_MAGIC | 213)) {
            if (bytes % 8) return 0;
            for (unsigned i = 0; i < bytes; i += 8) {
                unsigned char *word = lookup(pvr_get32(cmd + PVR_CCCB_HEADER_BYTES + i));
                if (!word) return 0;
                pvr_put32(word, pvr_get32(cmd + PVR_CCCB_HEADER_BYTES + i + 4));
            }
        }
        pos = (pos + PVR_CCCB_HEADER_BYTES + bytes) & mask;
    }
    pvr_put32(control + 4, end);
    return 1;
}
enum pvr_ccb_result pvr_ccb_submit_noreply(struct pvr_ccb *q, const void *command, uint64_t now, uint64_t deadline)
{
    (void)q; (void)now; (void)deadline;
    const unsigned char *cmd = command;
    const uint32_t type = pvr_get32(cmd);
    if (type == (PVR_CCB_MAGIC | 110)) {
        CHECK_FW(lookup(pvr_get32(cmd + 8)) && pvr_get32(cmd + 12) == 256);
        if (retry_grow) { retry_grow = 0; return PVR_CCB_AGAIN; }
        ++growth_responses;
    } else if (type == (PVR_CCB_MAGIC | 117)) {
        CHECK_FW(consume(cmd + 8) && consume(cmd + 40));
    } else CHECK_FW(type == (PVR_CCB_MAGIC | 101) && consume(cmd + 8));
    return PVR_CCB_OK;
}
enum pvr_ccb_result pvr_ccb_submit(struct pvr_ccb *q, const void *command, uint64_t now, uint64_t deadline,
                                  struct pvr_ccb_token *token)
{
    (void)q; (void)now; (void)deadline; (void)token;
    const unsigned char *cmd = command;
    CHECK_FW(pvr_get32(cmd) == (PVR_CCB_MAGIC | 106u) && lookup(pvr_get32(cmd + 12)));
    ++cleanups_seen;
    return PVR_CCB_OK;
}
enum pvr_ccb_result pvr_ccb_collect(struct pvr_ccb *q, struct pvr_ccb_token token, uint32_t *status)
{ (void)q; (void)token; *status = RETURN_EXECUTED; return PVR_CCB_OK; }

enum pvr_ccb_result pvr_ccb_abort(struct pvr_ccb *q)
{ (void)q; fail_line = __LINE__; return PVR_CCB_FAULT; }
enum pvr_ccb_result pvr_ccb_settle(struct pvr_ccb *q, struct pvr_ccb_token token, uint32_t *status)
{ (void)q; (void)token; (void)status; fail_line = __LINE__; return PVR_CCB_INVALID; }

static int begin(unsigned op, unsigned slot, uint64_t package_bytes)
{
    renderer.request = (struct gpu_render_replay){.operation = op, .package_lease = 0, .memory_lease = 1,
        .package_bytes = package_bytes, .work_offset = slot * work_bytes, .work_bytes = work_bytes,
        .job_us = 200000};
    atomic_store(&renderer.state, A733_GPU_RENDER_STAGED);
    struct pvr_gpu_service_message msg = {.request.timeout_us = 200000};
    return a733_gpu_render_begin(&renderer, &msg);
}
static int complete_request(void)
{
    while (a733_gpu_render_active(&renderer)) if (a733_gpu_render_poll(&renderer) < 0) return 0;
    return !fail_line && atomic_load(&renderer.state) == A733_GPU_RENDER_DONE && renderer.result.result == GPU_QUEUE_OK;
}
static int event(unsigned kind, unsigned id, unsigned flags)
{
    unsigned char cmd[PVR_CCB_COMMAND_BYTES] = {0};
    pvr_put32(cmd, PVR_CCB_MAGIC | kind); pvr_put32(cmd + 8, id); pvr_put32(cmd + 24, flags);
    return a733_gpu_render_event(&renderer, cmd);
}

unsigned exercise(uint64_t package_bytes)
{
    struct umem_range range = {0x50000000, 0x02000000};
    struct umem_hooks hooks = {.maintain = maintain, .convert_chunk = convert};
    CHECK(umem_init(&ledger, &hooks, cells, sizeof(cells)/umem_cell_bytes(), policy, range.offset, sizeof(policy),
                    &range, 1) == UMEM_OK);
    for (unsigned i = 0; i < 4; ++i) table_pages[i] = (uintptr_t)cpu_table + PAGE * i;
    table = (struct pvr_mips_buffer){{cpu_table, sizeof(cpu_table)}, table_pages, 4};
    firmware.prepared = 1;
    firmware.config.compute_queue = &queue;
    firmware.memory.firmware[2] = table;
    CHECK(a733_gpu_render_prepare(&renderer, &firmware, &service, &queue, 1, &ledger));
    work_bytes = page_round(package_bytes) + 32 * PAGE;
    service.phase = PVR_GPU_SERVICE_READY; service.epoch = service.queue.epoch = 1;
    service.queue.phase = PVR_CCB_ACTIVE;
    enum { TARGETS = GPU_QUEUE_LEASES + 1 };
    queue.lease_count = 2;
    queue.lease[0] = (struct gpu_queue_lease_info){.address = 0x61000000, .bytes = package_bytes, .access = SS_ACCESS_READ};
    queue.lease[1] = (struct gpu_queue_lease_info){.address = 0x62000000, .bytes = TARGETS * work_bytes,
                                                  .access = SS_ACCESS_READ | SS_ACCESS_GPU_WRITE};
    struct render_target *target[TARGETS];
    uint32_t frame1[TARGETS];
    uint64_t free_at_start = ledger.free_bytes + ledger.meta_bytes;
    for (unsigned i = 0; i < TARGETS; ++i) {
        CHECK(begin(i ? GPU_RENDER_CREATE : GPU_RENDER_BUILD, i, package_bytes) && complete_request());
        target[i] = renderer.current;
        CHECK(pvr_get32(target[i]->context.cpu + 140) == target[i]->context.id);
        CHECK((frame1[i] = frame_data(&renderer)) && lookup(frame1[i]));
        CHECK(target[i]->lists[1].blocks); /* the initial global PM request exceeds one work range */
    }
    CHECK(!begin(GPU_RENDER_CREATE, 1, package_bytes)); /* overlap */
    struct render_target *a = target[1], *b = target[2];
    CHECK(event(105, b->context.id, 0) && a->resets == 0 && b->resets == 1);
    CHECK(!event(105, 1, 0)); /* compute context */
    CHECK(event(105, UINT32_MAX, 0) && a->resets == 0 && b->resets == 1);
    CHECK(!event(105, UINT32_MAX, 2) && a->resets == 1 && b->resets == 2);
    retry_grow = 1;
    CHECK(event(103, b->lists[1].record.id, 0) && event(103, a->lists[1].record.id, 0));
    while (a733_gpu_render_active(&renderer)) CHECK(a733_gpu_render_poll(&renderer) >= 0);
    CHECK(growth_responses == 2 && a->grown_pages == 256 && b->grown_pages == 256 && !target[0]->grown_pages);
    CHECK(begin(GPU_RENDER_FRAME, 1, package_bytes) && complete_request());
    CHECK(renderer.result.frame == 2 && renderer.result.resets == 1 && frame_data(&renderer) == frame1[1] + 384);
    CHECK(a733_gpu_render_completed(&renderer) == TARGETS + 1);
    uint32_t stale = b->lists[1].record.id;
    CHECK(begin(GPU_RENDER_RELEASE, 2, package_bytes) && complete_request());
    CHECK(renderer.result.resets == 2 && renderer.result.grown_pages == 256 && !event(103, stale, 0));
    for (unsigned i = 0; i < TARGETS; ++i) if (i != 2)
        CHECK(begin(GPU_RENDER_RELEASE, i, package_bytes) && complete_request());
    CHECK(cleanups_seen == 6 * TARGETS && !renderer.heap.objects && !renderer.targets && !atomic_load(&renderer.targets_live));
    CHECK(ledger.free_bytes + ledger.meta_bytes == free_at_start);
    return 0;
}
