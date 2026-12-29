#ifndef SUNSTONE_NPU_ACTIVATION_H
#define SUNSTONE_NPU_ACTIVATION_H

#include "npucc.h"

enum { ACT_WORDS = 1024 + 3 };

/* Build the 1,024 interpolation values and three profile words.
 * Use -1 for binary16. ReLU ignores both positions.
 * Evaluation takes the canonical table and one raw 16-bit input. */
void activation_table(enum npu_op op, int input_fl, int output_fl, uint32_t table[ACT_WORDS]);
enum npu_op activation_kind(const void *table, int half, int input_fl);
int activation_evaluate(enum npu_op op, int output_fl, const uint32_t table[ACT_WORDS],
                        uint16_t input, int16_t *out);

/* The table maps raw input bytes to raw output bytes. With NULL codes
 * generate sigmoid from the input affine. Each launch spans 1..8191 rows
 * and columns. Rebuild and compare the graph before using decoded bytes. */
void activation_byte_table(uint32_t table[ACT_WORDS], const uint8_t *codes, struct npu_affine q, int sign);
void activation_byte_descriptor(uint32_t rows, uint32_t cols, uint32_t descriptor[48]);
void activation_byte_program(uint32_t prefix[18]);
int activation_byte_decode(const void *table, uint8_t codes[256]);

/* Unary passes between two whole SRAM rings after a transpose. Evaluate
 * the generated table with activation_evaluate(NPU_SWISH, ...). */
int activation_swish_lower(uint32_t rows, uint32_t cols, unsigned input_fl, unsigned output_fl,
                           uint32_t descriptor[48], uint32_t table[ACT_WORDS]);

/* Recover candidate fractions from ACT_WORDS possibly unaligned words.
 * Swish uses a 0..15 input fraction, fused SiLU a 0..30 accumulator fraction.
 * Compare the entire regenerated record before evaluating the table. */
int activation_swish_fractions(const void *table, unsigned *input_fl, unsigned *output_fl);

/* Halving increments the fractional bit count by one. The SP copies the
 * signed codes unchanged, so the emulator can reuse the input buffer. */
int activation_half_lower(uint32_t rows, uint32_t cols, uint32_t slot,
                          uint32_t descriptor[48], uint32_t prefix[18]);

/* Add the external input and half the second projection from SRAM.
 * linear2_fl describes the projection before halving. Both operands
 * shift right by 0..31 places into sum_fl units. Use the same validated
 * fractions for evaluation. The caller places the rings and image cache. */
int activation_residual_lower(uint32_t rows, uint32_t cols, int input_fl, int linear2_fl,
                              int sum_fl, uint32_t cache_base, int store_sram,
                              uint32_t descriptor[48]);
int16_t activation_residual_evaluate(int input_fl, int linear2_fl, int sum_fl,
                                     int16_t input, int16_t linear2);

uint32_t activation_pack(float x);
float activation_unpack(uint32_t value);
double activation_decay(double x);

#endif
