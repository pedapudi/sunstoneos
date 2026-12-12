/* SPDX-License-Identifier: MIT */
#pragma OPENCL EXTENSION cl_khr_fp16 : enable
#include "pco/usclib/libcl.h"

/* Each lane reads packed half4 inputs {a, b, c} (24 bytes = 6 dwords for 12
 * binary16 scalars, half the storage of FP32), runs 16 vector FMAs over half4
 * (64 FP16 MACs per lane), and writes the packed half4 result (8 bytes). */
KERNEL(32)
cs_fp16_throughput_common(void)
{
    uint2 input = (uint2)(nir_load_vtxin_pco(1, 0), nir_load_vtxin_pco(1, 1));
    uint2 output = (uint2)(nir_load_vtxin_pco(1, 2), nir_load_vtxin_pco(1, 3));
    uint lane = get_group_id(0) * 32 + get_local_id(0);
    uint2 raw_a = nir_dma_ld_pco(2, nir_uadd64_32(input.x, input.y, lane * 24));
    uint2 raw_b = nir_dma_ld_pco(2, nir_uadd64_32(input.x, input.y, lane * 24 + 8));
    uint2 raw_c = nir_dma_ld_pco(2, nir_uadd64_32(input.x, input.y, lane * 24 + 16));
    half4 a = as_half4(raw_a);
    half4 b = as_half4(raw_b);
    half4 acc = as_half4(raw_c);

    #pragma unroll
    for (uint step = 0; step < 16; ++step)
        acc = a * b + acc;

    uint2 bits = as_uint2(acc);
    nir_dma_st_pco(1, nir_uadd64_32(output.x, output.y, lane * 8), bits.x, bits.y);
}
