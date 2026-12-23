/* SPDX-License-Identifier: MIT */
#ifndef VISION_CONTROL_GPU_H
#define VISION_CONTROL_GPU_H
#include <stdint.h>

struct gpu_result {
    uint32_t jobs, max_gap_us; /* Checks completed in the interval. Gaps include both edges. */
    uint32_t mismatch_index, expected, actual; /* Zero-based index on GPU_MISMATCH. */
};

enum gpu_error {
    GPU_BAD_LEASE = 0x100, GPU_SLEEP_FAILED, GPU_BAD_SEQUENCE, GPU_MISMATCH, GPU_NO_PROGRESS,
    GPU_CREATE_ERROR = 0x180, GPU_SUBMIT_ERROR = 0x200, GPU_WAIT_ERROR = 0x300, GPU_RECORD_ERROR = 0x400
};

/* The main task owns one session. Call close even if open or run fails.
 * Return 1 on success or a negative error. Queue failures add status to their
 * error base before negation. Record detail occupies bits 16–31. */
int gpu_open(void);
int gpu_run(uint64_t start_ticks, uint64_t end_ticks, struct gpu_result *result);
int gpu_close(void);

#endif
