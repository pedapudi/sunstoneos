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
