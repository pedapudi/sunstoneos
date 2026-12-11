/* SPDX-License-Identifier: MIT */
#include "pco/usclib/libcl.h"

#define REPEAT_4(...) __VA_ARGS__ __VA_ARGS__ __VA_ARGS__ __VA_ARGS__
#define REPEAT_16(...) REPEAT_4(REPEAT_4(__VA_ARGS__))
#define REPEAT_64(...) REPEAT_4(REPEAT_16(__VA_ARGS__))

/* Give each accumulator three independent groups between updates.
 * Distinct seeds keep the partial sums separate during optimization.
 * All of the additions and the seed correction are exact for the fixture. */
KERNEL(32)
cs_fp32_throughput_common(void)
{
    uint2 input = (uint2)(nir_load_vtxin_pco(1, 0), nir_load_vtxin_pco(1, 1));
    uint2 output = (uint2)(nir_load_vtxin_pco(1, 2), nir_load_vtxin_pco(1, 3));
    uint lane = get_group_id(0) * 32 + get_local_id(0);
    float2 accum = as_float2(nir_dma_ld_pco(2, nir_uadd64_32(input.x, input.y, lane * 24)));
    float2 xy = as_float2(nir_dma_ld_pco(2, nir_uadd64_32(input.x, input.y, lane * 24 + 8)));
    float2 uv = as_float2(nir_dma_ld_pco(2, nir_uadd64_32(input.x, input.y, lane * 24 + 16)));
    float2 seed = (float2)(xy.y, uv.x);
    float2 a = xy, b = uv, c = seed;

    REPEAT_64(
        accum.x = fma(xy.x, xy.y, accum.x);
        accum.y = fma(uv.x, uv.y, accum.y);
        a.x = fma(xy.x, xy.y, a.x);
        a.y = fma(uv.x, uv.y, a.y);
        b.x = fma(xy.x, xy.y, b.x);
        b.y = fma(uv.x, uv.y, b.y);
        c.x = fma(xy.x, xy.y, c.x);
        c.y = fma(uv.x, uv.y, c.y);)
    accum = ((accum + a) + (b + c)) - ((xy + uv) + seed);

    uint2 bits = as_uint2(accum);
    nir_dma_st_pco(1, nir_uadd64_32(output.x, output.y, lane * 8), bits.x, bits.y);
}
