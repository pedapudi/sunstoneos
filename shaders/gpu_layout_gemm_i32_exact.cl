/* SPDX-License-Identifier: MIT
 * Pre-tiled exact int16 x int8 (and int8 x int8) GEMM -> exact int64 output.
 * Workgroup: 8x4 (32 lanes), 4x4 register tile per lane -> 16x32 outputs/WG.
 * Operands are pre-converted to native 32-bit signed integers and pre-tiled
 * by ss_gpu_gemm_pack_{a,b} (SS_GPU_LAYOUT_I32). Inner chunks span at most
 * 496 terms (31 * 16: 496 * 32768 * 128 = 2,080,374,784 < 2^31) before
 * exact signed 64-bit reduction, matching CPU int64 arithmetic across the
 * full int16 x int8 range including the +2^31 boundary at K = 512. */
#include "pco/usclib/libcl.h"

enum {
    CHUNK_BLOCKS16 = 31u, /* 31 * 16 = 496 terms per overflow-free int32 chunk */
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

#define IK4_PANEL(ap, bp, off, s0, s1, s2, s3) do { \
    int16 a = as_int16(nir_dma_ld_pco(16, nir_uadd64_32((ap).x, (ap).y, (off)))); \
    int16 b = as_int16(nir_dma_ld_pco(16, nir_uadd64_32((bp).x, (bp).y, (off)))); \
    IMAD_STEP_4x4(a.s0123, b.s0123, s0, s1, s2, s3); \
    IMAD_STEP_4x4(a.s4567, b.s4567, s0, s1, s2, s3); \
    IMAD_STEP_4x4(a.s89ab, b.s89ab, s0, s1, s2, s3); \
    IMAD_STEP_4x4(a.scdef, b.scdef, s0, s1, s2, s3); \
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
    uint m_blk = gy * 4u + ly;
    uint n_blk = gx * 8u + lx;

    uint panel_bytes = k_blocks * 256u;
    uint2 a_ptr = nir_uadd64_32(ptrs.x, ptrs.y, m_blk * panel_bytes);
    uint2 b_ptr = nir_uadd64_32(ptrs.z, ptrs.w, n_blk * panel_bytes);

    uint4 lo0 = (uint4)0, lo1 = (uint4)0, lo2 = (uint4)0, lo3 = (uint4)0;
    int4 up0 = (int4)0, up1 = (int4)0, up2 = (int4)0, up3 = (int4)0;

    for (uint chunk = 0; chunk < k_blocks; chunk += CHUNK_BLOCKS16) {
        int4 s0 = (int4)0, s1 = (int4)0, s2 = (int4)0, s3 = (int4)0;
        uint end = min(k_blocks, chunk + CHUNK_BLOCKS16);
        for (uint kb = chunk; kb < end; ++kb) {
            IK4_PANEL(a_ptr, b_ptr, 0u, s0, s1, s2, s3);
            IK4_PANEL(a_ptr, b_ptr, 64u, s0, s1, s2, s3);
            IK4_PANEL(a_ptr, b_ptr, 128u, s0, s1, s2, s3);
            IK4_PANEL(a_ptr, b_ptr, 192u, s0, s1, s2, s3);
            a_ptr = nir_uadd64_32(a_ptr.x, a_ptr.y, 256u);
            b_ptr = nir_uadd64_32(b_ptr.x, b_ptr.y, 256u);
        }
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
