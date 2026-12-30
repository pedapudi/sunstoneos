#ifndef SUNSTONE_TOOLS_NPU_SP_H
#define SUNSTONE_TOOLS_NPU_SP_H

#include <stdint.h>

enum sp_op { SP_ADD, SP_SUB, SP_MUL };

/* Saturate a binary32 value to signed 16-bit codes, rounding ties to even. */
int16_t npu_output_code(float code);

/* NN Add narrows each product to SE6M15 before cancellation. */
#define NPU_SE6M15_MAX 0x1.fffep31
int npu_residual_code(double left, double right, float correction);
void npu_add_image(const uint32_t d[48], const uint8_t *x, const uint8_t *skip,
                   uint8_t *y, unsigned count);

/* Add/Sub scale binary16 inputs by 2^output. Mul scales the signed
 * code product by 2^(output-left-right). */
struct sp_fractions { int left, right, output; };
/* Two 48-word descriptors and at most 12 program pairs plus two command tails. */
unsigned sp_row(enum sp_op op, struct sp_fractions f, unsigned vector, uint32_t width,
                uint32_t rows, uint32_t planes, uint32_t *d, uint32_t *commands);
int sp_scaled_descriptor(enum sp_op op, uint32_t rows, uint32_t cols, struct sp_fractions f,
                         uint32_t descriptor[48], uint32_t prefix[26]);
int sp_scaled_evaluate(enum sp_op op, struct sp_fractions f, uint16_t a, uint16_t b, int16_t *out);

/* Add or subtract finite binary16 inputs and store a binary16 result. */
int sp_half_sum(enum sp_op op, uint16_t a, uint16_t b, int16_t *out);

/* Two packed planes of equal shape. Add/sub take finite binary16 inputs.
 * Mul takes signed codes with 13 and 12 fractional bits respectively.
 * All three produce signed 16-bit codes with 12 fractional bits.
 * Both functions return 1 on success and 0 for unsupported arguments.
 * Only add/sub write the stream processor prefix. */
int sp_descriptor(enum sp_op op, uint32_t rows, uint32_t cols,
                  uint32_t descriptor[48], uint32_t prefix[26]);
int sp_evaluate(enum sp_op op, uint16_t a, uint16_t b, int16_t *out);

/* The fixed input to mixed Add can occupy either slot. The caller
 * places it in SRAM and sets the ring fields after scaling. */
int sp_mixed_add(uint32_t rows, uint32_t cols, int point, int output, int rhs,
                 uint32_t descriptor[48], uint32_t prefix[26]);
int sp_first_shift(const uint32_t descriptor[48]);

/* Add a finite half residual in external memory to a signed INT16
 * pointwise result in SRAM. The signed binary points describe real values
 * code * 2^-fraction. Place the image cache just below point_sram.
 * The caller checks the decoded fractions by rebuilding the whole graph. */
int sp_residual_descriptor(uint32_t rows, uint32_t cols, int point_fraction,
                           int output_fraction, uint32_t point_sram,
                           uint32_t descriptor[48], uint32_t prefix[26]);
int sp_residual_fractions(const uint32_t descriptor[48], int *point_fraction, int *output_fraction);
int sp_residual_evaluate(int point_fraction, int output_fraction, int16_t point,
                         uint16_t residual, int16_t *out);

void sp_scale_program(uint32_t prefix[18], uint32_t slot);
struct npu_affine;
int sp_convert(uint32_t rows, uint32_t cols, uint32_t channels, int fraction, int from_fixed,
               const struct npu_affine *q, int sign, uint32_t d[48]);
uint32_t sp_unit(uint32_t op, uint32_t dst, uint32_t a, uint32_t b);
void sp_pair(uint32_t *p, uint32_t lo, uint32_t hi);
float sp_half(uint16_t h);
uint16_t sp_narrow(float value);

/* The SP reduces adjacent pairs in each 16-lane group before adding
 * group results in order. Zero-pad the last group of each tile. */
static inline float sp_sum16(const float lanes[16])
{
    float pairs[8];
    for (unsigned i = 0; i < 8; ++i)
        pairs[i] = lanes[2 * i] + lanes[2 * i + 1];
    for (unsigned stride = 1; stride < 8; stride *= 2)
        for (unsigned i = 0; i < 8; i += 2 * stride)
            pairs[i] += pairs[i + stride];
    return pairs[0];
}

#ifdef NBG_MODEL_OFFLINE
#include "sh_eval.h"
struct nbg_model;
struct nbg_operation;
struct nbg_patch;

/* Host replay uses the same ports and scratch regions for every engine. */
struct binary_arena {
    struct sh_view *ports;
    struct sh_view pool, sram;
};
int binary_region(const struct nbg_model *, const struct binary_arena *,
                  const struct nbg_patch *, struct sh_view *);

/* Persistent SP vector register file carried across consecutive kind-6 ops. */
enum { SP_BIN_V11_LANES = 64 * 16 };
struct sp_context {
    uint64_t lookup_cells;
    float v11[SP_BIN_V11_LANES];
    float v12[SP_BIN_V11_LANES];
    uint32_t v11_len;
    uint32_t v12_len;
};

int sp_binary_op(const struct nbg_model *, const struct nbg_operation *,
                 const struct binary_arena *, struct sp_context *, uint32_t steps);
int sp_binary_mul(const struct nbg_model *, const struct nbg_operation *,
                  const struct binary_arena *, uint32_t steps, int last);
#endif
#endif
