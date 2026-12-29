#ifndef SUNSTONE_NPU_PAD_H
#define SUNSTONE_NPU_PAD_H
#include <stdint.h>

/* Signed pixel counts in spatial ONNX order. Negative counts crop.
 * The constant is an INT16 code at the image's fixed-point position. */
struct npu_border {
    int32_t top, left, bottom, right;
    int16_t code;
};

/* Valid NCHW pooling, batch one. Maximum uses binary16 (both positions
 * zero). Average uses signed fixed point. Global pooling spans one plane. */
struct npu_pool2d {
    enum { NPU_MAX_POOL, NPU_AVERAGE_POOL } kind;
    uint32_t width, height, channels, kernel_width, kernel_height, stride;
    int32_t input_fl, output_fl;
};

#endif
