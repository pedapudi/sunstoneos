/* SPDX-License-Identifier: MIT
 * Cooperative local-memory FP32 GEMM (16x32x8 workgroup tile, 4x4 per lane).
 * Workgroup: 8x4 (32 lanes), 16 FP32 accumulators per lane -> 16x32 outputs/WG.
 * Uses 384 words of per-workgroup common store (128 A + 256 B) with coalesced
 * ld.4 global loads, epilogue shape reload for 10-task occupancy (T=10), and
 * 64-bit st.2 epilogue stores.
 * Operands are pre-tiled by ss_gpu_gemm_pack_{a,b} (SS_GPU_LAYOUT_LMEM_F32). */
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

#define FMA4(c, s, b) do { \
    (c).x = fma((s), (b).x, (c).x); (c).y = fma((s), (b).y, (c).y); \
    (c).z = fma((s), (b).z, (c).z); (c).w = fma((s), (b).w, (c).w); \
} while (0)

#define FSTEP(TA, TB, aoff, boff, ka, kb, c0, c1, c2, c3) do { \
    float4 a = LD_LF4(TA, aoff, ka); \
    float4 b = LD_LF4(TB, boff, kb); \
    FMA4(c0, a.x, b); FMA4(c1, a.y, b); FMA4(c2, a.z, b); FMA4(c3, a.w, b); \
} while (0)

KERNEL2D(8, 4)
cs_gpu_layout_gemm_f32_local_common(void)
{
    uint2 args = (uint2)(nir_load_vtxin_pco(1, 0), nir_load_vtxin_pco(1, 1));
    uint2 out_base = (uint2)(nir_load_vtxin_pco(1, 2), nir_load_vtxin_pco(1, 3));
    uint4 ptrs = nir_dma_ld_pco(4, args);
    uint4 shape = nir_dma_ld_pco(4, nir_uadd64_32(args.x, args.y, 16u));
    uint k_blocks = shape.z; /* K_pad / 8 */

    uint gx = get_group_id(0), gy = get_group_id(1);
    uint lx = get_local_id(0), ly = get_local_id(1);
    uint lane = ly * 8u + lx;
    uint loff = (lane * 16u) & 0x1ffu;
    uint aoff = (ly * 16u) & 0x3fu;
    uint boff = (lx * 16u) & 0x7fu;

    uint2 a_ptr = nir_uadd64_32(ptrs.x, ptrs.y, gy * (k_blocks * 512u) + lane * 16u);
    uint2 b_ptr = nir_uadd64_32(ptrs.z, ptrs.w, gx * (k_blocks * 1024u) + lane * 16u);

    __local float4 ta[32];
    __local float4 tb0[32];
    __local float4 tb1[32];
    float4 c0 = (float4)0.0f, c1 = (float4)0.0f, c2 = (float4)0.0f, c3 = (float4)0.0f;

    for (uint kb = 0; kb < k_blocks; ++kb) {
        float4 a_ld = as_float4(nir_dma_ld_pco(4, a_ptr));
        float4 b0_ld = as_float4(nir_dma_ld_pco(4, b_ptr));
        float4 b1_ld = as_float4(nir_dma_ld_pco(4, nir_uadd64_32(b_ptr.x, b_ptr.y, 512u)));
        a_ptr = nir_uadd64_32(a_ptr.x, a_ptr.y, 512u);
        b_ptr = nir_uadd64_32(b_ptr.x, b_ptr.y, 1024u);
        LD_LF4(ta, loff, 0u) = a_ld;
        LD_LF4(tb0, loff, 0u) = b0_ld;
        LD_LF4(tb1, loff, 0u) = b1_ld;
        barrier(CLK_LOCAL_MEM_FENCE);
        FSTEP(ta, tb0, aoff, boff,   0u,   0u, c0, c1, c2, c3);
        FSTEP(ta, tb0, aoff, boff,  64u, 128u, c0, c1, c2, c3);
        FSTEP(ta, tb0, aoff, boff, 128u, 256u, c0, c1, c2, c3);
        FSTEP(ta, tb0, aoff, boff, 192u, 384u, c0, c1, c2, c3);
        FSTEP(ta, tb1, aoff, boff, 256u,   0u, c0, c1, c2, c3);
        FSTEP(ta, tb1, aoff, boff, 320u, 128u, c0, c1, c2, c3);
        FSTEP(ta, tb1, aoff, boff, 384u, 256u, c0, c1, c2, c3);
        FSTEP(ta, tb1, aoff, boff, 448u, 384u, c0, c1, c2, c3);
        barrier(CLK_LOCAL_MEM_FENCE);
    }

    uint4 ep = nir_dma_ld_pco(4, nir_uadd64_32(args.x, args.y, 16u));
    uint row0 = gy * 16u + ly * 4u, col0 = gx * 32u + lx * 4u;
    store_f32_row4(out_base, row0 + 0u, ep.x, col0, ep.y, ep.w, c0);
    store_f32_row4(out_base, row0 + 1u, ep.x, col0, ep.y, ep.w, c1);
    store_f32_row4(out_base, row0 + 2u, ep.x, col0, ep.y, ep.w, c2);
    store_f32_row4(out_base, row0 + 3u, ep.x, col0, ep.y, ep.w, c3);
}
