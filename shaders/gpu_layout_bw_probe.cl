/* SPDX-License-Identifier: MIT
 * Memory bandwidth & stride diagnostic probe (ld.4, 24+ resident tasks).
 * Separates DRAM bandwidth, SLC/MCU->USC return bandwidth, coalescing, and
 * power-of-two stride effects without multiply-add ALU pressure.
 * Arguments after binding 1 (src_ptr):
 *   cfg.x = loop iterations (each executes 2 x ld.4 = 32 bytes/lane)
 *   cfg.y = per-workgroup base byte stride (0 to force SLC reuse across WGs)
 *   cfg.z = per-lane byte stride (16 for coalesced, 0 for 32x broadcast)
 *   cfg.w = per-ld byte stride (512 for contiguous streaming across 32 lanes) */
#include "pco/usclib/libcl.h"

KERNEL2D(8, 4)
cs_gpu_layout_bw_probe_common(void)
{
    uint2 args = (uint2)(nir_load_vtxin_pco(1, 0), nir_load_vtxin_pco(1, 1));
    uint2 out_base = (uint2)(nir_load_vtxin_pco(1, 2), nir_load_vtxin_pco(1, 3));
    uint2 src_ptr = nir_dma_ld_pco(2, args);
    uint4 cfg = nir_dma_ld_pco(4, nir_uadd64_32(args.x, args.y, 8u));

    uint gx = get_group_id(0), gy = get_group_id(1);
    uint lane = get_local_id(1) * 8u + get_local_id(0);
    uint wg = gy * 8u + gx;

    uint2 p = nir_uadd64_32(src_ptr.x, src_ptr.y, wg * cfg.y + lane * cfg.z);
    uint step2 = cfg.w * 2u;
    uint4 acc = (uint4)0u;
    for (uint i = 0; i < cfg.x; ++i) {
        uint4 v0 = nir_dma_ld_pco(4, p);
        uint4 v1 = nir_dma_ld_pco(4, nir_uadd64_32(p.x, p.y, cfg.w));
        acc += v0 + v1;
        p = nir_uadd64_32(p.x, p.y, step2);
    }
    uint sum = acc.x + acc.y + acc.z + acc.w;
    nir_dma_st_pco(0, nir_uadd64_32(out_base.x, out_base.y, (wg * 32u + lane) * 4u), sum);
}
