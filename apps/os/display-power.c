/* The display service's shared providers (apps/os/display-power.h), the same calls G2D makes (apps/os/g2d.c): the rail
 * ledger, the PMIC, the power-domain owner's row for domain 1, the OS IOMMU and the owner memory. */
#include "display-power.h"
#include "os.h"
#include "application.h"
#include "board.h"
#include "app_large.h"
#include "iommu.h"
#include "owner-memory.h"
#include "a733_power_domains.h"
#include "aarch64_device_memory.h"
#include "sunstone_deadline.h"
#include "sunstone_stack_callbacks.h"
#include "FreeRTOS.h"
#include "task.h"
#include <string.h>

#define OWNER UINT64_C(0x5344495300000001) /* "DIS", lease owner of the rails and the domain row */
#define MASTER 8u                          /* the DE's IOMMU master (sun60iw2p1.dtsi de@5000000: iommus <&mmu_aw 8 1>) */
#define COMMAND_BYTES 4096u
/* Extents an output can show from at once: a frame, the one it replaces and one being filled, with one spare. A choice,
 * not a hardware limit: the IOMMU has room for many more. */
#define MAPS 4u

static void *const *owner_task;
static struct a733_power_domain_row row;
static struct a733_rail_token rail;
static uint32_t *command;
static struct os_iommu_iova command_range;
static uint32_t command_iova;
static struct {uint64_t base,bytes;struct os_iommu_iova range;uint32_t iova,used;} maps[MAPS];
static unsigned attached,requested;
static uint32_t uses;

static void wake_owner(void *unused){(void)unused;if(*owner_task)xTaskNotifyGive((TaskHandle_t)*owner_task);}
int os_display_power_start(void *const *task)
{
    owner_task=task;
    if(!a733_power_domain_row_init(&row,&providers.domains,1,OWNER,&rail))return 0;
    row.wake=SS_STACK_BIND(a733_power_domain_row.wake,wake_owner);
    return 1;
}
static uint64_t now_us(void){return sunstone_deadline_now_us();}
/* A provider that is busy with another owner answers within its own operation; 50 us is the retry spacing G2D uses. */
static void pause(void){const uint64_t t=now_us()+50;while(now_us()<t)(void)sunstone_deadline_wait_until(t);}
/* One PMIC snapshot of CLDO2 under the supply's shared lease. Its bound is the power owner's budget for its two boot
 * snapshots (A733_POWER_SUPPLY_BUDGET_US), which this one fits in. */
int os_display_cldo2(struct a733_pmic_snapshot *s,uint32_t *detail)
{
    *detail=0;
    struct a733_pmic *pmic=&providers.shared.pmic;
    const uint64_t until=now_us()+A733_POWER_SUPPLY_BUDGET_US;
    struct a733_pmic_request request={0};
    enum a733_pmic_status r;
    while((r=a733_pmic_submit(pmic,OWNER,&rail,A733_RAIL_CLDO2,until,&request))==A733_PMIC_BUSY&&now_us()<until)pause();
    if(r!=A733_PMIC_PENDING||!request.id){*detail=0x700u|r;return 0;}
    while(((r=a733_pmic_result(pmic,&request,s))==A733_PMIC_PENDING||r==A733_PMIC_BUSY)&&now_us()<until)pause();
    /* A complete or expired request ends its borrow of the rail token at the reap. The provider ends an unfinished one
     * at its deadline, at the power service's next step, which runs every tick while PMIC work is queued. */
    const uint64_t ended=until+providers.domains.config.tick_us;
    enum a733_pmic_status q;
    while((q=a733_pmic_reap(pmic,&request))==A733_PMIC_BUSY||(q==A733_PMIC_PENDING&&now_us()<ended))pause();
    if(r!=A733_PMIC_COMPLETE){*detail=0x800u|r;return 0;}
    return 1;
}
int os_display_supply(uint32_t *detail)
{
    *detail=0;
    /* HDMI's 0.8 V (DCDC2) and 1.8 V (CLDO2, VCC18_HDMI) supplies, as the HDMI images leased them. The retries are
     * bounded as os_owner_rail's (apps/os/device-owner.c). */
    const uint64_t limit=now_us()+50000;
    while(!rail.id){
        const enum a733_rail_result r=a733_rail_acquire(&providers.shared.rails,OWNER,
            A733_RAIL_BIT(A733_RAIL_DCDC2)|A733_RAIL_BIT(A733_RAIL_CLDO2),0,OS_NO_DEADLINE_US,&rail);
        if(r==A733_RAIL_BUSY&&now_us()<limit){pause();continue;}
        if(r!=A733_RAIL_READY&&r!=A733_RAIL_PENDING){*detail=0x100u|r;return 0;}
    }
    for(;;){
        const enum a733_rail_result r=a733_rail_poll(&providers.shared.rails,&rail);
        if(r==A733_RAIL_READY)break;
        if((r!=A733_RAIL_BUSY&&r!=A733_RAIL_PENDING)||now_us()>=limit){*detail=0x200u|r;return 0;}
        pause();
    }
    /* The power owner verifies DCDC2 at 800 mV once per boot and wakes every row when it publishes the result. */
    const uint64_t until=a733_power_supply_deadline(&providers.domains,OS_NO_DEADLINE_US);
    for(;;){
        const unsigned w=a733_power_authority_load(&providers.shared.rails.authority);
        if(w&A733_POWER_DCDC2_VERIFIED)return 1;
        if((w&A733_POWER_SUPPLY_DONE)||now_us()>=until){*detail=0x400u|w;return 0;}
        (void)sunstone_deadline_wait_until(until);
    }
}
void os_display_supply_release(void)
{
    /* Domain 1 stays ON once its row is admitted (only domain 5 accepts OFF), and the row pins the rail token, so the
     * rails are returned only if the domain was never requested. */
    if(rail.id&&!requested&&a733_rail_release(&providers.shared.rails,&rail,OS_NO_DEADLINE_US)==A733_RAIL_READY)
        rail=(struct a733_rail_token){0};
}
int os_display_domain(uint32_t *detail)
{
    *detail=0;
    if(a733_power_domain_state(&row)==A733_POWER_ROW_ON)return 1;
    if(!a733_power_domain_request(&row,1)){*detail=0x500u;return 0;}
    requested=1;
    const uint64_t until=a733_power_row_deadline(&providers.domains,now_us(),OS_NO_DEADLINE_US);
    for(;;){
        const enum a733_power_row_state r=a733_power_domain_state(&row);
        if(r==A733_POWER_ROW_ON)return 1;
        if(r!=A733_POWER_ROW_PENDING||now_us()>=until){*detail=0x600u|r;return 0;}
        (void)sunstone_deadline_wait_until(until);
    }
}
uint32_t *os_display_command(void)
{
    if(!command)command=os_owner_memory(COMMAND_BYTES,COMMAND_BYTES,OS_MEMORY_DEVICE);
    return command;
}
int os_display_map(uint64_t base,uint64_t bytes,uint32_t *iova,uint32_t *iova_command)
{
    /* The application may release an extent and acquire another at the same address, so the size is part of the key. */
    unsigned free=0;
    for(unsigned i=0;i<MAPS;++i){
        if(maps[i].base==base&&maps[i].bytes==bytes){maps[i].used=++uses;*iova=maps[i].iova;*iova_command=command_iova;return 1;}
        if(maps[i].used<maps[free].used)free=i;
    }
    /* With no entry unused, the one shown longest ago goes: each show waits for its flip, so only the last is on screen. */
    if(maps[free].base){
        if(os_iommu_release(&maps[free].range)!=1)return 0;
        memset(&maps[free],0,sizeof maps[free]);
    }
    if(!os_display_command())return 0;
    /* 2 MiB alignment keeps an extent's blocks on the IOMMU's second-level boundaries, as G2D maps them. */
    struct a733_iommu_span span[2]={{0,base,bytes,A733_IOMMU_READ}};
    if(os_iommu_iova(bytes,UINT64_C(0x200000),&span[0].iova,&maps[free].range,1u<<MASTER,0)!=1)return 0;
    unsigned n=1;
    if(!attached){
        uint64_t at;
        if(os_iommu_iova(COMMAND_BYTES,COMMAND_BYTES,&at,&command_range,1u<<MASTER,0)!=1){
            (void)os_iommu_release(&maps[free].range);return 0;}
        span[n++]=(struct a733_iommu_span){at,(uint64_t)(uintptr_t)command,COMMAND_BYTES,A733_IOMMU_READ};
        if(os_iommu_attach(1u<<MASTER,span,n)!=1){
            /* An attach that recorded ownership must be detached; one refused cleanly returns its addresses. */
            if(os_iommu_owner()->attached>>MASTER&1u)(void)os_iommu_detach(1u<<MASTER);
            else{(void)os_iommu_release(&maps[free].range);(void)os_iommu_release(&command_range);}
            return 0;
        }
        attached=1;command_iova=(uint32_t)at;
    }else if(os_iommu_map(span,1,1u<<MASTER)!=1){
        (void)os_iommu_release(&maps[free].range);return 0;
    }
    maps[free].base=base;maps[free].bytes=bytes;maps[free].used=++uses;maps[free].iova=(uint32_t)span[0].iova;
    *iova=maps[free].iova;*iova_command=command_iova;
    return 1;
}
int os_display_detach(void)
{
    if(attached||(os_iommu_owner()->attached>>MASTER&1u)){
        if(os_iommu_detach(1u<<MASTER)!=1)return 0;
    }
    attached=0;command_iova=0;
    memset(maps,0,sizeof maps);
    memset(&command_range,0,sizeof command_range);
    return 1;
}
int os_display_extent(uint64_t address,uint64_t *base,uint64_t *bytes,unsigned *access)
{return os_large_extent(address,base,bytes,access);}
int os_display_clean(uintptr_t first,size_t row_bytes,size_t stride,size_t rows)
{return aarch64_device_cache_rect(AARCH64_CACHE_CLEAN,first,row_bytes,stride,rows);}
