#ifndef SUNSTONE_NPU_DIVISION_H
#define SUNSTONE_NPU_DIVISION_H

#include <stdint.h>
#include "sp.h"

enum {
    SHADER_DIVISION_CODE_BYTES = 42 * 16,
    SHADER_DIVISION_PROGRAM_WORDS = 768 / 4,
    SHADER_MASS_CODE_BYTES = 55 * 16,
    SHADER_MASS_PROGRAM_WORDS = 1024 / 4,
    SHADER_DIVISION_STATE_BYTES = 824,
    SHADER_DIVISION_PATCH_PROGRAM = 548
};

/* Mimus attention reciprocal. Patch byte offsets 28, 76, 124 and 172
 * with a binary16 one, the INT16 denominators, the Q15 result and a
 * binary32 one respectively. State excludes graph initialization.
 * Each group covers 32 columns and up to four rows. Both image
 * dimensions are 16 bits. Fraction is the input binary point from 0 to 15,
 * or -1 for binary16 denominators and results. Use SHADER_DIVISION_PROGRAM_WORDS, or SHADER_MASS_PROGRAM_WORDS
 * with check_midpoint for nonnegative attention mass with 0..8 fractional
 * bits. Both functions return 1 on success and 0 on error. */
int shader_division(uint32_t width, uint32_t rows, int fraction, int check_midpoint,
                    uint32_t *code,
                    uint32_t state[SHADER_DIVISION_STATE_BYTES / 4]);

/* Supply disjoint packed tensors of finite binary16 or INT16 codes.
 * Zero gives positive infinity in binary16 or INT16_MAX for Q15. */
int shader_division_run(uint32_t elements, int fraction, const void *input, void *output);

/* The image arithmetic kernels share reciprocal's register layout.
 * A single column broadcasts across X in a one-plane dispatch. */
struct shader_operand { uint32_t width, rows, planes; };
enum { SHADER_BINARY_CODE_BYTES = 28 * 16, SHADER_BINARY_PROGRAM_BYTES = 512 };
void shader_binary(enum sp_op op, int shift, struct shader_operand a, struct shader_operand b,
                   uint32_t *code, uint32_t *state);

/* Three packed byte images share the lane maps and patch offsets above.
 * Zero points are in unsigned code space. Flip bit 7 for signed ports. */
enum { SHADER_PRODUCT_CODE_BYTES = 27 * 16 };
void shader_product(struct shader_operand a, struct shader_operand b, uint32_t multiplier,
                    const uint32_t zero[3], int sign, uint32_t *code, uint32_t *state);
#endif
