/* SPDX-License-Identifier: MIT */
#include "pco/usclib/libcl.h"

KERNEL(32)
cs_queue_cache_publication(void)
{
    uint2 input = (uint2)(nir_load_vtxin_pco(1, 0), nir_load_vtxin_pco(1, 1));
    uint2 output = (uint2)(nir_load_vtxin_pco(1, 2), nir_load_vtxin_pco(1, 3));
    uint count = nir_load_vtxin_pco(1, 4);
    uint rounds = nir_load_vtxin_pco(1, 5);
    uint i = get_group_id(0) * 32 + get_local_id(0);
    if (i < count) {
        uint2 a = nir_uadd64_32(input.x, input.y, 4 * i);
        uint2 b = nir_uadd64_32(input.x, input.y, 4 * (count + i));
        uint value = nir_dma_ld_pco(1, a) + nir_dma_ld_pco(1, b);

        /* Keep the second job running without adding a data working set
         * large enough to evict the first job's output. */
        for (uint r = 0; r < rounds; ++r) {
            value ^= 0x9e3779b9u;
            value = (value << 5) | (value >> 27);
            value += r;
        }
        uint2 dest = nir_uadd64_32(output.x, output.y, 4 * i);
        nir_dma_st_pco(0, dest, value);
    }
}
