#ifndef SUNSTONE_A733_MMC_PLATFORM_NATIVE_H
#define SUNSTONE_A733_MMC_PLATFORM_NATIVE_H
#include "a733_mmc_platform.h"
#include "a733_mmc_read.h"
#include "a733_storage_update.h"
#include "a733_storage_bounds.h"
struct a733_platform_locks;
struct a733_mmc_platform_native {
    struct a733_mmc_platform_ops operations;
    struct a733_platform_locks *locks;
    void *owner_task,*admission_cookie;
    int (*admit)(void *,const struct a733_mmc_platform_config *,const struct a733_clock_token *);
    enum sunxi_mmc_kind kind;
    enum a733_mmc_emmc_host emmc_host;
    struct a733_storage_update *update;
    const struct a733_storage_bounds *bounds; /* Bounded descriptor-DMA writer; write-capable builds only. */
    uint32_t write_dma_blocks; /* Derived from the bound platform's descriptor area. */
    unsigned initialized;
    unsigned holding; /* Register mutex entered by this binding, until leave or retain. */
    enum sunxi_mmc_sd_profile sd_profile; /* Set by successful actual platform admission. */
    unsigned bank_1v8; /* This binding stored the selector write to 1.8 V; only then is the write back to 3.3 V admitted. */
    unsigned pf_switchable; /* Set by successful admission from the board description (a733_mmc_platform_config.pf_switchable). */
    unsigned pf_mode_set, pf_mode_found; /* This binding stored the PF withstand field's move to adaptive; the field it replaced. */
};
/* Pure selected-aperture filter. Parent clocks, shared storage fabric, voltage,
 * PMIC, other storage controllers and card data writes are never writable. The
 * native adapter separately admits the UHS-I profile's one PF selector write. */
static inline int a733_mmc_platform_native_address_selected(enum sunxi_mmc_kind kind,
    enum a733_mmc_emmc_host host,uintptr_t a,unsigned writing)
{
    if((kind!=SUNXI_MMC_SD&&kind!=SUNXI_MMC_EMMC)||(a&3)||
       (unsigned)host>A733_MMC_EMMC_SDC3||(kind==SUNXI_MMC_SD&&host))return 0;
    unsigned index=a733_mmc_slot(kind,host);
    uintptr_t base=A733_MMC_BASE(index);
    if(a>=base&&a<=base+0x300) {
        switch(a-base) {
        case 0:case 4:case 8:case 0xc:case 0x10:case 0x14:case 0x18:case 0x1c:
        case 0x30:case 0x38:case 0x54:case 0x58:case 0x5c:case 0x80:case 0x8c:
        case 0x104:case 0x10c:case 0x140:case 0x144:return 1;
        /* IDMAC: FIFO watermarks, list base and status. The platform admits
         * their values only for a configuration with a descriptor area. */
        case 0x40:case 0x84:case 0x88:return 1;
        case 0x48:case 0x4c:case 0x90:return !writing; /* Transferred byte counts and the current host descriptor, read only (timing and the write fault's position). */
        case 0x100:return kind==SUNXI_MMC_SD; /* Read threshold: SD UHS-I only. */
        case 0x7c:return index==3&&!writing;
        case 0x20:case 0x24:case 0x28:case 0x2c:case 0x3c:case 0x200:case 0x300:return !writing;
        default:return 0;
        }
    }
    uintptr_t module=A733_MMC_MODULE(index);
    if(a==module||a==A733_MMC_BUS(index))return 1;
    if(a>=0x02002000&&a<0x02004000) {
        switch(a-0x02002000) {
        case 0:case 0xa0:case 0xa8:case 0xac:case 0x500:case 0x580:case 0x588:
        case 0x59c:case 0x5c0:case 0x5e0:case 0x1908:case 0x1988:return !writing;
        default:return 0;
        }
    }
    if(a==0x02000040||a==0x02000048||a==0x02000070||a==0x07090160)return !writing;
    /* GICD_ICENABLER, ICPENDR and ICACTIVER of the controller's interrupt (the native adapter admits its bit only). */
    if(a==0x03400198||a==0x03400298||a==0x03400398)return 1;
    return !writing&&(a==0x03400000||a==0x03400118||a==0x03400218||a==0x03400318);
}
static inline int a733_mmc_platform_native_address(enum sunxi_mmc_kind kind,uintptr_t a,unsigned writing)
{return a733_mmc_platform_native_address_selected(kind,A733_MMC_EMMC_SDC2,a,writing);}
/* Designated real FreeRTOS task and same common register mutex as other users.
 * kind is immutable and admission must authenticate this exact selection. */
int a733_mmc_platform_native_init(struct a733_mmc_platform_native *,
    struct a733_platform_locks *,void *owner_task,enum sunxi_mmc_kind,
    int (*admit)(void *,const struct a733_mmc_platform_config *,const struct a733_clock_token *),void *);
/* Explicit eMMC host selection; the existing initializer retains SDC2 default. */
int a733_mmc_platform_native_init_selected(struct a733_mmc_platform_native *,
    struct a733_platform_locks *,void *owner_task,enum sunxi_mmc_kind,enum a733_mmc_emmc_host,
    int (*admit)(void *,const struct a733_mmc_platform_config *,const struct a733_clock_token *),void *);
/* Exact data-write boundary used by the native adapter after task/mutex
 * admission. It adds no write authority to the default aperture filter. */
static inline int a733_mmc_platform_native_transfer_allowed(enum sunxi_mmc_kind kind,
    enum a733_mmc_emmc_host host,const struct a733_storage_update *u,uintptr_t a,uint32_t v)
{
#ifdef SUNXI_MMC_READ_ONLY
    (void)kind;(void)host;(void)u;(void)a;(void)v;return 0; /* A read-only core links no write boundary. */
#else
    return u&&u->platform&&u->platform->config.kind==kind&&u->platform->config.emmc_host==host&&
        a733_storage_update_mmio(u,a,v);
#endif
}
/* The same boundary for one FIFO write burst of count words. */
static inline int a733_mmc_platform_native_fifo_allowed(enum sunxi_mmc_kind kind,
    enum a733_mmc_emmc_host host,const struct a733_storage_update *u,uintptr_t a,unsigned count)
{
#ifdef SUNXI_MMC_READ_ONLY
    (void)kind;(void)host;(void)u;(void)a;(void)count;return 0;
#else
    return u&&u->platform&&u->platform->config.kind==kind&&u->platform->config.emmc_host==host&&
        a733_storage_update_fifo(u,a,count);
#endif
}
/* The adapter's rule for a write of `v` to the SMHC module register whose current value is `old`, with the controller bus register at
 * `bus`: only the module's own fields change; the running settings of the profile are admitted; and the terminal close, which restores
 * the inherited setting, is admitted for the high-speed and UHS-I profiles only once the module is off (neither value has bit 31) and the
 * bus reset is asserted (bus bits 0 and 16 clear). A pure function so that the adapter and the host models of the platform apply the
 * same rule. */
static inline int a733_mmc_platform_native_module_write_allowed(enum sunxi_mmc_kind kind,enum sunxi_mmc_sd_profile profile,
    uint32_t old,uint32_t v,uint32_t bus)
{
    const uint32_t mask=UINT32_C(0x87001f1f);
    if((old^v)&~mask)return 0;
    unsigned uhs=kind==SUNXI_MMC_SD&&profile==SUNXI_MMC_SD_UHS_SDR104;
    uint32_t setting=v&(mask&~UINT32_C(0x80000000));
    if(setting==29)return 1;
    if(kind!=SUNXI_MMC_SD||!profile)return 0;
    if (uhs && SUNSTONE_A733_OS_SD_SDR104_200 && setting == UINT32_C(0x01000000)) return 1;
    int running=uhs?(setting==UINT32_C(0x02000000)||setting==UINT32_C(0x01000001)||((setting&~31u)==UINT32_C(0x01000000)&&(setting&31u)>=3)):
        ((setting&~31u)==UINT32_C(0x01000000)&&(profile==SUNXI_MMC_SD_DEFAULT4?(setting&31u)>=7:(setting&31u)==3));
    if(running)return 1;
    /* Terminal close: the exact inherited factors, only after module and bus are off with reset asserted. */
    return (profile==SUNXI_MMC_SD_HIGH_SPEED4||uhs)&&!((old|v)&UINT32_C(0x80000000))&&!(bus&UINT32_C(0x10001));
}
/* Bind once after the actual service owns this exact platform. Existing native
 * initialization and address helper remain read-only until this binding. */
int a733_mmc_platform_native_bind_update(struct a733_mmc_platform_native *,struct a733_storage_update *);
/* Bind once the runner-admitted bounds object (a733_storage_bounds.h). CMD25 and the write threshold register are
 * then writable, each only while the object is verified and the command's whole sector range lies in a write range.
 * The binding refuses unless the platform that owns this adapter has identified an SD card addressed by sector: the
 * test is made here, from the platform's card, and cannot be skipped. SD only; absent from the read-only build. */
int a733_mmc_platform_native_bind_bounds(struct a733_mmc_platform_native *,const struct a733_mmc_platform *,
                                         const struct a733_storage_bounds *);
#endif
