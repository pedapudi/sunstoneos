/* SPDX-License-Identifier: MIT
 * Memory bandwidth & stride diagnostic probe (ld.16).
 * Direct paired control against gpu_layout_bw_probe.cl (ld.4) to separate
 * ld.16 burst serialization and power-of-two stride aliasing from coalesced ld.4.
 * Arguments after binding 1 (src_ptr):
 *   cfg.x = loop iterations (each executes 2 x ld.16 = 128 bytes/lane)
 *   cfg.y = per-workgroup base byte stride
 *   cfg.z = per-lane byte stride (64 coalesced; or masked lx*8192 for GEMM B)
 *   cfg.w = per-ld byte stride (64 sequential panels, or 2048 coalesced) */
#include "pco/usclib/libcl.h"

KERNEL2D(8, 4)
cs_gpu_layout_bw_probe_ld16_common(void)
{
    uint2 args = (uint2)(nir_load_vtxin_pco(1, 0), nir_load_vtxin_pco(1, 1));
    uint2 out_base = (uint2)(nir_load_vtxin_pco(1, 2), nir_load_vtxin_pco(1, 3));
    uint2 src_ptr = nir_dma_ld_pco(2, args);
    uint4 cfg = nir_dma_ld_pco(4, nir_uadd64_32(args.x, args.y, 8u));

    uint gx = get_group_id(0), gy = get_group_id(1);
    uint lx = get_local_id(0), ly = get_local_id(1);
    uint lane = ly * 8u + lx;
    uint wg = gy * 8u + gx;
    /* When cfg.z >= 1024, replicate across ly=0..3 like GEMM B (lx * cfg.z). */
    uint lane_off = (cfg.z >= 1024u) ? (lx * cfg.z) : (lane * cfg.z);

    uint2 p = nir_uadd64_32(src_ptr.x, src_ptr.y, wg * cfg.y + lane_off);
    uint step2 = cfg.w * 2u;
    uint4 acc = (uint4)0u;
    for (uint i = 0; i < cfg.x; ++i) {
        uint16 v0 = nir_dma_ld_pco(16, p);
        uint16 v1 = nir_dma_ld_pco(16, nir_uadd64_32(p.x, p.y, cfg.w));
        acc += v0.s0123 + v0.s4567 + v0.s89ab + v0.scdef
             + v1.s0123 + v1.s4567 + v1.s89ab + v1.scdef;
        p = nir_uadd64_32(p.x, p.y, step2);
    }
    uint sum = acc.x + acc.y + acc.z + acc.w;
    nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, (wg * 32u + lane) * 4u), sum);
}
