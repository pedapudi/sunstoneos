/* SPDX-License-Identifier: MIT
 * Direct cooperative local-memory packed FP16 2D/1D Convolution (FP32 accum).
 * Workgroup: 8x4 (32 lanes), 4 output pixels x 4 output channels per lane
 * (16 output pixels x 32 output channels per workgroup).
 * Uses 192 words of per-workgroup common store (64 X + 128 W) for a C_in=8
 * stage (128 MACs/lane/iter, 8-task occupancy T=8, masked byte-offset cfN[idx0]
 * folding, and 64-bit st.2 epilogue stores).
 * Packed by ss_gpu_conv2d_pack_{input,filter}_direct (SS_GPU_LAYOUT_LMEM_16X32_F16_PACKED). */
#include "pco/usclib/libcl.h"

float2 nir_unpack_half_2x16(uint x);

#define LD_LU2(base, off, c) (*(__local uint2 *)((__local uchar *)(base) + ((off) + (c))))
#define LD_LU4(base, off, c) (*(__local uint4 *)((__local uchar *)(base) + ((off) + (c))))

static inline void store_f32_row4(uint2 out_base, uint p, uint m_out, uint col0, uint c_out,
                                  uint out_stride, float4 v)
{
    if (p >= m_out)
        return;
    uint row_off = p * out_stride + col0 * 4u;
    uint4 u = as_uint4(v);
    if (col0 + 3u < c_out) {
        nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, row_off + 0u), u.x, u.y);
        nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, row_off + 8u), u.z, u.w);
    } else {
        if (col0 + 0u < c_out) nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, row_off + 0u), u.x);
        if (col0 + 1u < c_out) nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, row_off + 4u), u.y);
        if (col0 + 2u < c_out) nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, row_off + 8u), u.z);
    }
}

#define HCONV_PAIR_4x4(xw0, xw1, xw2, xw3, bw0, bw1, gw0, gw1, c0, c1, c2, c3) do { \
    float2 q0 = nir_unpack_half_2x16(xw0); float2 q1 = nir_unpack_half_2x16(xw1); \
    float2 q2 = nir_unpack_half_2x16(xw2); float2 q3 = nir_unpack_half_2x16(xw3); \
    float2 b01 = nir_unpack_half_2x16(bw0); float2 b23 = nir_unpack_half_2x16(bw1); \
    c0.x = fma(q0.x, b01.x, c0.x); c1.x = fma(q1.x, b01.x, c1.x); \
    c2.x = fma(q2.x, b01.x, c2.x); c3.x = fma(q3.x, b01.x, c3.x); \
    c0.y = fma(q0.x, b01.y, c0.y); c1.y = fma(q1.x, b01.y, c1.y); \
    c2.y = fma(q2.x, b01.y, c2.y); c3.y = fma(q3.x, b01.y, c3.y); \
    c0.z = fma(q0.x, b23.x, c0.z); c1.z = fma(q1.x, b23.x, c1.z); \
    c2.z = fma(q2.x, b23.x, c2.z); c3.z = fma(q3.x, b23.x, c3.z); \
    c0.w = fma(q0.x, b23.y, c0.w); c1.w = fma(q1.x, b23.y, c1.w); \
    c2.w = fma(q2.x, b23.y, c2.w); c3.w = fma(q3.x, b23.y, c3.w); \
    float2 g01 = nir_unpack_half_2x16(gw0); float2 g23 = nir_unpack_half_2x16(gw1); \
    c0.x = fma(q0.y, g01.x, c0.x); c1.x = fma(q1.y, g01.x, c1.x); \
    c2.x = fma(q2.y, g01.x, c2.x); c3.x = fma(q3.y, g01.x, c3.x); \
    c0.y = fma(q0.y, g01.y, c0.y); c1.y = fma(q1.y, g01.y, c1.y); \
    c2.y = fma(q2.y, g01.y, c2.y); c3.y = fma(q3.y, g01.y, c3.y); \
    c0.z = fma(q0.y, g23.x, c0.z); c1.z = fma(q1.y, g23.x, c1.z); \
    c2.z = fma(q2.y, g23.x, c2.z); c3.z = fma(q3.y, g23.x, c3.z); \
    c0.w = fma(q0.y, g23.y, c0.w); c1.w = fma(q1.y, g23.y, c1.w); \
    c2.w = fma(q2.y, g23.y, c2.w); c3.w = fma(q3.y, g23.y, c3.w); \
} while (0)

#define HCONV_STAGE(tx, tw, xp, wp, xloff, wloff, xoff, boff, c0, c1, c2, c3) do { \
    uint2 x_ld = nir_dma_ld_pco(2, (xp)); \
    uint4 w_ld = nir_dma_ld_pco(4, (wp)); \
    (xp) = nir_uadd64_32((xp).x, (xp).y, 16u); \
    (wp) = nir_uadd64_32((wp).x, (wp).y, 512u); \
    LD_LU2((tx), (xloff), 0u) = x_ld; \
    LD_LU4((tw), (wloff), 0u) = w_ld; \
    barrier(CLK_LOCAL_MEM_FENCE); \
    uint2 p0 = LD_LU2((tx), (xoff), 0u),  p1 = LD_LU2((tx), (xoff), 16u); \
    uint2 p2 = LD_LU2((tx), (xoff), 32u), p3 = LD_LU2((tx), (xoff), 48u); \
    uint4 w0 = LD_LU4((tw), (boff), 0u),  w1 = LD_LU4((tw), (boff), 128u); \
    HCONV_PAIR_4x4(p0.x, p1.x, p2.x, p3.x, w0.x, w0.y, w0.z, w0.w, c0, c1, c2, c3); \
    HCONV_PAIR_4x4(p0.y, p1.y, p2.y, p3.y, w1.x, w1.y, w1.z, w1.w, c0, c1, c2, c3); \
    p0 = LD_LU2((tx), (xoff), 8u);  p1 = LD_LU2((tx), (xoff), 24u); \
    p2 = LD_LU2((tx), (xoff), 40u); p3 = LD_LU2((tx), (xoff), 56u); \
    w0 = LD_LU4((tw), (boff), 256u); w1 = LD_LU4((tw), (boff), 384u); \
    HCONV_PAIR_4x4(p0.x, p1.x, p2.x, p3.x, w0.x, w0.y, w0.z, w0.w, c0, c1, c2, c3); \
    HCONV_PAIR_4x4(p0.y, p1.y, p2.y, p3.y, w1.x, w1.y, w1.z, w1.w, c0, c1, c2, c3); \
    barrier(CLK_LOCAL_MEM_FENCE); \
} while (0)

static inline uint pixel_x_off(uint p, uint m_out, uint w_out, uint stride_h_b, uint stride_w_b)
{
    uint pc = min(p, m_out - 1u);
    uint oh = pc / w_out;
    uint ow = pc - oh * w_out;
    return oh * stride_h_b + ow * stride_w_b;
}

KERNEL2D(8, 4)
cs_gpu_layout_conv2d_f16_common(void)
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
    uint2 x_kh = nir_uadd64_32(ptrs.x, ptrs.y, xo);
    uint2 w_ptr = nir_uadd64_32(ptrs.z, ptrs.w, gx * w_wg_b + lane * 16u);

    __local uint2 tx[32];
    __local uint4 tw[32];
    float4 c0 = (float4)0.0f, c1 = (float4)0.0f, c2 = (float4)0.0f, c3 = (float4)0.0f;

    for (uint kh = 0; kh < kh_n; ++kh) {
        uint2 x_kw = x_kh;
        for (uint kw = 0; kw < kw_n; ++kw) {
            uint2 xp = x_kw;
            for (uint cb = 0; cb < cin_blocks; ++cb) {
                HCONV_STAGE(tx, tw, xp, w_ptr, xloff, wloff, xoff, boff, c0, c1, c2, c3);
            }
            x_kw = nir_uadd64_32(x_kw.x, x_kw.y, dil_w_b);
        }
        x_kh = nir_uadd64_32(x_kh.x, x_kh.y, dil_h_b);
    }

    uint4 ep = nir_dma_ld_pco(4, nir_uadd64_32(args.x, args.y, 16u));
    uint ep_m = ep.x * ep.y;
    uint row0 = get_group_id(1) * 16u + get_local_id(1) * 4u;
    uint col0 = get_group_id(0) * 32u + get_local_id(0) * 4u;
    store_f32_row4(out_base, row0 + 0u, ep_m, col0, ep.z, ep.w, c0);
    store_f32_row4(out_base, row0 + 1u, ep_m, col0, ep.z, ep.w, c1);
    store_f32_row4(out_base, row0 + 2u, ep_m, col0, ep.z, ep.w, c2);
    store_f32_row4(out_base, row0 + 3u, ep_m, col0, ep.z, ep.w, c3);
}
