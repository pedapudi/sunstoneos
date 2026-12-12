/* SPDX-License-Identifier: MIT
 * Vectorized elementwise FMA: y[i] = a[i] * x[i] + b[i]
 * Workgroup: 32x1, 8 FP32 elements per lane (256 elements = 1 KiB per WG).
 * Operands are pre-padded once to 256-element multiples by ss_gpu_elemwise_pack
 * (SS_GPU_LAYOUT_F32), eliminating tail branches inside the compute path.
 * All 8 FMADs are independent and pair into 4 dual-issue FMAD groups. */
#include "pco/usclib/libcl.h"

KERNEL2D(32, 1)
cs_gpu_layout_elemwise_fma_f32_common(void)
{
    uint2 args = (uint2)(nir_load_vtxin_pco(1, 0), nir_load_vtxin_pco(1, 1));
    uint2 y_base = (uint2)(nir_load_vtxin_pco(1, 2), nir_load_vtxin_pco(1, 3));
    /* bindings 1..3: a, x, b (24 bytes) */
    uint4 ptr01 = nir_dma_ld_pco(4, args);
    uint2 ptr2 = nir_dma_ld_pco(2, nir_uadd64_32(args.x, args.y, 16u));

    uint lane = get_group_id(0) * 32u + get_local_id(0);
    uint off0 = lane * 32u;
    uint off1 = off0 + 16u;

    float4 a0 = as_float4(nir_dma_ld_pco(4, nir_uadd64_32(ptr01.x, ptr01.y, off0)));
    float4 x0 = as_float4(nir_dma_ld_pco(4, nir_uadd64_32(ptr01.z, ptr01.w, off0)));
    float4 b0 = as_float4(nir_dma_ld_pco(4, nir_uadd64_32(ptr2.x, ptr2.y, off0)));
    float4 a1 = as_float4(nir_dma_ld_pco(4, nir_uadd64_32(ptr01.x, ptr01.y, off1)));
    float4 x1 = as_float4(nir_dma_ld_pco(4, nir_uadd64_32(ptr01.z, ptr01.w, off1)));
    float4 b1 = as_float4(nir_dma_ld_pco(4, nir_uadd64_32(ptr2.x, ptr2.y, off1)));

    float r0 = fma(a0.x, x0.x, b0.x);
    float r1 = fma(a0.y, x0.y, b0.y);
    float r2 = fma(a0.z, x0.z, b0.z);
    float r3 = fma(a0.w, x0.w, b0.w);
    float r4 = fma(a1.x, x1.x, b1.x);
    float r5 = fma(a1.y, x1.y, b1.y);
    float r6 = fma(a1.z, x1.z, b1.z);
    float r7 = fma(a1.w, x1.w, b1.w);

    nir_dma_st_pco(0, nir_uadd64_32(y_base.x, y_base.y, off0 + 0u), as_uint(r0), as_uint(r1));
    nir_dma_st_pco(0, nir_uadd64_32(y_base.x, y_base.y, off0 + 8u), as_uint(r2), as_uint(r3));
    nir_dma_st_pco(0, nir_uadd64_32(y_base.x, y_base.y, off1 + 0u), as_uint(r4), as_uint(r5));
    nir_dma_st_pco(0, nir_uadd64_32(y_base.x, y_base.y, off1 + 8u), as_uint(r6), as_uint(r7));
}
