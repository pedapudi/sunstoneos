#ifndef SUNSTONE_NPU_DEPTHWISE_H
#define SUNSTONE_NPU_DEPTHWISE_H
#include <stdint.h>

/* One diagonal temporal convolution followed by SiLU. The hardware
 * consumes a channel-major 176 x 158 tile and produces 176 x 128. */
enum { NPU_DW_CHANNELS = 176, NPU_DW_TAPS = 31, NPU_DW_WEIGHTS = 176 * 31 };
struct npu_depthwise_dict {
    uint16_t runs[18];  /* Two short codes, then 8 or 16 indexed lengths. */
    uint8_t lengths[8]; /* Symbol class in prefix rank order. */
};
struct npu_depthwise {
    const int16_t *weights; /* [176][31] */
    const int32_t *bias;    /* [176], in input times weight units */
    unsigned input_fl, weight_fl, pre_fl, output_fl;
    struct npu_depthwise_dict dict; /* A zero initializer selects the default. */
};

/* Buffers are caller-owned and disjoint. Align coefficients to four
 * bytes. Decode takes input_fl in out and borrows the two scratch arrays.
 * Re-encode and compare with the full graph before evaluation. */
int npu_depthwise_lower(const struct npu_depthwise *p, uint32_t d[48],
                        uint8_t *coeff, uint32_t capacity, uint32_t *bytes);
int npu_depthwise_decode(const uint8_t *coeff, uint32_t bytes, struct npu_depthwise *out,
                         int16_t *weights, int32_t *bias);
int npu_depthwise_run(const struct npu_depthwise *p, const uint32_t *table,
                      const int16_t *input, int16_t *output);
#endif
