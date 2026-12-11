/* SPDX-License-Identifier: MIT */
#include "pco/usclib/libcl.h"

/* Each lane reads {a, b, x, y, u, v} and writes {a + 256*x*y, b + 256*u*v}.
 * The reference uses small integral floats so every intermediate is exact. */
KERNEL(32)
cs_fp32_throughput_common(void)
{
    uint2 input = (uint2)(nir_load_vtxin_pco(1, 0), nir_load_vtxin_pco(1, 1));
    uint2 output = (uint2)(nir_load_vtxin_pco(1, 2), nir_load_vtxin_pco(1, 3));
    uint lane = get_group_id(0) * 32 + get_local_id(0);
    float2 accum = as_float2(nir_dma_ld_pco(2, nir_uadd64_32(input.x, input.y, lane * 24)));
    float2 xy = as_float2(nir_dma_ld_pco(2, nir_uadd64_32(input.x, input.y, lane * 24 + 8)));
    float2 uv = as_float2(nir_dma_ld_pco(2, nir_uadd64_32(input.x, input.y, lane * 24 + 16)));

    #pragma unroll 1
    for (uint block = 0; block < 32; ++block) {
        #pragma unroll
        for (uint step = 0; step < 8; ++step) {
            accum.x = fma(xy.x, xy.y, accum.x);
            accum.y = fma(uv.x, uv.y, accum.y);
        }
    }

    uint2 bits = as_uint2(accum);
    nir_dma_st_pco(1, nir_uadd64_32(output.x, output.y, lane * 8), bits.x, bits.y);
}
