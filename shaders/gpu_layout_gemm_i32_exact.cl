/* SPDX-License-Identifier: MIT
 * Cooperative local-memory exact int16 x int8 (and int8 x int8) GEMM -> int64.
 * Workgroup: 8x4 (32 lanes), 4x4 register tile per lane -> 16x32 outputs/WG.
 * Uses 384 words of per-workgroup common store with coalesced ld.4 loads
 * (zero ld.16, 6.0 words/lane and 1.5 WDF per 64 MACs) and masked byte-offset
 * addressing for constant cfN[idx0] folding. Inner chunks span at most 496
 * terms (31 * 16: 496 * 32768 * 128 < 2^31) before exact int64 reduction.
 * Operands are pre-tiled by ss_gpu_gemm_pack_{a,b} (SS_GPU_LAYOUT_LMEM_16X32_I32). */
#include "pco/usclib/libcl.h"

#define LD_LI4(base, off, c) (*(__local int4 *)((__local uchar *)(base) + ((off) + (c))))

enum {
    CHUNK_BLOCKS8 = 62u, /* 62 * 8 = 496 terms per overflow-free int32 chunk */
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

#define IMAD_STEP_4x4(a, b, s0, s1, s2, s3) do { \
    s0.x += (a).x * (b).x; s1.x += (a).y * (b).x; s2.x += (a).z * (b).x; s3.x += (a).w * (b).x; \
    s0.y += (a).x * (b).y; s1.y += (a).y * (b).y; s2.y += (a).z * (b).y; s3.y += (a).w * (b).y; \
    s0.z += (a).x * (b).z; s1.z += (a).y * (b).z; s2.z += (a).z * (b).z; s3.z += (a).w * (b).z; \
    s0.w += (a).x * (b).w; s1.w += (a).y * (b).w; s2.w += (a).z * (b).w; s3.w += (a).w * (b).w; \
} while (0)

#define IK8_STAGE(ta, tb0, tb1, ap, bp, loff, aoff, boff, s0, s1, s2, s3) do { \
    uint2 bhi = nir_uadd64_32((bp).x, (bp).y, 512u); \
    int4 a_ld = as_int4(nir_dma_ld_pco(4, (ap))); \
    int4 b0_ld = as_int4(nir_dma_ld_pco(4, (bp))); \
    int4 b1_ld = as_int4(nir_dma_ld_pco(4, bhi)); \
    (ap) = nir_uadd64_32((ap).x, (ap).y, 512u); \
    (bp) = nir_uadd64_32((bp).x, (bp).y, 1024u); \
    LD_LI4((ta), (loff), 0u) = a_ld; \
    LD_LI4((tb0), (loff), 0u) = b0_ld; \
    LD_LI4((tb1), (loff), 0u) = b1_ld; \
    barrier(CLK_LOCAL_MEM_FENCE); \
    int4 a0 = LD_LI4((ta), (aoff), 0u),   a1 = LD_LI4((ta), (aoff), 64u); \
    int4 b0 = LD_LI4((tb0), (boff), 0u),  b1 = LD_LI4((tb0), (boff), 128u); \
    IMAD_STEP_4x4(a0, b0, s0, s1, s2, s3); IMAD_STEP_4x4(a1, b1, s0, s1, s2, s3); \
    a0 = LD_LI4((ta), (aoff), 128u); a1 = LD_LI4((ta), (aoff), 192u); \
    b0 = LD_LI4((tb0), (boff), 256u); b1 = LD_LI4((tb0), (boff), 384u); \
    IMAD_STEP_4x4(a0, b0, s0, s1, s2, s3); IMAD_STEP_4x4(a1, b1, s0, s1, s2, s3); \
    a0 = LD_LI4((ta), (aoff), 256u); a1 = LD_LI4((ta), (aoff), 320u); \
    b0 = LD_LI4((tb1), (boff), 0u);  b1 = LD_LI4((tb1), (boff), 128u); \
    IMAD_STEP_4x4(a0, b0, s0, s1, s2, s3); IMAD_STEP_4x4(a1, b1, s0, s1, s2, s3); \
    a0 = LD_LI4((ta), (aoff), 384u); a1 = LD_LI4((ta), (aoff), 448u); \
    b0 = LD_LI4((tb1), (boff), 256u); b1 = LD_LI4((tb1), (boff), 384u); \
    IMAD_STEP_4x4(a0, b0, s0, s1, s2, s3); IMAD_STEP_4x4(a1, b1, s0, s1, s2, s3); \
    barrier(CLK_LOCAL_MEM_FENCE); \
} while (0)

KERNEL2D(8, 4)
cs_gpu_layout_gemm_i32_exact_common(void)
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

    __local int4 ta[32];
    __local int4 tb0[32];
    __local int4 tb1[32];
    uint4 lo0 = (uint4)0, lo1 = (uint4)0, lo2 = (uint4)0, lo3 = (uint4)0;
    int4 up0 = (int4)0, up1 = (int4)0, up2 = (int4)0, up3 = (int4)0;

    for (uint chunk = 0; chunk < k_blocks; chunk += CHUNK_BLOCKS8) {
        int4 s0 = (int4)0, s1 = (int4)0, s2 = (int4)0, s3 = (int4)0;
        uint end = min(k_blocks, chunk + CHUNK_BLOCKS8);
        for (uint kb = chunk; kb < end; ++kb) {
            IK8_STAGE(ta, tb0, tb1, a_ptr, b_ptr, loff, aoff, boff, s0, s1, s2, s3);
        }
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
