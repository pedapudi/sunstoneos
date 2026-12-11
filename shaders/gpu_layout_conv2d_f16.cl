/* SPDX-License-Identifier: MIT
 * Direct pre-tiled packed FP16 2D/1D Convolution (FP32 accumulation).
 * Workgroup: 8x4 (32 lanes), 4 output pixels x 4 output channels per lane.
 * Input X packs two adjacent C_in halfs per uint32 (SS_GPU_LAYOUT_F16_PACKED),
 * so each ld.4 fetches 8 input channels per pixel. Filter W packs 8 C_in x
 * 4 C_out halfs into one 64-byte ld.16 panel -> 128 MACs per inner iteration. */
#include "pco/usclib/libcl.h"

float2 nir_unpack_half_2x16(uint x);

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

#define HCONV_PAIR(xw0, xw1, xw2, xw3, w0, w1, w2, w3, c0, c1, c2, c3) do { \
    float2 p0 = nir_unpack_half_2x16(xw0); \
    float2 p1 = nir_unpack_half_2x16(xw1); \
    float2 p2 = nir_unpack_half_2x16(xw2); \
    float2 p3 = nir_unpack_half_2x16(xw3); \
    float2 f01 = nir_unpack_half_2x16(w0); \
    float2 f23 = nir_unpack_half_2x16(w1); \
    c0.x = fma(p0.x, f01.x, c0.x); c1.x = fma(p1.x, f01.x, c1.x); \
    c2.x = fma(p2.x, f01.x, c2.x); c3.x = fma(p3.x, f01.x, c3.x); \
    c0.y = fma(p0.x, f01.y, c0.y); c1.y = fma(p1.x, f01.y, c1.y); \
    c2.y = fma(p2.x, f01.y, c2.y); c3.y = fma(p3.x, f01.y, c3.y); \
    c0.z = fma(p0.x, f23.x, c0.z); c1.z = fma(p1.x, f23.x, c1.z); \
    c2.z = fma(p2.x, f23.x, c2.z); c3.z = fma(p3.x, f23.x, c3.z); \
    c0.w = fma(p0.x, f23.y, c0.w); c1.w = fma(p1.x, f23.y, c1.w); \
    c2.w = fma(p2.x, f23.y, c2.w); c3.w = fma(p3.x, f23.y, c3.w); \
    float2 g01 = nir_unpack_half_2x16(w2); \
    float2 g23 = nir_unpack_half_2x16(w3); \
    c0.x = fma(p0.y, g01.x, c0.x); c1.x = fma(p1.y, g01.x, c1.x); \
    c2.x = fma(p2.y, g01.x, c2.x); c3.x = fma(p3.y, g01.x, c3.x); \
    c0.y = fma(p0.y, g01.y, c0.y); c1.y = fma(p1.y, g01.y, c1.y); \
    c2.y = fma(p2.y, g01.y, c2.y); c3.y = fma(p3.y, g01.y, c3.y); \
    c0.z = fma(p0.y, g23.x, c0.z); c1.z = fma(p1.y, g23.x, c1.z); \
    c2.z = fma(p2.y, g23.x, c2.z); c3.z = fma(p3.y, g23.x, c3.z); \
    c0.w = fma(p0.y, g23.y, c0.w); c1.w = fma(p1.y, g23.y, c1.w); \
    c2.w = fma(p2.y, g23.y, c2.w); c3.w = fma(p3.y, g23.y, c3.w); \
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
                uint16 w = nir_dma_ld_pco(16, w_ptr);
                w_ptr = nir_uadd64_32(w_ptr.x, w_ptr.y, 64u);

                uint2 x0 = nir_dma_ld_pco(2, xp0);
                uint2 x1 = nir_dma_ld_pco(2, xp1);
                uint2 x2 = nir_dma_ld_pco(2, xp2);
                uint2 x3 = nir_dma_ld_pco(2, xp3);
                HCONV_PAIR(x0.x, x1.x, x2.x, x3.x, w.s0, w.s1, w.s2, w.s3, c0, c1, c2, c3);
                HCONV_PAIR(x0.y, x1.y, x2.y, x3.y, w.s4, w.s5, w.s6, w.s7, c0, c1, c2, c3);

                x0 = nir_dma_ld_pco(2, nir_uadd64_32(xp0.x, xp0.y, 8u));
                x1 = nir_dma_ld_pco(2, nir_uadd64_32(xp1.x, xp1.y, 8u));
                x2 = nir_dma_ld_pco(2, nir_uadd64_32(xp2.x, xp2.y, 8u));
                x3 = nir_dma_ld_pco(2, nir_uadd64_32(xp3.x, xp3.y, 8u));
                xp0 = nir_uadd64_32(xp0.x, xp0.y, 16u);
                xp1 = nir_uadd64_32(xp1.x, xp1.y, 16u);
                xp2 = nir_uadd64_32(xp2.x, xp2.y, 16u);
                xp3 = nir_uadd64_32(xp3.x, xp3.y, 16u);
                HCONV_PAIR(x0.x, x1.x, x2.x, x3.x, w.s8, w.s9, w.sa, w.sb, c0, c1, c2, c3);
                HCONV_PAIR(x0.y, x1.y, x2.y, x3.y, w.sc, w.sd, w.se, w.sf, c0, c1, c2, c3);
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
