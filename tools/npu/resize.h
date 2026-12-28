#ifndef SUNSTONE_NPU_RESIZE_H
#define SUNSTONE_NPU_RESIZE_H

#include <stdint.h>

enum {
    SHADER_RESIZE_CODE_BYTES = 14 * 16,
    SHADER_RESIZE_PROGRAM_WORDS = 256 / 4,
    SHADER_RESIZE_STATE_BYTES = 472,
    SHADER_RESIZE_PATCH_PROGRAM = 196
};

/* Nearest-neighbor 2x enlargement of one packed binary16 NCHW image.
 * Width is a multiple of eight, height and channels multiples of four.
 * All counts are positive. Output width and height fit 16 bits each,
 * total output bytes fit 32 bits. State excludes graph initialization.
 * Both functions return zero for unsupported arguments. */
int shader_resize(uint32_t width, uint32_t height, uint32_t channels,
                  uint32_t code[SHADER_RESIZE_PROGRAM_WORDS],
                  uint32_t state[SHADER_RESIZE_STATE_BYTES / 4]);

/* Supply disjoint buffers of 2 and 8 bytes per input element respectively.
 * Neither buffer needs alignment. */
int shader_resize_evaluate(uint32_t width, uint32_t height, uint32_t channels,
                           const void *input, void *output);

#endif
