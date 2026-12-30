#ifndef NPU_CONV_H
#define NPU_CONV_H

#include <stddef.h>
#include <stdint.h>

struct npu_conv_pads { uint32_t top, left, bottom, right; };

/* One NCHW image, square kernel and zero padding up to half its size per side.
 * Zero kernel or stride selects 3 or 1 respectively.
 * Zero or one group selects ordinary convolution. For depthwise convolution
 * set groups = inputs = outputs and supply [outputs,1,K,K] weights.
 * Set max_pool = 1 for ordinary UINT8 convolution with stride one
 * followed by non-overlapping 2x2 maxima. Drop incomplete windows.
 * Set max_pool = 3 for 3x3 maxima with stride two and SAME_UPPER padding.
 * Weights are OIHW. Bias units are input scale times weight scale.
 * UINT8 uses one weight_scale and weight_zero for the whole kernel bank.
 * For INT8, pass one positive weight scale per output in channel_scale,
 * set weight_zero and weight_scale to zero and supply signed codes and
 * tensor zero points as their raw bytes. */
struct npu_conv {
    uint32_t width, height, inputs, outputs;
    float input_scale, weight_scale, output_scale;
    uint8_t input_zero, weight_zero, output_zero;
    const uint8_t *weights;
    const int32_t *bias;
    const float *channel_scale;
    uint32_t kernel;
    struct npu_conv_pads pads;
    uint32_t stride, groups, max_pool;
    /* UINT8 inputs and weights, raw accumulated codes saturated to INT16.
     * The next stage performs the two separate LiteRT rounding steps. */
    uint32_t accumulator;
};

/* Word 0 bit 29 selects the larger max window. Word 31 bit 2
 * selects a two-pixel step. */
static inline int npu_conv_max_pool(const uint32_t d[48])
{
    if ((d[0] & 0xd8000003) != 0xc8000002 || !(d[31] & 4)) return 0;
    return d[0] & (1u << 29) ? 3 : 1;
}

/* Stride-two windows containing pixel i. In a 3x3 pool an even
 * padded coordinate also finishes the preceding window. Only the
 * first real pixel of a window initializes its maximum. */
struct npu_windows { unsigned first, last, start; };
static inline struct npu_windows npu_windows(unsigned i, unsigned size, unsigned pool)
{
    unsigned p = i + (pool == 3 && (size & 1));
    unsigned last = p / 2;
    unsigned first = last - (pool == 3 && p && !(p & 1));
    return (struct npu_windows){first, last, !i || !(p & 1) ? last : UINT32_MAX};
}

/* Descriptor word 4 has 14 output bits. Keep two weight banks in
 * the projection decoder's weight budget. */
enum { NPU_CONV_OUTPUTS = (1 << 14) - 1, NPU_CONV_WEIGHTS = (512 - 96) * 1024 * 4 / 3,
       /* A single UINT8 launch borrows both weight arrays, the unused
        * bias array and both unused scale arrays. */
       NPU_CONV_SINGLE = 2 * NPU_CONV_WEIGHTS + 3 * 4 * NPU_CONV_OUTPUTS };

/* Return the coefficient byte count or zero. The descriptor and coefficients
 * go directly into the caller's graph. Discard partial results on failure. */
uint32_t npu_conv_lower(const struct npu_conv *, uint32_t descriptor[48],
                        uint8_t *coeff, uint32_t capacity, uint32_t *sram);
/* Retain the filter stream when only the image geometry changes. */
int npu_conv_layout(const struct npu_conv *, uint32_t descriptor[48], uint32_t bytes, uint32_t *sram);
/* After npu_conv_lower, place one accumulator bank above the caches.
 * Pass the returned coefficient size. Return the SRAM offset or zero. */
uint32_t npu_conv_resident(const struct npu_conv *, uint32_t descriptor[48],
                           uint32_t bytes, uint32_t *sram);
/* Guaranteed output channels per independent bank, or zero. */
unsigned npu_conv_resident_block(const struct npu_conv *);
unsigned npu_conv_block(const struct npu_conv *);
unsigned npu_conv_width(const struct npu_conv *);
unsigned npu_conv_height(const struct npu_conv *);
void npu_conv_geometry(struct npu_conv *, const uint32_t descriptor[48]);
int npu_conv_run(const struct npu_conv *, const uint8_t *input, uint8_t *output);

/* Decode into caller-owned scratch. The caller must re-encode and compare
 * the complete graph before using the weights and combined multipliers. */
int npu_conv_unpack(const uint32_t descriptor[48], const uint8_t *coeff, uint32_t coeff_bytes,
                    struct npu_conv *, uint8_t *weights, size_t capacity, int32_t *bias, float *channel_scale);
#endif
