/* SPDX-License-Identifier: MIT */
#ifndef SUNSTONE_PVR_JOB_STREAM_H
#define SUNSTONE_PVR_JOB_STREAM_H

#include <stddef.h>
#include <stdint.h>

/* drm_pvr_job.type and the partial-render bit of fragment job flags. */
enum pvr_job_kind { PVR_JOB_GEOMETRY, PVR_JOB_FRAGMENT, PVR_JOB_COMPUTE, PVR_JOB_TRANSFER };
enum {
    PVR_JOB_PARTIAL_RENDER = 1u << 6,
    PVR_JOB_GEOMETRY_BYTES = 112,
    PVR_JOB_FRAGMENT_BYTES = 480,
    PVR_JOB_COMPUTE_BYTES = 96,
    PVR_JOB_TRANSFER_BYTES = 192
};

/* Decode the complete BXM-4-64 Mesa register stream with its DRM job flags.
 * The command and stream may be unaligned and must be disjoint. On success
 * only the selected command's bytes are written. HWRT and partial-render
 * fence fields are zero for the service to fill after resolving ownership.
 * PVR_JOB_PARTIAL_RENDER selects the fragment task opcode in the caller.
 * Return 0 on refusal with command untouched, 1 on success. */
int pvr_job_stream_decode(enum pvr_job_kind kind, uint32_t flags, const void *stream,
                          size_t stream_bytes, void *command, size_t command_bytes);

#endif
