#ifndef NPU_COEFF_H
#define NPU_COEFF_H

#include <stdint.h>

/* Internal NN coefficient codec. A zero-run table selects sign-magnitude
 * coding with byte escapes. Without it the sign complements the magnitude. */
void npu_coeff_map(unsigned count[9], unsigned index[8], uint8_t *header);
unsigned npu_coeff_length(uint8_t value);
unsigned npu_coeff_encode(const uint8_t *data, unsigned n, const unsigned index[8],
                          int runs, uint8_t *out, unsigned capacity);
int npu_coeff_decode(const uint8_t *data, unsigned bits, uint32_t map, int runs,
                     uint8_t *out, unsigned n);
int64_t npu_rescale(int64_t acc, uint32_t scale);

#endif
