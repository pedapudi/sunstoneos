#ifndef SUNSTONE_NPU_REQUANTIZE_H
#define SUNSTONE_NPU_REQUANTIZE_H
#include <stdint.h>
#include "shader.h"

/* A binary operation has three byte images and five uniform vectors.
 * ADD uses two scales (the larger input already has scale 1/2).
 * MUL uses just the output scale and sets large to -1. */
enum {
    BINARY_Q31_PROGRAM_BYTES = 64 * 16,
    BINARY_Q31_DISPATCH = 6 + 11 * 6 + 8,
    BINARY_Q31_STATE_BYTES = (BINARY_Q31_DISPATCH + 74) * 4,
    BINARY_Q31_PATCH_PROGRAM = (BINARY_Q31_DISPATCH + 5) * 4
};
struct npu_affine;
struct q31_factor { int32_t multiplier, shift; };
struct binary_q31 { struct q31_factor input, output; int large; };

int binary_scales(const struct npu_affine *q, int add, int sign, struct binary_q31 *s);
uint32_t shader_binary_q31(const uint32_t size[3], const struct npu_affine *q,
                           const struct binary_q31 *s, int sign, int channel,
                           uint32_t *code, uint32_t *state);
enum {
    DOT_DISPATCH = 6 + 14 * 6 + 8,
    DOT_STATE_BYTES = (DOT_DISPATCH + 74) * 4,
    DOT_PATCH_PROGRAM = (DOT_DISPATCH + 5) * 4,
    /* Four independent tap maps instead of one. */
    DW5_DISPATCH = DOT_DISPATCH + 3 * 4 * 6,
    DW5_STATE_BYTES = (DW5_DISPATCH + 74) * 4,
    DW5_PATCH_PROGRAM = (DW5_DISPATCH + 5) * 4
};
/* Single or depthwise filters use one accumulator. Dense filters
 * share input loads across a complete pair or quartet. */
static inline uint32_t dot_filters(uint32_t outputs, uint32_t groups)
{
    return groups == 1 ? shader_group(outputs) : 1;
}

static inline uint32_t dot_program_bytes(uint32_t outputs, uint32_t groups, int sign)
{
    /* One 16-instruction fetch block for shared setup and the loop,
     * plus at most three blocks per filter including both roundings.
     * Unsigned inputs add up to 13 instructions to recenter both operands
     * and up to 10 for short final loads and their branches. */
    return (1 + 2 * !sign + 3 * dot_filters(outputs, groups)) * 256;
}

enum { AVG_PROGRAM_BYTES = 32*16, AVG_STATE_BYTES = (6 + 11*6 + 8 + 74)*4 };
uint32_t shader_average(uint32_t area, uint32_t channels, int sign, uint32_t *code, uint32_t *state);

/* Reserve whole 16-instruction fetch blocks before writing the stream.
 * 3x3 uses at most 64 setup, load and dot instructions plus two Q31 stores.
 * Padded 5x5 needs up to 32 setup, 3 pairs of rows (up to 48 instructions
 * each including both horizontal shifts), then a Q31 store (up to 32). */
enum { DW3_PROGRAM_BYTES = 128*16, DW5_PROGRAM_BYTES = 80*16, DW5_PADDED_PROGRAM_BYTES = 208*16 };
static inline uint32_t dw5_program_bytes(struct npu_dw_i8 s)
{
    int pad = s.left || s.top || (s.ow - 1) * s.stride + 5 > s.w || (s.oh - 1) * s.stride + 5 > s.h;
    return pad ? DW5_PADDED_PROGRAM_BYTES : DW5_PROGRAM_BYTES;
}
uint32_t shader_dw3(struct npu_dw_i8, int input_zero, int output_zero, uint32_t *code, uint32_t *state,
                    int right_only);
uint32_t shader_dw5(struct npu_dw_i8, int input_zero, int output_zero, uint32_t *code, uint32_t *state,
                    int right_only);
uint32_t shader_dot_bytes(uint32_t points, uint32_t rows, uint32_t k, uint32_t outputs, uint32_t groups,
                          int sign, int out_sign, int wz, int zero, uint32_t *code, uint32_t *state, int right_only);
enum {
    REQUANT_PROGRAM_BYTES = 96 * 16,
    REQUANT_DISPATCH = 6 + 13 * 6 + 8,
    REQUANT_STATE_BYTES = (REQUANT_DISPATCH + 74) * 4,
    REQUANT_PATCH_PROGRAM = (REQUANT_DISPATCH + 5) * 4
};
uint32_t shader_requant_bytes(uint32_t points, uint32_t rows, uint32_t channels, uint32_t depth, uint32_t windows,
                           int sign, int zero, uint32_t *code, uint32_t *state, int right_only);
#endif
