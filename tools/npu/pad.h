#ifndef SUNSTONE_NPU_PAD_H
#define SUNSTONE_NPU_PAD_H
#include <stdint.h>

/* Signed pixel counts in spatial ONNX order. Negative counts crop.
 * The constant is an INT16 code at the image's fixed-point position. */
struct npu_border {
    int32_t top, left, bottom, right;
    int16_t code;
};

/* Supply npu_pad_coeff_bytes(channels) bytes. Zero indicates failure. */
uint32_t npu_pad_coeff_bytes(uint32_t channels);
int npu_pad_lower(uint32_t width, uint32_t height, uint32_t channels, struct npu_border border,
                  uint32_t descriptor[48], uint32_t *coeff, uint32_t *sram);
int npu_pad_evaluate(uint32_t width, uint32_t height, uint32_t channels, struct npu_border border,
                     const void *input, void *output);
#endif
