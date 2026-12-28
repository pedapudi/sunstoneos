#ifndef SUNSTONE_NPU_SILU_H
#define SUNSTONE_NPU_SILU_H
#include <stdint.h>

/* Fused depthwise SiLU uses a signed accumulator grid followed by three
 * profile words and padding to the next 64-byte coefficient boundary. */
enum { SILU_WORDS = 1040 };
int silu_table(unsigned input_fl, unsigned weight_fl, unsigned pre_fl, unsigned output_fl,
               uint32_t table[SILU_WORDS]);

/* Recover candidate fractions for canonical re-encoding. Clipping can
 * erase the original preactivation scale. An equivalent scale suffices.
 * Compare the rebuilt record before evaluating an untrusted table. */
int silu_decode(const void *table, unsigned *accumulator_fl,
                unsigned *pre_fl, unsigned *output_fl);
int16_t silu_evaluate(const void *table, int64_t accumulator);

#endif
