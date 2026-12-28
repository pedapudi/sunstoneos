#ifndef SUNSTONE_NPU_DIVISION_H
#define SUNSTONE_NPU_DIVISION_H

#include <stdint.h>

enum {
    SHADER_DIVISION_CODE_BYTES = 42 * 16,
    SHADER_DIVISION_PROGRAM_WORDS = 768 / 4,
    SHADER_DIVISION_STATE_BYTES = 824,
    SHADER_DIVISION_PATCH_PROGRAM = 548
};

/* Mimus attention reciprocal. Patch byte offsets 28, 76, 124 and 172
 * with a binary16 one, the INT16 denominators, the Q15 result and a
 * binary32 one respectively. State excludes graph initialization.
 * Four threads process eight values each. Elements must be a multiple
 * of 32 that fits a 16-bit width. Fraction is the input binary point
 * from 0 to 15. Both functions return 1 on success and 0 on error. */
int shader_division(uint32_t elements, unsigned fraction,
                    uint32_t program[SHADER_DIVISION_PROGRAM_WORDS],
                    uint32_t state[SHADER_DIVISION_STATE_BYTES / 4]);

/* Supply disjoint packed INT16 tensors of elements codes.
 * A zero denominator saturates to INT16_MAX in the SDK simulator. */
int shader_division_run(uint32_t elements, unsigned fraction, const void *input, void *output);

#endif
