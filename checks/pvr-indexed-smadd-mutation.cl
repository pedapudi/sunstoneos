/* SPDX-License-Identifier: MIT */
#include "pco/usclib/libcl.h"

KERNEL(32)
cs_indexed_smadd_mutation_common(void)
{
    uint2 input = (uint2)(nir_load_vtxin_pco(1, 0), nir_load_vtxin_pco(1, 1));
    uint2 output = (uint2)(nir_load_vtxin_pco(1, 2), nir_load_vtxin_pco(1, 3));
    uint lane = get_local_id(0);
    uint index = get_group_id(0) * 32 + lane;
    uint2 pair = nir_dma_ld_pco(2, nir_uadd64_32(input.x, input.y, index * 8));
    int value = (int)(pair.x & 65535u);
    int scale = (int)(pair.y & 255u);
    __local int tile[32];

    tile[lane] = value;
    barrier(CLK_LOCAL_MEM_FENCE);
    int before = tile[lane ^ 1u];

    barrier(CLK_LOCAL_MEM_FENCE);
    tile[lane] = value + 1;
    barrier(CLK_LOCAL_MEM_FENCE);
    int after = tile[lane ^ 1u];

    /* This MAC needs the value of the coefficient before the write. */
    int result = before * scale + after;
    nir_dma_st_pco(0, nir_uadd64_32(output.x, output.y, index * 4), as_uint(result));
}
