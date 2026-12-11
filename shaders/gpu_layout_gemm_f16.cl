/* SPDX-License-Identifier: MIT
 * Cooperative local-memory packed binary16 GEMM (32x32x16 WG tile, 4x8/lane).
 * Workgroup: 4x8 (32 lanes), 32 FP32 accumulators per lane -> 32x32 outputs/WG.
 * Uses 512 words of per-workgroup common store (ta0, ta1, tb0, tb1) with
 * coalesced ld.4 global loads (zero ld.16, 2.0 words/lane and 0.5 WDF per 64
 * MACs) and masked byte-offset addressing for constant cfN[idx0] folding.
 * Single-stage K=16 (512 MACs/iter) keeps pristine and overlay compilations
 * spill-free while pairing 224/256 FMADs on overlay PCO.
 * Operands are pre-tiled by ss_gpu_gemm_pack_{a,b}
 * (SS_GPU_LAYOUT_LMEM_32X32_F16_PACKED). */
#include "pco/usclib/libcl.h"

float2 nir_unpack_half_2x16(uint x);

#define LD_LU4(base, off, c) (*(__local uint4 *)((__local uchar *)(base) + ((off) + (c))))

static inline void store_f32_row4(uint2 out_base, uint row, uint M, uint col0, uint N,
                                  uint out_stride, float4 v)
{
    if (row >= M)
        return;
    uint4 u = as_uint4(v);
    uint row_off = row * out_stride + col0 * 4u;
    if (col0 + 0u < N) nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, row_off + 0u), u.x);
    if (col0 + 1u < N) nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, row_off + 4u), u.y);
    if (col0 + 2u < N) nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, row_off + 8u), u.z);
    if (col0 + 3u < N) nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, row_off + 12u), u.w);
}

#define FMA4(c, s, b) do { \
    (c).x = fma((s), (b).x, (c).x); (c).y = fma((s), (b).y, (c).y); \
    (c).z = fma((s), (b).z, (c).z); (c).w = fma((s), (b).w, (c).w); \
} while (0)

#define FMA_H1(a01, a23, b01, b23, g01, g23, c0, c1, c2, c3, d0, d1, d2, d3) do { \
    float2 a01_ = (a01), a23_ = (a23), b01_ = (b01), b23_ = (b23), g01_ = (g01), g23_ = (g23); \
    float4 bf = (float4)(b01_.x, b01_.y, b23_.x, b23_.y); \
    float4 gf = (float4)(g01_.x, g01_.y, g23_.x, g23_.y); \
    FMA4(c0, a01_.x, bf); FMA4(d0, a01_.x, gf); \
    FMA4(c1, a01_.y, bf); FMA4(d1, a01_.y, gf); \
    FMA4(c2, a23_.x, bf); FMA4(d2, a23_.x, gf); \
    FMA4(c3, a23_.y, bf); FMA4(d3, a23_.y, gf); \
} while (0)

#define HSTEP(TA, TB, aoff, boff, ka, kb0, kb1, c0, c1, c2, c3, d0, d1, d2, d3) do { \
    uint4 av = LD_LU4(TA, aoff, ka); \
    uint4 b0 = LD_LU4(TB, boff, kb0); \
    FMA_H1(nir_unpack_half_2x16(av.x), nir_unpack_half_2x16(av.y), \
           nir_unpack_half_2x16(b0.x), nir_unpack_half_2x16(b0.y), \
           nir_unpack_half_2x16(b0.z), nir_unpack_half_2x16(b0.w), \
           c0, c1, c2, c3, d0, d1, d2, d3); \
    uint4 b1 = LD_LU4(TB, boff, kb1); \
    FMA_H1(nir_unpack_half_2x16(av.z), nir_unpack_half_2x16(av.w), \
           nir_unpack_half_2x16(b1.x), nir_unpack_half_2x16(b1.y), \
           nir_unpack_half_2x16(b1.z), nir_unpack_half_2x16(b1.w), \
           c0, c1, c2, c3, d0, d1, d2, d3); \
} while (0)

#define K8_BODY(TA, TB, aoff, boff, c0, c1, c2, c3, d0, d1, d2, d3) do { \
    HSTEP(TA, TB, aoff, boff,   0u,   0u,  64u, c0, c1, c2, c3, d0, d1, d2, d3); \
    HSTEP(TA, TB, aoff, boff, 128u, 128u, 192u, c0, c1, c2, c3, d0, d1, d2, d3); \
    HSTEP(TA, TB, aoff, boff, 256u, 256u, 320u, c0, c1, c2, c3, d0, d1, d2, d3); \
    HSTEP(TA, TB, aoff, boff, 384u, 384u, 448u, c0, c1, c2, c3, d0, d1, d2, d3); \
} while (0)

KERNEL2D(4, 8)
cs_gpu_layout_gemm_f16_common(void)
{
    uint2 args = (uint2)(nir_load_vtxin_pco(1, 0), nir_load_vtxin_pco(1, 1));
    uint2 out_base = (uint2)(nir_load_vtxin_pco(1, 2), nir_load_vtxin_pco(1, 3));
    uint4 ptrs = nir_dma_ld_pco(4, args);
    uint4 shape = nir_dma_ld_pco(4, nir_uadd64_32(args.x, args.y, 16u));

    uint M = shape.x;
    uint N = shape.y;
    uint k_blocks = shape.z; /* K_pad / 16 */
    uint out_stride = shape.w;

    uint gx = get_group_id(0), gy = get_group_id(1);
    uint lx = get_local_id(0), ly = get_local_id(1);
    uint lane = ly * 4u + lx;
    uint loff = (lane * 16u) & 0x1ffu;
    uint aoff = (ly * 16u) & 0x7fu;
    uint boff = (lx * 16u) & 0x3fu;

    uint2 a_ptr = nir_uadd64_32(ptrs.x, ptrs.y, gy * (k_blocks * 1024u) + lane * 16u);
    uint2 b_ptr = nir_uadd64_32(ptrs.z, ptrs.w, gx * (k_blocks * 1024u) + lane * 16u);

    __local uint4 ta0[32];
    __local uint4 ta1[32];
    __local uint4 tb0[32];
    __local uint4 tb1[32];
    float4 c0 = (float4)0.0f, c1 = (float4)0.0f, c2 = (float4)0.0f, c3 = (float4)0.0f;
    float4 d0 = (float4)0.0f, d1 = (float4)0.0f, d2 = (float4)0.0f, d3 = (float4)0.0f;

    for (uint kb = 0; kb < k_blocks; ++kb) {
        uint2 a1p = nir_uadd64_32(a_ptr.x, a_ptr.y, 512u);
        uint2 b1p = nir_uadd64_32(b_ptr.x, b_ptr.y, 512u);
        uint4 a0_ld = nir_dma_ld_pco(4, a_ptr);
        uint4 a1_ld = nir_dma_ld_pco(4, a1p);
        uint4 b0_ld = nir_dma_ld_pco(4, b_ptr);
        uint4 b1_ld = nir_dma_ld_pco(4, b1p);
        a_ptr = nir_uadd64_32(a_ptr.x, a_ptr.y, 1024u);
        b_ptr = nir_uadd64_32(b_ptr.x, b_ptr.y, 1024u);
        LD_LU4(ta0, loff, 0u) = a0_ld;
        LD_LU4(ta1, loff, 0u) = a1_ld;
        LD_LU4(tb0, loff, 0u) = b0_ld;
        LD_LU4(tb1, loff, 0u) = b1_ld;
        barrier(CLK_LOCAL_MEM_FENCE);
        K8_BODY(ta0, tb0, aoff, boff, c0, c1, c2, c3, d0, d1, d2, d3);
        K8_BODY(ta1, tb1, aoff, boff, c0, c1, c2, c3, d0, d1, d2, d3);
        barrier(CLK_LOCAL_MEM_FENCE);
    }

    uint row0 = gy * 32u + ly * 4u;
    uint col0 = gx * 32u + lx * 8u;
    store_f32_row4(out_base, row0 + 0u, M, col0, N, out_stride, c0);
    store_f32_row4(out_base, row0 + 1u, M, col0, N, out_stride, c1);
    store_f32_row4(out_base, row0 + 2u, M, col0, N, out_stride, c2);
    store_f32_row4(out_base, row0 + 3u, M, col0, N, out_stride, c3);
    store_f32_row4(out_base, row0 + 0u, M, col0 + 4u, N, out_stride, d0);
    store_f32_row4(out_base, row0 + 1u, M, col0 + 4u, N, out_stride, d1);
    store_f32_row4(out_base, row0 + 2u, M, col0 + 4u, N, out_stride, d2);
    store_f32_row4(out_base, row0 + 3u, M, col0 + 4u, N, out_stride, d3);
}
