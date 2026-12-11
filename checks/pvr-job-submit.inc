/* Submission bytes in the real CCCB and KCCB, checked against the pinned
 * drm/imagination ABI. setup() supplies the memory-backed kernel queue. */
#include "pvr_job_submit.h"
#include "pvr_rogue_fwif_client.h"

struct job_ring {
    struct pvr_cccb client;
    struct rogue_fwif_cccb_ctl ctrl;
    unsigned char data[2048];
};
static int job_write(void *ctx, enum pvr_cccb_region r, uint32_t off, const void *data, size_t n)
{
    struct job_ring *ring = ctx;
    if (r == PVR_CCCB_CONTROL) {
        assert(!off && n == sizeof(ring->ctrl));
        memcpy(&ring->ctrl, data, n);
    } else {
        assert(off + n <= sizeof(ring->data));
        memcpy(ring->data + off, data, n);
    }
    return 1;
}
static int job_read(void *ctx, enum pvr_cccb_region r, uint32_t off, void *data, size_t n)
{
    struct job_ring *ring = ctx;
    assert(r == PVR_CCCB_CONTROL && off + n <= sizeof(ring->ctrl));
    memcpy(data, (const unsigned char *)&ring->ctrl + off, n);
    return 1;
}
static int job_barrier(void *ctx, enum pvr_ccb_barrier b) { (void)ctx; (void)b; return 1; }
static int job_clock(void *ctx, uint64_t *out) { (void)ctx; *out = now; return 1; }
static void init_job_ring(struct job_ring *s, uint32_t fw)
{
    const struct pvr_cccb_ops ops = {job_clock, job_read, job_write, job_barrier};
    assert(pvr_cccb_init(&s->client, &ops, s, &queue, sizeof(s->data), fw, 10000));
    assert(pvr_cccb_poll(&s->client) == PVR_CCCB_OK);
}
static struct rogue_fwif_kccb_cmd job_kick;
static int job_doorbell(void *ctx, uint32_t off, uint32_t value)
{
    assert(ctx == &queue && off == 0xb00 && !value);
    const uint32_t slot = (queue.host_write - 1u) & (PVR_CCB_HOST_SLOTS - 1u);
    memcpy(&job_kick, qmem[PVR_CCB_HOST_COMMANDS] + slot * sizeof(job_kick), sizeof(job_kick));
    ++kicks;
    return 1;
}
static const unsigned char *expect_command(const struct job_ring *r, size_t *at, uint32_t type,
                                          size_t bytes, uint32_t id)
{
    struct rogue_fwif_ccb_cmd_header header;
    assert(*at + sizeof(header) + bytes <= r->client.write);
    memcpy(&header, r->data + *at, sizeof(header));
    assert(header.cmd_type == type && header.cmd_size == bytes);
    assert(header.int_job_ref == id && header.ext_job_ref == id);
    const unsigned char *data = r->data + *at + sizeof(header);
    *at += sizeof(header) + bytes;
    return data;
}
static void expect_syncs(const struct job_ring *r, size_t *at, uint32_t type,
                         struct pvr_job_ufo first, const struct pvr_job_ufo *second)
{
    struct rogue_fwif_ufo words[2] = {{first.address, first.value}};
    size_t n = 1;
    if (second) words[n++] = (struct rogue_fwif_ufo){second->address, second->value};
    const size_t bytes = n * sizeof(*words);
    assert(!memcmp(expect_command(r, at, type, bytes, 0), words, bytes));
}

static void job_submit_cases(void)
{
    setup();
    queue.ops.kick = job_doorbell;
    struct job_ring g = {0}, f = {0};
    init_job_ring(&g, 0xc0400000);
    init_job_ring(&f, 0xc0400098);
    struct pvr_job_stage gs = {.id=19, .wait={0xc0402000,2}, .signal={0xc0402004,1}, .done={0xc0402010,9}};
    const struct pvr_job_stage ps = {.id=20, .done={0xc0402014,17}};
    const struct pvr_job_stage fs = {.id=21, .wait={0xc0402008,1}, .signal={0xc040200c,1}, .done={0xc0402014,18}};
    unsigned char gc[sizeof(struct rogue_fwif_cmd_geom)] = {0}, pc[sizeof(struct rogue_fwif_cmd_frag)] = {0};
    unsigned char fc[sizeof(struct rogue_fwif_cmd_frag)] = {0};
    const uint32_t hwrt = 0xc0410080;
    struct job_ring other = {0};
    init_job_ring(&other, 0xc0430098);
    assert(pvr_job_kick_render_pair(&g.client, &other.client, gc, pc, hwrt, &gs, &ps, now, 10000) == PVR_CCCB_INVALID);
    assert(!g.client.write && !other.client.write && !kicks);
    /* A full KCCB withholds the combined kick and both published cursors. */
    queue.host_write = PVR_CCB_HOST_SLOTS - 1;
    put(qmem[PVR_CCB_HOST_CONTROL], queue.host_write);
    assert(pvr_job_kick_render_pair(&g.client, &f.client, gc, pc, hwrt, &gs, &ps, now, 10000) == PVR_CCCB_AGAIN);
    assert(!g.client.write && !f.client.write && !kicks);
    put(qmem[PVR_CCB_HOST_CONTROL] + 128, 1);
    assert(pvr_job_kick_render_pair(&g.client, &f.client, gc, pc, hwrt, &gs, &ps, now, 10000) == PVR_CCCB_OK);
    assert(kicks == 1 && job_kick.cmd_type == ROGUE_FWIF_KCCB_CMD_COMBINED_GEOM_FRAG_KICK);
    const struct rogue_fwif_kccb_cmd_combined_geom_frag_kick_data *pair = &job_kick.cmd_data.combined_geom_frag_cmd_kick_data;
    const uint32_t cleanup = hwrt + offsetof(struct rogue_fwif_hwrtdata, cleanup_state);
    assert(pair->geom_cmd_kick_data.cleanup_ctl_fw_addr[0] == cleanup &&
           pair->geom_cmd_kick_data.num_cleanup_ctl == 1 && !pair->frag_cmd_kick_data.num_cleanup_ctl);
    size_t ga = 0, fa = 0;
    expect_syncs(&g, &ga, ROGUE_FWIF_CCB_CMD_TYPE_FENCE, gs.wait, NULL);
    struct rogue_fwif_cmd_geom geom;
    memcpy(&geom, expect_command(&g, &ga, ROGUE_FWIF_CCB_CMD_TYPE_GEOM, sizeof(geom), gs.id), sizeof(geom));
    assert(geom.cmd_shared.hwrt_data_fw_addr == hwrt);
    assert(geom.partial_render_geom_frag_fence.addr == gs.done.address &&
           geom.partial_render_geom_frag_fence.value == gs.done.value - 1u);
    expect_syncs(&g, &ga, ROGUE_FWIF_CCB_CMD_TYPE_UPDATE, gs.signal, &gs.done);
    expect_syncs(&f, &fa, ROGUE_FWIF_CCB_CMD_TYPE_FENCE_PR, gs.done, NULL);
    struct rogue_fwif_cmd_frag frag;
    memcpy(&frag, expect_command(&f, &fa, ROGUE_FWIF_CCB_CMD_TYPE_FRAG_PR, sizeof(frag), ps.id), sizeof(frag));
    assert(frag.cmd_shared.hwrt_data_fw_addr == hwrt);
    expect_syncs(&f, &fa, ROGUE_FWIF_CCB_CMD_TYPE_UPDATE, ps.done, NULL);
    assert(ga == g.client.write && fa == f.client.write);
    /* The KCCB filled at the pair. Retry the tail alone. */
    assert(pvr_job_kick_fragment(&f.client, fc, hwrt, &fs, now, 10000) == PVR_CCCB_AGAIN);
    assert(kicks == 1 && fa == f.client.write);
    put(qmem[PVR_CCB_HOST_CONTROL] + 128, 2);
    assert(pvr_job_kick_fragment(&f.client, fc, hwrt, &fs, now, 10000) == PVR_CCCB_OK);
    assert(kicks == 2 && job_kick.cmd_type == ROGUE_FWIF_KCCB_CMD_KICK &&
           job_kick.cmd_data.cmd_kick_data.cleanup_ctl_fw_addr[0] == cleanup);
    expect_syncs(&f, &fa, ROGUE_FWIF_CCB_CMD_TYPE_FENCE, fs.wait, NULL);
    memcpy(&frag, expect_command(&f, &fa, ROGUE_FWIF_CCB_CMD_TYPE_FRAG, sizeof(frag), fs.id), sizeof(frag));
    assert(frag.cmd_shared.hwrt_data_fw_addr == hwrt);
    expect_syncs(&f, &fa, ROGUE_FWIF_CCB_CMD_TYPE_UPDATE, fs.signal, &fs.done);
    assert(fa == f.client.write && ga == g.client.write);

    struct job_ring dm = {0};
    init_job_ring(&dm, 0xc0420000);
    size_t pos = 0;
    for (unsigned i = 0; i < 2; ++i) {
        const enum pvr_job_kind kind = i ? PVR_JOB_TRANSFER : PVR_JOB_COMPUTE;
        const uint32_t op = i ? ROGUE_FWIF_CCB_CMD_TYPE_TQ_3D : ROGUE_FWIF_CCB_CMD_TYPE_CDM;
        const size_t bytes = i ? sizeof(struct rogue_fwif_cmd_transfer) : sizeof(struct rogue_fwif_cmd_compute);
        unsigned char stream[176] = {0};
        const size_t length = i ? 176 : 44;
        put(stream, length);
        put(qmem[PVR_CCB_HOST_CONTROL] + 128, queue.host_write);
        assert(pvr_job_kick_stream(&dm.client, kind, 0, stream, length - 1, &gs, now, 10000) == PVR_CCCB_INVALID);
        assert(pvr_job_kick_stream(&dm.client, kind, 0, stream, length, &gs, now, 10000) == PVR_CCCB_OK);
        expect_syncs(&dm, &pos, ROGUE_FWIF_CCB_CMD_TYPE_FENCE, gs.wait, NULL);
        expect_command(&dm, &pos, op, bytes, gs.id);
        expect_syncs(&dm, &pos, ROGUE_FWIF_CCB_CMD_TYPE_UPDATE, gs.signal, &gs.done);
        assert(pos == dm.client.write);
    }
    struct pvr_job_ufo points[ROGUE_FWIF_CCB_CMD_MAX_UFOS + 1];
    for (unsigned i = 0; i < sizeof(points) / sizeof(*points); ++i)
        points[i] = (struct pvr_job_ufo){0xc0402000 + i * 4, i};
    struct pvr_cccb_command descriptor;
    assert(pvr_job_sync_command(&descriptor, PVR_JOB_FENCE, points, ROGUE_FWIF_CCB_CMD_MAX_UFOS));
    assert(descriptor.bytes == ROGUE_FWIF_CCB_CMD_MAX_UFOS * sizeof(struct rogue_fwif_ufo));
    assert(!pvr_job_sync_command(&descriptor, PVR_JOB_FENCE, points, ROGUE_FWIF_CCB_CMD_MAX_UFOS + 1));
    gs.wait.address |= ROGUE_FWIF_UFO_ADDR_IS_SYNC_CHECKPOINT;
    assert(pvr_job_kick_render_pair(&g.client, &f.client, gc, pc, hwrt, &gs, &ps, now, 10000) == PVR_CCCB_INVALID);
    assert(kicks == 4 && g.client.write == ga && f.client.write == fa);
}

static void compute_kick_wrap(void)
{
    setup();
    queue.ops.kick = job_doorbell;
    struct job_ring dm = {0};
    init_job_ring(&dm, 0xc0420000);
    const unsigned char decoded[PVR_JOB_COMPUTE_BYTES] = {0};
    const struct pvr_job_ufo wait = {0xc0402000, 1}, signal = {0xc0402004, 1};
    enum { TASKS = 8 };
    struct pvr_job_stage stages[TASKS];
    for (unsigned i = 0; i < TASKS; ++i)
        stages[i] = (struct pvr_job_stage){.id=i+1, .done={0xc0402010, i+1}};
    stages[0].wait = wait;
    stages[TASKS-1].signal = signal;

    /* A full KCCB with its write cursor at the last slot. Each CCCB task
     * is staged, but no cursor can announce the batch while it is full. */
    queue.host_write = PVR_CCB_HOST_SLOTS - 1;
    put(qmem[PVR_CCB_HOST_CONTROL], queue.host_write);
    for (unsigned i = 0; i < TASKS; ++i)
        assert(pvr_job_append_dispatch(&dm.client, PVR_JOB_COMPUTE, decoded, &stages[i], now, 10000) == PVR_CCCB_OK);
    assert(pvr_cccb_try_publish(&dm.client, now, 10000) == PVR_CCCB_AGAIN);
    assert(dm.client.phase == PVR_CCCB_IDLE && !dm.client.write && !kicks);
    assert(get(qmem[PVR_CCB_HOST_CONTROL]) == PVR_CCB_HOST_SLOTS - 1);

    /* Firmware releases one KCCB entry. Publish only the original batch,
     * through the last KCCB slot and a write cursor wrapping to zero. */
    put(qmem[PVR_CCB_HOST_CONTROL] + 128, 1);
    for (unsigned i = 0; i < TASKS; ++i)
        assert(pvr_job_append_dispatch(&dm.client, PVR_JOB_COMPUTE, decoded, &stages[i], now, 10000) == PVR_CCCB_OK);
    assert(pvr_cccb_try_publish(&dm.client, now, 10000) == PVR_CCCB_OK);
    assert(kicks == 1 && !queue.host_write && !get(qmem[PVR_CCB_HOST_CONTROL]));
    assert(job_kick.cmd_type == ROGUE_FWIF_KCCB_CMD_KICK);
    assert(job_kick.cmd_data.cmd_kick_data.client_woff_update == dm.client.write);
    size_t pos = 0;
    expect_syncs(&dm, &pos, ROGUE_FWIF_CCB_CMD_TYPE_FENCE, wait, NULL);
    for (unsigned i = 0; i < TASKS; ++i) {
        expect_command(&dm, &pos, ROGUE_FWIF_CCB_CMD_TYPE_CDM, sizeof(decoded), stages[i].id);
        if (i+1 == TASKS)
            expect_syncs(&dm, &pos, ROGUE_FWIF_CCB_CMD_TYPE_UPDATE, signal, &stages[i].done);
        else
            expect_syncs(&dm, &pos, ROGUE_FWIF_CCB_CMD_TYPE_UPDATE, stages[i].done, NULL);
    }
    assert(pos == dm.client.write);
}
