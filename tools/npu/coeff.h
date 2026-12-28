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
/* Decode one core stream. n excludes the optional final zero lane. */
int npu_coeff_decode(const uint8_t *data, unsigned bits, const uint8_t header[64],
                     const struct npu_coeff_groups *groups, uint8_t *out, unsigned n);

/* The descriptor splits the unsigned binary32 multiplier across four words. */
static inline uint32_t npu_coeff_multiplier(const uint32_t d[48])
{
    return (d[15] & (3u << 28)) | ((d[2] >> 27) << 23) |
           (((d[22] >> 18) & 255) << 15) | ((d[17] >> 24) << 7) |
           (((d[15] >> 22) & 63) << 1) | ((d[2] >> 26) & 1);
}

int64_t npu_rescale(int64_t acc, uint32_t scale);

#endif
