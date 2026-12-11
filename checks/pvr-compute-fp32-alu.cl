/* SPDX-License-Identifier: MIT */
#include "pco/usclib/libcl.h"

#define REPEAT_4(...) __VA_ARGS__ __VA_ARGS__ __VA_ARGS__ __VA_ARGS__
#define REPEAT_16(...) REPEAT_4(REPEAT_4(__VA_ARGS__))
#define REPEAT_32(...) REPEAT_16(__VA_ARGS__) REPEAT_16(__VA_ARGS__)

/* Register-only ALU-bound FP32 benchmark: 8 independent accumulators (four
 * dual-FMAD pairs, 3 independent groups between updates of the same physical
 * register) across 16 outer iterations x 32 unrolled steps = 4,096 MACs/lane
 * (2,048 per output channel). Every intermediate product and partial sum stays
 * exact in IEEE-754 binary32 for the fixture's small integral inputs.
 * Each lane reads {a, b, x, y, u, v} and writes {a + 2048*x*y, b + 2048*u*v}. */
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

    #pragma unroll 1
    for (uint block = 0; block < 16; ++block) {
        REPEAT_32(
            accum.x = fma(xy.x, xy.y, accum.x);
            accum.y = fma(uv.x, uv.y, accum.y);
            a.x = fma(xy.x, xy.y, a.x);
            a.y = fma(uv.x, uv.y, a.y);
            b.x = fma(xy.x, xy.y, b.x);
            b.y = fma(uv.x, uv.y, b.y);
            c.x = fma(xy.x, xy.y, c.x);
            c.y = fma(uv.x, uv.y, c.y);)
    }
    accum = ((accum + a) + (b + c)) - ((xy + uv) + seed);

    uint2 bits = as_uint2(accum);
    nir_dma_st_pco(1, nir_uadd64_32(output.x, output.y, lane * 8), bits.x, bits.y);
}
