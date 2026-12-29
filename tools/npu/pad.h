#ifndef SUNSTONE_NPU_PAD_H
#define SUNSTONE_NPU_PAD_H
#include <stdint.h>

/* Add one zero on every spatial edge of one signed INT16 NCHW image.
 * The padded dimensions must fit 13 bits and each core's kernel
 * count must fit one byte. Supply npu_pad_coeff_bytes(channels) bytes.
 * All functions return zero on failure. */
uint32_t npu_pad_coeff_bytes(uint32_t channels);
int npu_pad_lower(uint32_t width, uint32_t height, uint32_t channels,
                  uint32_t descriptor[48], uint32_t *coeff, uint32_t *sram);

/* Disjoint buffers hold 2 * channels * width * height input bytes and
 * 2 * channels * (width + 2) * (height + 2) output bytes. */
int npu_pad_evaluate(uint32_t width, uint32_t height, uint32_t channels,
                     const void *input, void *output);
#endif
