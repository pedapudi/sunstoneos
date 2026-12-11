/* Shared read-only SD module and IDMAC admission used by the runtime and
 * cold loader. Callers own controller access, clocks and cache transitions. */
#ifndef SUNSTONE_A733_MMC_READ_H
#define SUNSTONE_A733_MMC_READ_H
#include "sunxi_mmc.h"
#include "sunxi_smhc.h"
static inline int a733_mmc_dma_value(uintptr_t area,uint32_t off,uint32_t value)
{
    switch(off) {
    case SUNXI_SMHC_FTRGL:return area&&value==SUNXI_SMHC_FTRGL_VALUE;
    case SUNXI_SMHC_DLBA:return area&&value==(uint32_t)(area>>2);
    case SUNXI_SMHC_IDST:return area&&!(value&~SUNXI_SMHC_IDST_CLEAR);
    case SUNXI_SMHC_IDIE:return !value;
    case SUNXI_SMHC_DMAC:return !value||(area&&(value==SUNXI_SMHC_DMAC_RESET||value==SUNXI_SMHC_DMAC_ON));
    case SUNXI_SMHC_GCTRL:return area||!(value&SUNXI_SMHC_GCTRL_DMA_ENABLE);
    default:return 1;
    }
}
/* Storage and buffer spans must already be admitted, disjoint, aligned and
 * inside the controller's 34-bit physical address range. */
static inline int a733_mmc_dma_chain_segment(volatile const struct sunxi_mmc_dma_descriptor *area,
                                           size_t slots,const void *buffer,size_t bytes,uint32_t count,uint32_t segment)
{
    uintptr_t first=(uintptr_t)buffer;
    if(!count||count!=bytes||!area||slots<2||(segment!=SUNXI_MMC_DMA_SEGMENT&&segment!=SUNXI_MMC_BLOCK_BYTES))return 0;
    unsigned n=(count-1)/segment+1;
    if(n>=slots)return 0;
    for(unsigned i=0;i<n;++i) {
        volatile const struct sunxi_mmc_dma_descriptor *d=&area[i];
        uint32_t expected=SUNXI_SMHC_DES_OWN|SUNXI_SMHC_DES_CH|SUNXI_SMHC_DES_DIC;
        if(!i)expected|=SUNXI_SMHC_DES_FD;
        if(i==n-1)expected=(expected|SUNXI_SMHC_DES_LD)&~SUNXI_SMHC_DES_DIC;
        uint32_t left=count-i*segment;
        if(d->config!=expected||d->size!=(left<segment?left:segment)||
           d->buffer!=(uint32_t)((first+(uintptr_t)i*segment)>>2)||
           d->next!=(uint32_t)((uintptr_t)&area[i+1]>>2))return 0;
    }
    volatile const struct sunxi_mmc_dma_descriptor *spare=&area[n];
    return !spare->config&&!spare->size&&!spare->buffer&&!spare->next;
}
static inline int a733_mmc_dma_chain(volatile const struct sunxi_mmc_dma_descriptor *area,
                                   size_t slots,const void *buffer,size_t bytes,uint32_t count)
{return a733_mmc_dma_chain_segment(area,slots,buffer,bytes,count,SUNXI_MMC_DMA_SEGMENT);}
#ifndef SUNSTONE_A733_OS_SD_SDR104_200
#define SUNSTONE_A733_OS_SD_SDR104_200 0
#endif
/* Profiles 1-2 use PERI0_400M/4..32. UHS-I adds 400M/2 and 300M/1
 * for tuned modes. The SDR104 qualification point uses 400M/1. */
static inline int a733_mmc_module_setting(enum sunxi_mmc_sd_profile profile,
                                        unsigned divisor,uint32_t *out)
{
    if(divisor==SUNXI_MMC_MODULE_IDENT){*out=UINT32_C(0x8000001d);return profile==SUNXI_MMC_SD_UHS_SDR104;}
    unsigned m=divisor&0xffu,source=(divisor&SUNXI_MMC_MODULE_300M)?2u:1u;
    if (divisor & ~(0xffu | SUNXI_MMC_MODULE_300M)) return 0;
    int uhs = profile == SUNXI_MMC_SD_UHS_SDR104;
    int admitted_400m = (m >= 4 && m <= 32) ||
        (uhs && (m == 2 || (m == SUNXI_MMC_DIVISOR_SDR104_200 && SUNSTONE_A733_OS_SD_SDR104_200)));
    if (source == 2 ? !(uhs && m == 1) : !admitted_400m) return 0;
    *out = UINT32_C(0x80000000) | ((uint32_t)source << 24) | (m - 1);
    return 1;
}
#endif
