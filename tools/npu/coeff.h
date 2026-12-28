#ifndef NPU_COEFF_H
#define NPU_COEFF_H

#include <stdint.h>

/* A convolution supplies one contiguous stream, optionally with zero runs.
 * A projection supplies a two-byte kernel count and streams the weights
 * in groups of nine. The codec requests a group before encoding and
 * delivers it after decoding. n counts all bytes including the count. */
enum { NPU_COEFF_GROUP = 9 };
struct npu_coeff_groups {
    void (*transfer)(void *context, uint8_t taps[NPU_COEFF_GROUP]);
    void *context;
};
void npu_coeff_map(unsigned count[9], unsigned index[8], int runs, uint8_t *header);
unsigned npu_coeff_length(uint8_t value);
unsigned npu_coeff_encode(const uint8_t *data, unsigned n, const unsigned index[8],
                          int runs, const struct npu_coeff_groups *groups, uint8_t *out, unsigned capacity);
int npu_coeff_decode(const uint8_t *data, unsigned bits, uint32_t map,
                     int runs, const struct npu_coeff_groups *groups, uint8_t *out, unsigned n);
int64_t npu_rescale(int64_t acc, uint32_t scale);

#endif
