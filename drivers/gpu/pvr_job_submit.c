/* SPDX-License-Identifier: MIT */
#include "pvr_job_submit.h"
#include "pvr_internal.h"

/* The payload points into trusted storage until try_kick has returned.
 * Both the A733 host and firmware consume these words little-endian. */
_Static_assert(sizeof(struct pvr_job_ufo) == 8 && offsetof(struct pvr_job_ufo, value) == 4,
               "firmware sync word layout");
#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error PowerVR sync word storage requires a little-endian host
#endif

int pvr_job_sync_command(struct pvr_cccb_command *out, enum pvr_job_sync_op op,
                         const struct pvr_job_ufo *ufos, size_t count)
{
    if ((op != PVR_JOB_FENCE && op != PVR_JOB_UPDATE && op != PVR_JOB_FENCE_PR) ||
        count > 64 || !a733_ranges_disjoint_nonempty(out, sizeof(*out), ufos, count * sizeof(*ufos))) return 0;
    for (size_t i = 0; i < count; ++i)
        if (!pvr_fw_heap_valid(ufos[i].address, 4, 4)) return 0;
    *out = (struct pvr_cccb_command){PVR_CCB_MAGIC | op, (uint32_t)(count * sizeof(*ufos)), 0, 0, ufos};
    return 1;
}

/* Mesa pvr_drm_job_render.c:524-625 and pvr_drm_job_compute.c:194-215.
 * The waits precede the task. Queue completion is the last UPDATE word,
 * after any external signal, so it also retires the external reference. */
struct stage_commands {
    struct pvr_cccb_command commands[4];  /* optional wait, optional PR fence, task, update */
    struct pvr_job_ufo updates[2];        /* optional binary signal, queue timeline */
    unsigned count;
};
static int build(struct stage_commands *s, uint32_t task, const void *command, uint32_t bytes,
                 const struct pvr_job_stage *stage, const struct pvr_job_ufo *geom_done)
{
    if (!stage || !command || !stage->done.value ||
        (stage->signal.address == stage->done.address && stage->signal.value != stage->done.value) ||
        (!stage->wait.address && stage->wait.value) || (!stage->signal.address && stage->signal.value))
        return 0;
    if (stage->wait.address &&
        !pvr_job_sync_command(&s->commands[s->count++], PVR_JOB_FENCE, &stage->wait, 1)) return 0;
    if (geom_done &&
        !pvr_job_sync_command(&s->commands[s->count++], PVR_JOB_FENCE_PR, geom_done, 1)) return 0;
    s->commands[s->count++] = (struct pvr_cccb_command){
        PVR_CCB_MAGIC | PVR_CCCB_TASK | task, bytes, stage->id, stage->id, command
    };
    unsigned n = 0;
    if (stage->signal.address && stage->signal.address != stage->done.address) s->updates[n++] = stage->signal;
    s->updates[n++] = stage->done;
    return pvr_job_sync_command(&s->commands[s->count++], PVR_JOB_UPDATE, s->updates, n);
}

static int build_dispatch(struct stage_commands *s, enum pvr_job_kind kind, const void *command,
                          const struct pvr_job_stage *stage)
{
    const int compute = kind == PVR_JOB_COMPUTE;
    return (compute || kind == PVR_JOB_TRANSFER) &&
           build(s, compute ? 205 : 202, command, compute ? PVR_JOB_COMPUTE_BYTES : PVR_JOB_TRANSFER_BYTES,
                 stage, NULL);
}

enum pvr_cccb_result pvr_job_append_dispatch(struct pvr_cccb *ring, enum pvr_job_kind kind, const void *command,
                                              const struct pvr_job_stage *stage, uint64_t now, uint64_t deadline)
{
    struct stage_commands s = {0};
    if (!build_dispatch(&s, kind, command, stage)) return PVR_CCCB_INVALID;
    return pvr_cccb_try_append(ring, s.commands, s.count, now, deadline);
}

enum pvr_cccb_result pvr_job_kick_stream(
    struct pvr_cccb *ring, enum pvr_job_kind kind, uint32_t flags, const void *stream, size_t stream_bytes,
    const struct pvr_job_stage *stage, uint64_t now, uint64_t deadline)
{
    if (kind != PVR_JOB_COMPUTE && kind != PVR_JOB_TRANSFER) return PVR_CCCB_INVALID;
    unsigned char command[PVR_JOB_TRANSFER_BYTES];
    _Static_assert(PVR_JOB_COMPUTE_BYTES <= PVR_JOB_TRANSFER_BYTES, "DM command workspace");
    struct stage_commands s = {0};
    if (!pvr_job_stream_decode(kind, flags, stream, stream_bytes, command, sizeof(command)) ||
        !build_dispatch(&s, kind, command, stage)) return PVR_CCCB_INVALID;
    return pvr_cccb_try_kick(ring, s.commands, s.count, NULL, 0, now, deadline);
}

enum pvr_cccb_result pvr_job_kick_render_pair(
    struct pvr_cccb *geometry_ring, struct pvr_cccb *fragment_ring,
    unsigned char *geometry, unsigned char *partial, uint32_t hwrt,
    const struct pvr_job_stage *geometry_stage, const struct pvr_job_stage *partial_stage,
    uint64_t now, uint64_t deadline)
{
    struct stage_commands g = {0}, f = {0};
    if (!pvr_fw_heap_valid(hwrt, 384, 64) ||
        !build(&g, 201, geometry, PVR_JOB_GEOMETRY_BYTES, geometry_stage, NULL) ||
        !build(&f, 204, partial, PVR_JOB_FRAGMENT_BYTES, partial_stage, &geometry_stage->done))
        return PVR_CCCB_INVALID;
    /* pvr_job.c:153-202 and pvr_queue.c:686-695. The paired geometry
     * command names the previous point, the partial-render wait the new one. */
    pvr_put32(geometry + 4, hwrt);
    pvr_put32(geometry + 84, geometry_stage->done.address);
    pvr_put32(geometry + 88, geometry_stage->done.value - 1);
    pvr_put32(partial + 4, hwrt);
    const uint32_t cleanup = hwrt + 320;
    return pvr_cccb_try_kick_pair(geometry_ring, fragment_ring, g.commands, g.count,
                                  f.commands, f.count, &cleanup, 1, now, deadline);
}

enum pvr_cccb_result pvr_job_kick_fragment(
    struct pvr_cccb *ring, unsigned char *fragment, uint32_t hwrt,
    const struct pvr_job_stage *stage, uint64_t now, uint64_t deadline)
{
    struct stage_commands s = {0};
    if (!pvr_fw_heap_valid(hwrt, 384, 64) ||
        !build(&s, 203, fragment, PVR_JOB_FRAGMENT_BYTES, stage, NULL)) return PVR_CCCB_INVALID;
    pvr_put32(fragment + 4, hwrt);
    const uint32_t cleanup = hwrt + 320;
    return pvr_cccb_try_kick(ring, s.commands, s.count, &cleanup, 1, now, deadline);
}
