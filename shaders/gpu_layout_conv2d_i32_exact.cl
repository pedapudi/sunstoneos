/* SPDX-License-Identifier: MIT
 * Direct pre-tiled exact int16 x int8 (and int8 x int8) 2D/1D Convolution -> int64.
 * Workgroup: 4x8 (32 lanes), 2 output pixels x 4 output channels per lane
 * (16 output pixels x 16 output channels per workgroup; keeps full-range
 * 64-bit accumulators spill-free in unified registers).
 * Input X is pre-converted to native int32 and halo-padded; filter W is
 * pre-tiled into 64-byte (4_cin x 4_cout) SLC panels (SS_GPU_LAYOUT_I32).
 * Each inner chunk spans at most 127 blocks of 4 channels (508 terms,
 * 508 * 32768 * 128 < 2^31) before reducing into exact signed 64-bit sums. */
#include "pco/usclib/libcl.h"

enum {
    CIN_CHUNK_BLOCKS = 127u, /* 127 * 4 = 508 overflow-free int16 x int8 terms */
};

static inline void store_i64_row4(uint2 out_base, uint p, uint m_out, uint col0, uint c_out,
                                  uint out_stride, uint4 lo, int4 up)
{
    if (p >= m_out)
        return;
    uint4 carry = as_uint4((as_uint4(up) << 8) > lo) & 1u;
    uint4 hi = as_uint4(up >> 24) + carry;
    uint row_off = p * out_stride + col0 * 8u;
    if (col0 + 0u < c_out) nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, row_off + 0u), lo.x, hi.x);
    if (col0 + 1u < c_out) nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, row_off + 8u), lo.y, hi.y);
    if (col0 + 2u < c_out) nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, row_off + 16u), lo.z, hi.z);
    if (col0 + 3u < c_out) nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, row_off + 24u), lo.w, hi.w);
}

#define IMAD_STEP_2x4(a0, a1, b, s0, s1) do { \
    s0.x += (a0) * (b).x; s1.x += (a1) * (b).x; \
    s0.y += (a0) * (b).y; s1.y += (a1) * (b).y; \
    s0.z += (a0) * (b).z; s1.z += (a1) * (b).z; \
    s0.w += (a0) * (b).w; s1.w += (a1) * (b).w; \
} while (0)

static inline uint pixel_x_off(uint p, uint m_out, uint w_out, uint stride_h_b, uint stride_w_b)
{
    uint pc = min(p, m_out - 1u);
    uint oh = pc / w_out;
    uint ow = pc - oh * w_out;
    return oh * stride_h_b + ow * stride_w_b;
}

KERNEL2D(4, 8)
cs_gpu_layout_conv2d_i32_exact_common(void)
{
    uint2 args = (uint2)(nir_load_vtxin_pco(1, 0), nir_load_vtxin_pco(1, 1));
    uint2 out_base = (uint2)(nir_load_vtxin_pco(1, 2), nir_load_vtxin_pco(1, 3));
    uint4 ptrs = nir_dma_ld_pco(4, args);
    uint4 a0 = nir_dma_ld_pco(4, nir_uadd64_32(args.x, args.y, 16u));
    uint4 a1 = nir_dma_ld_pco(4, nir_uadd64_32(args.x, args.y, 32u));
    uint4 a2 = nir_dma_ld_pco(4, nir_uadd64_32(args.x, args.y, 48u));
    uint4 a3 = nir_dma_ld_pco(4, nir_uadd64_32(args.x, args.y, 64u));

    uint m_out = a0.x * a0.y;
    uint kh_n = a1.x, kw_n = a1.y, cin_blocks = a1.z;
    uint dil_h_b = a2.w, dil_w_b = a3.x, w_nblk_b = a3.z;

    uint gx = get_group_id(0), gy = get_group_id(1);
    uint lx = get_local_id(0), ly = get_local_id(1);
    uint p0 = (gy * 8u + ly) * 2u;
    uint n_blk = gx * 4u + lx;

    uint xo0 = pixel_x_off(p0 + 0u, m_out, a0.y, a2.y, a2.z);
    uint xo1 = pixel_x_off(p0 + 1u, m_out, a0.y, a2.y, a2.z);

    uint2 w_ptr = nir_uadd64_32(ptrs.z, ptrs.w, n_blk * w_nblk_b);
    uint4 lo0 = (uint4)0, lo1 = (uint4)0;
    int4 up0 = (int4)0, up1 = (int4)0;

    uint kh_off = 0u;
    for (uint kh = 0; kh < kh_n; ++kh) {
        uint tap_off = kh_off;
        for (uint kw = 0; kw < kw_n; ++kw) {
            uint2 xp0 = nir_uadd64_32(ptrs.x, ptrs.y, xo0 + tap_off);
            uint2 xp1 = nir_uadd64_32(ptrs.x, ptrs.y, xo1 + tap_off);
            for (uint cchunk = 0; cchunk < cin_blocks; cchunk += CIN_CHUNK_BLOCKS) {
                int4 s0 = (int4)0, s1 = (int4)0;
                uint cend = min(cin_blocks, cchunk + CIN_CHUNK_BLOCKS);
                for (uint cb = cchunk; cb < cend; ++cb) {
                    int4 x0 = as_int4(nir_dma_ld_pco(4, xp0));
                    int4 x1 = as_int4(nir_dma_ld_pco(4, xp1));
                    int16 w = as_int16(nir_dma_ld_pco(16, w_ptr));
                    xp0 = nir_uadd64_32(xp0.x, xp0.y, 16u);
                    xp1 = nir_uadd64_32(xp1.x, xp1.y, 16u);
                    w_ptr = nir_uadd64_32(w_ptr.x, w_ptr.y, 64u);

                    IMAD_STEP_2x4(x0.x, x1.x, w.s0123, s0, s1);
                    IMAD_STEP_2x4(x0.y, x1.y, w.s4567, s0, s1);
                    IMAD_STEP_2x4(x0.z, x1.z, w.s89ab, s0, s1);
                    IMAD_STEP_2x4(x0.w, x1.w, w.scdef, s0, s1);
                }
                lo0 += as_uint4(s0); up0 += s0 >> 8;
                lo1 += as_uint4(s1); up1 += s1 >> 8;
            }
            tap_off += dil_w_b;
        }
        kh_off += dil_h_b;
    }

    uint4 ep = nir_dma_ld_pco(4, nir_uadd64_32(args.x, args.y, 16u));
    uint col0 = n_blk * 4u;
    store_i64_row4(out_base, p0 + 0u, ep.x * ep.y, col0, ep.z, ep.w, lo0, up0);
    store_i64_row4(out_base, p0 + 1u, ep.x * ep.y, col0, ep.z, ep.w, lo1, up1);
}
