/* SPDX-License-Identifier: MIT
 * Direct cooperative local-memory exact INT32 2D/1D Convolution (16x32x8 WG tile).
 * Workgroup: 8x4 (32 lanes), 4 output pixels x 4 output channels per lane
 * (16 output pixels x 32 output channels per workgroup).
 * Uses 384 words of per-workgroup common store (128 X + 256 W) for a C_in=8
 * stage (128 MACs/lane/iter, halving barrier overhead from 2.0 to 1.0/64 MACs)
 * with 496-element exact int32 chunks folded into exact 56-bit signed (lo, up)
 * accumulators stored as int64.
 * Packed by ss_gpu_conv2d_pack_{input,filter}_direct (SS_GPU_LAYOUT_LMEM_16X32_I32). */
#include "pco/usclib/libcl.h"

#define LD_LI4(base, off, c) (*(__local int4 *)((__local uchar *)(base) + ((off) + (c))))

enum { CHUNK_BLOCKS8 = 62u }; /* 62 * 8 = 496: 496 * 32768 * 128 < 2^31 */

static inline uint pixel_x_off(uint m_idx, uint m_out, uint w_out, uint sh_b, uint sw_b)
{
    if (m_idx >= m_out)
        return 0u;
    return (m_idx / w_out) * sh_b + (m_idx % w_out) * sw_b;
}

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

#define ICPIX(TX, TW, xoff, boff, px, acc) do { \
    int4 p = LD_LI4(TX, xoff, px); \
    acc += p.x * LD_LI4(TW, boff,   0u); \
    acc += p.y * LD_LI4(TW, boff, 128u); \
    acc += p.z * LD_LI4(TW, boff, 256u); \
    acc += p.w * LD_LI4(TW, boff, 384u); \
} while (0)

#define ICSTEP(TX, TW, xoff, boff, kx, s0, s1, s2, s3) do { \
    ICPIX(TX, TW, xoff, boff, (kx) +  0u, s0); \
    ICPIX(TX, TW, xoff, boff, (kx) + 32u, s1); \
    ICPIX(TX, TW, xoff, boff, (kx) + 64u, s2); \
    ICPIX(TX, TW, xoff, boff, (kx) + 96u, s3); \
} while (0)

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
    uint loff = (lane * 16u) & 0x1ffu;
    uint xoff = (ly * 128u) & 0x1ffu;
    uint boff = (lx * 16u) & 0x7fu;

    uint xo = pixel_x_off(gy * 16u + (lane >> 1), m_out, a0.y, a2.y, a2.z) + (lane & 1u) * 16u;
    uint2 x_kh = nir_uadd64_32(ptrs.x, ptrs.y, xo);
    uint2 w_ptr = nir_uadd64_32(ptrs.z, ptrs.w, gx * w_wg_b + lane * 16u);

    __local int4 tx[32];
    __local int4 tw0[32];
    __local int4 tw1[32];
    uint4 lo0 = (uint4)0, lo1 = (uint4)0, lo2 = (uint4)0, lo3 = (uint4)0;
    int4 up0 = (int4)0, up1 = (int4)0, up2 = (int4)0, up3 = (int4)0;

    for (uint kh = 0; kh < kh_n; ++kh) {
        uint2 x_kw = x_kh;
        for (uint kw = 0; kw < kw_n; ++kw) {
            uint2 xp = x_kw;
            for (uint ch = 0; ch < cin_blocks; ch += CHUNK_BLOCKS8) {
                int4 s0 = (int4)0, s1 = (int4)0, s2 = (int4)0, s3 = (int4)0;
                uint end = min(cin_blocks, ch + CHUNK_BLOCKS8);
                for (uint cb = ch; cb < end; ++cb) {
                    LD_LI4(tx, loff, 0u) = as_int4(nir_dma_ld_pco(4, xp));
                    xp = nir_uadd64_32(xp.x, xp.y, 32u);
                    LD_LI4(tw0, loff, 0u) = as_int4(nir_dma_ld_pco(4, w_ptr));
                    w_ptr = nir_uadd64_32(w_ptr.x, w_ptr.y, 512u);
                    LD_LI4(tw1, loff, 0u) = as_int4(nir_dma_ld_pco(4, w_ptr));
                    w_ptr = nir_uadd64_32(w_ptr.x, w_ptr.y, 512u);
                    barrier(CLK_LOCAL_MEM_FENCE);
                    ICSTEP(tx, tw0, xoff, boff,  0u, s0, s1, s2, s3);
                    ICSTEP(tx, tw1, xoff, boff, 16u, s0, s1, s2, s3);
                    barrier(CLK_LOCAL_MEM_FENCE);
                }
                lo0 += as_uint4(s0); up0 += s0 >> 8;
                lo1 += as_uint4(s1); up1 += s1 >> 8;
                lo2 += as_uint4(s2); up2 += s2 >> 8;
                lo3 += as_uint4(s3); up3 += s3 >> 8;
            }
            x_kw = nir_uadd64_32(x_kw.x, x_kw.y, dil_w_b);
        }
        x_kh = nir_uadd64_32(x_kh.x, x_kh.y, dil_h_b);
    }

    uint4 ep = nir_dma_ld_pco(4, nir_uadd64_32(args.x, args.y, 16u));
    uint ep_m = ep.x * ep.y;
    uint row0 = get_group_id(1) * 16u + get_local_id(1) * 4u;
    uint col0 = get_group_id(0) * 32u + get_local_id(0) * 4u;
    store_i64_row4(out_base, row0 + 0u, ep_m, col0, ep.z, ep.w, lo0, up0);
    store_i64_row4(out_base, row0 + 1u, ep_m, col0, ep.z, ep.w, lo1, up1);
    store_i64_row4(out_base, row0 + 2u, ep_m, col0, ep.z, ep.w, lo2, up2);
    store_i64_row4(out_base, row0 + 3u, ep_m, col0, ep.z, ep.w, lo3, up3);
}
