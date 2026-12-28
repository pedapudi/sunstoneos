#ifndef SUNSTONE_TOOLS_NPU_SP_H
#define SUNSTONE_TOOLS_NPU_SP_H

#include <stdint.h>

enum sp_op { SP_ADD, SP_SUB, SP_MUL };

/* Two packed planes of equal shape. Add/sub take finite binary16 inputs.
 * Mul takes signed codes with 13 and 12 fractional bits respectively.
 * All three produce signed 16-bit codes with 12 fractional bits.
 * Both functions return 1 on success and 0 for unsupported arguments.
 * Only add/sub write the stream processor prefix. */
int sp_descriptor(enum sp_op op, uint32_t rows, uint32_t cols,
                  uint32_t descriptor[48], uint32_t prefix[26]);
int sp_evaluate(enum sp_op op, uint16_t a, uint16_t b, int16_t *out);

#endif
