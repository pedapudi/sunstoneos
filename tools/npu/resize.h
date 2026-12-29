#ifndef SUNSTONE_NPU_RESIZE_H
#define SUNSTONE_NPU_RESIZE_H

#include <stdint.h>

enum {
    SHADER_DOUBLE_CODE_BYTES = 14 * 16,
    SHADER_RESIZE_CODE_BYTES = 9 * 16,
    SHADER_RESIZE_PROGRAM_WORDS = 256 / 4,
    SHADER_RESIZE_STATE_BYTES = 472,
    SHADER_RESIZE_PATCH_PROGRAM = 196
};

static inline uint32_t shader_resize_bytes(uint32_t w, uint32_t h, uint32_t ow, uint32_t oh)
{
    return ow == 2 * w && oh == 2 * h ? SHADER_DOUBLE_CODE_BYTES : SHADER_RESIZE_CODE_BYTES;
}

/* Nearest-neighbor resize of one packed binary16 NCHW image.
 * All counts are positive. Input and output width and height fit 16 bits each,
 * byte counts fit 32 bits. State excludes graph initialization.
 * Both functions return zero for unsupported arguments. */
int shader_resize(uint32_t width, uint32_t height, uint32_t channels,
                  uint32_t out_width, uint32_t out_height, uint32_t code[SHADER_RESIZE_PROGRAM_WORDS],
                  uint32_t state[SHADER_RESIZE_STATE_BYTES / 4]);

/* Supply disjoint buffers of two bytes per element.
 * Neither buffer needs alignment. */
int shader_resize_evaluate(uint32_t width, uint32_t height, uint32_t channels,
                           uint32_t out_width, uint32_t out_height, const void *input, void *output);

#endif
