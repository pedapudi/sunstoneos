/* Drive the registered Mesa API and native worker. The firmware model walks
 * published MIPS translations and applies each UFO in the kicked CCCBs. */
#define os_accel_event(...) replay_accel_event(__VA_ARGS__)
#define exercise exercise_replay
#define xTaskGetSchedulerState replay_scheduler_state
#define pvr_ccb_submit_noreply model_submit
#define pvr_gpu_service_notify_clients replay_notify_clients
#include "gpu-render-objects.c"
#undef pvr_ccb_submit_noreply
#undef pvr_gpu_service_notify_clients
#undef xTaskGetSchedulerState
#undef exercise
#undef os_accel_event
#include "a733_gpu_vulkan.h"
#include "pvr_fw_state.h"
#include "pvr_render_target.h"
#include "pvr_job_stream.h"
#include "sunstone_deadline.h"
#include "sunstone_gpu_vulkan.h"
#include <stdlib.h>

static unsigned vk_submissions, vk_completions, vk_faults;

void os_accel_event(enum os_accel_source source, enum os_accel_event event, uint64_t value)
{
    if (source != OS_ACCEL_VULKAN) { replay_accel_event(source, event, value); return; }
    unsigned pending = vk_submissions - vk_completions - vk_faults;
    if (value) event_error = __LINE__;
    switch (event) {
    case OS_ACCEL_SUBMIT: ++vk_submissions; break;
    case OS_ACCEL_COMPLETE:
        if (!pending) event_error = __LINE__;
        ++vk_completions;
        break;
    case OS_ACCEL_ABORT: vk_faults += pending; break;
    default: event_error = __LINE__; break;
    }
}

struct streams {
    uint32_t geom_flags, pr_flags, frag_flags;
    unsigned char geom[40], pr[384], frag[384];
    uint64_t compute_registers[7];
    uint32_t compute_flags, transfer_flags;
    unsigned char compute[44], transfer[176];
};
_Static_assert(offsetof(struct streams, compute_registers) == 824, "model input layout");
static const struct streams *input;
static TaskHandle_t current_task;
static uint64_t ticket_seq;
static int ticket_pending;
enum { FRAME_COUNT = 7 };
static uint32_t pair_count, frame_context[FRAME_COUNT], frame_hwrt[FRAME_COUNT];
static uint64_t geom_word[FRAME_COUNT], notifications;
static unsigned hold_second_tail, interrupt_at_admission;
enum { DISPATCH_COUNT = 4, DISPATCH_MAX = 5, COMPUTE_SINGLE_KICK_JOBS = 64, COMPUTE_BATCH_JOBS = 96,
       OVERLAP_JOBS = 5, MODEL_DISPATCHES = DISPATCH_MAX + COMPUTE_SINGLE_KICK_JOBS + COMPUTE_BATCH_JOBS + OVERLAP_JOBS };
static unsigned dispatch_count, retry_dispatch, hold_dispatch;
static uint32_t dispatch_context[MODEL_DISPATCHES], dispatch_waits[MODEL_DISPATCHES], dispatch_signals[MODEL_DISPATCHES];
static uint32_t external_signal[MODEL_DISPATCHES];
static struct pvr_job_ufo completion[MODEL_DISPATCHES];
static uint64_t dispatch_word[MODEL_DISPATCHES], engine_ids[2], high_engine;
static unsigned defer_ticket, wait_error;
static unsigned wakes;

BaseType_t xTaskGetSchedulerState(void) { return taskSCHEDULER_RUNNING; }
TaskHandle_t xTaskGetCurrentTaskHandle(void) { return current_task; }
BaseType_t xTaskGenericNotify(TaskHandle_t task, UBaseType_t index, uint32_t value,
                             eNotifyAction action, uint32_t *previous)
{
    if (task != service.worker || index || value || action != eIncrement || previous) return pdFAIL;
    ++wakes;
    return pdPASS;
}
uint16_t os_large_application_owner(void) { return 3; }
int os_gpu_vulkan_admit(void) { return SS_GPU_VK_OK; }
uint64_t os_gpu_vulkan_deadline(void) { return 50000; }
uint64_t sunstone_deadline_now_us(void) { return service.last_now; }

/* Only one registered caller owns a request snapshot in this device API. */
static struct umem_buf snapshot_allocation;
void *malloc(size_t bytes)
{
    const struct umem_request req = {.bytes = bytes, .owner = UMEM_OWNER_KERNEL, .flags = UMEM_RAW};
    if (!bytes || snapshot_allocation.cell || umem_alloc(&ledger, &req, &snapshot_allocation) != UMEM_OK)
        return NULL;
    return (void *)(uintptr_t)snapshot_allocation.base;
}
void free(void *p)
{
    if (!p) return;
    if (p != (void *)(uintptr_t)snapshot_allocation.base || umem_free(&ledger, &snapshot_allocation) != UMEM_OK)
        fail_line = __LINE__;
    snapshot_allocation = (struct umem_buf){0};
}

int pvr_gpu_service_send_epoch(struct pvr_gpu_service *s, uint64_t epoch,
        const struct pvr_gpu_service_request *req, TickType_t wait, uint64_t *ticket)
{
    if (s != &service || epoch != s->epoch || !req || req->operation != PVR_GPU_SERVICE_RENDER_REPLAY ||
        wait || ticket_pending || !a733_vk_staged()) return 0;
    const struct pvr_gpu_service_message msg = {.request = *req};
    if (!a733_gpu_render_begin(&renderer, &msg)) return 0;
    if (interrupt_at_admission) {
        interrupt_at_admission = 0;
        if (pending_count != 1 || !service_pending() || pending_count) return 0;
    }
    ticket_pending = 1;
    *ticket = ++ticket_seq;
    return 1;
}
int pvr_gpu_service_collect(struct pvr_gpu_service *s, uint64_t ticket, struct pvr_gpu_service_reply *r, TickType_t wait)
{
    if (s != &service || !ticket_pending || ticket != ticket_seq || wait || defer_ticket) return 0;
    ticket_pending = 0;
    *r = (struct pvr_gpu_service_reply){.result = PVR_GPU_SERVICE_OK};
    return 1;
}
void pvr_gpu_service_notify_clients(struct pvr_gpu_service *s) { if (s == &service) ++notifications; }
uint64_t pvr_gpu_service_event_sequence(struct pvr_gpu_service *s) { (void)s; return notifications; }
int pvr_gpu_service_wait_event(struct pvr_gpu_service *s, uint64_t seq, uint64_t deadline)
{
    if (wait_error) { wait_error = 0; return SUNSTONE_DEADLINE_ERROR; }
    if (s != &service || seq > notifications || s->last_now >= deadline) return SUNSTONE_DEADLINE_EXPIRED;
    do {
        if (!a733_gpu_render_active(&renderer)) { s->last_now = deadline; return SUNSTONE_DEADLINE_EXPIRED; }
        if (a733_gpu_render_poll(&renderer) < 0) return SUNSTONE_DEADLINE_ERROR;
        if (s->last_now >= deadline) return SUNSTONE_DEADLINE_EXPIRED;
        /* A CPU blocked in the stage wait resumes when the worker notifies
         * its owner. The simulated worker can perform several steps first. */
    } while (seq == notifications);
    return SUNSTONE_DEADLINE_NOTIFIED;
}

static int record_dispatch(const unsigned char *ctx, const unsigned char *kick, uint32_t dm)
{
    const unsigned char *control = lookup(pvr_get32(ctx)), *ring = lookup(pvr_get32(ctx + 4));
    CHECK_FW(control && ring && lookup(pvr_get32(ctx+24)) && lookup(pvr_get32(ctx+136)));
    CHECK_FW(pvr_get32(ctx+32) == (pvr_get32(ctx+140) == high_engine ? 2 : 1) && pvr_get32(ctx+144) == PVR_FW_PROCESS_ID);
    if (dm == 4) CHECK_FW(!memcmp(ctx+152, input->compute_registers, sizeof(input->compute_registers)));
    const unsigned first = dispatch_count;
    uint32_t pos = pvr_get32(control + 4), end = pvr_get32(kick + 12), mask = pvr_get32(kick + 16);
    uint32_t task = 0;
    while (pos != end) {
        const unsigned id = dispatch_count;
        const unsigned char *cmd = ring + pos, *payload = cmd + PVR_CCCB_HEADER_BYTES;
        uint32_t type = pvr_get32(cmd), bytes = pvr_get32(cmd+4);
        CHECK_FW(id < MODEL_DISPATCHES && bytes <= mask && pos + PVR_CCCB_HEADER_BYTES + bytes <= mask + 1);
        if (type == (PVR_CCB_MAGIC | PVR_CCCB_TASK | (dm == 4 ? 205u : 202u))) {
            CHECK_FW(!task && bytes == (dm == 4 ? PVR_JOB_COMPUTE_BYTES : PVR_JOB_TRANSFER_BYTES));
            task = pvr_get32(cmd+8);
            CHECK_FW(task && task == pvr_get32(cmd+12));
            dispatch_word[id] = pvr_get64(payload + (dm == 4 ? 8 : 80));
        } else if (type == (PVR_CCB_MAGIC | 212)) {
            CHECK_FW(!task && bytes == 8 && lookup(pvr_get32(payload)) && pvr_get32(payload+4) == 1);
            ++dispatch_waits[id];
        } else if (type == (PVR_CCB_MAGIC | 213)) {
            CHECK_FW(task && (bytes == 8 || bytes == 16));
            dispatch_signals[id] = bytes == 16;
            if (bytes == 16) external_signal[id] = pvr_get32(payload);
            completion[id] = (struct pvr_job_ufo){pvr_get32(payload + bytes - 8), pvr_get32(payload + bytes - 4)};
            CHECK_FW(completion[id].value == task && lookup(completion[id].address));
            dispatch_context[id] = pvr_get32(ctx+140);
            task = 0;
            ++dispatch_count;
        } else {
            CHECK_FW(type == (PVR_CCB_MAGIC | 221) && pos + PVR_CCCB_HEADER_BYTES + bytes == mask + 1);
        }
        pos = (pos + PVR_CCCB_HEADER_BYTES + bytes) & mask;
    }
    CHECK_FW(!task && dispatch_count > first);
    return 1;
}

enum pvr_ccb_result pvr_ccb_submit_noreply(struct pvr_ccb *q, const void *cmd, uint64_t now, uint64_t deadline)
{
    const unsigned char *kick = cmd;
    if (pvr_get32(kick) == (PVR_CCB_MAGIC | 117)) {
        const unsigned char *ctx = lookup(pvr_get32(kick + 8));
        CHECK_FW(ctx && pair_count < FRAME_COUNT);
        const unsigned char *ctrl = lookup(pvr_get32(ctx)), *ring = lookup(pvr_get32(ctx + 4));
        CHECK_FW(ctrl && ring);
        uint32_t pos = pvr_get32(ctrl + 4), end = pvr_get32(kick + 12), mask = pvr_get32(kick + 16);
        unsigned found = 0;
        while (pos != end) {
            CHECK_FW(pos + PVR_CCCB_HEADER_BYTES <= mask + 1);
            uint32_t type = pvr_get32(ring + pos), bytes = pvr_get32(ring + pos + 4);
            CHECK_FW(bytes <= mask && pos + PVR_CCCB_HEADER_BYTES + bytes <= mask + 1);
            if (type == (PVR_CCB_MAGIC | PVR_CCCB_TASK | 201)) {
                const unsigned char *geom = ring + pos + PVR_CCCB_HEADER_BYTES;
                CHECK_FW(!found && bytes == PVR_JOB_GEOMETRY_BYTES);
                frame_context[pair_count] = pvr_get32(ctx + 140);
                frame_hwrt[pair_count] = pvr_get32(geom + 4);
                geom_word[pair_count] = pvr_get64(geom + 16);
                found = 1;
            }
            pos = (pos + PVR_CCCB_HEADER_BYTES + bytes) & mask;
        }
        CHECK_FW(found);
        ++pair_count;
    }
    if (pvr_get32(kick) == (PVR_CCB_MAGIC | 101)) {
        const unsigned char *ctx = lookup(pvr_get32(kick + 8));
        CHECK_FW(ctx);
        const uint32_t id = pvr_get32(ctx+140), dm = pvr_get32(ctx+60);
        if (dm == 4 || (engine_ids[1] && id == engine_ids[1])) {
            CHECK_FW((dm == 4 && (id == engine_ids[0] || id == high_engine)) || (dm == 3 && id == engine_ids[1]));
            if (retry_dispatch) { retry_dispatch = 0; return PVR_CCB_AGAIN; }
            CHECK_FW(record_dispatch(ctx, kick, dm) == 1);
            if (id == high_engine && pending_count) {
                /* Finish this context while the normal queue is suspended. */
                CHECK_FW(consume(kick+8) == 1);
                return PVR_CCB_OK;
            }
            if (hold_dispatch) {
                CHECK_FW(!pending_count);
                memcpy(pending[pending_count++], kick+8, 32);
                hold_dispatch = 0;
                return PVR_CCB_OK;
            }
        }
    }
    if (hold_second_tail && pair_count == 2 && pvr_get32(kick) == (PVR_CCB_MAGIC | 101)) {
        CHECK_FW(!pending_count);
        memcpy(pending[pending_count++], kick+8, 32);
        hold_second_tail = 0;
        return PVR_CCB_OK;
    }
    return model_submit(q, cmd, now, deadline);
}

static int firmware_wake(void *ctx, uint32_t offset, uint32_t value)
{
    /* A CPU signal can release a worker-side wait without a firmware
     * command behind it. The hardware doorbell still accepts the wake. */
    return pending_count ? kick_model(ctx, offset, value) : offset == 0xb00 && !value;
}

static struct ss_gpu_vk_reply reply;
static int call(struct ss_gpu_vk_request req) { return ss_gpu_vk_call(&req, &reply); }
static uint64_t space_id;
static int operation(enum ss_gpu_vk_op op, uint64_t id)
{
    return call((struct ss_gpu_vk_request){.op = op, .space = space_id, .id = id});
}
static int value(uint64_t id, uint64_t expected)
{
    return operation(SS_GPU_VK_SYNC_VALUE, id) == SS_GPU_VK_OK && reply.value == expected;
}
static struct ss_gpu_vk_request render(uint64_t target, struct streams *s)
{
    return (struct ss_gpu_vk_request){.op = SS_GPU_VK_RENDER, .space = space_id, .id = target,
        .render = {.geom = {s->geom,sizeof(s->geom),s->geom_flags}, .partial = {s->pr,sizeof(s->pr),s->pr_flags},
                   .fragment = {s->frag,sizeof(s->frag),s->frag_flags}}};
}
static int prepare(void)
{
    static struct pvr_gpu_service_client client = {.task = (TaskHandle_t)1};
    const struct umem_range ram = {0x50000000, 32 << 20};
    const struct umem_hooks hooks = {.maintain = maintain, .convert_chunk = convert};
    CHECK(umem_init(&ledger, &hooks, cells, sizeof(cells)/umem_cell_bytes(), policy, ram.offset, sizeof(policy),
                    &ram, 1) == UMEM_OK);
    for (unsigned i = 0; i < 4; ++i) table_pages[i] = (uintptr_t)cpu_table + PAGE * i;
    table = (struct pvr_mips_buffer){{cpu_table, sizeof(cpu_table)}, table_pages, 4};
    firmware.prepared = 1;
    firmware.config.compute_queue = &queue;
    firmware.memory.firmware[2] = table;
    CHECK(a733_gpu_render_prepare(&renderer, &firmware, &service, &queue, &ledger));
    service.phase = PVR_GPU_SERVICE_READY;
    atomic_store(&service.published_epoch, 1);
    service.epoch = service.queue.epoch = 1;
    service.queue.phase = PVR_CCB_ACTIVE;
    service.queue.ops.kick = firmware_wake;
    service.queue.ops.barrier = release_barrier;
    service.clients = &client;
    service.client_count = 1;
    return 0;
}

static int dispatch_exercise(struct ss_gpu_vk_request unmap_pds)
{
    struct ss_gpu_vk_request create = {.op=SS_GPU_VK_ENGINE_CREATE,.space=space_id,
        .engine={.kind=SS_GPU_VK_COMPUTE,.priority=1}};
    memcpy(create.engine.switch_regs, input->compute_registers, sizeof(create.engine.switch_regs));
    struct ss_gpu_vk_request invalid = create;
    invalid.engine.switch_regs[4] |= 1; /* reserved low PDS address bit */
    CHECK(call(invalid) == SS_GPU_VK_REFUSED);
    CHECK(call(create) == SS_GPU_VK_OK && (engine_ids[0] = reply.id));
    CHECK(call(unmap_pds) == SS_GPU_VK_REFUSED);
    create.engine.kind = SS_GPU_VK_TRANSFER;
    memset(create.engine.switch_regs, 0, sizeof(create.engine.switch_regs));
    CHECK(call(create) == SS_GPU_VK_OK && (engine_ids[1] = reply.id));
    CHECK(operation(SS_GPU_VK_SPACE_DROP, 0) == SS_GPU_VK_REFUSED);
    unsigned char first[sizeof(input->transfer)], second[sizeof(input->transfer)];
    memcpy(first, input->transfer, sizeof(first));
    memcpy(second, first, sizeof(second));
    const uint64_t transfer0 = pvr_get64(first+8), transfer1 = transfer0 ^ 0x40;
    pvr_put64(second+8, transfer1);
    const struct ss_gpu_vk_stream cs = {input->compute,sizeof(input->compute),input->compute_flags};
    struct ss_gpu_vk_stream ts[] = {{first,sizeof(first),input->transfer_flags},
                                    {second,sizeof(second),input->transfer_flags}};
    uint64_t ready, complete;
    CHECK(operation(SS_GPU_VK_SYNC_CREATE, 0) == SS_GPU_VK_OK && (ready = reply.id));
    CHECK(operation(SS_GPU_VK_SYNC_CREATE, 0) == SS_GPU_VK_OK && (complete = reply.id));
    struct ss_gpu_vk_request copy = {.op=SS_GPU_VK_ENGINE_SUBMIT,.space=space_id,.id=engine_ids[1],
        .dispatch={.streams=ts,.count=2,.wait=ready,.signal=complete}};
    ts[1].bytes -= 4;
    CHECK(call(copy) == SS_GPU_VK_REFUSED);
    ts[1].bytes = sizeof(second);
    CHECK(call(copy) == SS_GPU_VK_OK);
    memset(first, 0, sizeof(first));
    memset(second, 0, sizeof(second));
    ts[0] = (struct ss_gpu_vk_stream){0};
    ts[1] = (struct ss_gpu_vk_stream){0};
    CHECK(!a733_gpu_render_poll(&renderer) && !dispatch_count && value(complete,0));
    CHECK(operation(SS_GPU_VK_ENGINE_DROP, engine_ids[1]) == SS_GPU_VK_REFUSED);
    struct ss_gpu_vk_request compute = {.op=SS_GPU_VK_ENGINE_SUBMIT,.space=space_id,.id=engine_ids[0],
        .dispatch={.streams=&cs,.count=1,.signal=ready}};
    CHECK(call(compute) == SS_GPU_VK_OK);
    retry_dispatch = 1;
    CHECK(!a733_gpu_render_poll(&renderer) && !dispatch_count && !retry_dispatch);
    CHECK(a733_gpu_render_poll(&renderer) == 1 && dispatch_count == 1);
    CHECK(value(ready,1) && a733_gpu_render_completed(&renderer) == FRAME_COUNT+1);
    CHECK(a733_gpu_render_poll(&renderer) == 1 && dispatch_count == 2);
    CHECK(value(complete,0) && a733_gpu_render_completed(&renderer) == FRAME_COUNT+2);
    hold_dispatch = 1;
    CHECK(a733_gpu_render_poll(&renderer) == 1 && dispatch_count == 3 && pending_count == 1);
    CHECK(external_signal[2] && lookup(external_signal[2]));
    pvr_put32(lookup(external_signal[2]), 1); /* The UPDATE's first store is visible before its second. */
    CHECK(value(complete,0) && a733_gpu_render_completed(&renderer) == FRAME_COUNT+2);
    interrupt_at_admission = 1;
    const struct ss_gpu_vk_point point = {complete,0};
    const struct ss_gpu_vk_request wait = {.op=SS_GPU_VK_SYNC_WAIT,.space=space_id,
        .sync={.points=&point,.count=1}};
    CHECK(ss_gpu_vk_wait(&wait,UINT64_MAX) == SS_GPU_VK_OK && !interrupt_at_admission && !pending_count);
    CHECK(a733_gpu_render_completed(&renderer) == FRAME_COUNT+3);
    CHECK(dispatch_context[0] == engine_ids[0] && dispatch_context[1] == engine_ids[1] &&
          dispatch_context[2] == engine_ids[1] && dispatch_word[0] == pvr_get64(input->compute+8) &&
          dispatch_word[1] == transfer0 && dispatch_word[2] == transfer1);
    CHECK(!dispatch_waits[0] && dispatch_waits[1] == 1 && !dispatch_waits[2] &&
          dispatch_signals[0] && !dispatch_signals[1] && dispatch_signals[2]);
    CHECK(event(105, engine_ids[1], 0));
    ts[0] = (struct ss_gpu_vk_stream){input->transfer,sizeof(input->transfer),input->transfer_flags};
    copy.dispatch.count = 1;
    CHECK(call(copy) == SS_GPU_VK_LOST);
    compute.dispatch.signal = 0;
    CHECK(call(compute) == SS_GPU_VK_OK);
    CHECK(a733_gpu_render_poll(&renderer) == 1 && a733_gpu_render_poll(&renderer) == 1);
    CHECK(dispatch_count == DISPATCH_COUNT && a733_gpu_render_completed(&renderer) == FRAME_COUNT+DISPATCH_COUNT);
    for (unsigned i = 0; i < 2; ++i) {
        const unsigned cleanups = cleanups_seen;
        CHECK(operation(SS_GPU_VK_ENGINE_DROP, engine_ids[i]) == SS_GPU_VK_OK);
        CHECK(cleanups_seen == cleanups+1 && event(105, engine_ids[i], 0));
        CHECK(operation(SS_GPU_VK_ENGINE_DROP, engine_ids[i]) == SS_GPU_VK_REFUSED);
    }
    CHECK(operation(SS_GPU_VK_SYNC_DROP, ready) == SS_GPU_VK_OK);
    CHECK(operation(SS_GPU_VK_SYNC_DROP, complete) == SS_GPU_VK_OK);
    return 0;
}

static int compute_batch_exercise(void)
{
    struct ss_gpu_vk_request create = {.op=SS_GPU_VK_ENGINE_CREATE,.space=space_id,
        .engine={.kind=SS_GPU_VK_COMPUTE,.priority=1}};
    memcpy(create.engine.switch_regs, input->compute_registers, sizeof(create.engine.switch_regs));
    CHECK(call(create) == SS_GPU_VK_OK && (engine_ids[0] = reply.id));

    uint64_t ready, finished;
    CHECK(operation(SS_GPU_VK_SYNC_CREATE, 0) == SS_GPU_VK_OK && (ready = reply.id));
    CHECK(operation(SS_GPU_VK_SYNC_CREATE, 0) == SS_GPU_VK_OK && (finished = reply.id));
    CHECK(operation(SS_GPU_VK_QUERY, 0) == SS_GPU_VK_OK);
    const uint64_t initial_kicks = reply.dispatch_kicks, initial_jobs = a733_gpu_render_completed(&renderer);
    const uint64_t code = pvr_get64(input->compute + 8);
    /* 64 consecutive Vulkan compute command buffers must fit behind ONE KICK. */
    const unsigned single_first = dispatch_count;
    static unsigned char raw64[COMPUTE_SINGLE_KICK_JOBS][sizeof(input->compute)];
    static struct ss_gpu_vk_stream streams64[COMPUTE_SINGLE_KICK_JOBS];
    for (unsigned i = 0; i < COMPUTE_SINGLE_KICK_JOBS; ++i) {
        memcpy(raw64[i], input->compute, sizeof(raw64[i]));
        pvr_put64(raw64[i]+8, code + i*4);
        streams64[i] = (struct ss_gpu_vk_stream){raw64[i],sizeof(raw64[i]),input->compute_flags};
    }
    const struct ss_gpu_vk_request submit64 = {.op=SS_GPU_VK_ENGINE_SUBMIT,.space=space_id,.id=engine_ids[0],
        .dispatch={.streams=streams64,.count=COMPUTE_SINGLE_KICK_JOBS}};
    CHECK(call(submit64) == SS_GPU_VK_OK);
    memset(raw64, 0, sizeof(raw64));
    CHECK(a733_gpu_render_poll(&renderer) == 1 && dispatch_count == single_first + COMPUTE_SINGLE_KICK_JOBS);
    CHECK(a733_gpu_render_poll(&renderer) == 1 && a733_gpu_render_completed(&renderer) == initial_jobs + COMPUTE_SINGLE_KICK_JOBS);
    CHECK(operation(SS_GPU_VK_QUERY, 0) == SS_GPU_VK_OK && reply.dispatch_kicks == initial_kicks + 1);
    for (unsigned i = 0; i < COMPUTE_SINGLE_KICK_JOBS; ++i) {
        const unsigned id = single_first + i;
        CHECK(dispatch_context[id] == engine_ids[0] && dispatch_word[id] == code + i*4);
        CHECK(completion[id].value == i + 1 && !dispatch_waits[id] && !dispatch_signals[id]);
    }

    /* A 96-job batch exceeds the 16 KiB ring (88 jobs), exercising partial
     * prefix retirement, ring wrap and unpublished retry in two KICKs. */
    const unsigned first = dispatch_count;
    const uint64_t wrap_kicks = reply.dispatch_kicks, wrap_jobs = a733_gpu_render_completed(&renderer);
    static unsigned char raw[COMPUTE_BATCH_JOBS][sizeof(input->compute)];
    static struct ss_gpu_vk_stream streams[COMPUTE_BATCH_JOBS];
    for (unsigned i = 0; i < COMPUTE_BATCH_JOBS; ++i) {
        memcpy(raw[i], input->compute, sizeof(raw[i]));
        pvr_put64(raw[i]+8, code + i*4);
        streams[i] = (struct ss_gpu_vk_stream){raw[i],sizeof(raw[i]),input->compute_flags};
    }
    const struct ss_gpu_vk_request submit = {.op=SS_GPU_VK_ENGINE_SUBMIT,.space=space_id,.id=engine_ids[0],
        .dispatch={.streams=streams,.count=COMPUTE_BATCH_JOBS,.wait=ready,.signal=finished}};
    CHECK(call(submit) == SS_GPU_VK_OK);
    memset(raw, 0, sizeof(raw)); /* Neither caller pointers nor bytes are borrowed. */
    CHECK(!a733_gpu_render_poll(&renderer) && dispatch_count == first);
    CHECK(operation(SS_GPU_VK_SYNC_SIGNAL, ready) == SS_GPU_VK_OK);
    hold_dispatch = 1;
    CHECK(a733_gpu_render_poll(&renderer) == 1 && pending_count == 1);
    const unsigned prefix = dispatch_count - first;
    CHECK(prefix >= COMPUTE_SINGLE_KICK_JOBS && prefix < COMPUTE_BATCH_JOBS);
    /* One IRQ may observe several retired jobs, while later jobs in the
     * same KICK still wait. A later poll cannot count those jobs twice. */
    pvr_put32(lookup(completion[first+1].address), completion[first+1].value);
    CHECK(a733_gpu_render_poll(&renderer) == 1 && a733_gpu_render_completed(&renderer) == wrap_jobs+2);
    CHECK(!a733_gpu_render_poll(&renderer) && value(finished,0));
    CHECK(service_pending() && a733_gpu_render_poll(&renderer) == 1);
    CHECK(a733_gpu_render_completed(&renderer) == wrap_jobs+prefix && value(finished,0));
    /* An unpublished retry follows the wrap. The next successful prefix
     * has the original remaining job order and sends the only signal. */
    retry_dispatch = 1;
    CHECK(!a733_gpu_render_poll(&renderer) && !retry_dispatch && dispatch_count == first+prefix);
    CHECK(a733_gpu_render_poll(&renderer) == 1 && dispatch_count == first+COMPUTE_BATCH_JOBS);
    CHECK(value(finished,1) && a733_gpu_render_completed(&renderer) == wrap_jobs+COMPUTE_BATCH_JOBS);
    CHECK(operation(SS_GPU_VK_QUERY, 0) == SS_GPU_VK_OK && reply.dispatch_kicks == wrap_kicks+2);
    for (unsigned i = 0; i < COMPUTE_BATCH_JOBS; ++i) {
        const unsigned id = first+i;
        CHECK(dispatch_context[id] == engine_ids[0] && dispatch_word[id] == code+i*4);
        CHECK(completion[id].value == COMPUTE_SINGLE_KICK_JOBS + i + 1 && dispatch_waits[id] == !i);
        CHECK(dispatch_signals[id] == (i+1 == COMPUTE_BATCH_JOBS));
    }
    /* Queue another normal job ahead of an independent high-priority job.
     * Only high may pass the unfinished first submission. */
    create.engine.priority = 2;
    CHECK(call(create) == SS_GPU_VK_OK && (high_engine = reply.id));
    const unsigned start = dispatch_count;
    const struct ss_gpu_vk_stream cs = {input->compute, sizeof(input->compute), input->compute_flags};
    struct ss_gpu_vk_request job = {.op=SS_GPU_VK_ENGINE_SUBMIT,.space=space_id,.id=engine_ids[0],
        .dispatch={.streams=&cs,.count=1,.signal=finished}};
    hold_dispatch = 1;
    CHECK(call(job) == SS_GPU_VK_OK && a733_gpu_render_poll(&renderer) == 1 && pending_count == 1);
    job.dispatch.signal = 0;
    CHECK(call(job) == SS_GPU_VK_OK);
    job.id = high_engine;
    job.dispatch.signal = ready;
    CHECK(call(job) == SS_GPU_VK_OK && a733_gpu_render_poll(&renderer) == 1);
    CHECK(dispatch_count == start+2 && dispatch_context[start+1] == high_engine);
    CHECK(value(ready,1) && value(finished,0) && !a733_gpu_render_poll(&renderer));
    CHECK(operation(SS_GPU_VK_ENGINE_DROP, high_engine) == SS_GPU_VK_OK && pending_count == 1);
    CHECK(call(create) == SS_GPU_VK_OK && (job.id = high_engine = reply.id));
    /* A ready transfer needs exclusive access. A later high-priority job
     * must leave a gap for it once the normal queue drains. */
    create.engine = (struct ss_gpu_vk_engine_create){.kind=SS_GPU_VK_TRANSFER,.priority=1};
    CHECK(call(create) == SS_GPU_VK_OK && (engine_ids[1] = reply.id));
    const struct ss_gpu_vk_stream ts = {input->transfer, sizeof(input->transfer), input->transfer_flags};
    CHECK(call((struct ss_gpu_vk_request){.op=SS_GPU_VK_ENGINE_SUBMIT,.space=space_id,.id=engine_ids[1],
                                         .dispatch={.streams=&ts,.count=1}}) == SS_GPU_VK_OK);
    CHECK(call(job) == SS_GPU_VK_OK && !a733_gpu_render_poll(&renderer));
    CHECK(dispatch_count == start+2 && pending_count == 1 && value(ready,0));
    CHECK(service_pending() && value(finished,1) && value(ready,0));
    for (unsigned i = 2; i < OVERLAP_JOBS; ++i)
        CHECK(a733_gpu_render_poll(&renderer) == 1 && a733_gpu_render_poll(&renderer) == 1);
    CHECK(value(ready,1));
    CHECK(dispatch_count == start+OVERLAP_JOBS && dispatch_context[start+2] == engine_ids[0] &&
          dispatch_context[start+3] == engine_ids[1] && dispatch_context[start+4] == high_engine);
    CHECK(operation(SS_GPU_VK_ENGINE_DROP, high_engine) == SS_GPU_VK_OK);
    CHECK(operation(SS_GPU_VK_ENGINE_DROP, engine_ids[1]) == SS_GPU_VK_OK);
    CHECK(operation(SS_GPU_VK_SYNC_DROP, finished) == SS_GPU_VK_OK);
    CHECK(operation(SS_GPU_VK_SYNC_DROP, ready) == SS_GPU_VK_OK);
    CHECK(operation(SS_GPU_VK_ENGINE_DROP, engine_ids[0]) == SS_GPU_VK_OK);
    return 0;
}

static int recovery_exercise(uint64_t initial)
{
    const struct ss_gpu_vk_stream stream={input->transfer,sizeof(input->transfer),input->transfer_flags};
    const struct ss_gpu_vk_engine_create transfer={.kind=SS_GPU_VK_TRANSFER,.priority=1};
    CHECK(call((struct ss_gpu_vk_request){.op=SS_GPU_VK_SPACE_CREATE}) == SS_GPU_VK_OK && (space_id=reply.id));
    struct ss_gpu_vk_request create={.op=SS_GPU_VK_ENGINE_CREATE,.space=space_id,.engine=transfer};
    CHECK(call(create) == SS_GPU_VK_OK && (engine_ids[1]=reply.id));
    struct ss_gpu_vk_request command={.op=SS_GPU_VK_ENGINE_SUBMIT,.space=space_id,.id=engine_ids[1],
                                      .dispatch={.streams=&stream,.count=1}};
    const unsigned submissions = vk_submissions, completions = vk_completions;
    CHECK(call(command) == SS_GPU_VK_OK && call(command) == SS_GPU_VK_OK);
    CHECK(vk_submissions == submissions + 2 && vk_completions == completions);
    hold_dispatch=1;
    CHECK(a733_gpu_render_poll(&renderer) == 1 && pending_count == 1 && dispatch_count == MODEL_DISPATCHES);
    CHECK(event(105,engine_ids[1],0) == A733_GPU_RENDER_RESET);
    CHECK(a733_vk_objects_live() && renderer.heap.objects);
    const uint64_t completed=a733_gpu_render_completed(&renderer);
    /* The old command reaches its private UPDATE before isolation completes.
     * Account it after STOP, without kicking the queued second submission. */
    CHECK(service_pending() && !pending_count);
    CHECK(a733_gpu_render_reset_stopped(&renderer));
    CHECK(dispatch_count == MODEL_DISPATCHES && a733_gpu_render_completed(&renderer) == completed+1);
    CHECK(vk_completions == completions + 1 && vk_faults == 1 && !event_error);
    CHECK(operation(SS_GPU_VK_SPACE_DROP, 0) == SS_GPU_VK_LOST);
    CHECK(!a733_vk_objects_live() && ledger.free_bytes+ledger.meta_bytes == initial);

    CHECK(call((struct ss_gpu_vk_request){.op=SS_GPU_VK_SPACE_CREATE}) == SS_GPU_VK_OK && (space_id=reply.id));
    create.space=command.space=space_id;
    CHECK(call(create) == SS_GPU_VK_OK && (engine_ids[1]=reply.id));
    command.id=engine_ids[1];
    /* Simulate the caller leaving after posting the transport request but
     * before consuming either reply. Worker abort owns snapshot release. */
    defer_ticket=wait_error=1;
    CHECK(call(command) == SS_GPU_VK_LOST && ticket_pending && snapshot_allocation.cell && wakes == 1);
    CHECK(event(105,0,2) == A733_GPU_RENDER_RESET); /* ALL_CTXS has no legacy target ID. */
    CHECK(a733_gpu_render_reset_stopped(&renderer));
    CHECK(!snapshot_allocation.cell && ticket_pending && !a733_vk_objects_live());
    CHECK(ledger.free_bytes+ledger.meta_bytes == initial);
    defer_ticket=0;
    CHECK(a733_vk_reap_abandoned(50000) && !ticket_pending);
    CHECK(call((struct ss_gpu_vk_request){.op=SS_GPU_VK_SPACE_CREATE}) == SS_GPU_VK_OK && (space_id=reply.id));
    CHECK(operation(SS_GPU_VK_SPACE_DROP, 0) == SS_GPU_VK_OK);
    return 0;
}

unsigned exercise(const struct streams *raw)
{
    input = raw;
    unsigned rc = prepare();
    if (rc) return rc;
    CHECK(operation(SS_GPU_VK_QUERY, 0) == SS_GPU_VK_REFUSED);
    current_task = service.clients[0].task;
    CHECK(operation(SS_GPU_VK_QUERY, 0) == SS_GPU_VK_OK && reply.id == PVR_FW_A733_BVNC);
    uint64_t initial = ledger.free_bytes + ledger.meta_bytes;
    CHECK(operation(SS_GPU_VK_SPACE_CREATE, 0) == SS_GPU_VK_OK && (space_id = reply.id));

    const uint64_t va = UINT64_C(0x8000000000), pm = va + UMEM_CHUNK, pds = UINT64_C(0xda00000000);
    const uint64_t addresses[] = {va, pm, pds};
    struct umem_buf bo[3] = {0};
    uint64_t private_id = 0;
    struct ss_gpu_vk_request maps[3];
    for (unsigned i = 0; i < 3; ++i) {
        const struct umem_request rq = {.bytes = UMEM_CHUNK, .align = UMEM_CHUNK, .owner = os_large_application_owner(),
            .policy = UMEM_NC, .access = SS_ACCESS_READ | SS_ACCESS_WRITE | SS_ACCESS_GPU_READ |
                SS_ACCESS_GPU_WRITE | SS_ACCESS_UNCACHED};
        if (i == 1) {
            CHECK(call((struct ss_gpu_vk_request){.op=SS_GPU_VK_PM_BO_CREATE,.space=space_id,
                       .map.bytes=UMEM_CHUNK}) == SS_GPU_VK_OK && (private_id = reply.id));
        } else {
            CHECK(umem_alloc(&ledger, &rq, bo+i) == UMEM_OK && umem_prepare_step(&ledger, bo+i, UMEM_CHUNK) == 1);
        }
        maps[i] = (struct ss_gpu_vk_request){.op = SS_GPU_VK_MAP, .space = space_id,
            .map = {.block = i == 1 ? private_id : bo[i].base, .bytes = UMEM_CHUNK, .va = addresses[i],
                    .flags = SS_GPU_VK_BYPASS_CACHE | (i == 1 ? SS_GPU_VK_PM_PROTECT : 0)}};
        CHECK(call(maps[i]) == SS_GPU_VK_OK && (i == 1 || umem_device_maps(&ledger, bo+i) == 1));
        maps[i].op = SS_GPU_VK_UNMAP;
    }
    struct ss_gpu_vk_request target = {.op = SS_GPU_VK_TARGET_CREATE, .space = space_id};
    const uint32_t pages[] = {32, 512};
    for (unsigned i = 0; i < 2; ++i) {
        const struct ss_gpu_vk_request q = {.op = SS_GPU_VK_LIST_CREATE, .space = space_id,
            .list = {.va = pm + i*PAGE, .initial = pages[i], .maximum = pages[i]}};
        CHECK(call(q) == SS_GPU_VK_OK && (target.target.lists[i] = reply.id));
    }
    CHECK(call(maps[1]) == SS_GPU_VK_REFUSED);
    struct ss_gpu_vk_target *t = &target.target;
    struct pvr_render_requirements z;
    CHECK(pvr_render_target_sizes(64, 64, pages[0]+pages[1], &z));
    t->priority = 1;
    pvr_put32(t->hwrt+8,z.bytes[PVR_RENDER_TPC]);
    pvr_put32(t->hwrt+88,64); pvr_put32(t->hwrt+92,64);
    pvr_put32(t->hwrt+96,1); pvr_put32(t->hwrt+100,1); pvr_put32(t->hwrt+128,z.region_headers);
    const unsigned offsets[] = {16, 0, 32, 56, 48, 72};
    uint64_t targets[2], local_lists[2] = {t->lists[0],0};
    for (unsigned i = 0; i < 2; ++i) {
        /* Each framebuffer owns its dataset and local list. Both share the
         * same device-wide global list. */
        if (i) {
            const struct ss_gpu_vk_request list = {.op=SS_GPU_VK_LIST_CREATE,.space=space_id,
                .list={.va=pm+2*PAGE,.initial=pages[0],.maximum=pages[0]}};
            CHECK(call(list) == SS_GPU_VK_OK && (local_lists[i] = reply.id));
        }
        t->lists[0] = local_lists[i];
        const uint64_t context = va+i*32*PAGE;
        t->callstack = context;
        t->switch_regs[0] = context + PAGE; t->switch_regs[2] = context + 2*PAGE;
        for (unsigned j = 0; j < PVR_RENDER_REGIONS; ++j) {
            uint64_t base = j == PVR_RENDER_MLIST0 || j == PVR_RENDER_MLIST1 ? pm : va;
            pvr_put64(t->hwrt + offsets[j], base + (8+32*i+j)*PAGE);
        }
        CHECK(call(target) == SS_GPU_VK_OK && (targets[i] = reply.id));
    }
    CHECK(targets[0] != targets[1]);
    CHECK(operation(SS_GPU_VK_LIST_DROP, t->lists[1]) == SS_GPU_VK_REFUSED);
    CHECK(call(maps[2]) == SS_GPU_VK_REFUSED);

    uint64_t ready, moved, done, timeline;
    CHECK(operation(SS_GPU_VK_SYNC_CREATE, 0) == SS_GPU_VK_OK && (ready = reply.id));
    CHECK(operation(SS_GPU_VK_SYNC_CREATE, 0) == SS_GPU_VK_OK && (moved = reply.id));
    CHECK(operation(SS_GPU_VK_SYNC_CREATE, 0) == SS_GPU_VK_OK && (done = reply.id));
    const uint64_t base = UINT64_C(1)<<40;
    CHECK(call((struct ss_gpu_vk_request){.op = SS_GPU_VK_SYNC_CREATE, .space = space_id,
               .sync = {.timeline = 1, .value = base}}) == SS_GPU_VK_OK && (timeline = reply.id));

    /* Enqueue A while its input has no producer. The owner can move A's
     * dependency and queue its producer on B, a different Mesa render context. */
    struct streams copied = *input;
    struct ss_gpu_vk_request a = render(targets[0], &copied);
    a.render.geom_wait = ready; a.render.frag_signal = done;
    CHECK(call(a) == SS_GPU_VK_OK && !a733_gpu_render_poll(&renderer) && !pair_count);
    memset(copied.geom, 0xff, sizeof(copied.geom));
    const struct ss_gpu_vk_point joined = {done, 0}, point = {timeline, base+1};
    CHECK(call((struct ss_gpu_vk_request){.op = SS_GPU_VK_SYNC_JOIN,.id = timeline,.space = space_id,
               .sync = {.value = point.value, .points = &joined, .count = 1}}) == SS_GPU_VK_OK);
    CHECK(call((struct ss_gpu_vk_request){.op = SS_GPU_VK_SYNC_MOVE,.id = moved,.space = space_id,
               .sync = {.source = ready}}) == SS_GPU_VK_OK);
    CHECK(operation(SS_GPU_VK_SYNC_DROP, ready) == SS_GPU_VK_OK);
    CHECK(operation(SS_GPU_VK_SYNC_VALUE, ready) == SS_GPU_VK_REFUSED);
    CHECK(value(timeline, base) && !pair_count);
    struct streams producer = *input;
    struct ss_gpu_vk_request b = render(targets[1], &producer);
    b.render.frag_signal = moved;
    CHECK(call(b) == SS_GPU_VK_OK);
    CHECK(operation(SS_GPU_VK_SYNC_DROP, moved) == SS_GPU_VK_OK);
    hold_second_tail = 1;
    CHECK(a733_gpu_render_poll(&renderer) == 1 && pair_count == 1);
    CHECK(!a733_gpu_render_poll(&renderer) && pair_count == 2 && pending_count == 1);
    CHECK(a733_gpu_render_completed(&renderer) == 1 && !hold_second_tail);
    /* The modeled interrupt writes the external word after the next wait is
     * admitted but before its service predicate runs. Its reply must already
     * include the completed job in the receipt. */
    interrupt_at_admission = 1;
    const struct ss_gpu_vk_request binary = {.op=SS_GPU_VK_SYNC_WAIT,.space=space_id,.sync={.points=&joined,.count=1}};
    CHECK(ss_gpu_vk_wait(&binary,UINT64_MAX) == SS_GPU_VK_OK && !interrupt_at_admission);
    CHECK(a733_gpu_render_completed(&renderer) == 2 && operation(SS_GPU_VK_SYNC_DROP, done) == SS_GPU_VK_OK);
    const struct ss_gpu_vk_request wait = {.op=SS_GPU_VK_SYNC_WAIT,.space=space_id,.sync={.points=&point,.count=1}};
    CHECK(ss_gpu_vk_wait(&wait, UINT64_MAX) == SS_GPU_VK_OK);
    CHECK(value(timeline, base+1) && a733_gpu_render_completed(&renderer) == 2 && pair_count == 2);
    CHECK(frame_context[0] == targets[1] && frame_context[1] == targets[0] && waits_seen == 1);
    CHECK(geom_word[0] == pvr_get64(input->geom+8) && geom_word[1] == geom_word[0]);
    /* Reuse A's second HWRT and retire on the partial-render timeline. */
    struct ss_gpu_vk_request third = render(targets[0], &producer);
    third.render.fragment = (struct ss_gpu_vk_stream){0};
    CHECK(call(third) == SS_GPU_VK_REFUSED); /* A finished slot 0 */
    third.render.data_index = 1;
    CHECK(call(third) == SS_GPU_VK_OK);
    CHECK(operation(SS_GPU_VK_TARGET_DROP, targets[0]) == SS_GPU_VK_REFUSED);
    CHECK(a733_gpu_render_poll(&renderer) == 1);
    CHECK(pair_count == 3 && frame_context[2] == targets[0] && frame_hwrt[2] == frame_hwrt[1]+384);
    CHECK(a733_gpu_render_completed(&renderer) == 3 && !pending_count && !fail_line);
    /* Finishing the geometry-only work uses the same data slot. */
    struct ss_gpu_vk_request fourth = render(targets[0], &producer);
    CHECK(call(fourth) == SS_GPU_VK_REFUSED); /* A is still filling slot 1 */
    fourth.render.data_index = 1;
    CHECK(call(fourth) == SS_GPU_VK_OK && a733_gpu_render_poll(&renderer) == 1);
    CHECK(pair_count == 4 && frame_hwrt[3] == frame_hwrt[2] && a733_gpu_render_completed(&renderer) == 4);
    /* G signals A, its final fragment waits for B. The owner waits for a
     * timeline JOIN of A before submitting the independent queue's render
     * that waits for A and signals B. All firmware waits are binary. */
    uint64_t geometry_done, release_fragment, fragment_done;
    CHECK(operation(SS_GPU_VK_SYNC_CREATE, 0) == SS_GPU_VK_OK && (geometry_done = reply.id));
    CHECK(operation(SS_GPU_VK_SYNC_CREATE, 0) == SS_GPU_VK_OK && (release_fragment = reply.id));
    CHECK(operation(SS_GPU_VK_SYNC_CREATE, 0) == SS_GPU_VK_OK && (fragment_done = reply.id));
    const struct ss_gpu_vk_point geometry_point = {geometry_done,0}, phase_point = {timeline,base+2};
    CHECK(call((struct ss_gpu_vk_request){.op=SS_GPU_VK_SYNC_JOIN,.space=space_id,.id=timeline,
               .sync={.value=phase_point.value,.points=&geometry_point,.count=1}}) == SS_GPU_VK_OK);
    /* No persistent object pins this alias. The opaque streams may still
     * address it while any stage of this submission is outstanding. */
    struct ss_gpu_vk_request shader_alias = maps[0];
    shader_alias.op = SS_GPU_VK_MAP;
    shader_alias.map.va += 5*UMEM_CHUNK;
    shader_alias.map.bytes = PAGE;
    CHECK(call(shader_alias) == SS_GPU_VK_OK && umem_device_maps(&ledger, bo) == 2);
    shader_alias.op = SS_GPU_VK_UNMAP;
    struct ss_gpu_vk_request split = render(targets[0], &producer);
    split.render.geom_signal = geometry_done;
    split.render.frag_wait = release_fragment;
    split.render.frag_signal = fragment_done;
    CHECK(call(split) == SS_GPU_VK_OK);
    const struct ss_gpu_vk_request geometry_wait = {.op=SS_GPU_VK_SYNC_WAIT,.space=space_id,
                                                    .sync={.points=&phase_point,.count=1}};
    CHECK(ss_gpu_vk_wait(&geometry_wait, (service.last_now+200)*1000) == SS_GPU_VK_OK);
    CHECK(pair_count == 5 && frame_context[4] == targets[0] && !pending_count);
    CHECK(value(geometry_done,1) && value(release_fragment,0) && value(fragment_done,0));
    CHECK(a733_gpu_render_completed(&renderer) == 4);
    CHECK(call(shader_alias) == SS_GPU_VK_REFUSED && umem_device_maps(&ledger, bo) == 2);
    struct ss_gpu_vk_request unblock = render(targets[1], &producer);
    unblock.render.data_index = 1;
    unblock.render.geom_wait = geometry_done;
    unblock.render.frag_signal = release_fragment;
    CHECK(call(unblock) == SS_GPU_VK_OK);
    const struct ss_gpu_vk_point finished = {fragment_done,0};
    const struct ss_gpu_vk_request final_wait = {.op=SS_GPU_VK_SYNC_WAIT,.space=space_id,
                                                  .sync={.points=&finished,.count=1}};
    CHECK(ss_gpu_vk_wait(&final_wait, (service.last_now+200)*1000) == SS_GPU_VK_OK);
    CHECK(pair_count == 6 && frame_context[5] == targets[1] && !pending_count && !fail_line);
    CHECK(a733_gpu_render_completed(&renderer) == 6 && value(release_fragment,1));
    CHECK(call(shader_alias) == SS_GPU_VK_OK && umem_device_maps(&ledger, bo) == 1);
    CHECK(operation(SS_GPU_VK_SYNC_DROP, geometry_done) == SS_GPU_VK_OK);
    CHECK(operation(SS_GPU_VK_SYNC_DROP, release_fragment) == SS_GPU_VK_OK);
    CHECK(operation(SS_GPU_VK_SYNC_DROP, fragment_done) == SS_GPU_VK_OK);
    CHECK(operation(SS_GPU_VK_TARGET_DROP, targets[0]) == SS_GPU_VK_OK);
    CHECK(call(third) == SS_GPU_VK_REFUSED);
    CHECK(event(105, targets[0], 0)); /* consume a late renderer reset without handing it to compute */
    CHECK(!event(105, 1, 0)); /* context 1 still belongs to the compute queue */
    struct ss_gpu_vk_request last = render(targets[1], &producer);
    CHECK(call(last) == SS_GPU_VK_OK && a733_gpu_render_poll(&renderer) == 1);
    CHECK(pair_count == FRAME_COUNT && frame_context[6] == targets[1]);
    CHECK(a733_gpu_render_completed(&renderer) == FRAME_COUNT && !fail_line);
    CHECK(operation(SS_GPU_VK_TARGET_DROP, targets[1]) == SS_GPU_VK_OK);
    if ((rc = dispatch_exercise(maps[2]))) return rc;
    if ((rc = compute_batch_exercise())) return rc;
    for (unsigned i = 0; i < 2; ++i) CHECK(operation(SS_GPU_VK_LIST_DROP, local_lists[i]) == SS_GPU_VK_OK);
    CHECK(operation(SS_GPU_VK_LIST_DROP, t->lists[1]) == SS_GPU_VK_OK);
    CHECK(operation(SS_GPU_VK_SYNC_DROP, timeline) == SS_GPU_VK_OK);
    for (unsigned i = 0; i < 3; ++i) {
        CHECK(call(maps[i]) == SS_GPU_VK_OK);
        if (i == 1) CHECK(operation(SS_GPU_VK_PM_BO_DROP, private_id) == SS_GPU_VK_OK);
        else CHECK(!umem_device_maps(&ledger, bo+i) && umem_free(&ledger, bo+i) == UMEM_OK);
    }
    CHECK(operation(SS_GPU_VK_SPACE_DROP, 0) == SS_GPU_VK_OK && !a733_vk_objects_live());
    CHECK(operation(SS_GPU_VK_SPACE_DROP, 0) == SS_GPU_VK_REFUSED);
    CHECK(!renderer.syncs.blocks && !renderer.heap.objects && !snapshot_allocation.cell && !fail_line);
    CHECK(ledger.free_bytes + ledger.meta_bytes == initial);
    /* The two-command transfer and both compute batches (64 and 96) each count once. */
    CHECK(vk_submissions == FRAME_COUNT + DISPATCH_COUNT + 1 + OVERLAP_JOBS && vk_completions == vk_submissions && !vk_faults && !event_error);
    return recovery_exercise(initial);
}
