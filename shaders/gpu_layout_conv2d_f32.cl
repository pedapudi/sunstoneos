/* SPDX-License-Identifier: MIT
 * Direct pre-tiled FP32 2D/1D Convolution: Y[H_out, W_out, C_out]
 * Workgroup: 8x4 (32 lanes), 4 output pixels x 4 output channels per lane
 * (16 output pixels x 32 output channels per workgroup).
 * Input X is pre-converted and halo-padded by ss_gpu_conv2d_pack_input_direct
 * (SS_GPU_LAYOUT_F32); filter W is pre-tiled once at registration by
 * ss_gpu_conv2d_pack_filter_direct into 64-byte (4_cin x 4_cout) SLC panels.
 * Inner loop performs 4 x ld.4 (input, 8x SLC broadcast) + 1 x ld.16 (filter,
 * 4x SLC broadcast) + 64 dual-issue-ready FMADs with constant address advances
 * and zero bounds checks. */
#include "pco/usclib/libcl.h"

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

#define FMA_STEP_4x4(a0, a1, a2, a3, b, c0, c1, c2, c3) do { \
    c0.x = fma((a0), (b).x, c0.x); c1.x = fma((a1), (b).x, c1.x); \
    c2.x = fma((a2), (b).x, c2.x); c3.x = fma((a3), (b).x, c3.x); \
    c0.y = fma((a0), (b).y, c0.y); c1.y = fma((a1), (b).y, c1.y); \
    c2.y = fma((a2), (b).y, c2.y); c3.y = fma((a3), (b).y, c3.y); \
    c0.z = fma((a0), (b).z, c0.z); c1.z = fma((a1), (b).z, c1.z); \
    c2.z = fma((a2), (b).z, c2.z); c3.z = fma((a3), (b).z, c3.z); \
    c0.w = fma((a0), (b).w, c0.w); c1.w = fma((a1), (b).w, c1.w); \
    c2.w = fma((a2), (b).w, c2.w); c3.w = fma((a3), (b).w, c3.w); \
} while (0)

static inline uint pixel_x_off(uint p, uint m_out, uint w_out, uint stride_h_b, uint stride_w_b)
{
    uint pc = min(p, m_out - 1u);
    uint oh = pc / w_out;
    uint ow = pc - oh * w_out;
    return oh * stride_h_b + ow * stride_w_b;
}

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
    uint dil_h_b = a2.w, dil_w_b = a3.x, w_nblk_b = a3.z;

    uint gx = get_group_id(0), gy = get_group_id(1);
    uint lx = get_local_id(0), ly = get_local_id(1);
    uint p0 = (gy * 4u + ly) * 4u;
    uint n_blk = gx * 8u + lx;

    uint xo0 = pixel_x_off(p0 + 0u, m_out, a0.y, a2.y, a2.z);
    uint xo1 = pixel_x_off(p0 + 1u, m_out, a0.y, a2.y, a2.z);
    uint xo2 = pixel_x_off(p0 + 2u, m_out, a0.y, a2.y, a2.z);
    uint xo3 = pixel_x_off(p0 + 3u, m_out, a0.y, a2.y, a2.z);

    uint2 w_ptr = nir_uadd64_32(ptrs.z, ptrs.w, n_blk * w_nblk_b);
    float4 c0 = (float4)0.0f, c1 = (float4)0.0f, c2 = (float4)0.0f, c3 = (float4)0.0f;

    uint kh_off = 0u;
    for (uint kh = 0; kh < kh_n; ++kh) {
        uint tap_off = kh_off;
        for (uint kw = 0; kw < kw_n; ++kw) {
            uint2 xp0 = nir_uadd64_32(ptrs.x, ptrs.y, xo0 + tap_off);
            uint2 xp1 = nir_uadd64_32(ptrs.x, ptrs.y, xo1 + tap_off);
            uint2 xp2 = nir_uadd64_32(ptrs.x, ptrs.y, xo2 + tap_off);
            uint2 xp3 = nir_uadd64_32(ptrs.x, ptrs.y, xo3 + tap_off);
            for (uint cb = 0; cb < cin_blocks; ++cb) {
                float4 x0 = as_float4(nir_dma_ld_pco(4, xp0));
                float4 x1 = as_float4(nir_dma_ld_pco(4, xp1));
                float4 x2 = as_float4(nir_dma_ld_pco(4, xp2));
                float4 x3 = as_float4(nir_dma_ld_pco(4, xp3));
                float16 w = as_float16(nir_dma_ld_pco(16, w_ptr));
                xp0 = nir_uadd64_32(xp0.x, xp0.y, 16u);
                xp1 = nir_uadd64_32(xp1.x, xp1.y, 16u);
                xp2 = nir_uadd64_32(xp2.x, xp2.y, 16u);
                xp3 = nir_uadd64_32(xp3.x, xp3.y, 16u);
                w_ptr = nir_uadd64_32(w_ptr.x, w_ptr.y, 64u);

                FMA_STEP_4x4(x0.x, x1.x, x2.x, x3.x, w.s0123, c0, c1, c2, c3);
                FMA_STEP_4x4(x0.y, x1.y, x2.y, x3.y, w.s4567, c0, c1, c2, c3);
                FMA_STEP_4x4(x0.z, x1.z, x2.z, x3.z, w.s89ab, c0, c1, c2, c3);
                FMA_STEP_4x4(x0.w, x1.w, x2.w, x3.w, w.scdef, c0, c1, c2, c3);
            }
            tap_off += dil_w_b;
        }
        kh_off += dil_h_b;
    }

    uint4 ep = nir_dma_ld_pco(4, nir_uadd64_32(args.x, args.y, 16u));
    uint ep_m = ep.x * ep.y;
    uint col0 = n_blk * 4u;
    store_f32_row4(out_base, p0 + 0u, ep_m, col0, ep.z, ep.w, c0);
    store_f32_row4(out_base, p0 + 1u, ep_m, col0, ep.z, ep.w, c1);
    store_f32_row4(out_base, p0 + 2u, ep_m, col0, ep.z, ep.w, c2);
    store_f32_row4(out_base, p0 + 3u, ep_m, col0, ep.z, ep.w, c3);
}
