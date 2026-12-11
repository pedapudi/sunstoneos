/* SPDX-License-Identifier: MIT
 * Pre-tiled packed FP16 GEMM (FP32 accumulation): C[M, N] = A[M, K] * B^T[K, N]
 * Workgroup: 8x4 (32 lanes), 4x4 register tile per lane -> 16x32 outputs/WG.
 * Operands are pre-converted and packed by ss_gpu_gemm_pack_{a,b}
 * (SS_GPU_LAYOUT_F16_PACKED): two adjacent rows/cols packed per uint32 word,
 * 8 K-steps x 2 words = 16 words (64 B = 1 SLC line) per micro-panel.
 * Achieves 5.33 MAC/byte unique DRAM traffic (above the 64.512 GMAC/s FP16
 * ridge point of 3.95 MAC/byte). Independent FMAD pairs enable dual-issue
 * today and direct packed FP16 lowering once Stream B lands. */
#include "pco/usclib/libcl.h"

float2 nir_unpack_half_2x16(uint x);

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

#define HSTEP_4x4(aw0, aw1, bw0, bw1, c0, c1, c2, c3) do { \
    float2 a01 = nir_unpack_half_2x16(aw0); \
    float2 a23 = nir_unpack_half_2x16(aw1); \
    float2 b01 = nir_unpack_half_2x16(bw0); \
    float2 b23 = nir_unpack_half_2x16(bw1); \
    c0.x = fma(a01.x, b01.x, c0.x); c1.x = fma(a01.y, b01.x, c1.x); \
    c2.x = fma(a23.x, b01.x, c2.x); c3.x = fma(a23.y, b01.x, c3.x); \
    c0.y = fma(a01.x, b01.y, c0.y); c1.y = fma(a01.y, b01.y, c1.y); \
    c2.y = fma(a23.x, b01.y, c2.y); c3.y = fma(a23.y, b01.y, c3.y); \
    c0.z = fma(a01.x, b23.x, c0.z); c1.z = fma(a01.y, b23.x, c1.z); \
    c2.z = fma(a23.x, b23.x, c2.z); c3.z = fma(a23.y, b23.x, c3.z); \
    c0.w = fma(a01.x, b23.y, c0.w); c1.w = fma(a01.y, b23.y, c1.w); \
    c2.w = fma(a23.x, b23.y, c2.w); c3.w = fma(a23.y, b23.y, c3.w); \
} while (0)

#define HK8_PANEL(ap, bp, off, c0, c1, c2, c3) do { \
    uint16 a = nir_dma_ld_pco(16, nir_uadd64_32((ap).x, (ap).y, (off))); \
    uint16 b = nir_dma_ld_pco(16, nir_uadd64_32((bp).x, (bp).y, (off))); \
    HSTEP_4x4(a.s0, a.s1, b.s0, b.s1, c0, c1, c2, c3); \
    HSTEP_4x4(a.s2, a.s3, b.s2, b.s3, c0, c1, c2, c3); \
    HSTEP_4x4(a.s4, a.s5, b.s4, b.s5, c0, c1, c2, c3); \
    HSTEP_4x4(a.s6, a.s7, b.s6, b.s7, c0, c1, c2, c3); \
    HSTEP_4x4(a.s8, a.s9, b.s8, b.s9, c0, c1, c2, c3); \
    HSTEP_4x4(a.sa, a.sb, b.sa, b.sb, c0, c1, c2, c3); \
    HSTEP_4x4(a.sc, a.sd, b.sc, b.sd, c0, c1, c2, c3); \
    HSTEP_4x4(a.se, a.sf, b.se, b.sf, c0, c1, c2, c3); \
} while (0)

KERNEL2D(8, 4)
cs_gpu_layout_gemm_f16_common(void)
{
    uint2 args = (uint2)(nir_load_vtxin_pco(1, 0), nir_load_vtxin_pco(1, 1));
    uint2 out_base = (uint2)(nir_load_vtxin_pco(1, 2), nir_load_vtxin_pco(1, 3));
    uint4 ptrs = nir_dma_ld_pco(4, args);
    uint4 shape = nir_dma_ld_pco(4, nir_uadd64_32(args.x, args.y, 16u));
    uint M = shape.x, N = shape.y, k_blocks = shape.z, out_stride = shape.w;

    uint gx = get_group_id(0), gy = get_group_id(1);
    uint lx = get_local_id(0), ly = get_local_id(1);
    uint m_blk = gy * 4u + ly;
    uint n_blk = gx * 8u + lx;

    uint panel_bytes = k_blocks * 128u;
    uint2 a_ptr = nir_uadd64_32(ptrs.x, ptrs.y, m_blk * panel_bytes);
    uint2 b_ptr = nir_uadd64_32(ptrs.z, ptrs.w, n_blk * panel_bytes);

    float4 c0 = (float4)0.0f, c1 = (float4)0.0f, c2 = (float4)0.0f, c3 = (float4)0.0f;

    for (uint kb = 0; kb < k_blocks; ++kb) {
        HK8_PANEL(a_ptr, b_ptr, 0u, c0, c1, c2, c3);
        HK8_PANEL(a_ptr, b_ptr, 64u, c0, c1, c2, c3);
        a_ptr = nir_uadd64_32(a_ptr.x, a_ptr.y, 128u);
        b_ptr = nir_uadd64_32(b_ptr.x, b_ptr.y, 128u);
    }

    uint row0 = m_blk * 4u;
    uint col0 = n_blk * 4u;
    store_f32_row4(out_base, row0 + 0u, M, col0, N, out_stride, c0);
    store_f32_row4(out_base, row0 + 1u, M, col0, N, out_stride, c1);
    store_f32_row4(out_base, row0 + 2u, M, col0, N, out_stride, c2);
    store_f32_row4(out_base, row0 + 3u, M, col0, N, out_stride, c3);
}
