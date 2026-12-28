#ifndef SUNSTONE_NPU_PAD_H
#define SUNSTONE_NPU_PAD_H
#include <stdint.h>

/* Add one zero on every spatial edge of one signed Q13 NCHW image.
 * Input width and height are 1..14 so the output fits a single 16x16
 * tile. Each of 1..8 channels uses one core. Supply 16 * (channels + 2)
 * coefficient words. Both functions return zero on failure. */
int npu_pad_lower(uint32_t width, uint32_t height, uint32_t channels,
                  uint32_t descriptor[48], uint32_t *coeff, uint32_t *sram);

/* Disjoint buffers hold 2 * channels * width * height input bytes and
 * 2 * channels * (width + 2) * (height + 2) output bytes. */
int npu_pad_evaluate(uint32_t width, uint32_t height, uint32_t channels,
                     const void *input, void *output);
#endif
