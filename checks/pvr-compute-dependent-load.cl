/* SPDX-License-Identifier: MIT */
#include "pco/usclib/libcl.h"

KERNEL(32)
cs_dependent_load_common(void)
{
    uint2 input = (uint2)(nir_load_vtxin_pco(1, 0), nir_load_vtxin_pco(1, 1));
    uint2 output = (uint2)(nir_load_vtxin_pco(1, 2), nir_load_vtxin_pco(1, 3));
    uint lane = get_group_id(0) * 32 + get_local_id(0);
    uint first = nir_dma_ld_pco(1, nir_uadd64_32(input.x, input.y, lane * 4));
    uint second = nir_dma_ld_pco(1, nir_uadd64_32(input.x, input.y, first & 60));
    nir_dma_st_pco(1, nir_uadd64_32(output.x, output.y, lane * 8), first, second);
}
