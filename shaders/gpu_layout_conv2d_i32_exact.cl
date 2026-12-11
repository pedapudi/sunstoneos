/* SPDX-License-Identifier: MIT
 * Direct cooperative local-memory exact int16 x int8 2D/1D Convolution -> int64.
 * Workgroup: 8x4 (32 lanes), 4 output pixels x 4 output channels per lane
 * (16 output pixels x 32 output channels per workgroup).
 * Uses 192 words of per-workgroup common store (64 X + 128 W) with ld.2 + ld.4
 * per 64 MACs/lane (zero ld.16, 6.0 words/lane and 2.0 WDFs per 64 MACs, down
 * from 48 words/lane and 6.0 WDFs) and masked byte-offset cfN[idx0] folding.
 * Inner chunks span at most 508 terms (127 * 4: 508 * 32768 * 128 < 2^31).
 * Packed by ss_gpu_conv2d_pack_{input,filter}_direct (SS_GPU_LAYOUT_LMEM_16X32_I32). */
#include "pco/usclib/libcl.h"

#define LD_LI2(base, off, c) (*(__local int2 *)((__local uchar *)(base) + ((off) + (c))))
#define LD_LI4(base, off, c) (*(__local int4 *)((__local uchar *)(base) + ((off) + (c))))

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

#define IMAD_4x4(a0, a1, a2, a3, b, s0, s1, s2, s3) do { \
    s0.x += (a0) * (b).x; s1.x += (a1) * (b).x; s2.x += (a2) * (b).x; s3.x += (a3) * (b).x; \
    s0.y += (a0) * (b).y; s1.y += (a1) * (b).y; s2.y += (a2) * (b).y; s3.y += (a3) * (b).y; \
    s0.z += (a0) * (b).z; s1.z += (a1) * (b).z; s2.z += (a2) * (b).z; s3.z += (a3) * (b).z; \
    s0.w += (a0) * (b).w; s1.w += (a1) * (b).w; s2.w += (a2) * (b).w; s3.w += (a3) * (b).w; \
} while (0)

static inline uint pixel_x_off(uint p, uint m_out, uint w_out, uint stride_h_b, uint stride_w_b)
{
    uint pc = min(p, m_out - 1u);
    uint oh = pc / w_out;
    uint ow = pc - oh * w_out;
    return oh * stride_h_b + ow * stride_w_b;
}

KERNEL2D(8, 4)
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
    uint dil_h_b = a2.w, dil_w_b = a3.x, w_wg_b = a3.z;

    uint gx = get_group_id(0), gy = get_group_id(1);
    uint lx = get_local_id(0), ly = get_local_id(1);
    uint lane = ly * 8u + lx;
    uint xloff = (lane * 8u) & 0xffu;
    uint wloff = (lane * 16u) & 0x1ffu;
    uint xoff = (ly * 64u) & 0xffu;
    uint boff = (lx * 16u) & 0x7fu;

    uint xo = pixel_x_off(gy * 16u + (lane >> 1), m_out, a0.y, a2.y, a2.z) + (lane & 1u) * 8u;
    uint2 w_ptr = nir_uadd64_32(ptrs.z, ptrs.w, gx * w_wg_b + lane * 16u);

    __local int2 tx[32];
    __local int4 tw[32];
    uint4 lo0 = (uint4)0, lo1 = (uint4)0, lo2 = (uint4)0, lo3 = (uint4)0;
    int4 up0 = (int4)0, up1 = (int4)0, up2 = (int4)0, up3 = (int4)0;

    uint kh_off = 0u;
    for (uint kh = 0; kh < kh_n; ++kh) {
        uint tap_off = kh_off;
        for (uint kw = 0; kw < kw_n; ++kw) {
            uint2 xp = nir_uadd64_32(ptrs.x, ptrs.y, xo + tap_off);
            for (uint cchunk = 0; cchunk < cin_blocks; cchunk += CIN_CHUNK_BLOCKS) {
                int4 s0 = (int4)0, s1 = (int4)0, s2 = (int4)0, s3 = (int4)0;
                uint cend = min(cin_blocks, cchunk + CIN_CHUNK_BLOCKS);
                for (uint cb = cchunk; cb < cend; ++cb) {
                    int2 x_ld = as_int2(nir_dma_ld_pco(2, xp));
                    int4 w_ld = as_int4(nir_dma_ld_pco(4, w_ptr));
                    xp = nir_uadd64_32(xp.x, xp.y, 16u);
                    w_ptr = nir_uadd64_32(w_ptr.x, w_ptr.y, 512u);

                    LD_LI2(tx, xloff, 0u) = x_ld;
                    LD_LI4(tw, wloff, 0u) = w_ld;
                    barrier(CLK_LOCAL_MEM_FENCE);

                    int2 p0 = LD_LI2(tx, xoff, 0u),  p1 = LD_LI2(tx, xoff, 16u);
                    int2 p2 = LD_LI2(tx, xoff, 32u), p3 = LD_LI2(tx, xoff, 48u);
                    int4 b = LD_LI4(tw, boff, 0u);
                    IMAD_4x4(p0.x, p1.x, p2.x, p3.x, b, s0, s1, s2, s3);
                    b = LD_LI4(tw, boff, 128u);
                    IMAD_4x4(p0.y, p1.y, p2.y, p3.y, b, s0, s1, s2, s3);

                    p0 = LD_LI2(tx, xoff, 8u);  p1 = LD_LI2(tx, xoff, 24u);
                    p2 = LD_LI2(tx, xoff, 40u); p3 = LD_LI2(tx, xoff, 56u);
                    b = LD_LI4(tw, boff, 256u);
                    IMAD_4x4(p0.x, p1.x, p2.x, p3.x, b, s0, s1, s2, s3);
                    b = LD_LI4(tw, boff, 384u);
                    IMAD_4x4(p0.y, p1.y, p2.y, p3.y, b, s0, s1, s2, s3);
                    barrier(CLK_LOCAL_MEM_FENCE);
                }
                lo0 += as_uint4(s0); up0 += s0 >> 8;
                lo1 += as_uint4(s1); up1 += s1 >> 8;
                lo2 += as_uint4(s2); up2 += s2 >> 8;
                lo3 += as_uint4(s3); up3 += s3 >> 8;
            }
            tap_off += dil_w_b;
        }
        kh_off += dil_h_b;
    }

    uint4 ep = nir_dma_ld_pco(4, nir_uadd64_32(args.x, args.y, 16u));
    uint ep_m = ep.x * ep.y;
    uint row0 = gy * 16u + ly * 4u;
    uint col0 = gx * 32u + lx * 4u;
    store_i64_row4(out_base, row0 + 0u, ep_m, col0, ep.z, ep.w, lo0, up0);
    store_i64_row4(out_base, row0 + 1u, ep_m, col0, ep.z, ep.w, lo1, up1);
    store_i64_row4(out_base, row0 + 2u, ep_m, col0, ep.z, ep.w, lo2, up2);
    store_i64_row4(out_base, row0 + 3u, ep_m, col0, ep.z, ep.w, lo3, up3);
}
