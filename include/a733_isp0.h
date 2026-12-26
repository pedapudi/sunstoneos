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
#define A733_ISP0_MASTERS ((1u<<A733_IOMMU_CSI_MASTER)|(1u<<2))
#define A733_ISP0_LOAD_BYTES 0x7700u
#define A733_ISP0_SAVE_BYTES 0x6a00u
#define A733_ISP0_SAVE_LOAD_BYTES 0x3400u
/* Fixed ISP600 channel0, BGGR12 in LE16 containers -> NV16.
 * All optional processing/3A modules are disabled; mandatory Bayer conversion
 * retains the pinned complete default coefficient image. Table/stat/save-load
 * DMA remains mapped. No release, drain or sensor/PHY configuration exists. */
struct a733_isp0_ops {
 int (*now)(void *,uint64_t *);
 int (*read)(void *,uintptr_t,uint32_t *);
 int (*write)(void *,uintptr_t,uint32_t);
};
struct a733_isp0 {
 struct a733_isp0_ops ops;void *context;
 uint64_t deadline,last_now;
 uint32_t width,height,plane_bytes,uv_offset;
 struct a733_iommu_span spans[A733_ISP0_BUFFERS];
 uint32_t isp_status,vipp_status,pattern_status;
 /* A refused configuration leaves index at the failing step. The last
  * successful MMIO read distinguishes the word observed at that step. */
 uintptr_t last_address;
 uint32_t last_read;
 unsigned initialized,configured,index,phase,armed,started,fault;
};
/* Init supplies page sizes and device permissions without I/O. The owner
 * fills spans[].physical and .iova, attaches all spans for A733_ISP0_MASTERS
 * before poll and keeps them unchanged. Zero 64 bytes after the input.
 * DMA0 writes Y and UV at offsets 0 and uv_offset into the NV16 span. */
int a733_isp0_parameters(struct a733_isp0 *,void *load,size_t,void *save_load,size_t,void *vipp,size_t);
int a733_isp0_init(struct a733_isp0 *,const struct a733_isp0_ops *,void *,uint64_t,
                   uint32_t width,uint32_t height);
/* Bounded configuration under exclusive VI/ISP0/TOP/VIPP0 ownership and
 * actual master1+2 mappings. Each step performs at most three ordered accesses.
 * Producer is quiet until trigger, after the downstream DMA is armed. */
int a733_isp0_poll(struct a733_isp0 *);
int a733_isp0_trigger(struct a733_isp0 *);
/* Leave DMA0 status latched through completion and the first rearm step.
 * CAPTURE_DONE with capture idle and fresh ISP/VIPP/TOP flags does not
 * establish drain. The owner still needs both fault scans before readout. */
int a733_isp0_complete(struct a733_isp0 *);
#endif
