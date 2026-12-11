/* SPDX-License-Identifier: MIT
 * Cooperative local-memory exact int8 x int8 GEMM -> exact int64 output.
 * Workgroup: 8x4 (32 lanes), 4x4 register tile per lane -> 16x32 outputs/WG.
 * Every signed int8 [-128, +127] is bit-exact in IEEE-754 binary16 (exact
 * integer range [-2048, +2048]), so operands are packed as binary16 pairs
 * (SS_GPU_LAYOUT_LMEM_16X32_F16_PACKED), cooperatively staged in 384 words
 * of common store with coalesced ld.4 loads (zero ld.16, 3.0 words/lane and
 * 0.75 WDF per 64 MACs), unpacked via unpck.f16f16, accumulated in exact
 * FP32 dual-issue chunks of at most 1,024 terms (64 * 16: 1024*128^2 = 2^24),
 * and reduced into exact signed 64-bit sums. */
#include "pco/usclib/libcl.h"

float2 nir_unpack_half_2x16(uint x);

#define LD_LU4(base, off, c) (*(__local uint4 *)((__local uchar *)(base) + ((off) + (c))))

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

#define H4x4(aw0, aw1, bw0, bw1, c0, c1, c2, c3) do { \
    float2 a01 = nir_unpack_half_2x16(aw0); float2 a23 = nir_unpack_half_2x16(aw1); \
    float2 b01 = nir_unpack_half_2x16(bw0); float2 b23 = nir_unpack_half_2x16(bw1); \
    c0.x = fma(a01.x, b01.x, c0.x); c1.x = fma(a01.y, b01.x, c1.x); \
    c2.x = fma(a23.x, b01.x, c2.x); c3.x = fma(a23.y, b01.x, c3.x); \
    c0.y = fma(a01.x, b01.y, c0.y); c1.y = fma(a01.y, b01.y, c1.y); \
    c2.y = fma(a23.x, b01.y, c2.y); c3.y = fma(a23.y, b01.y, c3.y); \
    c0.z = fma(a01.x, b23.x, c0.z); c1.z = fma(a01.y, b23.x, c1.z); \
    c2.z = fma(a23.x, b23.x, c2.z); c3.z = fma(a23.y, b23.x, c3.z); \
    c0.w = fma(a01.x, b23.y, c0.w); c1.w = fma(a01.y, b23.y, c1.w); \
    c2.w = fma(a23.x, b23.y, c2.w); c3.w = fma(a23.y, b23.y, c3.w); \
} while (0)

#define HPAIR4(av, bv, c0, c1, c2, c3) do { \
    H4x4((av).x, (av).y, (bv).x, (bv).y, c0, c1, c2, c3); \
    H4x4((av).z, (av).w, (bv).z, (bv).w, c0, c1, c2, c3); \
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
    uint lane = ly * 8u + lx;
    uint loff = (lane * 16u) & 0x1ffu;
    uint aoff = (ly * 16u) & 0x3fu;
    uint boff = (lx * 16u) & 0x7fu;

    uint2 a_ptr = nir_uadd64_32(ptrs.x, ptrs.y, gy * (k_blocks * 512u) + lane * 16u);
    uint2 b_ptr = nir_uadd64_32(ptrs.z, ptrs.w, gx * (k_blocks * 1024u) + lane * 16u);

    __local uint4 ta[32];
    __local uint4 tb0[32];
    __local uint4 tb1[32];
    uint4 lo0 = (uint4)0, lo1 = (uint4)0, lo2 = (uint4)0, lo3 = (uint4)0;
    int4 up0 = (int4)0, up1 = (int4)0, up2 = (int4)0, up3 = (int4)0;

    for (uint chunk = 0; chunk < k_blocks; chunk += CHUNK_BLOCKS16) {
        float4 c0 = (float4)0.0f, c1 = (float4)0.0f, c2 = (float4)0.0f, c3 = (float4)0.0f;
        uint end = min(k_blocks, chunk + CHUNK_BLOCKS16);
        for (uint kb = chunk; kb < end; ++kb) {
            uint2 bhi = nir_uadd64_32(b_ptr.x, b_ptr.y, 512u);
            uint4 a_ld = nir_dma_ld_pco(4, a_ptr);
            uint4 b0_ld = nir_dma_ld_pco(4, b_ptr);
            uint4 b1_ld = nir_dma_ld_pco(4, bhi);
            a_ptr = nir_uadd64_32(a_ptr.x, a_ptr.y, 512u);
            b_ptr = nir_uadd64_32(b_ptr.x, b_ptr.y, 1024u);

            LD_LU4(ta, loff, 0u) = a_ld;
            LD_LU4(tb0, loff, 0u) = b0_ld;
            LD_LU4(tb1, loff, 0u) = b1_ld;
            barrier(CLK_LOCAL_MEM_FENCE);

            uint4 a0 = LD_LU4(ta, aoff, 0u),   a1 = LD_LU4(ta, aoff, 64u);
            uint4 b0 = LD_LU4(tb0, boff, 0u),  b1 = LD_LU4(tb0, boff, 128u);
            HPAIR4(a0, b0, c0, c1, c2, c3); HPAIR4(a1, b1, c0, c1, c2, c3);
            a0 = LD_LU4(ta, aoff, 128u); a1 = LD_LU4(ta, aoff, 192u);
            b0 = LD_LU4(tb0, boff, 256u); b1 = LD_LU4(tb0, boff, 384u);
            HPAIR4(a0, b0, c0, c1, c2, c3); HPAIR4(a1, b1, c0, c1, c2, c3);
            a0 = LD_LU4(ta, aoff, 256u); a1 = LD_LU4(ta, aoff, 320u);
            b0 = LD_LU4(tb1, boff, 0u);  b1 = LD_LU4(tb1, boff, 128u);
            HPAIR4(a0, b0, c0, c1, c2, c3); HPAIR4(a1, b1, c0, c1, c2, c3);
            a0 = LD_LU4(ta, aoff, 384u); a1 = LD_LU4(ta, aoff, 448u);
            b0 = LD_LU4(tb1, boff, 256u); b1 = LD_LU4(tb1, boff, 384u);
            HPAIR4(a0, b0, c0, c1, c2, c3); HPAIR4(a1, b1, c0, c1, c2, c3);
            barrier(CLK_LOCAL_MEM_FENCE);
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

    uint row0 = gy * 16u + ly * 4u;
    uint col0 = gx * 32u + lx * 4u;
    store_i64_row4(out_base, row0 + 0u, M, col0, N, out_stride, lo0, up0);
    store_i64_row4(out_base, row0 + 1u, M, col0, N, out_stride, lo1, up1);
    store_i64_row4(out_base, row0 + 2u, M, col0, N, out_stride, lo2, up2);
    store_i64_row4(out_base, row0 + 3u, M, col0, N, out_stride, lo3, up3);
}
