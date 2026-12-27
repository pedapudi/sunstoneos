/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SUNSTONE_A733_ISP0_H
#define SUNSTONE_A733_ISP0_H
#include <stdint.h>
#include <stddef.h>
#include "a733_iommu.h"
enum a733_isp0_buffer {
 A733_ISP0_INPUT, A733_ISP0_LOAD, A733_ISP0_SAVE, A733_ISP0_SAVE_LOAD,
 A733_ISP0_VIPP, A733_ISP0_NV16, A733_ISP0_BUFFERS
};
/* TOP/VIPP/DMA0 (master 1) and ISP0 (master 2) share one detach boundary. */
#define A733_ISP0_MASTER 2u
#define A733_ISP0_MASTERS ((1u<<A733_IOMMU_CSI_MASTER)|(1u<<A733_ISP0_MASTER))
#define A733_ISP0_LOAD_BYTES 0x7700u
#define A733_ISP0_SAVE_BYTES 0x6a00u
#define A733_ISP0_SAVE_LOAD_BYTES 0x3400u
/* Fixed ISP600 channel0, BGGR10 or BGGR12 in LE16 containers -> NV16.
 * All optional processing/3A modules are disabled; mandatory Bayer conversion
 * retains the pinned complete default coefficient image. Table/stat/save-load
 * DMA remains mapped. No release, drain or sensor/PHY configuration exists. */
struct a733_isp0_ops {
 int (*now)(void *,uint64_t *);
 int (*read)(void *,uintptr_t,uint32_t *);
 int (*write)(void *,uintptr_t,uint32_t);
 /* os_iommu_attach and os_iommu_scan_group take the same master mask. */
 int (*attach)(uint16_t,const struct a733_iommu_span *,unsigned);
 int (*scan_group)(uint16_t);
};
struct a733_isp0 {
 struct a733_isp0_ops ops;void *context;
 uint64_t deadline,last_now;
 uint32_t width,height,input_bits,plane_bytes,uv_offset;
 struct a733_iommu_span spans[A733_ISP0_BUFFERS];
 uint32_t isp_status,vipp_status,pattern_status;
 /* A refused configuration leaves index at the failing step. The last
  * successful MMIO read distinguishes the word observed at that step. */
 uintptr_t last_address;
 uint32_t last_read;
 /* Preserve OS_IOMMU_ATTACH_RETAINED even if setup fails before READY.
  * Once attached, retain both masters and all six spans on every exit. */
 int attach_result;
 unsigned initialized,entry_ok,configured,index,phase,armed,started,fault;
};
/* Init supplies page sizes and device permissions without I/O. The owner
 * fills spans[].physical and .iova before poll and keeps them unchanged.
 * Keep each sample in the low input_bits (10 or 12) of its word.
 * Zero 64 bytes after the input.
 * DMA0 writes Y and UV at offsets 0 and uv_offset into the NV16 span. */
int a733_isp0_parameters(struct a733_isp0 *,void *load,size_t,void *save_load,size_t,void *vipp,size_t);
int a733_isp0_init(struct a733_isp0 *,const struct a733_isp0_ops *,void *,uint64_t,
                   uint32_t width,uint32_t height,uint32_t input_bits);
/* Under exclusive cold ownership with VI and local clocks already on,
 * check entry once before attaching any mappings. Requires only now/read.
 * Returns 1 on success or -1 at the first refusal. Cannot prove drain. */
int a733_isp0_entry(struct a733_isp0 *);
/* After entry and parameter setup, attach both masters in one call, then
 * configure at most one register per poll. READY may start parameter DMA
 * before the owner arms output DMA and triggers the TOP reader. */
int a733_isp0_poll(struct a733_isp0 *);
int a733_isp0_trigger(struct a733_isp0 *);
/* Leave DMA0 status latched through completion and the first rearm step.
 * CAPTURE_DONE with capture idle and fresh ISP/VIPP/TOP flags does not
 * establish drain. Returns 1 only after both master scans report clean. */
int a733_isp0_complete(struct a733_isp0 *);
#endif
