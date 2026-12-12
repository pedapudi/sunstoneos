/* SPDX-License-Identifier: MIT
 * Direct pre-tiled exact int8 x int8 -> int64 GEMM via packed binary16 + FP32
 * chunked accumulation (zero barriers, zero local memory, zero ld.16).
 * Workgroup: 8x4 (32 lanes), 4x4 register tile per lane -> 16x32 outputs/WG.
 * Every signed int8 in [-128, 127] is exact in IEEE-754 binary16, and each
 * 1,024-term chunk satisfies |sum| <= 1024 * 128 * 128 = 2^24 (exact in FP32)
 * before folding into an exact 56-bit signed (lo, up) -> int64 output.
 * Uses 4-word ld.4 global loads (zero ld.16 stall, 8-task occupancy T=8).
 * Operands are pre-tiled by ss_gpu_gemm_pack_{a,b} (SS_GPU_LAYOUT_F16_PACKED). */
#include "pco/usclib/libcl.h"

float2 nir_unpack_half_2x16(uint x);

enum { CHUNK_BLOCKS16 = 64u }; /* 64 * 16 = 1024 terms: |sum| <= 2^24 exact in FP32 */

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

#define FMA_HPAIR(aw0, aw1, bw0, bw1, c0, c1, c2, c3) do { \
    float2 a01 = nir_unpack_half_2x16(aw0), a23 = nir_unpack_half_2x16(aw1); \
    float2 b01 = nir_unpack_half_2x16(bw0), b23 = nir_unpack_half_2x16(bw1); \
    c0.x = fma(a01.x, b01.x, c0.x); c1.x = fma(a01.y, b01.x, c1.x); \
    c2.x = fma(a23.x, b01.x, c2.x); c3.x = fma(a23.y, b01.x, c3.x); \
    c0.y = fma(a01.x, b01.y, c0.y); c1.y = fma(a01.y, b01.y, c1.y); \
    c2.y = fma(a23.x, b01.y, c2.y); c3.y = fma(a23.y, b01.y, c3.y); \
    c0.z = fma(a01.x, b23.x, c0.z); c1.z = fma(a01.y, b23.x, c1.z); \
    c2.z = fma(a23.x, b23.x, c2.z); c3.z = fma(a23.y, b23.x, c3.z); \
    c0.w = fma(a01.x, b23.y, c0.w); c1.w = fma(a01.y, b23.y, c1.w); \
    c2.w = fma(a23.x, b23.y, c2.w); c3.w = fma(a23.y, b23.y, c3.w); \
} while (0)

#define STEP4_F16(ap, bp, c0, c1, c2, c3) do { \
    uint4 a = nir_dma_ld_pco(4, (ap)); \
    uint4 b = nir_dma_ld_pco(4, (bp)); \
    (ap) = nir_uadd64_32((ap).x, (ap).y, 16u); \
    (bp) = nir_uadd64_32((bp).x, (bp).y, 16u); \
    FMA_HPAIR(a.x, a.y, b.x, b.y, c0, c1, c2, c3); \
    FMA_HPAIR(a.z, a.w, b.z, b.w, c0, c1, c2, c3); \
} while (0)

KERNEL2D(8, 4)
cs_gpu_layout_gemm_i8_f32_exact_common(void)
{
    uint2 args = (uint2)(nir_load_vtxin_pco(1, 0), nir_load_vtxin_pco(1, 1));
    uint2 out_base = (uint2)(nir_load_vtxin_pco(1, 2), nir_load_vtxin_pco(1, 3));
    uint4 ptrs = nir_dma_ld_pco(4, args);
    uint4 shape = nir_dma_ld_pco(4, nir_uadd64_32(args.x, args.y, 16u));
    uint k_blocks = shape.z; /* K_pad / 16 */

    uint gx = get_group_id(0), gy = get_group_id(1);
    uint lx = get_local_id(0), ly = get_local_id(1);
    uint panel_bytes = k_blocks * 128u;
    uint2 a_ptr = nir_uadd64_32(ptrs.x, ptrs.y, (gy * 4u + ly) * panel_bytes);
    uint2 b_ptr = nir_uadd64_32(ptrs.z, ptrs.w, (gx * 8u + lx) * panel_bytes);

    uint4 lo0 = (uint4)0, lo1 = (uint4)0, lo2 = (uint4)0, lo3 = (uint4)0;
    int4 up0 = (int4)0, up1 = (int4)0, up2 = (int4)0, up3 = (int4)0;

    for (uint chunk = 0; chunk < k_blocks; chunk += CHUNK_BLOCKS16) {
        float4 c0 = (float4)0.0f, c1 = (float4)0.0f, c2 = (float4)0.0f, c3 = (float4)0.0f;
        uint end = min(k_blocks, chunk + CHUNK_BLOCKS16);
        for (uint kb = chunk; kb < end; ++kb) {
            STEP4_F16(a_ptr, b_ptr, c0, c1, c2, c3);
            STEP4_F16(a_ptr, b_ptr, c0, c1, c2, c3);
            STEP4_F16(a_ptr, b_ptr, c0, c1, c2, c3);
            STEP4_F16(a_ptr, b_ptr, c0, c1, c2, c3);
            STEP4_F16(a_ptr, b_ptr, c0, c1, c2, c3);
            STEP4_F16(a_ptr, b_ptr, c0, c1, c2, c3);
            STEP4_F16(a_ptr, b_ptr, c0, c1, c2, c3);
            STEP4_F16(a_ptr, b_ptr, c0, c1, c2, c3);
        }
        int4 s0 = convert_int4_rte(c0), s1 = convert_int4_rte(c1);
        int4 s2 = convert_int4_rte(c2), s3 = convert_int4_rte(c3);
        lo0 += as_uint4(s0); up0 += s0 >> 8;
        lo1 += as_uint4(s1); up1 += s1 >> 8;
        lo2 += as_uint4(s2); up2 += s2 >> 8;
        lo3 += as_uint4(s3); up3 += s3 >> 8;
    }

    uint4 ep = nir_dma_ld_pco(4, nir_uadd64_32(args.x, args.y, 16u));
    uint row0 = gy * 16u + ly * 4u, col0 = gx * 32u + lx * 4u;
    store_i64_row4(out_base, row0 + 0u, ep.x, col0, ep.y, ep.w, lo0, up0);
    store_i64_row4(out_base, row0 + 1u, ep.x, col0, ep.y, ep.w, lo1, up1);
    store_i64_row4(out_base, row0 + 2u, ep.x, col0, ep.y, ep.w, lo2, up2);
    store_i64_row4(out_base, row0 + 3u, ep.x, col0, ep.y, ep.w, lo3, up3);
}
