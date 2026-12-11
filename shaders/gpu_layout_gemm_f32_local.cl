/* SPDX-License-Identifier: MIT
 * Cooperative local-memory 16x32 FP32 GEMM: C[M, N] = A[M, K] * B^T[K, N]
 * Workgroup: 8x4 (32 lanes), 4x4 register tile per lane -> 16x32 outputs/WG.
 * Uses 384 words of per-workgroup common store (128 A + 256 B) with coalesced
 * ld.4 loads and masked byte-offset addressing so PCO folds constant offsets
 * into cfN[idx0] (reusing idx0 across K-steps). Serves both as a low-register
 * 16x32 alternative and as a direct tile-size control against 32x32 gemm_f32.
 * Operands are pre-tiled by ss_gpu_gemm_pack_{a,b} (SS_GPU_LAYOUT_LMEM_F32). */
#include "pco/usclib/libcl.h"

#define LD_LF4(base, off, c) (*(__local float4 *)((__local uchar *)(base) + ((off) + (c))))

static inline void store_f32_row4(uint2 out_base, uint row, uint M, uint col0, uint N,
                                  uint out_stride, float4 v)
{
    if (row >= M)
        return;
    uint row_off = row * out_stride + col0 * 4u;
    uint4 u = as_uint4(v);
    if (col0 + 0u < N) nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, row_off + 0u), u.x);
    if (col0 + 1u < N) nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, row_off + 4u), u.y);
    if (col0 + 2u < N) nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, row_off + 8u), u.z);
    if (col0 + 3u < N) nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, row_off + 12u), u.w);
}

#define FMA_STEP_4x4(a, b, c0, c1, c2, c3) do { \
    c0.x = fma((a).x, (b).x, c0.x); c1.x = fma((a).y, (b).x, c1.x); \
    c2.x = fma((a).z, (b).x, c2.x); c3.x = fma((a).w, (b).x, c3.x); \
    c0.y = fma((a).x, (b).y, c0.y); c1.y = fma((a).y, (b).y, c1.y); \
    c2.y = fma((a).z, (b).y, c2.y); c3.y = fma((a).w, (b).y, c3.y); \
    c0.z = fma((a).x, (b).z, c0.z); c1.z = fma((a).y, (b).z, c1.z); \
    c2.z = fma((a).z, (b).z, c2.z); c3.z = fma((a).w, (b).z, c3.z); \
    c0.w = fma((a).x, (b).w, c0.w); c1.w = fma((a).y, (b).w, c1.w); \
    c2.w = fma((a).z, (b).w, c2.w); c3.w = fma((a).w, (b).w, c3.w); \
} while (0)

KERNEL2D(8, 4)
cs_gpu_layout_gemm_f32_local_common(void)
{
    uint2 args = (uint2)(nir_load_vtxin_pco(1, 0), nir_load_vtxin_pco(1, 1));
    uint2 out_base = (uint2)(nir_load_vtxin_pco(1, 2), nir_load_vtxin_pco(1, 3));
    uint4 ptrs = nir_dma_ld_pco(4, args);
    uint4 shape = nir_dma_ld_pco(4, nir_uadd64_32(args.x, args.y, 16u));
    uint M = shape.x, N = shape.y, k_tiles = shape.z, out_stride = shape.w;

    uint gx = get_group_id(0), gy = get_group_id(1);
    uint lx = get_local_id(0), ly = get_local_id(1);
    uint lane = ly * 8u + lx;
    uint loff = (lane * 16u) & 0x1ffu;
    uint aoff = (ly * 16u) & 0x3fu;
    uint boff = (lx * 16u) & 0x7fu;

    uint2 a_ptr = nir_uadd64_32(ptrs.x, ptrs.y, gy * (k_tiles * 512u) + lane * 16u);
    uint2 b_ptr = nir_uadd64_32(ptrs.z, ptrs.w, gx * (k_tiles * 1024u) + lane * 16u);

    __local float4 ta[32];
    __local float4 tb0[32];
    __local float4 tb1[32];
    float4 c0 = (float4)0.0f, c1 = (float4)0.0f, c2 = (float4)0.0f, c3 = (float4)0.0f;

    for (uint kt = 0; kt < k_tiles; ++kt) {
        uint2 b_hi = nir_uadd64_32(b_ptr.x, b_ptr.y, 512u);
        float4 a_ld = as_float4(nir_dma_ld_pco(4, a_ptr));
        float4 b_ld0 = as_float4(nir_dma_ld_pco(4, b_ptr));
        float4 b_ld1 = as_float4(nir_dma_ld_pco(4, b_hi));
        a_ptr = nir_uadd64_32(a_ptr.x, a_ptr.y, 512u);
        b_ptr = nir_uadd64_32(b_ptr.x, b_ptr.y, 1024u);

        LD_LF4(ta, loff, 0u) = a_ld;
        LD_LF4(tb0, loff, 0u) = b_ld0;
        LD_LF4(tb1, loff, 0u) = b_ld1;
        barrier(CLK_LOCAL_MEM_FENCE);

        float4 a0 = LD_LF4(ta, aoff, 0u),   a1 = LD_LF4(ta, aoff, 64u);
        float4 a2 = LD_LF4(ta, aoff, 128u), a3 = LD_LF4(ta, aoff, 192u);
        float4 b0 = LD_LF4(tb0, boff, 0u),  b1 = LD_LF4(tb0, boff, 128u);
        float4 b2 = LD_LF4(tb0, boff, 256u), b3 = LD_LF4(tb0, boff, 384u);
        FMA_STEP_4x4(a0, b0, c0, c1, c2, c3);
        FMA_STEP_4x4(a1, b1, c0, c1, c2, c3);
        FMA_STEP_4x4(a2, b2, c0, c1, c2, c3);
        FMA_STEP_4x4(a3, b3, c0, c1, c2, c3);

        a0 = LD_LF4(ta, aoff, 256u); a1 = LD_LF4(ta, aoff, 320u);
        a2 = LD_LF4(ta, aoff, 384u); a3 = LD_LF4(ta, aoff, 448u);
        b0 = LD_LF4(tb1, boff, 0u);  b1 = LD_LF4(tb1, boff, 128u);
        b2 = LD_LF4(tb1, boff, 256u); b3 = LD_LF4(tb1, boff, 384u);
        FMA_STEP_4x4(a0, b0, c0, c1, c2, c3);
        FMA_STEP_4x4(a1, b1, c0, c1, c2, c3);
        FMA_STEP_4x4(a2, b2, c0, c1, c2, c3);
        FMA_STEP_4x4(a3, b3, c0, c1, c2, c3);
        barrier(CLK_LOCAL_MEM_FENCE);
    }

    uint row0 = gy * 16u + ly * 4u;
    uint col0 = gx * 32u + lx * 4u;
    store_f32_row4(out_base, row0 + 0u, M, col0, N, out_stride, c0);
    store_f32_row4(out_base, row0 + 1u, M, col0, N, out_stride, c1);
    store_f32_row4(out_base, row0 + 2u, M, col0, N, out_stride, c2);
    store_f32_row4(out_base, row0 + 3u, M, col0, N, out_stride, c3);
}
