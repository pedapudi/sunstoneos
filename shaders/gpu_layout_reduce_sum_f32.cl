/* SPDX-License-Identifier: MIT
 * Row-wise cooperative FP32 sum reduction: out[row] = sum_c in[row, c]
 * Workgroup: 32x1 (one workgroup per row). Each lane reduces 4 elements per
 * 128-element chunk with 4 independent accumulators (enabling dual-issue
 * FADD pairing), then combines all 32 lanes through a 32-word common-store
 * tree reduction. Rows are zero-padded once to 128-element multiples by
 * ss_gpu_reduce_pack (SS_GPU_LAYOUT_F32, SS_GPU_REDUCE_SUM). */
#include "pco/usclib/libcl.h"

KERNEL2D(32, 1)
cs_gpu_layout_reduce_sum_f32_common(void)
{
    uint2 args = (uint2)(nir_load_vtxin_pco(1, 0), nir_load_vtxin_pco(1, 1));
    uint2 out_base = (uint2)(nir_load_vtxin_pco(1, 2), nir_load_vtxin_pco(1, 3));
    /* binding 1: input (8B), then struct ss_gpu_reduce_args (16B) */
    uint2 in_base = nir_dma_ld_pco(2, args);
    uint4 shape = nir_dma_ld_pco(4, nir_uadd64_32(args.x, args.y, 8u));
    uint chunks128 = shape.z, row_stride = shape.w;

    uint row = get_group_id(0);
    uint lane = get_local_id(0);
    uint2 ptr = nir_uadd64_32(in_base.x, in_base.y, row * row_stride + lane * 16u);

    float4 acc = (float4)0.0f;
    for (uint ch = 0; ch < chunks128; ++ch) {
        float4 v = as_float4(nir_dma_ld_pco(4, ptr));
        ptr = nir_uadd64_32(ptr.x, ptr.y, 512u);
        acc.x += v.x;
        acc.y += v.y;
        acc.z += v.z;
        acc.w += v.w;
    }

    __local float scratch[32];
    scratch[lane] = (acc.x + acc.y) + (acc.z + acc.w);
    barrier(CLK_LOCAL_MEM_FENCE);

    if (lane < 16u) scratch[lane] += scratch[lane + 16u];
    barrier(CLK_LOCAL_MEM_FENCE);
    if (lane < 8u) scratch[lane] += scratch[lane + 8u];
    barrier(CLK_LOCAL_MEM_FENCE);
    if (lane < 4u) scratch[lane] += scratch[lane + 4u];
    barrier(CLK_LOCAL_MEM_FENCE);
    if (lane < 2u) scratch[lane] += scratch[lane + 2u];
    barrier(CLK_LOCAL_MEM_FENCE);

    if (lane == 0u) {
        float total = scratch[0] + scratch[1];
        nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, row * 4u), as_uint(total));
    }
}
