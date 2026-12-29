#ifndef SUNSTONE_NPU_RESIZE_H
#define SUNSTONE_NPU_RESIZE_H

#include <stdint.h>

enum resize_mode { NEAREST_BYTE = 1, NEAREST_HALF, BILINEAR_U8, BILINEAR_I8 };

enum {
    SHADER_DOUBLE_CODE_BYTES = 14 * 16,
    SHADER_RESIZE_CODE_BYTES = 9 * 16,
    SHADER_BILINEAR_CODE_BYTES = 30 * 16,
    SHADER_RESIZE_STATE_BYTES = 472,
    SHADER_RESIZE_PATCH_PROGRAM = 196
};

static inline uint32_t shader_resize_bytes(uint32_t w, uint32_t h, uint32_t ow, uint32_t oh,
                                           enum resize_mode mode)
{
    if (mode == BILINEAR_U8 || mode == BILINEAR_I8) return SHADER_BILINEAR_CODE_BYTES;
    if (mode == NEAREST_HALF && ow == 2 * w && oh == 2 * h) return SHADER_DOUBLE_CODE_BYTES;
    return SHADER_RESIZE_CODE_BYTES;
}

/* Resize one packed NCHW image. Round program storage to 256 bytes.
 * Bilinear requires both dimensions doubled and uses half-pixel centers.
 * All counts are positive. Input and output width and height fit 16 bits each,
 * byte counts fit 32 bits. State excludes graph initialization.
 * Both functions return zero for unsupported arguments. */
int shader_resize(uint32_t width, uint32_t height, uint32_t channels,
                  uint32_t out_width, uint32_t out_height, enum resize_mode mode,
                  uint32_t *code, uint32_t state[SHADER_RESIZE_STATE_BYTES / 4]);

/* Supply disjoint buffers of one byte per element or two for binary16.
 * Neither buffer needs alignment. */
int shader_resize_evaluate(uint32_t width, uint32_t height, uint32_t channels,
                           uint32_t out_width, uint32_t out_height, enum resize_mode mode,
                           const void *input, void *output);

#endif
