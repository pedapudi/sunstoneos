/* SPDX-License-Identifier: MIT
 * Cooperative local-memory exact INT32 GEMM (16x32x8 WG tile, int16 x int8 -> int64).
 * Workgroup: 8x4 (32 lanes), 4x4 register tile per lane -> 16x32 outputs/WG.
 * Uses 384 words of per-workgroup common store (128 A + 256 B) with coalesced
 * ld.4 global loads, sequential store-to-local + epilogue reload for 8-task
 * occupancy (T=8), and 496-element chunks (62 * 8: 496 * 32768 * 128 < 2^31)
 * folded into an exact 56-bit signed (lo, up) accumulator stored as int64.
 * Operands are pre-tiled by ss_gpu_gemm_pack_{a,b} (SS_GPU_LAYOUT_LMEM_16X32_I32). */
#include "pco/usclib/libcl.h"

#define LD_LI4(base, off, c) (*(__local int4 *)((__local uchar *)(base) + ((off) + (c))))

enum { CHUNK_BLOCKS8 = 62u };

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

#define ISTEP(TA, TB, aoff, boff, ka, kb, s0, s1, s2, s3) do { \
    int4 a = LD_LI4(TA, aoff, ka); \
    int4 b = LD_LI4(TB, boff, kb); \
    s0 += a.x * b; s1 += a.y * b; s2 += a.z * b; s3 += a.w * b; \
} while (0)

KERNEL2D(8, 4)
cs_gpu_layout_gemm_i32_exact_common(void)
{
    uint2 args = (uint2)(nir_load_vtxin_pco(1, 0), nir_load_vtxin_pco(1, 1));
    uint2 out_base = (uint2)(nir_load_vtxin_pco(1, 2), nir_load_vtxin_pco(1, 3));
    uint4 ptrs = nir_dma_ld_pco(4, args);
    uint4 shape = nir_dma_ld_pco(4, nir_uadd64_32(args.x, args.y, 16u));
    uint k_blocks = shape.z; /* K_pad / 8 */

    uint gx = get_group_id(0), gy = get_group_id(1);
    uint lx = get_local_id(0), ly = get_local_id(1);
    uint lane = ly * 8u + lx;
    uint loff = (lane * 16u) & 0x1ffu;
    uint aoff = (ly * 16u) & 0x3fu;
    uint boff = (lx * 16u) & 0x7fu;

    uint2 a_ptr = nir_uadd64_32(ptrs.x, ptrs.y, gy * (k_blocks * 512u) + lane * 16u);
    uint2 b_ptr = nir_uadd64_32(ptrs.z, ptrs.w, gx * (k_blocks * 1024u) + lane * 16u);

    __local int4 ta[32];
    __local int4 tb0[32];
    __local int4 tb1[32];
    uint4 lo0 = (uint4)0, lo1 = (uint4)0, lo2 = (uint4)0, lo3 = (uint4)0;
    int4 up0 = (int4)0, up1 = (int4)0, up2 = (int4)0, up3 = (int4)0;

    for (uint chunk = 0; chunk < k_blocks; chunk += CHUNK_BLOCKS8) {
        int4 s0 = (int4)0, s1 = (int4)0, s2 = (int4)0, s3 = (int4)0;
        uint end = min(k_blocks, chunk + CHUNK_BLOCKS8);
        for (uint kb = chunk; kb < end; ++kb) {
            LD_LI4(ta, loff, 0u) = as_int4(nir_dma_ld_pco(4, a_ptr));
            a_ptr = nir_uadd64_32(a_ptr.x, a_ptr.y, 512u);
            LD_LI4(tb0, loff, 0u) = as_int4(nir_dma_ld_pco(4, b_ptr));
            b_ptr = nir_uadd64_32(b_ptr.x, b_ptr.y, 512u);
            LD_LI4(tb1, loff, 0u) = as_int4(nir_dma_ld_pco(4, b_ptr));
            b_ptr = nir_uadd64_32(b_ptr.x, b_ptr.y, 512u);
            barrier(CLK_LOCAL_MEM_FENCE);
            ISTEP(ta, tb0, aoff, boff,   0u,   0u, s0, s1, s2, s3);
            ISTEP(ta, tb0, aoff, boff,  64u, 128u, s0, s1, s2, s3);
            ISTEP(ta, tb0, aoff, boff, 128u, 256u, s0, s1, s2, s3);
            ISTEP(ta, tb0, aoff, boff, 192u, 384u, s0, s1, s2, s3);
            ISTEP(ta, tb1, aoff, boff, 256u,   0u, s0, s1, s2, s3);
            ISTEP(ta, tb1, aoff, boff, 320u, 128u, s0, s1, s2, s3);
            ISTEP(ta, tb1, aoff, boff, 384u, 256u, s0, s1, s2, s3);
            ISTEP(ta, tb1, aoff, boff, 448u, 384u, s0, s1, s2, s3);
            barrier(CLK_LOCAL_MEM_FENCE);
        }
        lo0 += as_uint4(s0); up0 += s0 >> 8;
        lo1 += as_uint4(s1); up1 += s1 >> 8;
        lo2 += as_uint4(s2); up2 += s2 >> 8;
        lo3 += as_uint4(s3); up3 += s3 >> 8;
    }

    uint4 ep = nir_dma_ld_pco(4, nir_uadd64_32(args.x, args.y, 16u));
    uint row0 = get_group_id(1) * 16u + get_local_id(1) * 4u;
    uint col0 = get_group_id(0) * 32u + get_local_id(0) * 4u;
    store_i64_row4(out_base, row0 + 0u, ep.x, col0, ep.y, ep.w, lo0, up0);
    store_i64_row4(out_base, row0 + 1u, ep.x, col0, ep.y, ep.w, lo1, up1);
    store_i64_row4(out_base, row0 + 2u, ep.x, col0, ep.y, ep.w, lo2, up2);
    store_i64_row4(out_base, row0 + 3u, ep.x, col0, ep.y, ep.w, lo3, up3);
}
