/* SPDX-License-Identifier: MIT
 * Pre-tiled exact int8 x int8 GEMM using FP32 dual-issue FMADs -> exact int64.
 * Workgroup: 8x4 (32 lanes), 4x4 register tile per lane -> 16x32 outputs/WG.
 * Operands are int8 values pre-converted once to exact FP32 (SS_GPU_LAYOUT_F32).
 * Each inner chunk spans at most 1,024 terms (64 * 16: 1024 * 128 * 128 = 2^24,
 * exact in FP32 significand) and reduces exact integer sums into int64.
 * Unlocks dual-issue FP32 FMAD (32.256 GMAC/s peak) for exact int8 x int8. */
#include "pco/usclib/libcl.h"

enum {
    CHUNK_BLOCKS16 = 64u, /* 64 * 16 = 1,024 exact int8 x int8 terms per FP32 chunk */
};

static inline void store_i64_row4(uint2 out_base, uint row, uint M, uint col0, uint N,
                                  uint out_stride, uint4 lo, int4 up)
{
    if (row >= M)
        return;
    uint4 carry = as_uint4((as_uint4(up) << 8) > lo) & 1u;
    uint4 hi = as_uint4(up >> 24) + carry;
    uint row_off = row * out_stride + col0 * 8u;
    if (col0 + 0u < N) nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, row_off + 0u), lo.x, hi.x);
    if (col0 + 1u < N) nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, row_off + 8u), lo.y, hi.y);
    if (col0 + 2u < N) nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, row_off + 16u), lo.z, hi.z);
    if (col0 + 3u < N) nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, row_off + 24u), lo.w, hi.w);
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

#define K4_PANEL(ap, bp, off, c0, c1, c2, c3) do { \
    float16 a = as_float16(nir_dma_ld_pco(16, nir_uadd64_32((ap).x, (ap).y, (off)))); \
    float16 b = as_float16(nir_dma_ld_pco(16, nir_uadd64_32((bp).x, (bp).y, (off)))); \
    FMA_STEP_4x4(a.s0123, b.s0123, c0, c1, c2, c3); \
    FMA_STEP_4x4(a.s4567, b.s4567, c0, c1, c2, c3); \
    FMA_STEP_4x4(a.s89ab, b.s89ab, c0, c1, c2, c3); \
    FMA_STEP_4x4(a.scdef, b.scdef, c0, c1, c2, c3); \
} while (0)

KERNEL2D(8, 4)
cs_gpu_layout_gemm_i8_f32_exact_common(void)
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

    uint panel_bytes = k_blocks * 256u;
    uint2 a_ptr = nir_uadd64_32(ptrs.x, ptrs.y, m_blk * panel_bytes);
    uint2 b_ptr = nir_uadd64_32(ptrs.z, ptrs.w, n_blk * panel_bytes);

    uint4 lo0 = (uint4)0, lo1 = (uint4)0, lo2 = (uint4)0, lo3 = (uint4)0;
    int4 up0 = (int4)0, up1 = (int4)0, up2 = (int4)0, up3 = (int4)0;

    for (uint chunk = 0; chunk < k_blocks; chunk += CHUNK_BLOCKS16) {
        float4 c0 = (float4)0.0f, c1 = (float4)0.0f, c2 = (float4)0.0f, c3 = (float4)0.0f;
        uint end = min(k_blocks, chunk + CHUNK_BLOCKS16);
        for (uint kb = chunk; kb < end; ++kb) {
            K4_PANEL(a_ptr, b_ptr, 0u, c0, c1, c2, c3);
            K4_PANEL(a_ptr, b_ptr, 64u, c0, c1, c2, c3);
            K4_PANEL(a_ptr, b_ptr, 128u, c0, c1, c2, c3);
            K4_PANEL(a_ptr, b_ptr, 192u, c0, c1, c2, c3);
            a_ptr = nir_uadd64_32(a_ptr.x, a_ptr.y, 256u);
            b_ptr = nir_uadd64_32(b_ptr.x, b_ptr.y, 256u);
        }
        int4 s0 = convert_int4_rte(c0);
        int4 s1 = convert_int4_rte(c1);
        int4 s2 = convert_int4_rte(c2);
        int4 s3 = convert_int4_rte(c3);
        lo0 += as_uint4(s0); up0 += s0 >> 8;
        lo1 += as_uint4(s1); up1 += s1 >> 8;
        lo2 += as_uint4(s2); up2 += s2 >> 8;
        lo3 += as_uint4(s3); up3 += s3 >> 8;
    }

    uint row0 = m_blk * 4u;
    uint col0 = n_blk * 4u;
    store_i64_row4(out_base, row0 + 0u, M, col0, N, out_stride, lo0, up0);
    store_i64_row4(out_base, row0 + 1u, M, col0, N, out_stride, lo1, up1);
    store_i64_row4(out_base, row0 + 2u, M, col0, N, out_stride, lo2, up2);
    store_i64_row4(out_base, row0 + 3u, M, col0, N, out_stride, lo3, up3);
}
