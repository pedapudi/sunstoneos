/* SPDX-License-Identifier: MIT
 * Direct cooperative local-memory FP32 2D/1D Convolution: Y[H_out, W_out, C_out]
 * Workgroup: 4x8 (32 lanes), 4 output pixels x 8 output channels per lane
 * (32 output pixels x 32 output channels per workgroup).
 * Uses 256 words of per-workgroup common store (128 X + 128 W) with 2 x ld.4
 * per 128 MACs/lane (zero ld.16, 4.0 words/lane and 1.0 WDF per 64 MACs, down
 * from 32 words/lane and 5.0 WDFs) and masked byte-offset cfN[idx0] folding.
 * Packed by ss_gpu_conv2d_pack_{input,filter}_direct (SS_GPU_LAYOUT_LMEM_32X32_F32). */
#include "pco/usclib/libcl.h"

#define LD_LF4(base, off, c) (*(__local float4 *)((__local uchar *)(base) + ((off) + (c))))

static inline void store_f32_row4(uint2 out_base, uint p, uint m_out, uint col0, uint c_out,
                                  uint out_stride, float4 v)
{
    if (p >= m_out)
        return;
    uint row_off = p * out_stride + col0 * 4u;
    uint4 u = as_uint4(v);
    if (col0 + 0u < c_out) nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, row_off + 0u), u.x);
    if (col0 + 1u < c_out) nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, row_off + 4u), u.y);
    if (col0 + 2u < c_out) nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, row_off + 8u), u.z);
    if (col0 + 3u < c_out) nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, row_off + 12u), u.w);
}

#define FMA_4x8(a, b0, b1, c0, c1, c2, c3, d0, d1, d2, d3) do { \
    c0.x = fma((a).x, (b0).x, c0.x); c1.x = fma((a).y, (b0).x, c1.x); \
    c2.x = fma((a).z, (b0).x, c2.x); c3.x = fma((a).w, (b0).x, c3.x); \
    c0.y = fma((a).x, (b0).y, c0.y); c1.y = fma((a).y, (b0).y, c1.y); \
    c2.y = fma((a).z, (b0).y, c2.y); c3.y = fma((a).w, (b0).y, c3.y); \
    c0.z = fma((a).x, (b0).z, c0.z); c1.z = fma((a).y, (b0).z, c1.z); \
    c2.z = fma((a).z, (b0).z, c2.z); c3.z = fma((a).w, (b0).z, c3.z); \
    c0.w = fma((a).x, (b0).w, c0.w); c1.w = fma((a).y, (b0).w, c1.w); \
    c2.w = fma((a).z, (b0).w, c2.w); c3.w = fma((a).w, (b0).w, c3.w); \
    d0.x = fma((a).x, (b1).x, d0.x); d1.x = fma((a).y, (b1).x, d1.x); \
    d2.x = fma((a).z, (b1).x, d2.x); d3.x = fma((a).w, (b1).x, d3.x); \
    d0.y = fma((a).x, (b1).y, d0.y); d1.y = fma((a).y, (b1).y, d1.y); \
    d2.y = fma((a).z, (b1).y, d2.y); d3.y = fma((a).w, (b1).y, d3.y); \
    d0.z = fma((a).x, (b1).z, d0.z); d1.z = fma((a).y, (b1).z, d1.z); \
    d2.z = fma((a).z, (b1).z, d2.z); d3.z = fma((a).w, (b1).z, d3.z); \
    d0.w = fma((a).x, (b1).w, d0.w); d1.w = fma((a).y, (b1).w, d1.w); \
    d2.w = fma((a).z, (b1).w, d2.w); d3.w = fma((a).w, (b1).w, d3.w); \
} while (0)

static inline uint pixel_x_off(uint p, uint m_out, uint w_out, uint stride_h_b, uint stride_w_b)
{
    uint pc = min(p, m_out - 1u);
    uint oh = pc / w_out;
    uint ow = pc - oh * w_out;
    return oh * stride_h_b + ow * stride_w_b;
}

KERNEL2D(4, 8)
cs_gpu_layout_conv2d_f32_common(void)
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
    uint lane = ly * 4u + lx;
    uint loff = (lane * 16u) & 0x1ffu;
    uint xoff = (ly * 64u) & 0x1ffu;
    uint boff = (lx * 16u) & 0x3fu;

    uint xo = pixel_x_off(gy * 32u + lane, m_out, a0.y, a2.y, a2.z);
    uint2 w_ptr = nir_uadd64_32(ptrs.z, ptrs.w, gx * w_wg_b + lane * 16u);

    __local float4 tx[32];
    __local float4 tw[32];
    float4 c0 = (float4)0.0f, c1 = (float4)0.0f, c2 = (float4)0.0f, c3 = (float4)0.0f;
    float4 d0 = (float4)0.0f, d1 = (float4)0.0f, d2 = (float4)0.0f, d3 = (float4)0.0f;

    uint kh_off = 0u;
    for (uint kh = 0; kh < kh_n; ++kh) {
        uint tap_off = kh_off;
        for (uint kw = 0; kw < kw_n; ++kw) {
            uint2 xp = nir_uadd64_32(ptrs.x, ptrs.y, xo + tap_off);
            for (uint cb = 0; cb < cin_blocks; ++cb) {
                float4 x_ld = as_float4(nir_dma_ld_pco(4, xp));
                float4 w_ld = as_float4(nir_dma_ld_pco(4, w_ptr));
                xp = nir_uadd64_32(xp.x, xp.y, 16u);
                w_ptr = nir_uadd64_32(w_ptr.x, w_ptr.y, 512u);

                LD_LF4(tx, loff, 0u) = x_ld;
                LD_LF4(tw, loff, 0u) = w_ld;
                barrier(CLK_LOCAL_MEM_FENCE);

                float4 p0 = LD_LF4(tx, xoff, 0u),  p1 = LD_LF4(tx, xoff, 16u);
                float4 p2 = LD_LF4(tx, xoff, 32u), p3 = LD_LF4(tx, xoff, 48u);
                float4 b0, b1;
                b0 = LD_LF4(tw, boff, 0u);   b1 = LD_LF4(tw, boff, 64u);
                FMA_4x8((float4)(p0.x, p1.x, p2.x, p3.x), b0, b1, c0, c1, c2, c3, d0, d1, d2, d3);
                b0 = LD_LF4(tw, boff, 128u); b1 = LD_LF4(tw, boff, 192u);
                FMA_4x8((float4)(p0.y, p1.y, p2.y, p3.y), b0, b1, c0, c1, c2, c3, d0, d1, d2, d3);
                b0 = LD_LF4(tw, boff, 256u); b1 = LD_LF4(tw, boff, 320u);
                FMA_4x8((float4)(p0.z, p1.z, p2.z, p3.z), b0, b1, c0, c1, c2, c3, d0, d1, d2, d3);
                b0 = LD_LF4(tw, boff, 384u); b1 = LD_LF4(tw, boff, 448u);
                FMA_4x8((float4)(p0.w, p1.w, p2.w, p3.w), b0, b1, c0, c1, c2, c3, d0, d1, d2, d3);
                barrier(CLK_LOCAL_MEM_FENCE);
            }
            tap_off += dil_w_b;
        }
        kh_off += dil_h_b;
    }

    uint4 ep = nir_dma_ld_pco(4, nir_uadd64_32(args.x, args.y, 16u));
    uint ep_m = ep.x * ep.y;
    uint row0 = gy * 32u + ly * 4u;
    uint col0 = gx * 32u + lx * 4u;
    store_f32_row4(out_base, row0 + 0u, ep_m, col0, ep.z, ep.w, c0);
    store_f32_row4(out_base, row0 + 1u, ep_m, col0, ep.z, ep.w, c1);
    store_f32_row4(out_base, row0 + 2u, ep_m, col0, ep.z, ep.w, c2);
    store_f32_row4(out_base, row0 + 3u, ep_m, col0, ep.z, ep.w, c3);
    store_f32_row4(out_base, row0 + 0u, ep_m, col0 + 16u, ep.z, ep.w, d0);
    store_f32_row4(out_base, row0 + 1u, ep_m, col0 + 16u, ep.z, ep.w, d1);
    store_f32_row4(out_base, row0 + 2u, ep_m, col0 + 16u, ep.z, ep.w, d2);
    store_f32_row4(out_base, row0 + 3u, ep_m, col0 + 16u, ep.z, ep.w, d3);
}
