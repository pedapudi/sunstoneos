/* SPDX-License-Identifier: MIT
 * Direct cooperative local-memory FP32 2D/1D Convolution (16x32x8 WG tile).
 * Workgroup: 8x4 (32 lanes), 4 output pixels x 4 output channels per lane
 * (16 output pixels x 32 output channels per workgroup).
 * Uses 384 words of per-workgroup common store (128 X + 256 W) for a C_in=8
 * stage (128 MACs/lane/iter, 8-task occupancy T=8, 48 paired FMAD groups on
 * overlay PCO, 64-bit st.2 epilogue stores).
 * Packed by ss_gpu_conv2d_pack_{input,filter}_direct (SS_GPU_LAYOUT_LMEM_F32). */
#include "pco/usclib/libcl.h"

#define LD_LF4(base, off, c) (*(__local float4 *)((__local uchar *)(base) + ((off) + (c))))

static inline void store_f32_row4(uint2 out_base, uint row, uint M, uint col0, uint N,
                                  uint out_stride, float4 v)
{
    if (row >= M)
        return;
    uint4 u = as_uint4(v);
    uint row_off = row * out_stride + col0 * 4u;
    if (col0 + 3u < N) {
        nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, row_off + 0u), u.x, u.y);
        nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, row_off + 8u), u.z, u.w);
    } else {
        if (col0 + 0u < N) nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, row_off + 0u), u.x);
        if (col0 + 1u < N) nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, row_off + 4u), u.y);
        if (col0 + 2u < N) nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, row_off + 8u), u.z);
    }
}

static inline uint pixel_x_off(uint m_idx, uint m_out, uint w_out, uint sh_b, uint sw_b)
{
    if (m_idx >= m_out)
        return 0u;
    return (m_idx / w_out) * sh_b + (m_idx % w_out) * sw_b;
}

#define FMA4(c, s, b) do { \
    (c).x = fma((s), (b).x, (c).x); (c).y = fma((s), (b).y, (c).y); \
    (c).z = fma((s), (b).z, (c).z); (c).w = fma((s), (b).w, (c).w); \
} while (0)

#define CSTEP(TX, TW, xoff, boff, kx, kw0, kw1, kw2, kw3, c0, c1, c2, c3) do { \
    float4 p0 = LD_LF4(TX, xoff, (kx) +  0u); \
    float4 p1 = LD_LF4(TX, xoff, (kx) + 32u); \
    float4 p2 = LD_LF4(TX, xoff, (kx) + 64u); \
    float4 p3 = LD_LF4(TX, xoff, (kx) + 96u); \
    float4 w0 = LD_LF4(TW, boff, kw0); \
    FMA4(c0, p0.x, w0); FMA4(c1, p1.x, w0); FMA4(c2, p2.x, w0); FMA4(c3, p3.x, w0); \
    float4 w1 = LD_LF4(TW, boff, kw1); \
    FMA4(c0, p0.y, w1); FMA4(c1, p1.y, w1); FMA4(c2, p2.y, w1); FMA4(c3, p3.y, w1); \
    float4 w2 = LD_LF4(TW, boff, kw2); \
    FMA4(c0, p0.z, w2); FMA4(c1, p1.z, w2); FMA4(c2, p2.z, w2); FMA4(c3, p3.z, w2); \
    float4 w3 = LD_LF4(TW, boff, kw3); \
    FMA4(c0, p0.w, w3); FMA4(c1, p1.w, w3); FMA4(c2, p2.w, w3); FMA4(c3, p3.w, w3); \
} while (0)

KERNEL2D(8, 4)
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
    uint lane = ly * 8u + lx;
    uint loff = (lane * 16u) & 0x1ffu;
    uint xoff = (ly * 128u) & 0x1ffu;
    uint boff = (lx * 16u) & 0x7fu;

    uint xo = pixel_x_off(gy * 16u + (lane >> 1), m_out, a0.y, a2.y, a2.z) + (lane & 1u) * 16u;
    uint2 x_kh = nir_uadd64_32(ptrs.x, ptrs.y, xo);
    uint2 w_ptr = nir_uadd64_32(ptrs.z, ptrs.w, gx * w_wg_b + lane * 16u);

    __local float4 tx[32];
    __local float4 tw0[32];
    __local float4 tw1[32];
    float4 c0 = (float4)0.0f, c1 = (float4)0.0f, c2 = (float4)0.0f, c3 = (float4)0.0f;

    for (uint kh = 0; kh < kh_n; ++kh) {
        uint2 x_kw = x_kh;
        for (uint kw = 0; kw < kw_n; ++kw) {
            uint2 xp = x_kw;
            for (uint cb = 0; cb < cin_blocks; ++cb) {
                LD_LF4(tx, loff, 0u) = as_float4(nir_dma_ld_pco(4, xp));
                xp = nir_uadd64_32(xp.x, xp.y, 32u);
                LD_LF4(tw0, loff, 0u) = as_float4(nir_dma_ld_pco(4, w_ptr));
                w_ptr = nir_uadd64_32(w_ptr.x, w_ptr.y, 512u);
                LD_LF4(tw1, loff, 0u) = as_float4(nir_dma_ld_pco(4, w_ptr));
                w_ptr = nir_uadd64_32(w_ptr.x, w_ptr.y, 512u);
                barrier(CLK_LOCAL_MEM_FENCE);
                CSTEP(tx, tw0, xoff, boff,  0u,   0u, 128u, 256u, 384u, c0, c1, c2, c3);
                CSTEP(tx, tw1, xoff, boff, 16u,   0u, 128u, 256u, 384u, c0, c1, c2, c3);
                barrier(CLK_LOCAL_MEM_FENCE);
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
