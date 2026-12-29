#ifndef NPU_COEFF_H
#define NPU_COEFF_H

#include <stdint.h>
#include <string.h>

/* Convolutions and projections supply a two-byte kernel count followed
 * by groups of nine weights. The codec requests a group before encoding and
 * delivers it after decoding. n counts all bytes including the count. */
enum { NPU_COEFF_GROUP = 9, NPU_CORES = 8 };
struct npu_coeff_groups {
    void (*transfer)(void *context, uint8_t taps[NPU_COEFF_GROUP]);
    void *context;
};
static inline unsigned padded(unsigned inputs)
{
    return (inputs + NPU_COEFF_GROUP - 1) / NPU_COEFF_GROUP * NPU_COEFF_GROUP;
}

/* Give any remainder to the first cores of the final superblock. */
static inline unsigned assigned(unsigned outputs, unsigned core)
{
    return outputs / NPU_CORES + (core < outputs % NPU_CORES);
}

/* Each core handles consecutive outputs in a superblock. Within the core,
 * store the first nine taps of every kernel, then the next nine, and so on. */
struct kernel_stream {
    unsigned core, inputs, outputs, kernels;
    const int8_t *src;
    int8_t *dst;
    unsigned base, k, j, zero, depthwise;
};

static inline void interleave(void *context, uint8_t taps[NPU_COEFF_GROUP])
{
    struct kernel_stream *s = context;
    unsigned block = s->outputs - s->base;
    unsigned first, count;
    if (s->depthwise) {
        /* Reverse the active cores in each stripe. All nine-tap groups
         * of the same filter stay together before the next stripe. */
        if (block > NPU_CORES) block = NPU_CORES;
        first = s->base + block - 1 - s->core;
        count = 1;
    } else {
        if (block > NPU_CORES * s->kernels) block = NPU_CORES * s->kernels;
        count = assigned(block, s->core);
        unsigned extra = block % NPU_CORES;
        first = s->base + s->core * (block / NPU_CORES) + (s->core < extra ? s->core : extra);
    }
    unsigned pos = (first + s->j) * s->inputs + s->k;
    unsigned n = s->inputs - s->k < NPU_COEFF_GROUP ? s->inputs - s->k : NPU_COEFF_GROUP;
    if (s->src) {
        for (unsigned i = 0; i < n; ++i) taps[i] = s->src[pos+i] - s->zero;
        memset(taps + n, 0, NPU_COEFF_GROUP - n);
        if (s->depthwise && s->inputs == 1) {
            taps[4] = taps[0]; /* Scalar at the center of the 3x3 filter. */
            taps[0] = 0;
        }
    } else {
        for (unsigned i = 0; i < n; ++i) s->dst[pos+i] = taps[i] + s->zero;
    }

    if (++s->j == count) {
        s->j = 0;
        s->k += NPU_COEFF_GROUP;
        if (s->k >= s->inputs) {
            s->k = 0;
            s->base += block;
        }
    }
}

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
