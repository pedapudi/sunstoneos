#ifndef SUNSTONE_PVR_COMPUTE_JOB_H
#define SUNSTONE_PVR_COMPUTE_JOB_H
#include "pvr_compute_programs.h"
#include "pvr_cccb.h"

/* The compute queue's encoders; each writes only the bytes it names.
 * command_flags: the 96-byte firmware compute command, into a buffer the
 * caller has zeroed. fence_pds: the five-instruction fence program at byte 16
 * of a 64-byte region. */
#define PVR_COMPUTE_CMD_PREVENT_ALL_OVERLAP (1u << 2)
#define PVR_COMPUTE_CMD_SINGLE_CORE (1u << 5)

void pvr_compute_job_command_flags(unsigned char compute[96], uint64_t border,
                                   uint64_t cdm, uint64_t resume, uint32_t flags);
void pvr_compute_job_fence_pds(void *fence);
/* Immutable descriptor admission: total coefficient allocation in words, or
 * zero on unsupported resources. No runtime code inspection or source proof. */
struct gpu_queue_program;
unsigned pvr_compute_job_common_words(const struct gpu_queue_program *);
/* Same grid stream with a per-workgroup on-chip coefficient allocation.
 * common_words includes system values and local memory; allocation rounds up
 * to 64 bytes. Does not set USC_COMMON_SHARED, which selects a different bank.
 * Refuses zero or more than 247 words without changing cdm. Other arguments
 * have the same prevalidated lifetime and extent contract as grid_cdm_data. */
int pvr_compute_job_grid_cdm_resources(void *cdm, uint32_t pds, uint32_t fence,
                                      const uint32_t groups[3], unsigned common_words);
/* The queue's program ABIs (gpu_queue.h). grid_pds_abi: the 18-word data block
 * with the task word at byte 0, the group counts at byte 48 and the two
 * pointer constants at bytes 80-111, and the 60-byte program at byte 128;
 * pds is an offset in the PDS heap, and for GRID_INLINE the third pointer write (data bytes 112-127, code to byte 191)
 * and the local index at unified register 6. grid_inline: writes the first
 * 16 bytes of a job's argument block, zero-filled, into the PDS data at
 * bytes 80 and 112; returns zero without writing when the block is longer.
 * The job's bindings are admitted against lease. pds_data_units: the CDM's
 * PDS data size, 7 or 8 16-byte units.
 * grid_cdm_data: grid_cdm_resources with that data size; refuses a size
 * other than 7 or 8 without changing cdm. */
void pvr_compute_job_grid_pds_abi(void *pds, unsigned abi, uint64_t task, const uint32_t groups[3],
                                  uint64_t input, uint64_t output);
struct gpu_queue_lease_info;
struct gpu_queue_job;
int pvr_compute_job_grid_inline(void *pds, const struct gpu_queue_lease_info *lease, const struct gpu_queue_job *job);
unsigned pvr_compute_job_pds_data_units(unsigned abi);
int pvr_compute_job_grid_cdm_data(void *cdm, uint32_t pds, uint32_t fence, const uint32_t groups[3],
                                  unsigned common_words, unsigned data_units);
/* Replace the trailing fence+terminate in a 60-byte grid CDM slot with a
 * CDMCTRL_STREAM_LINK to the next 4-byte-aligned GPU CDM address. */
void pvr_compute_job_grid_cdm_link(void *cdm, uint64_t next_cdm_gpu);
#endif
