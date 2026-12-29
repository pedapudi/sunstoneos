#ifndef SUNSTONE_NPU_PAD_H
#define SUNSTONE_NPU_PAD_H
#include <stdint.h>

/* Signed pixel counts in spatial ONNX order. Negative counts crop.
 * The constant is an INT16 code at the image's fixed-point position. */
struct npu_border {
    int32_t top, left, bottom, right;
    int16_t code;
};

/* NCHW pooling, batch one. Average uses signed fixed point. Maximum
 * preserves binary16 or affine byte codes and takes zero positions.
 * A clipped maximum can retain only part of the original padding. */
struct npu_pool2d {
    enum { NPU_MAX_POOL, NPU_AVERAGE_POOL, NPU_MAX_POOL_U8, NPU_MAX_POOL_I8 } kind;
    uint32_t width, height, channels, kernel_width, kernel_height, stride;
    int32_t input_fl, output_fl;
    struct npu_border edges;
};

#endif
