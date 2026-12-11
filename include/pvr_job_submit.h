/* SPDX-License-Identifier: MIT */
#ifndef SUNSTONE_PVR_JOB_SUBMIT_H
#define SUNSTONE_PVR_JOB_SUBMIT_H

#include "pvr_cccb.h"
#include "pvr_job_stream.h"

/* A service-resolved sync word in firmware memory (rogue_fwif_ufo). Firmware
 * reads these packed pairs in little-endian order on A733. The service owns
 * the mapping and retains it through completion of the waiting/signalling
 * jobs. An application handle must be resolved before calling this interface. */
struct pvr_job_ufo { uint32_t address, value; };
enum pvr_job_sync_op { PVR_JOB_FENCE = 212, PVR_JOB_UPDATE = 213, PVR_JOB_FENCE_PR = 215 };
/* One firmware command, borrowing 1..64 words (pvr_rogue_fwif_shared.h:26).
 * Refusal leaves out unchanged. */
int pvr_job_sync_command(struct pvr_cccb_command *out, enum pvr_job_sync_op op,
                         const struct pvr_job_ufo *ufos, size_t count);

/* Mesa supplies at most one binary wait and signal per DM job. Missing
 * points are {0,0}. The owner retains each binary payload generation at its
 * signalled value until its last wait retires. A reset of a still-referenced
 * binary syncobj therefore needs a fresh word. done names the kernel queue's
 * next nonzero completion sequence and is required even without a Mesa signal.
 * Before it wraps, drain the queue and start a new timeline at zero.
 * Vulkan 64-bit points are resolved by the null-job submit, before reaching
 * this binary DM interface (Mesa pvr_arch_queue.c, pvr_drm_job_null.c). */
struct pvr_job_stage {
    uint32_t id;
    struct pvr_job_ufo wait, signal, done;
};

/* Privileged, single-owner, immediate submissions to admitted contexts.
 * All inputs are stable service storage disjoint from rings and each other.
 * Render buffers hold decoded 112/480-byte commands. These calls fill their
 * per-kick HWRT and geometry fence fields. Select the same HWRT data for the
 * pair and its optional tail, advancing Mesa's data index after the frame.
 * AGAIN leaves BOTH published cursors unchanged. After an accepted pair,
 * retry only the tail on its own ring. An uncertain kick retains the jobs
 * and their resources through service recovery. */
enum pvr_cccb_result pvr_job_kick_render_pair(
    struct pvr_cccb *geometry_ring, struct pvr_cccb *fragment_ring,
    unsigned char *geometry, unsigned char *partial, uint32_t hwrt,
    const struct pvr_job_stage *geometry_stage, const struct pvr_job_stage *partial_stage,
    uint64_t now, uint64_t deadline);
enum pvr_cccb_result pvr_job_kick_fragment(
    struct pvr_cccb *ring, unsigned char *fragment, uint32_t hwrt,
    const struct pvr_job_stage *stage, uint64_t now, uint64_t deadline);
/* Compute or transfer: append one already decoded firmware task and its
 * synchronization commands to the unpublished batch. Publish or discard
 * using the CCCB batch operations under the same ownership. */
enum pvr_cccb_result pvr_job_append_dispatch(
    struct pvr_cccb *ring, enum pvr_job_kind kind, const void *command,
    const struct pvr_job_stage *stage, uint64_t now, uint64_t deadline);
/* Compute or transfer: the same stream and flags as the Mesa winsys submits.
 * Decode into the firmware record before touching a ring. */
enum pvr_cccb_result pvr_job_kick_stream(
    struct pvr_cccb *ring, enum pvr_job_kind kind, uint32_t flags,
    const void *stream, size_t stream_bytes, const struct pvr_job_stage *stage,
    uint64_t now, uint64_t deadline);
#endif
