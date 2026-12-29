#ifndef SUNSTONE_TOOLS_NPU_SP_H
#define SUNSTONE_TOOLS_NPU_SP_H

#include <stdint.h>

enum sp_op { SP_ADD, SP_SUB, SP_MUL };

/* Saturate a binary32 value to signed 16-bit codes, rounding ties to even. */
int16_t npu_output_code(float code);

/* NN UINT8 Add, before restoring the zero point and clamping to a byte. */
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

/* One secondary 16-bit scalar per plane, repeated down its rows. Its
 * two-byte pitch clears secondary alignment even for aligned outputs. */
static inline void sp_row_factor(uint32_t d[48], uint32_t groups)
{
    d[4] = (d[4] & ~0x3fffu) | groups;
    d[32] = 2u << 16;
    d[33] = d[36] = 0;
}

/* Two packed planes of equal shape. Add/sub take finite binary16 inputs.
 * Mul takes signed codes with 13 and 12 fractional bits respectively.
 * All three produce signed 16-bit codes with 12 fractional bits.
 * Both functions return 1 on success and 0 for unsupported arguments.
 * Only add/sub write the stream processor prefix. */
int sp_descriptor(enum sp_op op, uint32_t rows, uint32_t cols,
                  uint32_t descriptor[48], uint32_t prefix[26]);
int sp_evaluate(enum sp_op op, uint16_t a, uint16_t b, int16_t *out);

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

/* Apply sp_evaluate to a and b, then combine its Q12 result with c.
 * After SP_MUL, add finite binary16 c in either order and write Q12.
 * After SP_ADD, multiply by signed Q13 c and write Q11.
 * Return 1 on success and 0 for unsupported arguments. */
int sp_chain_evaluate(enum sp_op first, uint16_t a, uint16_t b, uint16_t c, int16_t *out);

void sp_scale_program(uint32_t prefix[18], uint32_t slot);
void sp_convert(uint32_t rows, uint32_t cols, uint32_t channels, int input, int output, uint32_t descriptor[48]);
uint32_t sp_unit(uint32_t op, uint32_t dst, uint32_t a, uint32_t b);
void sp_pair(uint32_t *p, uint32_t lo, uint32_t hi);
float sp_half(uint16_t h);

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

#endif
