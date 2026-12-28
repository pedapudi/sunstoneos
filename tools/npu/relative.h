#ifndef SUNSTONE_NPU_RELATIVE_H
#define SUNSTONE_NPU_RELATIVE_H
#include <stdint.h>

enum {
    RELATIVE_CODE_BYTES = 23 * 16,
    RELATIVE_PROGRAM_WORDS = 512 / 4,
    RELATIVE_STATE_BYTES = 512,
    RELATIVE_PATCH_PROGRAM = 236
};

/* The FP32 pad and two crops for [4,128,255] -> [4,128,128].
 * State is the shader state alone, excluding init and NT packets. */
int relative_lower(uint32_t heads, uint32_t frames, uint32_t code[RELATIVE_PROGRAM_WORDS],
                   uint32_t state[RELATIVE_STATE_BYTES / 4], uint32_t descriptors[3 * 48]);
int relative_run(uint32_t heads, uint32_t frames, const void *input, void *output);

/* Internal NT builder for the validated shape. */
void relative_slices(uint32_t heads, uint32_t frames, uint32_t descriptors[3 * 48]);
#endif
