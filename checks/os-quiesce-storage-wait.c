/* Production native wait functions, with modeled IRQ, card and lease effects. */
#include <assert.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "a733_mmc_platform.h"
#include "a733_storage_bounds.h"
#include "device_memory_pool.h"
#include "storage_wait.h"
#include "sd_note.h"
#include "sd_hw.h"
#include "fat32_rw.h"
#include "os-boot.h"
#define SUNSTONE_DEADLINE_ERROR (-1)
#define SUNSTONE_DEADLINE_NOTIFIED 1
#define DIAGP(stage,detail) ((void)(stage),(void)(detail),(const void *)0)
#define PLAT(r) (r)
#define DIAG(stage,detail) ((void)(stage),(void)(detail),0)
#define PLATX(r) (r)
static struct {struct {atomic_uint pmic_ready;} shared;} providers;
static struct a733_mmc_platform platform;
/* As apps/os/os.h: a bound no operation reaches. */
#define OS_NO_DEADLINE_US (UINT64_MAX/24u)
static struct a733_mmc_platform_config config={.deadline_us=5000000};
static struct sunxi_mmc_result result;
static struct sunxi_mmc_card card={.card_hz=25000000,.bus_width=4,.sectors=32768};
enum { SD_WRITE_DENIED, SD_WRITE_BENCH, SD_WRITE_CARD, SD_MEDIA_RETIRED };
static atomic_uchar write_policy;
static struct os_boot test_boot;
const struct os_boot *os_boot(void){return &test_boot;}
static uint64_t last_sector;
static uint32_t last_count;
static uint8_t *last_dma;
static struct a733_storage_bounds bounds;
static const size_t buffer_bytes = 131072;
static uint8_t *buffers, *write_region;
static size_t write_region_bytes;
enum { AARCH64_CACHE_CLEAN, AARCH64_CACHE_INVALIDATE };
static struct { int operation; uintptr_t address; size_t bytes; unsigned calls; } cache;
static int aarch64_device_cache(int operation,uintptr_t address,size_t bytes)
{
    cache.operation=operation;
    cache.address=address;
    cache.bytes=bytes;
    ++cache.calls;
    return 1;
}
enum { SD_BOUNCE_BUFFER = 0 };
static uint64_t os_sd_write_pieces,os_sd_write_sectors,os_sd_mode[5],busy_total;
static uint64_t first_fault_detail, saved_where;
static unsigned first_fault_piece, first_fault_idst, saved_aux, restarts;
static uint64_t clock_us, closing;
static uint64_t write_allowances[3];
static unsigned write_progress_calls;
static int requested, scenario, starts, polls, takes, recoveries, close_calls, retained, released, sleeps;
static int yields, milestones;
static uint64_t slept_us;
/* The identification waits yield to owners of the same priority and log the sweep's start. */
#define taskYIELD() ((void)++yields)
static void open_milestone(const char *event){assert(!strcmp(event,"card tuning started"));++milestones;}
static int opened=1;
static unsigned reopened;
static uint32_t os_sd_bank_first[3], os_sd_bank_reopen[3];
static uint8_t os_sd_pf_closed;
static atomic_uint close_proven;
static struct device_memory_lease descriptor_lease;
static struct device_memory_pool descriptor_pool={.initialized=1};
static uint64_t now_us(void){return clock_us;}
static uint64_t os_stop_deadline_us(void){return closing;}
static int os_stop_requested(void){return requested;}
/* The card's closing (apps/os/sd_owner.c os_sd_closing): with no resident stop linked, the stop request itself. */
static int os_sd_closing(void){return os_stop_requested();}
typedef void *TaskHandle_t;
static TaskHandle_t sd_task_handle=(TaskHandle_t)1;
static _Atomic(TaskHandle_t) pmic_waiter;
static int board_is_live=1;
static unsigned sd_notifies;
static void pmic_publish_ready(void);
static TaskHandle_t xTaskGetCurrentTaskHandle(void)
{
    if(scenario==35)pmic_publish_ready(); /* between the fast path and registration */
    return sd_task_handle;
}
static void xTaskNotifyGive(TaskHandle_t task){assert(task==sd_task_handle);++sd_notifies;}
static int board_live(void *p)
{
    (void)p;
    if(scenario==36)pmic_publish_ready(); /* registered, before the second check */
    return board_is_live;
}
static int in_region(const uint8_t *p,size_t n){(void)p;(void)n;return 1;}
static int write_fail(unsigned s,enum a733_mmc_platform_result r,uint64_t b,uint32_t n)
{(void)s;(void)r;(void)b;(void)n;return 0;}
static uint64_t os_sd_diag[4];
#define GIC_TRIES OS_SD_GIC_TRIES
static int sd_gic,irq_live,irq_owner_on,mask_polls;
static atomic_uint irq_stray_count;
static uint32_t sd_irq_state(void){return 0;}
static int gicv3_spi_mask(int *gic){assert(gic==&sd_gic);return 1;}
static int gicv3_spi_masked(int *gic)
{
    assert(gic==&sd_gic);
    ++mask_polls;
    if(scenario==27 || scenario==29){
        /* Change classes before a pending or delayed mask check returns. */
        closing=5000;
        if(scenario==29){clock_us=300;return 1;}
        return 0;
    }
    return 1;
}
int a733_mmc_platform_irq(struct a733_mmc_platform *p,int enable)
{
    assert(p==&platform && !enable && scenario!=27 && scenario!=29);
    return 1;
}
static unsigned board_live_refusal(void){return 0;}
void os_sd_write_progress(uint64_t allowance_us)
{
    if(scenario!=0)return;
    assert(write_progress_calls<sizeof write_allowances/sizeof *write_allowances);
    write_allowances[write_progress_calls++]=allowance_us;
}
static void record_mode(void){assert(!requested);}
static unsigned irq_suspends;
static int irq_suspend(void){++irq_suspends;return 1;}
static int irq_resume(void){assert(!requested);return 1;}
void a733_storage_bounds_authority(const struct a733_storage_bounds *b,struct sunxi_mmc_write_authority *a)
{(void)b;memset(a,0,sizeof *a);}
static void before_hardware(uint64_t deadline)
{assert(!closing||clock_us<closing);assert(deadline>clock_us);assert(!closing||deadline<=closing);}
enum a733_mmc_platform_result a733_mmc_platform_write_dma(struct a733_mmc_platform *p,const struct sunxi_mmc_write_authority *a,uintptr_t t,uint64_t b,uint32_t n,const uint8_t *s,uint64_t d)
{
    (void)p;(void)a;(void)t;(void)b;(void)n;(void)s;before_hardware(d);++starts;
    if(scenario==9){requested=1;closing=0;}
    return A733_MMC_PENDING;
}
enum a733_mmc_platform_result a733_mmc_platform_sd_status(struct a733_mmc_platform *p,uint8_t *b,uint64_t d)
{
    before_hardware(d);++starts;
    b[10]=p->core.card.signal_1v8 ? 0xa0 : 0x90;
    b[14]=p->core.card.signal_1v8 ? 9 : 10;
    return A733_MMC_PENDING;
}
enum a733_mmc_platform_result a733_mmc_platform_read(struct a733_mmc_platform *p,uint64_t sector,
    uint32_t blocks,uint8_t *buffer,size_t bytes,uint64_t deadline)
{
    assert(p==&platform && scenario>=14 && sector==last_sector && blocks==last_count &&
           buffer==last_dma && bytes==(size_t)blocks*512 && deadline>clock_us);
    ++starts;
    if(scenario==31){
        p->core.borrowed=buffer;
        p->fault=1;
        return A733_MMC_RETAINED;
    }
    if(scenario>=18){
        assert(deadline-clock_us<=OS_SD_READ_US(OS_SD_READ_SECTORS));
        for(size_t i=0;i<bytes;++i)buffer[i]=(uint8_t)(sector+i/512u+i);
    }
    return A733_MMC_PENDING;
}
enum a733_mmc_platform_result a733_mmc_platform_poll(struct a733_mmc_platform *p)
{
    assert(p==&platform && (!closing||clock_us<closing));++polls;
    if(scenario==0){
        if(polls==1){
            p->core.result.transferred_bytes=SUNXI_MMC_BLOCK_BYTES/2;
            return A733_MMC_PENDING;
        }
        p->core.result.transferred_bytes=SUNXI_MMC_BLOCK_BYTES;
        p->core.result.submitted=SUNXI_MMC_BLOCK_BYTES;
        return A733_MMC_COMPLETE;
    }
    if(scenario==32)return A733_MMC_COMPLETE;
    if(scenario>=22 && close_calls){
        /* Only the platform's identification drain can still be polled.
         * The next class publishes a later deadline while the poll runs. */
        if(scenario==24)closing+=5000;
        if(scenario==26){p->core.state=SUNXI_MMC_READY;return A733_MMC_READY;}
        return A733_MMC_PENDING;
    }
    if(scenario>=22){
        /* The stop is already visible when the failed DMA poll returns. */
        if(scenario==22){requested=1;closing=clock_us+1250;return A733_MMC_ERROR;}
        /* Fail the DMA read, then stop during identification or the card lookup.
         * Time remains for cleanup, but the owner must admit no more recovery work. */
        if(!recoveries)return A733_MMC_ERROR;
        assert(!requested);
        clock_us+=200;
        if(scenario==30){p->core.state=SUNXI_MMC_READY;return A733_MMC_READY;}
        requested=1;
        closing=clock_us+1250;
        return A733_MMC_PENDING;
    }
    if(scenario>=18)return A733_MMC_COMPLETE;
    if(scenario==14)return clock_us>=105000u?A733_MMC_COMPLETE:A733_MMC_PENDING;
    if(scenario==15){
        if(!recoveries)return clock_us>=90000u?A733_MMC_ERROR:A733_MMC_PENDING;
        if(starts==1){              /* identification after the recovery takes 200 ms */
            clock_us+=200000u;
            return A733_MMC_READY;
        }
        return A733_MMC_COMPLETE;
    }
    if(scenario==11){requested=1;closing=1000;clock_us+=200;return A733_MMC_PENDING;}
    if(scenario==17){
        /* Identification: three platform stages of 400 us each before the core runs, then the core's commands. Each
         * command is on the bus for 30 us (no wait named), a 700 us hold (a timer) follows the third poll of the core,
         * the sweep starts at the fifth and the card is ready at the eighth. */
        assert(polls<64);
        if(polls<=3){clock_us+=400;return A733_MMC_PENDING;}
        p->core.state=SUNXI_MMC_IDENTIFY;clock_us+=30;
        if(polls==6){p->core.retry_us=clock_us+700;return A733_MMC_PENDING;}
        if(polls>=8)return A733_MMC_READY;
        p->core.tuning=polls>=5;
        return A733_MMC_PENDING;
    }
    if(scenario==3){requested=1;closing=1000;return A733_MMC_ERROR;}
    if(scenario==5)return A733_MMC_COMPLETE;
    return A733_MMC_PENDING;
}
enum a733_mmc_platform_result a733_mmc_platform_take(struct a733_mmc_platform *p,struct sunxi_mmc_result *r,uint64_t d)
{
    (void)p;before_hardware(d);++takes;
    if(scenario==19){
        assert(d<=OS_SD_READ_US(OS_SD_READ_SECTORS));
        clock_us=d;
        return A733_MMC_BUSY;
    }
    if(scenario==5){requested=1;closing=1000;clock_us+=200;return A733_MMC_BUSY;}
    r->error=SUNXI_MMC_OK;r->confirmed_blocks=1;r->received=scenario==32?SUNXI_MMC_SD_STATUS_BYTES:(size_t)last_count*512;
    return A733_MMC_READY;
}
enum a733_mmc_platform_result a733_mmc_platform_recover(struct a733_mmc_platform *p,uint64_t d)
{
    (void)p;before_hardware(d);++recoveries;
    if(scenario>=22){p->core.state=SUNXI_MMC_IDENTIFY;p->deadline=d;}
    else if(scenario!=15){requested=1;closing=1000;}
    return A733_MMC_PENDING;
}
enum a733_mmc_platform_result a733_mmc_platform_card(struct a733_mmc_platform *p,struct sunxi_mmc_card *c,uint64_t d)
{
    before_hardware(d);
    if(scenario==30){
        /* The card matches, but a stop arrives during the metadata call. */
        assert(p->core.state==SUNXI_MMC_READY && c==&card && !requested);
        requested=1;closing=clock_us+1250;
    }
    return A733_MMC_READY;
}
enum a733_mmc_platform_result a733_mmc_platform_close(struct a733_mmc_platform *p,uint64_t d)
{
    (void)p;before_hardware(d);++close_calls;
    if(scenario==12){requested=1;closing=1000;}
    if(scenario==28){assert(d==250);clock_us=d;closing=5000;return A733_MMC_INVALID;}
    if(scenario==23)closing+=5000;
    if(scenario>=22)return A733_MMC_INVALID;
    return scenario==7?A733_MMC_CLOSED:A733_MMC_PENDING;
}
enum a733_mmc_platform_result a733_mmc_platform_retain(struct a733_mmc_platform *p)
{
    (void)p;++retained;
    if(scenario==24 && retained==1)closing=clock_us+350;
    if((scenario==26 || scenario==30) && p->core.state==SUNXI_MMC_READY)return A733_MMC_RETAINED;
    if(scenario>=23){
        assert(clock_us<OS_SD_CLOSE_WORST_US);
        return A733_MMC_BUSY;
    }
    return A733_MMC_RETAINED;
}
int device_memory_release(struct device_memory_pool *p,struct device_memory_lease l)
{(void)p;(void)l;++released;return 1;}
enum sunxi_mmc_wait sunxi_mmc_wait_hint(const struct sunxi_mmc *p,uint32_t *us)
{
    if(scenario!=17){*us=0;return SUNXI_MMC_WAIT_IRQ;}
    /* As the core: a timer while its hold lasts, else no wait while a command is on the bus. */
    if(clock_us<p->retry_us){*us=(uint32_t)(p->retry_us-clock_us);return SUNXI_MMC_WAIT_TIMER;}
    return SUNXI_MMC_WAIT_NONE;
}
static int sunstone_deadline_wait_until(uint64_t until)
{
    ++sleeps;
    assert(until>=clock_us);
    slept_us+=until-clock_us;
    if(scenario==34||scenario==37){
        assert(until==1000+OS_SD_PMIC_WAIT_US && atomic_load(&pmic_waiter)==sd_task_handle);
        if(sleeps==1){clock_us=1500;return SUNSTONE_DEADLINE_NOTIFIED;}
        if(scenario==34){
            clock_us=8000;
            pmic_publish_ready();
            return SUNSTONE_DEADLINE_NOTIFIED;
        }
    }
    if(scenario==38){
        board_is_live=0;
        os_sd_pmic_ready();
        return SUNSTONE_DEADLINE_NOTIFIED;
    }
    if(scenario==39&&sleeps==1){
        closing=4000;
        clock_us=2000;
        return SUNSTONE_DEADLINE_NOTIFIED;
    }
    if((scenario==1||scenario==4||scenario==13)&&!requested){requested=1;closing=1000;clock_us=500;return SUNSTONE_DEADLINE_NOTIFIED;}
    assert(!closing||until<=closing);clock_us=until;return 0;
}
/* Dispatch the FAT32 device callback synchronously to the native read path. */
enum { K_READ, FILE_SECTORS = 8193 };
struct request { unsigned kind; uint64_t sector; uint32_t count; uint8_t *buffer; };
static int writer_slot;
static atomic_int card_client;
static int reader_starts;
static int start(void) {++reader_starts; return 1;}
static int admitted(void) {return atomic_load(&write_policy) == SD_WRITE_BENCH;}
static const struct os_sd_hw *hw;
static int post(int *,struct request *,int);
#include "storage-native-wait-model.h"
static int post(int *slot,struct request *r,int wait)
{
    assert(slot==&writer_slot && wait && r->kind==K_READ);
    if (scenario == 20 || scenario == 21) {
        assert(reader_starts == 1 && !starts);
        last_sector=0;
        last_count=1;
        last_dma=buffers;
        return sd_read(NULL,r->sector,r->count,r->buffer);
    }
    last_sector=8u+(uint64_t)starts*OS_SD_READ_SECTORS;
    last_count=FILE_SECTORS-(uint32_t)starts*OS_SD_READ_SECTORS;
    if(last_count>OS_SD_READ_SECTORS)last_count=OS_SD_READ_SECTORS;
    last_dma=buffers;
    return sd_read(NULL,r->sector,r->count,r->buffer);
}
static void check_sync(uint8_t *start,size_t bytes,int allowed)
{
    const unsigned phases[]={SUNXI_MMC_DMA_BEFORE,SUNXI_MMC_DMA_AFTER};
    for(unsigned i=0;i<2;++i){
        cache.calls=0;
        int ok=dma_sync(NULL,start,bytes,phases[i]);
        if(ok!=allowed || cache.calls!=(unsigned)allowed)
            fprintf(stderr,"dma_sync write=%u offset from bounce=%td bytes=%zu phase=%u expected=%d result=%d calls=%u\n",
                    platform.core.dma_write,start-buffers,bytes,phases[i],allowed,ok,cache.calls);
        assert(ok==allowed && cache.calls==(unsigned)allowed);
        if(allowed){
            assert(cache.operation==(i?AARCH64_CACHE_INVALIDATE:AARCH64_CACHE_CLEAN));
            assert(cache.address==(uintptr_t)start && cache.bytes==bytes);
        }
    }
}
int main(int argc,char **argv)
{
    assert(argc==2);scenario=atoi(argv[1]);
    static uint8_t payload[512] __attribute__((aligned(64)));
    if(scenario==2||scenario==6||scenario==7||scenario==8){requested=1;closing=scenario==8?0:1000;}
    if(scenario>=33 && scenario<=39){
        uint64_t elapsed=0;
        clock_us=1000;
        if(scenario==33)pmic_publish_ready();
        assert(sd_wait_pmic(&elapsed)==(scenario<=36));
        assert(!atomic_load(&pmic_waiter));
        if(scenario==34)assert(sleeps==2 && sd_notifies==1 && clock_us==8000);
        else if(scenario==37)assert(sleeps==2 && !sd_notifies && elapsed==OS_SD_PMIC_WAIT_US/1000u);
        else if(scenario==38)assert(sleeps==1 && sd_notifies==1);
        else if(scenario==39)assert(sleeps==2 && !sd_notifies && clock_us==4000 && elapsed==3);
        else assert(!sleeps && sd_notifies==(scenario==36));
        const unsigned count=sd_notifies;
        pmic_publish_ready();
        assert(sd_notifies==count);
    } else if(scenario==32){
        /* In each mode the inactive size is larger. One SD Status read supplies both. */
        for(unsigned mode=0;mode<2;mode++){
            uint32_t unit,boot;
            platform.core.card.signal_1v8=mode;
            assert(hw_allocation_unit(&unit,&boot) && unit==8192 && boot==16384);
        }
        assert(starts==2 && takes==2);
    } else if(scenario>=27 && scenario<=29){
        requested=1;closing=250;
        buffers=payload;
        descriptor_lease.pool=(uintptr_t)&descriptor_pool;
        if(scenario==28){
            /* The 1.8 V reopen uses the same close and retention interval. */
            assert(close_platform(OS_NO_DEADLINE_US)==A733_MMC_INVALID && close_calls==1 && clock_us==250);
        } else {
            os_sd_close_owner();
            assert(mask_polls==1 && !close_calls && clock_us==(scenario==27?250u:300u));
        }
        assert(!retained && !released && opened && !close_proven && buffers==payload && descriptor_lease.pool);
    } else if(scenario==25){
        /* Metadata can stay BUSY even without a supervisor deadline. */
        buffers=payload;
        descriptor_lease.pool=(uintptr_t)&descriptor_pool;
        os_sd_close_owner();
        assert(clock_us==OS_SD_CLOSE_WORST_US && retained && retained==polls);
        assert(!released && opened && !close_proven && buffers==payload && descriptor_lease.pool);
    } else if(scenario>=18){
        static _Alignas(64) uint8_t area[4096u+OS_SD_STAGING_BYTES];
        static uint8_t out[FILE_SECTORS*512u+2u];
        write_region=area;
        write_region_bytes=4096;
        buffers=area+write_region_bytes;
        if(scenario==18){
            platform.core.dma_write=1;
            check_sync(write_region,write_region_bytes,1);
            check_sync(buffers-512,1024,0); /* straddles two adjacent allocations */
            check_sync(buffers+512,buffer_bytes,0);
            check_sync(buffers,buffer_bytes,1);
            platform.core.dma_write=0;
        }
        check_sync(buffers,OS_SD_READ_SECTORS*512u,1);
        check_sync(buffers,OS_SD_READ_SECTORS*512u+512u,0);
        check_sync(write_region,512,0);
        card.card_hz=OS_SD_SLOWEST_CLOCK_HZ;
        assert(OS_SD_SECTORS==2040 && OS_SD_STAGING_BYTES>=2040u*512u);
        assert(!sd_read(NULL,UINT64_MAX,2,out));
        assert(!sd_read(NULL,8,OS_SD_READ_SECTORS+1u,out));
        assert(!starts);
        memset(out,0xa5,sizeof out);
        const uint32_t identity[4]={1,2,3,4};
        struct os_sd_hw reader={.cid=identity,.sectors=card.sectors,.sector_addressed=scenario==20,.write_admitted=admitted};
        hw=&reader;
        if(scenario==20||scenario==21){
            uint32_t cid[4],limit;
            struct fat32_device device;
            test_boot.boot_source=A733_BOOT_SOURCE_CARD;
            assert(!ss_card_open_read_only(&device,cid,1,&limit));
            test_boot.boot_source=A733_BOOT_SOURCE_BENCH;
            test_boot.bench_sd_write.sectors=card.sectors;
            assert(!ss_card_open_read_only(&device,cid,1,&limit));
            test_boot.bench_sd_write.sectors=0;
            assert(!ss_card_open_read_only(&device,cid,OS_SD_READ_SECTORS+1,&limit));
            assert(limit==OS_SD_READ_SECTORS && !card_client && !reader_starts && !starts);
            /* Even a card refused after identification has a collected read for close_ready. */
            int ok=ss_card_open_read_only(&device,cid,OS_SD_READ_SECTORS,&limit);
            assert(ok==(scenario==20) && card_client==1 && reader_starts==1 && starts==1 && takes==1 && result.received==512);
            if(ok){
                assert(!memcmp(cid,identity,sizeof cid) && device.sectors==card.sectors && device.read==writer_read);
                /* post() permits only the sector-zero read in this case. */
                assert(!device.read(NULL,device.sectors-limit,limit+1,out));
                assert(!device.read(NULL,UINT64_MAX,2,out));
                assert(!device.read(NULL,0,0,out));
                assert(!device.read(NULL,0,1,NULL));
            }
            assert(!ss_card_open_read_only(&device,cid,1,&limit) && reader_starts==1);
            puts("PASS bench reader preflight and collected sector zero before card checks");
            return 0;
        }
        /* This fixture starts after mount. Size the volume for the file so
         * its last cluster is the last legal one in the cached FAT sector. */
        enum { SPC=128, CLUSTERS=(FILE_SECTORS+SPC-1)/SPC };
        uint8_t fat[512]={0};
        _Static_assert(CLUSTERS+2<=sizeof fat/4, "file chain must fit one FAT sector");
        for(unsigned c=2;c<CLUSTERS+1;++c)fat[c*4]=(uint8_t)(c+1);
        memset(fat+4*(CLUSTERS+1),0xff,4);
        struct fwr_volume volume={.cfg={.device={.read=writer_read},.fat_window=fat},
            .data_start=8,.total_end=8+CLUSTERS*SPC,.clusters=CLUSTERS,.spc=SPC,.csize=SPC*512,
            .fat_sectors=1,.window_valid_sectors=1};
        struct fwr_cursor cursor={.stamp=1,.first=2,.cluster=2,.size=sizeof out-2};
        size_t got;
        int rc=fwr_read_cursor(&volume,&cursor,"/data",0,out+1,sizeof out-2,&got);
        if(scenario==19||scenario>=22){
            assert(rc==FWR_IO && !got && starts==1 && media_retired() && bounds.state==A733_BOUNDS_CLOSED);
            if(scenario==31){
                assert(platform.core.borrowed==buffers && !polls && !takes && !recoveries);
                assert(!sd_read(NULL,last_sector,last_count,out) && starts==1);
            } else if(scenario>=22){
                assert(last_count==8192 && !takes && requested && clock_us<closing);
                if(scenario==22)assert(!irq_suspends && !recoveries && !restarts && polls==1);
                else assert(irq_suspends==1 && recoveries==1 && restarts==1 && polls==2);
                descriptor_lease.pool=(uintptr_t)&descriptor_pool;
                const uint64_t original=closing;
                os_sd_close_owner();
                if(scenario==22)assert(retained==1 && polls==1);
                if(scenario==23)assert(clock_us==original && retained==2 && polls==4);
                if(scenario==24)assert(clock_us==550 && retained==1 && polls==3);
                /* Identification can also finish in time for containment. */
                if(scenario==26)assert(clock_us<original && retained==2 && polls==3);
                if(scenario==30)assert(clock_us<original && retained==1 && polls==2);
                assert(close_calls==1 && starts==1 && !takes && !released);
                assert(opened && !close_proven && buffers==last_dma && descriptor_lease.pool);
            } else assert(takes==1);
            for(size_t i=0;i<sizeof out;++i)assert(out[i]==0xa5);
        } else {
            assert(rc==FWR_OK && got==sizeof out-2);
            assert((unsigned)starts==(FILE_SECTORS+OS_SD_READ_SECTORS-1)/OS_SD_READ_SECTORS && takes==starts);
            assert(out[0]==0xa5 && out[sizeof out-1]==0xa5);
            for(size_t i=0;i<sizeof out-2;++i)assert(out[i+1]==(uint8_t)(8u+i/512u+i));
        }
        printf("read limit %u sectors, supervision %llu us\n",OS_SD_READ_SECTORS,(unsigned long long)OS_SD_BOUND_FILE_READ_US);
    } else if(scenario>=14&&scenario<=16){
        /* The owner receives no interrupt. The timer recheck must collect a full-buffer read after a one-sector read's
         * budget and inside its own, including one actual restart; at the stop deadline the read ends untaken. */
        static uint8_t large[131072] __attribute__((aligned(64)));
        last_sector=8;last_count=(uint32_t)(buffer_bytes/512u);last_dma=large;
        const uint64_t one=read_attempt_us(1,SUNXI_MMC_BLOCK_BYTES),full=read_attempt_us(last_count,SUNXI_MMC_BLOCK_BYTES);
        assert(sizeof large==buffer_bytes&&one<105000u&&full>105000u);
        if(scenario==16)closing=105000u;
        int ok=read_blocking(last_sector,last_count,last_dma);
        if(scenario==16)assert(!ok && !takes && !recoveries && starts==1 && clock_us==105000u);
        else {
            assert(ok && takes==1 && !retained && clock_us>=105000u);
            assert(recoveries==(scenario==15) && starts==1+(scenario==15));
            if(scenario==14)assert(clock_us<=full);
        }
    } else if(scenario==11){assert(!identify_owner());assert(polls==1&&retained==1);}
    else if(scenario==17){
        /* The platform stages spin with yields until a millisecond has passed and then pause once; the core's commands
         * are polled back to back with yields, and its hold is slept out to the microsecond; the sweep is logged once. */
        card.sectors=1;
        assert(identify_owner());
        assert(polls==8&&sleeps==2&&slept_us==1000+700&&yields==2+3&&milestones==1&&!retained);
        assert(clock_us==3*400+1000+5*30+700);
    }
    else if(scenario==12){assert(close_platform(OS_NO_DEADLINE_US)==A733_MMC_ERROR);assert(close_calls==1&&!retained&&clock_us==1000);}
    else if(scenario==13){
        uint64_t elapsed=UINT64_MAX;
        assert(!sd_wait_pmic(&elapsed));
        assert(!polls&&sleeps==1&&!elapsed&&!atomic_load(&pmic_waiter)&&!sd_notifies);
    }
    else if(scenario==6||scenario==7){
        /* A close that the controller did not prove keeps the buffers and descriptors that DMA may still use. */
        static uint8_t buffer;
        buffers=&buffer;descriptor_lease.pool=(uintptr_t)&descriptor_pool;os_sd_close_owner();
        if(scenario==6){assert(!retained&&!released&&opened&&!close_proven&&clock_us==1000&&buffers==&buffer&&descriptor_lease.pool);}
        else {assert(!retained&&released==1&&!opened&&close_proven&&!buffers&&!descriptor_lease.pool);}
    } else if(scenario==10){assert(!recover_blocking());assert(recoveries==1&&polls==0);}
    else {
        uint32_t unit=0,boot=0;
        int r=scenario==4?hw_allocation_unit(&unit,&boot):hw_write_piece(1,1,payload);
        if(scenario==0){
            assert(r==1&&starts==1&&takes==1);
            assert(write_progress_calls==3);
            assert(write_allowances[0]==OS_SD_BOUND_WRITE_US);
            assert(write_allowances[1]==OS_SD_WRITE_PROGRESS_US);
            assert(write_allowances[2]==OS_SD_WRITE_STOP_US+OS_SD_PAUSE_US);
        }
        else assert(!r);
        if(scenario==2||scenario==8)assert(!starts&&!polls);
        else assert(starts==1);
        assert(recoveries==0);
        if(scenario==1||scenario==4||scenario==5)assert(clock_us==1000);
        if(scenario==3)assert(polls==1);
        if(scenario==9)assert(polls==0);
    }
    printf("PASS native storage wait case %d: polls=%d starts=%d close=%d time=%llu us\n",scenario,polls,starts,close_calls,(unsigned long long)clock_us);
    return 0;
}
