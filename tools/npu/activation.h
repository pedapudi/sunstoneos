#ifndef SUNSTONE_NPU_ACTIVATION_H
#define SUNSTONE_NPU_ACTIVATION_H

#include "npucc.h"

enum { ACT_WORDS = 1024 + 3 };

/* Build the 1,024 interpolation values and three profile words.
 * Evaluation takes the canonical table and one raw 16-bit input. */
void activation_table(enum npu_op op, uint32_t table[ACT_WORDS]);
int activation_evaluate(enum npu_op op, const uint32_t table[ACT_WORDS],
                        uint16_t input, int16_t *out);

uint32_t activation_pack(float x);
float activation_unpack(uint32_t value);
double activation_decay(double x);

#endif
