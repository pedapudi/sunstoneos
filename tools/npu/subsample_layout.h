#ifndef NPU_SUBSAMPLE_LAYOUT_H
#define NPU_SUBSAMPLE_LAYOUT_H

#include <stdint.h>

enum {
    SUBSAMPLE_STEPS = 12, SUBSAMPLE_PATCHES = 49, SUBSAMPLE_STATE_BYTES = 400,
    SUBSAMPLE_PAD_BYTES = 192, SUBSAMPLE_SHIFT_BYTES = 1664
};

/* Coefficient ranges 1..3 hold the three encoded kernels, contiguous from
 * SUBSAMPLE_PAD_BYTES. Reserve SUBSAMPLE_SHIFT_BYTES after the third kernel.
 * All other extents count uint32_t words. */
int subsample_layout(uint32_t d[12*48], uint32_t operations[13*8], uint32_t patches[49*7],
                     uint32_t ranges[13*2], uint32_t states[100], uint32_t *coeff,
                     uint32_t coeff_range[5*2], uint32_t *sram, uint32_t *scratch);

#endif
