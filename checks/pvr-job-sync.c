/* Run the service-side sync lifecycle on the native ledger and firmware
 * heap. The test worker consumes FENCE/UPDATE pairs through MIPS PTEs. */
#include "pvr_vk_sync.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RAM_BASE UINT64_C(0x50000000)
static _Alignas(4096) unsigned char ram[8 * UMEM_CHUNK];
static _Alignas(4096) uint32_t table[PVR_MIPS_TABLE_BYTES / 4];
static unsigned notifications, wakes, fail_kick, barrier_stage;

static void *address(void *ctx, uint64_t physical)
{
    (void)ctx;
    assert(physical - RAM_BASE < sizeof(ram));
    return ram + (physical - RAM_BASE);
}
static int maintain(void *ctx, enum umem_op op, uint64_t pa, uint64_t bytes)
{
    if (op == UMEM_OP_ZERO) memset(address(ctx, pa), 0, bytes);
    return 0;
}
static int convert(void *ctx, uint64_t chunk, unsigned policy)
{ (void)ctx; (void)chunk; (void)policy; return 0; }
static void notify(void *ctx) { (void)ctx; ++notifications; }
static int barrier(void *ctx, enum pvr_ccb_barrier op)
{
    (void)ctx;
    if (op == PVR_CCB_RELEASE) { assert(!barrier_stage); barrier_stage = 1; }
    else { assert(op == PVR_CCB_DEVICE_COMPLETE && barrier_stage == 2); barrier_stage = 0; }
    return 1;
}
static int kick(void *ctx, uint32_t reg, uint32_t value)
{
    (void)ctx;
    assert(barrier_stage == 1 && reg == 0xb00 && !value);
    barrier_stage = 2;
    ++wakes;
    return !fail_kick;
}
static uint32_t *fw_word(struct pvr_job_ufo u)
{
    uint32_t pte = table[(u.address - 0xc0000000u) / 4096u];
    assert((pte & 7) == 7 && u.value == 1);
    return address(NULL, ((uint64_t)(pte & ~63u) << 6) + (u.address % 4096u));
}
static void flush(struct pvr_fw_heap *h)
{ assert(pvr_fw_heap_publish(h) && pvr_fw_heap_flushed(h)); }

static int call(struct pvr_vk_sync_store *store, enum ss_gpu_vk_op op, uint64_t id,
                struct ss_gpu_vk_sync args, struct ss_gpu_vk_reply *reply)
{
    const struct ss_gpu_vk_request req = {.op = op, .id = id, .sync = args};
    return pvr_vk_sync_dispatch(store, &req, reply);
}

static void vk_sync_objects(struct pvr_job_sync_set *s)
{
    struct pvr_vk_sync_store a = {.set = s}, b = {.set = s};
    struct ss_gpu_vk_reply reply = {0};
    const struct ss_gpu_vk_sync none = {0};
    const uint64_t value = UINT64_C(1) << 45;
    assert(call(&a, SS_GPU_VK_SYNC_CREATE, 0, (struct ss_gpu_vk_sync){.timeline=1}, &reply) == SS_GPU_VK_OK);
    uint64_t timeline = reply.id;
    assert(call(&a, SS_GPU_VK_SYNC_CREATE, 0, none, &reply) == SS_GPU_VK_OK);
    uint64_t bin = reply.id;
    assert(call(&b, SS_GPU_VK_SYNC_CREATE, 0, none, &reply) == SS_GPU_VK_OK);
    uint64_t other = reply.id;
    assert(call(&a, SS_GPU_VK_SYNC_DROP, other, none, &reply) == SS_GPU_VK_REFUSED);
    struct ss_gpu_vk_point points[] = {{timeline, value}, {bin, 0}};
    struct ss_gpu_vk_sync args = {.points = points, .count = 2, .wait_any = 1};
    assert(call(&a, SS_GPU_VK_SYNC_WAIT, 0, args, &reply) == SS_GPU_VK_PENDING);
    assert(call(&a, SS_GPU_VK_SYNC_JOIN, bin, (struct ss_gpu_vk_sync){.points=points,.count=1}, &reply) == SS_GPU_VK_OK);
    assert(call(&a, SS_GPU_VK_SYNC_SIGNAL, timeline, (struct ss_gpu_vk_sync){.value=value+5}, &reply) == SS_GPU_VK_OK);
    assert(call(&a, SS_GPU_VK_SYNC_VALUE, timeline, none, &reply) == SS_GPU_VK_OK && reply.value == value+5);
    assert(call(&a, SS_GPU_VK_SYNC_WAIT, 0, args, &reply) == SS_GPU_VK_OK);
    args.wait_any = 0;
    assert(call(&a, SS_GPU_VK_SYNC_WAIT, 0, args, &reply) == SS_GPU_VK_OK);
    assert(call(&a, SS_GPU_VK_SYNC_RESET, timeline, none, &reply) == SS_GPU_VK_REFUSED);
    assert(call(&a, SS_GPU_VK_SYNC_RESET, bin, none, &reply) == SS_GPU_VK_OK);
    assert(call(&a, SS_GPU_VK_SYNC_WAIT, 0, args, &reply) == SS_GPU_VK_PENDING);
    args.wait_any = 1;
    assert(call(&a, SS_GPU_VK_SYNC_WAIT, 0, args, &reply) == SS_GPU_VK_OK);
    points[1].id = other; /* Every ID must belong to this space, even for ANY. */
    assert(call(&a, SS_GPU_VK_SYNC_WAIT, 0, args, &reply) == SS_GPU_VK_REFUSED);
    assert(call(&a, SS_GPU_VK_SYNC_DROP, timeline, none, &reply) == SS_GPU_VK_OK);
    assert(call(&a, SS_GPU_VK_SYNC_CREATE, 0, none, &reply) == SS_GPU_VK_OK);
    uint64_t replacement = reply.id;
    assert(replacement != timeline && !pvr_vk_sync_lookup(&a, timeline));

    enum { MANY = 600 };
    uint64_t ids[MANY];
    struct ss_gpu_vk_point joins[MANY];
    for (unsigned i = 0; i < MANY; ++i) {
        assert(call(&a, SS_GPU_VK_SYNC_CREATE, 0, (struct ss_gpu_vk_sync){.timeline=1,.value=i}, &reply) == SS_GPU_VK_OK);
        ids[i] = reply.id;
        joins[i] = (struct ss_gpu_vk_point){ids[i], i};
    }
    assert(call(&a, SS_GPU_VK_SYNC_JOIN, replacement,
                (struct ss_gpu_vk_sync){.points=joins,.count=MANY}, &reply) == SS_GPU_VK_OK);
    assert(call(&a, SS_GPU_VK_SYNC_MOVE, bin, (struct ss_gpu_vk_sync){.source=replacement}, &reply) == SS_GPU_VK_OK);
    assert(pvr_vk_sync_binary_status(&a, bin) == SS_GPU_VK_OK);
    assert(pvr_vk_sync_binary_status(&a, replacement) == SS_GPU_VK_PENDING);
    assert(call(&a, SS_GPU_VK_SYNC_DROP, replacement, none, &reply) == SS_GPU_VK_OK);
    for (unsigned i = 0; i < MANY; ++i)
        assert(call(&a, SS_GPU_VK_SYNC_DROP, ids[i], none, &reply) == SS_GPU_VK_OK);
    flush(s->heap);
    assert(pvr_job_sync_collect(s));

    /* Drop the last public handle with a kick still staged. Its generation
     * can then be accepted or retired without a use-after-free. */
    struct pvr_job_sync_refs bound = {0};
    struct pvr_job_stage stage = {0};
    assert(pvr_vk_sync_bind(&a, 0, bin, &stage, &bound) == SS_GPU_VK_OK);
    struct pvr_job_sync_refs fragment = {0};
    struct pvr_job_stage frag = {0};
    assert(pvr_vk_sync_bind_after(&a, bin, bin, &bound, &frag, &fragment) == SS_GPU_VK_REFUSED);
    assert(pvr_vk_sync_bind_after(&a, bin, 0, &bound, &frag, &fragment) == SS_GPU_VK_OK);
    assert(frag.wait.address && frag.wait.address == stage.signal.address && !*fw_word(frag.wait));
    assert(call(&a, SS_GPU_VK_SYNC_DROP, bin, none, &reply) == SS_GPU_VK_OK);
    assert(!pvr_vk_sync_lookup(&a, bin) && !pvr_vk_sync_store_empty(&a));
    assert(!pvr_vk_sync_store_finish_stopped(&a));
    pvr_job_sync_accepted(&bound);
    assert(pvr_vk_sync_store_empty(&a));
    *fw_word(stage.signal) = 1;
    pvr_job_sync_retire(&bound);
    assert(*fw_word(frag.wait) == 1);
    pvr_job_sync_retire(&fragment);
    assert(pvr_vk_sync_bind(&b, 0, other, &stage, &bound) == SS_GPU_VK_OK);
    assert(call(&b, SS_GPU_VK_SYNC_DROP, other, none, &reply) == SS_GPU_VK_OK);
    pvr_job_sync_retire(&bound); /* proved pre-publication refusal */
    assert(pvr_vk_sync_store_empty(&b));
    assert(pvr_job_sync_collect(s));
    flush(s->heap);
    assert(pvr_job_sync_collect(s) && !s->blocks);
}

int main(void)
{
    struct umem u;
    const struct umem_hooks hooks = {.maintain = maintain, .convert_chunk = convert, .phys_to_virt = address};
    const struct umem_range range = {RAM_BASE, sizeof(ram)};
    uint8_t policy[sizeof(ram) / UMEM_CHUNK] = {0};
    void *cells = calloc(256, umem_cell_bytes());
    assert(cells && !umem_init(&u, &hooks, cells, 256, policy, RAM_BASE, sizeof(policy), &range, 1));
    const uint64_t pages[] = {0x40000000, 0x40001000, 0x40002000, 0x40003000};
    const struct pvr_mips_buffer mips = {{table, sizeof(table)}, pages, 4};
    struct pvr_fw_heap h = {0};
    assert(pvr_fw_heap_init(&h, &u, &mips));
    struct pvr_ccb queue = {.phase = PVR_CCB_ACTIVE, .ops = {.kick = kick, .barrier = barrier}};
    struct pvr_job_sync_set s = {.heap = &h, .queue = &queue, .notify = notify};
    vk_sync_objects(&s);
    struct pvr_job_sync a = {0}, b = {0}, t = {0}, joined = {0};
    const uint64_t high = UINT64_C(1) << 32;
    assert(pvr_job_sync_create(&s, &a, PVR_SYNC_BINARY, 0));
    assert(pvr_job_sync_create(&s, &b, PVR_SYNC_BINARY, 0));
    assert(pvr_job_sync_create(&s, &joined, PVR_SYNC_BINARY, 0));
    assert(pvr_job_sync_create(&s, &t, PVR_SYNC_TIMELINE, high - 7));

    /* The same binary holds multiple waits. The word stays live even when
     * its handle is moved or reset while a submitted job uses it. */
    struct pvr_job_sync_refs wr = {0}, sr = {0};
    struct pvr_job_stage consumer = {0}, producer = {0};
    assert(!pvr_job_sync_bind(&s, a, NULL, &consumer, &wr));
    flush(&h);
    assert(pvr_job_sync_bind(&s, a, NULL, &consumer, &wr));
    pvr_job_sync_accepted(&wr);
    assert(pvr_job_sync_move(&b, &a));
    assert(!pvr_job_sync_value(a) && !pvr_job_sync_value(b));
    assert(pvr_job_sync_bind(&s, (struct pvr_job_sync){0}, &b, &producer, &sr));
    assert(producer.signal.address == consumer.wait.address && !*fw_word(producer.signal));
    pvr_job_sync_accepted(&sr);

    /* A pending GPU signal joins pre-submitted timeline and binary waits.
     * The firmware counter is exactly 1 even across the 32-bit boundary. */
    struct pvr_job_sync_point gpu_done = {b, 0}, wait_high = {t, high}, both[] = {{a, 0}, {t, high + 1}};
    assert(pvr_job_sync_join(&s, &gpu_done, 1, &t, high + 16));
    assert(pvr_job_sync_join(&s, both, 2, &joined, 0));
    struct pvr_job_sync_refs stalled = {0};
    struct pvr_job_stage wait_join = {0};
    assert(pvr_job_sync_bind(&s, joined, NULL, &wait_join, &stalled));
    pvr_job_sync_accepted(&stalled);
    assert(!pvr_job_sync_reached(wait_high));
    assert(pvr_job_sync_signal(&s, &a, 0));
    assert(!pvr_job_sync_value(joined) && !wakes);
    assert(pvr_job_sync_reset(&b));
    assert(!pvr_job_sync_value(b) && !*fw_word(consumer.wait));
    *fw_word(producer.signal) = producer.signal.value;
    assert(pvr_job_sync_progress(&s) && pvr_job_sync_value(t) == high - 7);
    assert(pvr_job_sync_completed(&sr));
    assert(pvr_job_sync_progress(&s));
    assert(pvr_job_sync_value(t) == high + 16 && pvr_job_sync_reached(wait_high));
    assert(pvr_job_sync_value(joined) == 1 && *fw_word(wait_join.wait) == 1 && wakes == 1);
    assert(!pvr_job_sync_value(b));
    pvr_job_sync_retire(&sr); pvr_job_sync_retire(&wr); pvr_job_sync_retire(&stalled);

    /* Replacement signals stage independently. A refused second submission
     * leaves the old handle signalled. Accepting installs the new word. */
    assert(pvr_job_sync_bind(&s, joined, &joined, &producer, &sr));
    assert(!producer.wait.address && !*fw_word(producer.signal));
    pvr_job_sync_retire(&sr);
    assert(pvr_job_sync_value(joined) == 1);
    assert(pvr_job_sync_bind(&s, joined, &joined, &producer, &sr));
    pvr_job_sync_accepted(&sr);
    assert(!pvr_job_sync_value(joined));
    *fw_word(producer.signal) = producer.signal.value;
    assert(!pvr_job_sync_value(joined) && pvr_job_sync_completed(&sr));
    assert(pvr_job_sync_value(joined) == 1);
    pvr_job_sync_retire(&sr);

    /* Many independent handles and one many-input join outgrow a page of
     * metadata. Failure to release any captured reference prevents unmap. */
    enum { MANY = 400 };
    struct pvr_job_sync many[MANY] = {0};
    struct pvr_job_sync_point inputs[MANY];
    for (unsigned i = 0; i < MANY; ++i) {
        assert(pvr_job_sync_create(&s, &many[i], PVR_SYNC_TIMELINE, i));
        inputs[i] = (struct pvr_job_sync_point){many[i], i + 1};
    }
    assert(pvr_job_sync_join(&s, inputs, MANY, &t, UINT64_MAX));
    for (unsigned i = 0; i < MANY; ++i) {
        assert(pvr_job_sync_value(t) == high + 16);
        assert(pvr_job_sync_signal(&s, &many[i], high + i));
        pvr_job_sync_drop(&many[i]);
    }
    assert(pvr_job_sync_value(t) == UINT64_MAX);
    assert(!pvr_job_sync_signal(&s, &t, high));
    flush(&h);

    /* Retain pending joins, payloads and backing when the firmware wake
     * fails. Only proven STOP plus heap reset permits unconditional teardown. */
    pvr_job_sync_drop(&joined); pvr_job_sync_drop(&t);
    assert(pvr_job_sync_collect(&s));
    flush(&h);
    assert(pvr_job_sync_collect(&s));
    assert(s.blocks && h.objects && !h.objects->next);
    assert(pvr_job_sync_bind(&s, b, NULL, &consumer, &wr));
    pvr_job_sync_accepted(&wr);
    fail_kick = 1;
    assert(!pvr_job_sync_signal(&s, &b, 0));
    assert(s.failed && !pvr_job_sync_collect(&s) && h.objects && h.objects->buffer.cell);
    assert(!pvr_job_sync_bind(&s, b, NULL, &consumer, &sr));
    assert(!pvr_job_sync_finish_stopped(&s));
    assert(pvr_fw_heap_reset_stopped(&h));
    assert(pvr_job_sync_finish_stopped(&s) && !s.failed);
    assert(!s.blocks && !s.joins && !h.objects && !umem_check(&u));
    assert(notifications > MANY);
    free(cells);
    puts("PASS binary payload lifetime, 64-bit wait-before-signal joins, CPU wake and fault retention");
}
