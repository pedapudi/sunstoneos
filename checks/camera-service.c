/* Exercise the real CSI camera service (apps/os/camera.c) and the real OV5640 and OV5647 drivers
 * (drivers/camera/ov5640.c, drivers/camera/ov5647.c) against a model of the CCU, CSIC CCU, camera blocks,
 * sensor I2C engine and both sensor register files, with the DMA producing NV16 (OV5640) or SBGGR10 (OV5647) frames. It checks the bring-up order (gates closed and resets asserted from whatever state
 * boot left, pins, resets released, the CSIC CCU enables, analog setup, the I2C controller, the sensor clock),
 * PLL_VIDEO0 brought to 324 MHz in the manual's order from off or another rate, the start order (memory mapped, sensor
 * powered and configured, VIPP, DMA and its interrupt, receiver with the packet port last, stream on), the frame ring
 * (sequences, NV16 planes, contents, drops while the application holds every slot, never a write into a held frame),
 * stop and close, the VI domain turned on through its row before anything else, and the refusals: a domain row refused,
 * a PLL_VIDEO0 that never locks, a CSIC CCU that ignores writes, no sensor, a DMA error. The owner's calls run in line;
 * the queue is apps/os/device-owner.c. */
#define _DEFAULT_SOURCE
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "FreeRTOS.h"
#include "task.h"
#include "register_latency.h"

#define SUNSTONE_OS_H
#define vTaskSuspend(t) abort()
#define portYIELD_FROM_ISR(w) ((void)(w))
#define pdFALSE 0
#include "../apps/os/os-services.h"
enum os_pck_media_client { OS_PCK_CAMERA = 5 };
static unsigned os_pck_media_client(enum os_pck_media_client r){assert(r==OS_PCK_CAMERA);return 10;}
#define OS_NO_DEADLINE_US (UINT64_MAX/24)
#define configTICK_RATE_HZ 1000 /* include/FreeRTOSConfig.h; this check's FreeRTOS.h stub has no configuration */
#include "a733_pins.h"
static uint64_t now_us=1000;
static int pwdn_level=-1, pins_held, pin_writes;
int os_owner_pins_write(const struct a733_pin_lease_banked *lease,unsigned bank,uint32_t mask,uint32_t levels,uint64_t until)
{
    if(until<=now_us)return 0;
    assert(pins_held&&lease->id==1&&bank==A733_PIN_E&&mask==(1u<<6));
    pwdn_level=levels?1:0;++pin_writes;
    return 1;
}
#include "../apps/os/camera.c"

/* --- environment stubs ------------------------------------------------------------------------------------------ */
_Noreturn void platform_panic(const char *file,unsigned line){fprintf(stderr,"panic %s:%u\n",file,line);abort();}
static TaskHandle_t caller=(void *)1;
TaskHandle_t xTaskGetCurrentTaskHandle(void){return caller;}
int sunstone_deadline_register(void){return 1;}
TaskHandle_t os_guarded_task_create_runtime(TaskFunction_t entry,const char *name,uint32_t words,
    void *arg,UBaseType_t priority,StaticTask_t *task,UBaseType_t affinity,StackType_t **stack)
{
    assert(words==4096&&stack);
    assert(entry==camera_task&&!strcmp(name,"os-camera")&&!arg&&priority==4&&affinity==1&&task==&owner_tcb);
    return task;
}

/* --- register model --------------------------------------------------------------------------------------------- */
#define MAP 8192u
static struct { uintptr_t a; uint32_t v; int used; } map[MAP];
static uint32_t *slot_of(uintptr_t a)
{
    unsigned h=(unsigned)((a>>2)*2654435761u)%MAP;
    while(map[h].used&&map[h].a!=a)h=(h+1)%MAP;
    if(!map[h].used){map[h].used=1;map[h].a=a;map[h].v=0;}
    return &map[h].v;
}
static uint32_t get(uintptr_t a){return *slot_of(a);}
static void put(uintptr_t a,uint32_t v){*slot_of(a)=v;}
static int camera_block(uintptr_t a){return a>=UINT32_C(0x05800000)&&a<UINT32_C(0x05940000);}
/* The camera's clock controller (manual 16.1.7), named here as well so that the model does not depend on the service's
 * names. */
#define CSIC_CCU UINT32_C(0x05800000)
/* The CSIC CCU's clock-mode word resets to 3 (manual 16.1.8.1); every other camera word to 0. */
static void clear_camera_blocks(void)
{
    for(unsigned i=0;i<MAP;++i)if(map[i].used&&camera_block(map[i].a))map[i].v=0;
    put(CSIC_CCU,3);
}
/* A block behind a closed CSIC CCU enable ignores writes and reads 0, as the board's analog TOP word did with the
 * enables at their reset value (run 1797258089982367490-ac76fdea). The enables per block (manual 16.1.8.2-4, the
 * vendor's vin_subdev_ccu_en): the combo clock (0x04 bit 8) for the analog PHY, the lane PHYs and the packet ports;
 * parser n's clock (0x04 bit n); POST0 (0x0c bit 16) with VIPP0 (bit 8) for VIPP0, with BK0 (bit 0) for DMA0. The CSIC
 * TOP words at 0x05800800 (the route selectors) have no enable in the CSIC CCU's register description, so the model
 * leaves them clocked; the ISP is not on the service's register path. */
static int csic_clocked(uintptr_t a)
{
    const uint32_t parsers=get(CSIC_CCU+4),post=get(CSIC_CCU+0xc);
    if(a>=TOP&&a<UINT32_C(0x05812000))return (parsers&BIT(8))!=0;
    if(a>=PARSER(0)&&a<PARSER(3))return (parsers&BIT((a-PARSER(0))>>12))!=0;
    if(a>=VIPP&&a<VIPP+0x400)return (post&(BIT(16)|BIT(8)))==(BIT(16)|BIT(8));
    if(a>=DMA&&a<DMA+0x1000)return (post&(BIT(16)|BIT(0)))==(BIT(16)|BIT(0));
    return 1;
}
/* The words 0x00-0x0c the vendor leaves for connector 0's route (parser 0). */
static const uint32_t ccu_route[4]={3u,BIT(8)|BIT(0),0x33u,BIT(16)|BIT(8)|BIT(0)};
static int ccu_open_for_route(void)
{for(unsigned i=0;i<4;++i)if(get(CSIC_CCU+4u*i)!=ccu_route[i])return 0;return 1;}
static unsigned ccu_writes, events;
/* When the module clocks last opened, the CSIC CCU enables at the last CSI reset assertion, and a CSIC CCU that
 * ignores writes. */
static uint64_t modules_open_at;
static uint32_t ccu_at_reset[4];
static int ccu_dead;
static char trace[64];
static void event(char c){if(!strchr(trace,c)){assert(events<sizeof trace-1);trace[events++]=c;}}
static struct register_latency capture_done;
static int capture_stuck;
static unsigned inject_error;
static int dma_stuck, vipp_stuck, ready_stuck, scan_result=1;
static int gic_dma, gic_i2c, clock_held, attached, held_memory, vipp_off_pending;
enum sensor_model_kind { MODEL_NONE, MODEL_OV5640, MODEL_OV5647, MODEL_OV5647_RPI, MODEL_BAD_ID };
static enum sensor_model_kind sensor_model=MODEL_OV5640;
static int sensor_streaming, vi_on;
static uint64_t ov5647_reset_at;
/* PLL_VIDEO0: LOCK (bit 28) reads set from pll_lock_at while enable and lock enable are set; 0 never locks. */
static int pll_locks=1;
static uint64_t pll_lock_at;
#define PLL_WORD_324 (UINT32_C(0xf8000000)|3u<<20|53u<<8)
static uint8_t sensor[65536];
static uint8_t staged[12];
static int group_open,launch;
static int cross_vsync;
static void produce(void);
static unsigned i2c_transfers, sensor_writes;
static int clocks_running(void){return (get(CSI_BGR)&(BIT(0)|BIT(16)))==(BIT(0)|BIT(16))&&(get(CSI_CLK)&BIT(31))&&
    (get(VIDEO_IN_BGR)&BIT(16));}

uint32_t os_owner_rd(uintptr_t a)
{
    assert(vi_on||!camera_block(a));
    if(camera_block(a)&&(!clocks_running()||!csic_clocked(a)))return 0;
    if(a==DMA_STATUS&&capture_done.pending&&(get(DMA)&1u))
        put(a,reg_latency_apply(&capture_done,now_us,get(a)));
    const uint32_t v=get(a);
    if(a==PLL_VIDEO0)return (v&BIT(31))&&(v&BIT(29))&&pll_lock_at&&now_us>=pll_lock_at?v|BIT(28):v&~BIT(28);
    if(a==TOP+4)return (v&2u)?((v&0x1f7u)|((v>>4)&0x1fu)<<16|8u):v&0x1f7u;
    if(a==VIPP+0x40)return (v&~4u)|(vipp_off_pending?1u:0u)|(ready_stuck?4u:0u);
    return v;
}
void os_owner_wr(uintptr_t a,uint32_t v)
{
    assert(camera_block(a));
    assert(clocks_running());
    if(a>=CSIC_CCU&&a<CSIC_CCU+0x800){
        /* The CSIC CCU after the vendor's 100 us hold behind the module clocks. */
        assert(now_us>=modules_open_at+100u);
        if(ccu_dead)return;
        const int was=ccu_open_for_route();
        put(a,v);
        if(!was&&ccu_open_for_route())event('c');
        return;
    }
    if(!csic_clocked(a))return;
    /* Automatic length mode ignores the programmed stride. */
    if(a==DMA+0x238&&!(get(DMA)&BIT(29)))return;
    if(a==DMA+0x200&&(get(a)&1u)&&!(v&1u)){
        if(dma_stuck)return;
        if(capture_stuck||inject_error){
            assert(sensor_streaming&&attached&&held_memory);
            reg_latency_schedule(&capture_done,now_us,cam.frame_us/2,1u,1u);
            capture_done.stuck=capture_stuck;
        }
    }
    if(a==DMA_STATUS||a==VIPP+0x30||a==PORT(0)+0x118||a==PARSER(0)+0x44){put(a,get(a)&~v);return;}
    if(a==VIPP+0x40&&(get(a)&1u)&&!(v&1u)&&sensor_streaming)vipp_off_pending=1;
    if(a==TOP&&(v&15u)>(get(TOP)&15u)){
        /* Analog enables in order PWDNZ, RSTN, VREF, LVLDO, each after trim and calibration are written. */
        assert((get(TOP)&UINT32_C(0x67001f00))==0xb00&&(get(TOP+4)&2u));
        assert(((v&15u)&((v&15u)+1u))==0);
        event('a');
    }
    if(a==PORT(0)&&(v&1u)&&!(get(a)&1u)){
        /* The packet port last: DMA enabled with its interrupt routed, and VIPP capturing for YUV422 or off for RAW. */
        const int raw=get(PARSER(0)+0x24)==0;
        if(raw)assert(!(get(VIPP)&3u)&&!(get(VIPP+0x40)&1u));
        else assert(get(VIPP+0x40)&1u);
        assert((get(DMA+0x200)&1u)&&gic_dma&&get(DMA_INT_EN)==DMA_EVENTS);
        event('p');
    }
    if(a==DMA+0x200&&(v&1u))event('d');
    put(a,v);
}
int os_owner_update(uintptr_t a,uint32_t mask,uint32_t value)
{
    assert(a>=CCU&&a<CCU+0x2000&&vi_on);
    ++ccu_writes;
    assert(!(a==PLL_VIDEO0&&(mask&BIT(28))));
    const uint32_t old=get(a),next=((old&~mask)|(value&mask))&~(a==PLL_VIDEO0?BIT(28):0u);
    if(a==PLL_VIDEO0||a==PLL_VIDEO0+8||a==PLL_VIDEO0+12||a==VIDEOPLL_GATE){
        /* Every PLL change with the CSI and ISP module clocks gated and under the exclusive PLL_VIDEO0 lease. */
        assert(clock_held&&!(get(CSI_CLK)&BIT(31))&&!(get(ISP_CLK)&BIT(31)));
    }
    if(a==PLL_VIDEO0+8||a==PLL_VIDEO0+12)assert(!(get(PLL_VIDEO0)&(BIT(27)|BIT(26))));
    if(a==PLL_VIDEO0){
        /* Factors only with the outputs gated; enable after LDO; lock enable after enable, restarting the lock. */
        if((old^next)&UINT32_C(0x0070ffe2))assert(!(old&(BIT(27)|BIT(26))));
        if((next&BIT(31))&&!(old&BIT(31)))assert(next&BIT(30));
        if((next&BIT(29))&&!(old&BIT(29))){assert(next&BIT(31));pll_lock_at=pll_locks?now_us+30u:0;}
        if(!(next&BIT(29))||!(next&BIT(31)))pll_lock_at=0;
        if((next&BIT(27))&&!(old&BIT(27))){
            /* Output opened at 324 MHz, an integer PLL, at least three 3 us-spaced locked reads and 20 us after LOCK. */
            assert((next&UINT32_C(0xfc70ffe2))==(PLL_WORD_324&~BIT(28))&&pll_lock_at&&now_us>=pll_lock_at+6u+20u);
            assert(!(get(PLL_VIDEO0+8)&BIT(31))&&!(get(PLL_VIDEO0+12)&(BIT(31)|BIT(27)|BIT(25))));
            event('v');
        }
    }
    if(a==VIDEOPLL_GATE){put(VIDEOPLL_STATUS,next&0xffff0000u);}
    if(a==CSI_CLK&&(next&BIT(31))){
        /* The module clocks open only on a running PLL_VIDEO0 at 324 MHz with its 4X gate open. */
        assert((os_owner_rd(PLL_VIDEO0)&UINT32_C(0xfc70ffe2))==PLL_WORD_324&&(get(VIDEOPLL_STATUS)&BIT(16)));
    }
    if((a==CSI_BGR||a==VIDEO_IN_BGR)&&(old&BIT(16))&&!(next&BIT(16))){
        for(unsigned i=0;i<4;++i)ccu_at_reset[i]=get(CSIC_CCU+4u*i);
        clear_camera_blocks();event('h');
    }
    if(a==ISP_CLK&&(next&BIT(31))&&!(old&BIT(31)))modules_open_at=now_us;
    if(a==CSI_BGR&&!(old&BIT(16))&&(next&BIT(16))){assert(pins_held);event('r');}
    if(a==CSI_MASTER(1)&&(next&BIT(31))&&!(old&BIT(31))){assert(gic_i2c&&pwdn_level==1);event('m');}
    if(a==CSI_CLK&&(next&BIT(31)))assert((next&0x0700001fu)==UINT32_C(5)<<24&&(get(CSI_BGR)&BIT(0)));
    put(a,next);
    return 1;
}
uint64_t os_owner_now_us(void){return now_us;}
uint64_t sunstone_deadline_now_us(void){return now_us;}
void os_owner_sleep_us(uint64_t us){now_us+=us;if(!vipp_stuck&&us>=cam.frame_us&&cam.frame_us)vipp_off_pending=0;}
int os_owner_settle(int (*ready)(void *),void *context,uint64_t until,uint64_t step_us)
{while(!ready(context)){if(os_owner_now_us()>=until)return 0;os_owner_sleep_us(step_us);}return 1;}
int os_owner_wait(int (*ready)(void *),void *context,uint64_t until)
{
    if(!ready(context)&&gic_i2c)os_camera_i2c_irq();
    if(ready(context))return 1;
    now_us=until;return 0;
}
void os_owner_notify_from_isr(const struct os_owner *o){assert(o==&owner);}
int os_owner_clock(uint64_t id,a733_clock_mask_t shared,a733_clock_mask_t exclusive,struct a733_clock_token *t)
{
    assert(id==OWNER_ID&&!clock_held&&!(shared&A733_CLOCK_PLL_VIDEO0)&&
        exclusive==(A733_CLOCK_VI|A733_CLOCK_PLL_VIDEO0|A733_CLOCK_TWI11));
    clock_held=1;t->id=1;return 1;
}
int os_owner_clock_release(struct a733_clock_token *t){if(t->id){assert(clock_held);clock_held=0;t->id=0;}return 1;}
int os_owner_pins(uint64_t id,const struct a733_pin_request_banked *r,unsigned count,struct a733_pin_lease_banked *l,int *retained)
{
    assert(id==OWNER_ID&&count==14&&!pins_held&&strchr(trace,'h')&&!(get(CSI_BGR)&BIT(16)));
    for(unsigned i=0;i<10;++i)assert(r[i].bank==A733_PIN_K&&r[i].pin==i&&r[i].desired.function==2);
    assert(r[10].bank==A733_PIN_E&&r[10].pin==5&&r[10].desired.function==2);
    assert(r[11].bank==A733_PIN_E&&r[11].pin==6&&r[11].desired.function==1&&r[11].output_value==1);
    assert(r[12].pin==7&&r[13].pin==8&&r[12].desired.function==8&&r[12].desired.pull==1);
    pins_held=1;pwdn_level=1;l->id=1;*retained=0;event('P');return 1;
}
static int expected_pwdn_down(void){return sensor_model==MODEL_OV5647_RPI?0:1;}
int os_owner_pins_release(struct a733_pin_lease_banked *l){if(l->id){assert(pins_held&&pwdn_level==expected_pwdn_down());pins_held=0;l->id=0;}return 1;}
uint32_t os_owner_apb1_hz(a733_clock_mask_t *shared){*shared=A733_CLOCK_FABRIC|A733_CLOCK_OSC|A733_CLOCK_REF;return 24000000u;}
int os_owner_gic_enable(const struct gicv3_spi *g)
{
    if(g->intid==DMA_INTID&&dma_stuck)return 0;
    if(g->intid==DMA_INTID)gic_dma=1;else{assert(g->intid==54);gic_i2c=1;event('i');}
    return 1;
}
static int dma_mask_fails;
int os_owner_gic_disable(const struct gicv3_spi *g)
{
    if(g->intid==DMA_INTID){
        if(dma_mask_fails)return 0;
        gic_dma=0;
    }else gic_i2c=0;
    return 1;
}
int gicv3_spi_mask(const struct gicv3_spi *g){(void)g;abort();}
int os_owner_call(struct os_owner *o,unsigned op,void *arg){assert(o==&owner&&o->task);return dispatch(op,arg);}
#include "inline-owner.h"
void os_owner_fault(struct os_owner *o,unsigned step,uint32_t detail){(void)o;(void)detail;if(!faults){faults=1;fault_step=step;}}
/* PCK600 domain 0 through the power-domain owner's row: registered at start for domain 0; ON turns the domain on,
 * unless the owner refuses (domain_refused, answered as a row refusal, stage 5). */
static int registered, domain_refused;
int os_owner_domain_register(struct os_owner_domain *d,const struct os_owner *o,unsigned domain,uint64_t id)
{assert(d==&cam.domain&&o==&owner&&domain==0&&id==OWNER_ID&&!owner.task);registered=1;return 1;}
int os_owner_domain_on(struct os_owner_domain *d,unsigned pck_client,uint64_t limit,uint32_t *detail)
{
    assert(d==&cam.domain&&registered&&pck_client==10&&limit==OS_NO_DEADLINE_US);
    if(domain_refused){*detail=5u<<24;return 0;}
    *detail=0;vi_on=1;return 1;
}
int os_owner_register(struct os_owner *o,enum os_quiesce_owner who,enum os_service service)
{assert(o==&owner&&who==OS_QUIESCE_CAMERA&&service==OS_SERVICE_CAMERA);return 1;}

/* --- cache, memory and IOMMU ------------------------------------------------------------------------------------ */
static unsigned invalidates;
int aarch64_device_cache(enum aarch64_cache_op op,uintptr_t a,size_t bytes)
{(void)a;(void)bytes;if(op==AARCH64_CACHE_INVALIDATE)++invalidates;return 1;}
/* Low addresses, below the IOMMU's 16 GiB physical reach and outside the sanitizer's shadow. */
#define POOL ((void *)UINT64_C(0x40000000))
#define POOL_BYTES (UINT64_C(40)<<20)
static uint64_t available=POOL_BYTES;
static uint8_t *pool;
int os_memory_device_acquire(uint64_t bytes,unsigned access,uint32_t devices,void **base)
{
    assert(access==SS_MEMORY_READ&&devices==UMEM_DEV_CAMERA&&!held_memory&&bytes<=POOL_BYTES);
    if(bytes>available)return SS_MEMORY_NO_SPACE;
    if(!pool){
        pool=mmap(POOL,POOL_BYTES,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0);
        assert(pool==POOL);
    }
    memset(pool,0,(size_t)bytes);
    held_memory=1;*base=pool;return SS_MEMORY_OK;
}
int os_memory_held_release(void *base){assert(held_memory&&base==pool&&!attached);held_memory=0;return SS_MEMORY_OK;}
static int reservation_fault;
static uint64_t next_iova=OS_IOMMU_IOVA_BASE;
static struct a733_iommu_span maps[2];
int os_iommu_iova(uint64_t bytes,uint64_t align,uint64_t *iova,struct os_iommu_iova *r,uint16_t masters,uint64_t guard)
{
    assert(masters==CAMERA_MASTERS&&!r->masters&&align==4096);
    if(reservation_fault&&r==&cam.parameter_range)return -1;
    next_iova+=guard;
    *r=(struct os_iommu_iova){.iova=next_iova,.bytes=bytes,.masters=masters};
    *iova=next_iova;next_iova+=bytes+guard;
    return 1;
}
int os_iommu_attach(uint16_t masters,const struct a733_iommu_span *s,unsigned count)
{
    assert(masters==CAMERA_MASTERS&&(count==1||count==2)&&!attached&&clocks_running());
    assert(s[0].access==A733_IOMMU_WRITE);
    maps[0]=s[0];
    if(count==2){assert(s[1].access==A733_IOMMU_READ&&s[1].bytes==4096);maps[1]=s[1];}
    else maps[1]=(struct a733_iommu_span){0};
    attached=1;event('I');return 1;
}
int os_iommu_release(struct os_iommu_iova *r)
{
    if(reservation_fault)return -1;
    *r=(struct os_iommu_iova){0};return 1;
}
int os_iommu_detach_clean(unsigned master,struct a733_iommu_owner_fault *f)
{
    assert(master==1&&attached&&!(get(DMA+0x200)&1u)&&!(os_owner_rd(VIPP+0x40)&5u));
    if(scan_result==0)*f=(struct a733_iommu_owner_fault){.micro_status=2u};
    if(scan_result!=1)return scan_result;
    attached=0;cam.frame_range=(struct os_iommu_iova){0};cam.parameter_range=(struct os_iommu_iova){0};return 1;
}
static uint8_t *physical(uint64_t iova,uint64_t bytes)
{
    for(unsigned i=0;i<2;++i)
        if(iova>=maps[i].iova&&iova+bytes<=maps[i].iova+maps[i].bytes)return (uint8_t *)(uintptr_t)(maps[i].physical+(iova-maps[i].iova));
    fprintf(stderr,"unmapped iova %#llx\n",(unsigned long long)iova);abort();
}

/* --- the sensor's I2C engine and the OV5640 ----------------------------------------------------------------------- */
static int engine_on, engine_pending;
static unsigned fail_id_transfer;
int a733_i2c_clock_word(uint32_t input_hz,uint32_t target_hz,uint32_t *word,uint32_t *rate)
{assert(input_hz==24000000u&&target_hz==400000u);*word=0x11;*rate=target_hz;return 1;}
void a733_i2c_engine_init(struct a733_i2c_engine *e,const struct a733_i2c_io *io){*e=(struct a733_i2c_engine){.io=*io};}
void a733_i2c_engine_reset(struct a733_i2c_engine *e){(void)e;assert(get(twi11.bgr)==(BIT(0)|BIT(16)));}
int a733_i2c_engine_reset_done(struct a733_i2c_engine *e){(void)e;return 1;}
void a733_i2c_engine_enable(struct a733_i2c_engine *e,uint32_t word){(void)e;assert(word==0x11);engine_on=1;}
int a733_i2c_engine_idle(struct a733_i2c_engine *e){(void)e;return engine_on;}
void a733_i2c_engine_disable(struct a733_i2c_engine *e){(void)e;engine_on=0;}
static int model_is_ov5647(void){return sensor_model==MODEL_OV5647||sensor_model==MODEL_OV5647_RPI;}
static uint8_t model_address(void){return sensor_model==MODEL_OV5640?0x3cu:OV5647_I2C_ADDR;}
static int model_active_pwdn_level(void){return sensor_model==MODEL_OV5647_RPI?1:0;}
static void sensor_written(uint16_t reg)
{
    ++sensor_writes;
    if(model_is_ov5647()){
        if(reg==0x0103||reg==0x0100)assert(strchr(trace,'p'));
        if(reg==0x0103&&sensor[reg]==1){
            ov5647_reset_at=now_us;
            sensor[0x4202]=0; /* Reset clears the frame mask. */
        }
        if((reg>=0x3500&&reg<=0x350b)||reg==0x380e||reg==0x380f||reg==0x4814||reg==0x503d)
            assert(!(sensor[0x0100]&1u));
        const int on=(sensor[0x0100]&1u)&&sensor[0x4800]==0x04&&sensor[0x4202]==0x00&&sensor[0x300d]==0x00;
        if(reg==0x0100&&(sensor[reg]&1u))assert(on);
        if(on&&!sensor_streaming){assert(reg==0x0100&&strchr(trace,'p'));event('s');}
        sensor_streaming=on;
        return;
    }
    const int on=sensor[0x300e]==0x45&&sensor[0x4202]==0;
    if(on&&!sensor_streaming){
        assert(strchr(trace,'p'));
        event('s');
    }
    sensor_streaming=on;
}
int a733_i2c_engine_begin(struct a733_i2c_engine *e,const struct a733_i2c_message *m,uint32_t count)
{
    assert(engine_on&&gic_i2c&&!engine_pending&&(count==1||count==2));
    ++i2c_transfers;
    engine_pending=1;
    e->result=A733_I2C_OK;
    e->last_status=0;
    if(i2c_transfers==fail_id_transfer){
        if(m[0].data[1]==0x0a){engine_pending=0;e->result=A733_I2C_PENDING;return 1;}
        e->result=A733_I2C_NACK_ADDRESS;e->last_status=0x20;
        return 1;
    }
    /* The sensor answers only with its clock running and its module power-down released. */
    if(sensor_model==MODEL_NONE||m[0].address!=model_address()||pwdn_level!=model_active_pwdn_level()||
       !(get(CSI_MASTER(1))&BIT(31))){e->result=A733_I2C_NACK_ADDRESS;e->last_status=0x20;return 1;}
    if(ov5647_reset_at){assert(now_us>=ov5647_reset_at+5000u);ov5647_reset_at=0;}
    event('S');
    assert(m[0].flags==0&&m[0].length>=2);
    const uint16_t reg=(uint16_t)(m[0].data[0]<<8|m[0].data[1]);
    if(count==2&&cross_vsync&&reg==0x3501){cross_vsync=0;produce();}
    if(count==2){assert(m[0].length==2&&m[1].flags==A733_I2C_READ&&m[1].length==1);m[1].data[0]=sensor[reg];return 1;}
    if(model_is_ov5647()&&sensor_streaming){
        const uint8_t v=m[0].data[2];
        if(reg==0x3208){
            assert(!launch);
            if(v==0){assert(!group_open);group_open=1;memcpy(staged,sensor+0x3500,sizeof staged);}
            else if(v==0x10)group_open=0;
            else {assert(v==0xa0&&!group_open);launch=1;}
            return 1;
        }
        if(group_open){
            assert(reg>=0x3500&&reg<=0x350b);
            staged[reg-0x3500]=v;
            return 1;
        }
    }
    for(uint32_t i=2;i<m[0].length;++i){sensor[(uint16_t)(reg+i-2)]=m[0].data[i];sensor_written((uint16_t)(reg+i-2));}
    return 1;
}
int a733_i2c_engine_irq(struct a733_i2c_engine *e){(void)e;if(!engine_pending)return 0;engine_pending=0;return 1;}
int a733_i2c_engine_abort(struct a733_i2c_engine *e){engine_pending=0;e->result=A733_I2C_TIMEOUT;return 1;}
static void sensor_reset(void)
{
    memset(sensor,0,sizeof sensor);
    sensor[0x300a]=0x56;
    sensor[0x300b]=sensor_model==MODEL_OV5640?0x40u:model_is_ov5647()?0x47u:0x99u;
    sensor_streaming=0;ov5647_reset_at=0;sensor_writes=0;
}

/* --- the application's side and the DMA producer ------------------------------------------------------------------ */
static unsigned wakes, frames_made;
static int capture_app, preview_requested;
static uint64_t held_y[SLOTS+1];static unsigned holding;
static unsigned stop_wakes;
void os_application_wake_task(TaskHandle_t t){assert(t==(void *)1);++stop_wakes;}
void os_application_wake_task_from_isr(TaskHandle_t t,long *woken){assert(t==(void *)1);++wakes;*woken=1;}
static uint8_t pattern(unsigned frame,unsigned plane,size_t i){return (uint8_t)(frame*29u+plane*101u+i*7u+(i>>9));}
/* One frame: VSYNC latches the programmed addresses, the frame is written there, then frame done. */
static void produce(void)
{
    const int raw=get(PARSER(0)+0x24)==0;
    if(!sensor_streaming||!(get(DMA+0x200)&1u)||!(get(PORT(0))&1u)||!gic_dma)return;
    if(raw){if(get(VIPP+0x40)&1u)return;}else{if(!(get(VIPP+0x40)&1u))return;}
    const uint64_t y=(uint64_t)get(DMA_Y)<<2,uv=(uint64_t)get(DMA_UV)<<2;
    if(launch){memcpy(sensor+0x3500,staged,sizeof staged);launch=0;}
    put(DMA_STATUS,get(DMA_STATUS)|DMA_VSYNC);
    os_camera_irq();
    if(raw){
        assert(uv==0&&((get(DMA+0x204)>>16)&0xfu)==1u);
        const size_t plane=(size_t)cam.mode.width*cam.mode.height*2u;
        uint8_t *py=physical(y,plane);
        for(unsigned h=0;h<holding;++h)assert((uint64_t)(uintptr_t)py!=held_y[h]);
        ++frames_made;
        if(capture_app){
            /* A step from a dim to a bright field when the gain change latches. */
            const uint16_t level=sensor[0x350b]==128?901:12;
            for(size_t i=0;i<plane;i+=2)memcpy(py+i,&level,2);
        }else for(size_t i=0;i<plane;++i)py[i]=pattern(frames_made,0,i);
        if(preview_requested){
            /* Last BGGR cell has blue at full scale, green at half and red at zero. */
            const uint16_t cell[]={1023,128,895,0};
            memcpy(py+plane-1280-4,cell,4);
            memcpy(py+plane-4,cell+2,4);
        }
    }else{
        const size_t plane=(size_t)cam.mode.width*cam.mode.height;
        uint8_t *py=physical(y,plane),*puv=physical(uv,plane);
        for(unsigned h=0;h<holding;++h)assert((uint64_t)(uintptr_t)py!=held_y[h]);
        ++frames_made;
        for(size_t i=0;i<plane;++i){py[i]=pattern(frames_made,0,i);puv[i]=pattern(frames_made,1,i);}
    }
    now_us+=cam.frame_us;
    put(DMA_STATUS,get(DMA_STATUS)|DMA_FRAME_DONE|(inject_error&&frames_made>=inject_error?BIT(6):0));
    os_camera_irq();
}
static void (*during_wait)(void);
static int wait_error;
int os_application_wait_ready(uint64_t until,int (*ready)(void *),void *context)
{
    if(wait_error)return SUNSTONE_DEADLINE_ERROR;
    if(during_wait){
        void (*hook)(void)=during_wait;
        during_wait=NULL;
        caller=(void *)2;
        hook();
        caller=(void *)1;
    }
    if(!ready(context))produce();
    if(ready(context))return 1;
    now_us=until;return 0;
}
static uint32_t fnv(const struct sunstone_camera_frame *f)
{
    uint32_t h=2166136261u;
    for(unsigned p=0;p<2;++p)for(size_t i=0;i<f->bytes[p];++i)h=(h^f->plane[p][i])*16777619u;
    return h;
}
static uint32_t expected_planes(unsigned frame,unsigned planes,size_t plane)
{
    uint32_t h=2166136261u;
    for(unsigned p=0;p<planes;++p)for(size_t i=0;i<plane;++i)h=(h^pattern(frame,p,i))*16777619u;
    return h;
}
static uint32_t expected(unsigned frame,size_t plane){return expected_planes(frame,2,plane);}

/* PLL_VIDEO0 as boot leaves it: PLL_ON at the vendor point (N 54, P0 4: VCO 1296 MHz, 4X 324 MHz) with its output
 * open; PLL_OFF at its reset value; PLL_OTHER running at 1188 MHz (N 99, P0 2) with the 3X output, a fraction mode and
 * its 4X gate closed. */
enum { PLL_OFF, PLL_ON, PLL_OTHER };
static void boot_state(int pll,int domain)
{
    memset(map,0,sizeof map);
    put(OSC,UINT32_C(0x10000002));put(CCU,UINT32_C(0xf8000000)|79u<<16|79u<<8);
    vi_on=domain;domain_refused=0;ccu_dead=0;put(CSIC_CCU,3);
    put(PLL_VIDEO0,pll==PLL_ON?PLL_WORD_324:pll==PLL_OTHER?UINT32_C(0xfc000000)|1u<<20|1u<<16|98u<<8:UINT32_C(0x40126200));
    pll_lock_at=pll==PLL_OFF?0:1;pll_locks=1;
    put(PLL_VIDEO0+12,pll==PLL_OTHER?UINT32_C(0x38000000):UINT32_C(0x30000000));
    put(VIDEOPLL_GATE,pll==PLL_OTHER?UINT32_C(0x00760077):UINT32_C(0x00770077));
    put(VIDEOPLL_STATUS,get(VIDEOPLL_GATE)&0xffff0000u);
    put(AHB_GATES,4);put(MBUS_GATES,BIT(24));
    /* Boot left the block running: gates open, resets released, the PHY powered and a port and DMA enabled. */
    put(VIDEO_IN_BGR,BIT(16));put(CSI_BGR,BIT(0)|BIT(16));put(CSI_CLK,BIT(31)|3u);
    put(TOP,0xb0f);put(PORT(0),1);put(DMA,1);put(DMA+0x200,1);put(VIPP,1);
    put(twi11.bgr,BIT(0)|BIT(16));put(twi11.base+A733_I2C_STAT,A733_I2C_STAT_IDLE);
    sensor_reset();
    memset(trace,0,sizeof trace);events=0;ccu_writes=0;
}
static struct sunstone_camera camera;
static int cstart_fmt(unsigned w,unsigned h,uint32_t fmt)
{
    struct sunstone_camera_mode m={w,h,fmt,0,0};
    return camera.ops->start(camera.context,&m,now_us+2000000u);
}
static int cstart(unsigned w,unsigned h){return cstart_fmt(w,h,SUNSTONE_CAMERA_NV16);}
static int cnext(struct sunstone_camera_frame *f){return camera.ops->next(camera.context,f,now_us+1000000u);}

static void competing_next(void)
{
    struct sunstone_camera_frame f;
    assert(camera.ops->next(camera.context,&f,now_us)==-1);
}
static void restart_stream(void)
{
    assert(camera.ops->stop(camera.context,0)==(dma_mask_fails?-1:1));
    if(dma_mask_fails){
        assert(gic_dma);
        put(DMA_STATUS,DMA_FRAME_DONE);
        os_camera_irq();
        dma_mask_fails=0;
    }
    assert(cstart(640,480)==1);
}

static void check_ov5647_controls(unsigned lines,unsigned gain_x16)
{
    const unsigned exposure=sensor[0x3500]<<16|sensor[0x3501]<<8|sensor[0x3502];
    const unsigned vts=sensor[0x380e]<<8|sensor[0x380f];
    assert(sensor[0x3503]==3&&exposure==lines*16u&&lines+4u<=vts);
    assert((sensor[0x350a]*256u+sensor[0x350b])==gain_x16);
}
static void test_ov5647(enum sensor_model_kind kind,const char *label)
{
    sensor_model=kind;
    boot_state(PLL_ON,1);
    const uint32_t xclk=kind==MODEL_OV5647_RPI?25000000u:24000000u;
    const uint32_t pixel=xclk==25000000u?55000000u:52800000u;
    assert(ss_csi_camera_open(0,xclk,&camera)==1&&clock_held&&pins_held);
    assert(ss_csi_camera_open(0,49000000u-xclk,&camera)==-1);
    assert(!strcmp(trace,"hPrcaimS"));
    assert(pwdn_level==expected_pwdn_down()&&!sensor_writes);
    struct ss_csi_camera_info info;
    assert(ss_csi_camera_info(&info)==1&&!info.fault&&info.sensor_id==0x5647u);
    /* Inventory: VGA first, NV16 is refused without taking memory. */
    struct sunstone_camera_mode m;
    assert(camera.ops->enumerate(camera.context,0,&m)==1);
    assert(m.width==640&&m.height==480&&m.format==SUNSTONE_CAMERA_SBGGR10&&m.interval_num&&m.interval_den);
    assert((uint64_t)m.interval_num*pixel==(uint64_t)m.interval_den*1852*504);
    assert(camera.ops->enumerate(camera.context,4,&m)==0);
    assert(cstart(640,480)==-1&&!held_memory);
    struct sunstone_camera_mode changed=m;
    ++changed.interval_num;
    assert(camera.ops->start(camera.context,&changed,now_us+2000000u)==-1&&!held_memory);
    assert(ss_csi_camera_start_manual(&m,501,32,now_us+2000000u)==-1);
    assert(ss_csi_camera_start_manual(&m,3,32,now_us+2000000u)==-1);
    assert(ss_csi_camera_start_manual(&m,500,15,now_us+2000000u)==-1);
    assert(ss_csi_camera_start_manual(&m,500,1024,now_us+2000000u)==-1&&!sensor_writes&&!held_memory);
    /* Start VGA RAW10. */
    memset(trace,0,sizeof trace);events=0;
    assert(cstart_fmt(640,480,SUNSTONE_CAMERA_SBGGR10)==1&&held_memory&&attached&&sensor_streaming);
    assert(!strcmp(trace,"ISdps")&&pwdn_level==model_active_pwdn_level());
    assert(ss_csi_camera_info(&info)==1&&!info.fault&&info.width==640&&info.height==480&&
           info.format==SUNSTONE_CAMERA_SBGGR10&&info.sensor_id==0x5647u&&info.settle==46u);
    assert(info.pixel_hz==pixel&&info.link_hz==pixel*10u/4u&&cam.sensor.ov5647.mode.xclk_hz==xclk);
    printf("ov5647 (%s): settle %u cycles, link %u Hz, pixel %u Hz, frame %u us\n",
        label,info.settle,info.link_hz,info.pixel_hz,cam.frame_us);
    /* 46 cycles lies inside the D-PHY settle window for both 24 MHz MCLK (132 MHz) and 25 MHz crystal (137.5 MHz). */
    const double links[2]={132000000.0,137500000.0};
    for(unsigned i=0;i<2;++i){
        const double ui=1.0/(2.0*links[i]),cycles=info.settle/(double)CSI_HZ;
        assert(cycles>85e-9+6*ui&&cycles<145e-9+10*ui);
    }
    /* RAW10 hardware path: DT 0x2b, parser FMT_RAW (0), VIPP0 off, DMA OUTPUT_FMT 1, stride 1280. */
    assert(get(PORT(0)+0x100)==1u&&get(PORT(0)+0x108)==0x2bu&&get(PARSER(0)+0x24)==0u);
    assert(get(PARSER(0)+0x28)==640u<<16&&get(PARSER(0)+0x2c)==480u<<16);
    assert(get(ROUTE+0x40)==0u&&get(ROUTE+0xa0)==4u&&!(get(VIPP)&3u)&&!(get(VIPP+0x40)&1u));
    assert((get(DMA+0x204)&UINT32_C(0x002f3ffc))==UINT32_C(0x00010800));
    assert(get(DMA+0x238)==(1280u<<16|1280u)&&get(DMA_UV)==0u);
    assert(maps[1].bytes==0);
    /* Sensor registers: VGA crop, VTS 504, VC 0, stream on. */
    assert(sensor[0x3808]==0x02&&sensor[0x3809]==0x80&&sensor[0x380a]==0x01&&sensor[0x380b]==0xe0);
    assert(sensor[0x380e]==0x01&&sensor[0x380f]==0xf8&&(sensor[0x4814]&0xc0u)==0u);
    assert((sensor[0x0100]&1u)&&sensor[0x4800]==0x04&&sensor[0x4202]==0x00&&sensor[0x300d]==0x00);
    check_ov5647_controls(500,32);
    const unsigned before=i2c_transfers;
    assert(ss_csi_camera_set_exposure(501,32,now_us+100000u)==-1);
    assert(ss_csi_camera_set_exposure(100,0,now_us+100000u)==-1);
    assert(ss_csi_camera_set_exposure(100,32,now_us)==-1&&i2c_transfers==before);
    /* Single-plane SBGGR10 frames and drops. */
    const unsigned base_frames=frames_made;
    struct sunstone_camera_frame f;
    for(unsigned i=1;i<=3;++i){
        assert(cnext(&f)==1);
        assert(f.sequence==i&&f.plane[0]>=pool&&f.plane[1]==NULL);
        assert(f.completed_us==now_us&&!f.dropped);
        assert(f.bytes[0]==640u*480u*2u&&f.bytes[1]==0&&f.stride[0]==1280u&&f.stride[1]==0);
        assert(fnv(&f)==expected_planes(base_frames+i,1,640u*480u*2u));
        assert(camera.ops->release(camera.context,f.token,0)==1&&camera.ops->release(camera.context,f.token,0)==-1);
    }
    struct sunstone_camera_frame kept[SLOTS];
    holding=0;
    while(holding<SLOTS){
        const int r=cnext(&kept[holding]);
        if(r!=1){assert(r==0);break;}
        held_y[holding]=(uint64_t)(uintptr_t)kept[holding].plane[0];
        ++holding;
    }
    assert(holding==SLOTS-1);
    assert(ss_csi_camera_set_exposure(257,0x123,now_us+100000u)==1&&launch);
    assert(ss_csi_camera_set_exposure(0,0,now_us+100000u)==0);
    check_ov5647_controls(500,32);
    struct ss_csi_exposure sampled={.lines=99};
    cross_vsync=1;
    assert(!ss_csi_camera_get_exposure(&sampled,now_us+100000u)&&sampled.lines==99);
    produce();
    check_ov5647_controls(257,0x123);
    assert(ss_csi_camera_info(&info)==1&&info.dropped>=2);
    for(unsigned h=0;h<holding;++h)assert(camera.ops->release(camera.context,kept[h].token,0)==1);
    holding=0;
    /* Stop, restart, stop and close. */
    assert(camera.ops->stop(camera.context,0)==1&&!sensor_streaming&&pwdn_level==expected_pwdn_down());
    assert(!attached&&!held_memory&&!gic_dma&&sensor[0x4800]==0x25&&sensor[0x4202]==0x0f&&sensor[0x300d]==0x01);
    sensor[0x3a00]=0x78; /* Reset keeps night mode and freeze off. */
    if(xclk==24000000u){
        struct sunstone_camera_mode hd;
        assert(camera.ops->enumerate(camera.context,2,&hd)==1&&hd.width==1920&&hd.height==1080);
        assert(hd.interval_num==1&&hd.interval_den==30&&ss_csi_camera_start_auto(&hd,now_us+2000000u)==1);
        assert(sensor[0x3036]==105&&sensor[0x4837]==0x19&&sensor[0x3503]==0);
        assert(sensor[0x380c]*256u+sensor[0x380d]==2500&&sensor[0x380e]*256u+sensor[0x380f]==1120);
        assert(sensor[0x3a08]*256u+sensor[0x3a09]==336&&sensor[0x3a0a]*256u+sensor[0x3a0b]==280);
        assert(sensor[0x3a0d]==3&&sensor[0x3a0e]==3);
        assert(ss_csi_camera_info(&info)==1&&info.pixel_hz==84000000&&info.link_hz==210000000&&info.settle==43);
        assert(cnext(&f)==1&&f.stride[0]==3840&&camera.ops->release(camera.context,f.token,0)==1);
        assert(camera.ops->stop(camera.context,0)==1);
    }
    assert(ss_csi_camera_start_auto(&m,now_us+2000000u)==1);
    assert(sensor[0x3503]==0&&sensor[0x3a19]==0xf8&&sensor[0x380e]*256u+sensor[0x380f]==504);
    assert(cnext(&f)==1&&camera.ops->release(camera.context,f.token,0)==1&&camera.ops->stop(camera.context,0)==1);
    assert(ss_csi_camera_start_manual(&m,257,0x123,now_us+2000000u)==1);
    check_ov5647_controls(257,0x123);
    assert(cnext(&f)==1);
    /* NACK after staging part of an update. The old frame can still
     * be released. Stop ends the group without launching it. */
    fail_id_transfer=i2c_transfers+4;
    assert(ss_csi_camera_set_exposure(120,32,now_us+100000u)==-1&&group_open);
    assert(camera.ops->release(camera.context,f.token,0)==1&&cnext(&f)==-1);
    assert(camera.ops->stop(camera.context,0)==1&&!group_open&&!launch&&!attached);
    check_ov5647_controls(257,0x123);
    assert(ss_csi_camera_info(&info)==1&&info.fault==F_SENSOR_BUS);
    fail_id_transfer=0;
    assert(ss_csi_camera_close()==1&&ss_csi_camera_open(0,25000000u,&camera)==1);
    if(kind==MODEL_OV5647){
        /* Same chip ID and PWDN, but a module with its own crystal. */
        assert(camera.ops->start(camera.context,&m,now_us+2000000u)==-1&&!held_memory);
        assert(camera.ops->enumerate(camera.context,0,&m)==1);
        assert((uint64_t)m.interval_num*55000000u==(uint64_t)m.interval_den*1852*504);
        static const unsigned sizes[][4]={{1296,972,1896,1435},{1920,1080,2416,1104},{2592,1944,2844,1968}};
        for(unsigned i=0;i<3;++i){
            assert(camera.ops->enumerate(camera.context,i+1,&m)==1);
            assert(m.width==sizes[i][0]&&m.height==sizes[i][1]&&m.format==SUNSTONE_CAMERA_SBGGR10);
            assert(camera.ops->start(camera.context,&m,now_us+2000000u)==1);
            check_ov5647_controls(1000,32);
            if(m.width==1920)assert(sensor[0x3036]==98&&sensor[0x3a09]==0x4b&&sensor[0x3a0b]==0x13);
            for(unsigned j=0;j<4;++j)
                assert((sensor[0x3808+2*j]*256u+sensor[0x3809+2*j])==sizes[i][j]);
            assert(cnext(&f)==1&&f.stride[0]==2u*m.width&&f.bytes[0]==2u*m.width*m.height);
            assert(maps[0].bytes==SLOTS*((f.bytes[0]+4095u)&~4095u)&&!maps[1].bytes);
            assert(camera.ops->release(camera.context,f.token,0)==1&&camera.ops->stop(camera.context,0)==1);
        }
    }
    /* A DMA error on OV5647 ends the stream cleanly and stop returns everything. */
    assert(cstart_fmt(640,480,SUNSTONE_CAMERA_SBGGR10)==1);
    inject_error=frames_made+1;
    assert(cnext(&f)==-1&&ss_csi_camera_info(&info)==1&&info.fault==F_STREAM&&(info.fault_detail&BIT(6)));
    assert(camera.ops->stop(camera.context,0)==1&&!held_memory&&!attached);
    assert(capture_done.delay&&!capture_done.pending&&ss_csi_camera_close()==1);
    inject_error=0;
    assert(!clock_held&&!pins_held&&!gic_i2c&&!engine_on);
}

/* Each retained owner needs its own process. DMA can be enabled with CAP_STA still clear before the first frame. */
static void test_retained(const char *failure)
{
    boot_state(PLL_ON,1);
    assert(ss_csi_camera_open(0,25000000u,&camera)==1);
    if(!strcmp(failure,"reservation")){
        /* The IOMMU faults between reserving the frame ring and the parameter page. */
        reservation_fault=1;
        assert(cstart(640,480)==-1&&fault_step==F_IOMMU);
        assert(cam.frame_range.masters==CAMERA_MASTERS&&!cam.parameter_range.masters&&cam.frames==pool);
    }else if(!strcmp(failure,"partial-start")){
        dma_stuck=1; /* Refuse IRQ routing after arming DMA, then ignore the channel disable. */
        assert(cstart(640,480)==-1&&fault_step==F_GIC&&(get(DMA+0x200)&1u));
    }else if(!strcmp(failure,"last-write")){
        assert(cstart(640,480)==1);
        capture_stuck=1;
        /* A pending VSYNC and error coincide with stop. A stale capture-done
         * bit must not let the next stream reuse the ring. */
        put(DMA_STATUS,BIT(7)|BIT(6)|1u);
        assert(camera.ops->stop(camera.context,0)==-1&&capture_done.pending);
        assert(fault_step==F_STOP&&cam.info.fault_detail==32);
    }else{
        assert(cstart(640,480)==1);
        if(!strcmp(failure,"vipp"))vipp_stuck=1;
        else if(!strcmp(failure,"ready"))ready_stuck=1;
        else if(!strcmp(failure,"translation"))scan_result=0;
        else {assert(!strcmp(failure,"scan"));scan_result=-1;}
        assert(camera.ops->stop(camera.context,0)==-1);
        if(vipp_stuck||ready_stuck){
            assert((os_owner_rd(VIPP+0x40)&5u)==(ready_stuck?4u:1u));
            assert(fault_step==F_STOP&&cam.info.fault_detail==4);
        }
        else assert(fault_step==F_IOMMU&&cam.info.iommu_fault==(scan_result==0?2u:0u));
    }
    assert(!get(DMA_ACTIVE)&&held_memory&&attached==!reservation_fault&&cam.phase==RETAINED&&clock_held&&pins_held);
    assert(ss_csi_camera_close()==-1&&ss_csi_camera_open(0,25000000u,&camera)==-1);
    printf("PASS retained camera after %s failure\n",failure);
}

#include "../apps/camera-capture/main.c"
static jmp_buf app_done;
uint64_t ss_counter_ticks(void){return now_us*24u;}
void ss_progress(void){}
int ss_file_stat(const char *path,uint64_t *bytes,int *directory)
{
    *bytes=1;*directory=0;
    if(preview_requested&&!strcmp(path,"/input/xrgb"))return 0;
    return strcmp(path,"/input/exposure")?-1:0;
}
_Noreturn void ss_fail(uint32_t detail){(void)detail;abort();}
_Noreturn void ss_finish(const void *data,size_t bytes)
{
    const struct report *r=data;
    assert(bytes==offsetof(struct report,pixels)+(preview_requested?WIDTH*HEIGHT:0));
    assert(r->open_status==1&&r->close_status==1);
    assert(r->start_status==1&&r->stop_status==1&&!r->info.fault&&!r->info.dropped);
    const unsigned sequence[FRAMES]={7,8,14,15,16,22,23,24};
    for(unsigned i=0;i<FRAMES;++i)assert(r->frame[i].sequence==sequence[i]&&r->frame[i].release_status==1);
    for(unsigned i=0;i<3;++i)assert(r->exposure[i].read_status==1);
    assert(r->exposure[0].set_status==1&&r->exposure[1].set_status==1);
    assert(r->exposure[0].settings.lines==500&&r->exposure[0].settings.gain_x16==32);
    assert(!r->exposure[1].settings.automatic&&r->exposure[1].settings.lines==250&&r->exposure[1].settings.gain_x16==128);
    assert(r->exposure[2].settings.automatic);
    assert(!memcmp(data,"CAMERA_E",8)&&offsetof(struct report,pixels)==716);
    const struct raw_range *dim=&r->range[0], *bright=&r->range[1];
    if(!preview_requested){
        assert(r->frame[1].raw_mean_milli==12000&&r->frame[4].raw_mean_milli==901000);
        assert(dim->minimum==12&&dim->maximum==12&&!dim->saturated);
        assert(dim->darkest_sum==12*6400&&dim->brightest_sum==12*6400);
        assert(bright->darkest_sum==901*6400&&bright->brightest_sum==901*6400);
        printf("PASS exposure metering without pixels, %zu report bytes\n",bytes);
    }else{
        assert(dim->minimum==0&&dim->maximum==1023&&dim->saturated==1);
        assert(dim->darkest_sum==12*6400&&dim->brightest_sum==12*6396+2046);
        assert(bright->darkest_sum==901*6396+2046&&bright->brightest_sum==901*6400);
        assert(r->range[2].saturated==1);
        const uint8_t expected[]={255,128,0,255};
        assert(!memcmp(r->pixels+WIDTH*HEIGHT-4,expected,4));
        printf("PASS live exposure and preview, %zu report bytes\n",bytes);
        free((void *)data);
    }
    longjmp(app_done,1);
}
int main(int argc,char **argv)
{
    assert(os_camera_start()==1);
    assert(!owner.task&&os_camera_launch()==1&&owner.task==&owner_tcb);
    if(argc==2){test_retained(argv[1]);return 0;}
    /* An open that fails starts the service and does not make it ready; a refusal that left nothing held is no fault. */
    boot_state(PLL_OFF,1);pll_locks=0;
    assert(ss_csi_camera_open(0,25000000u,&camera)==-1&&owner_starts&&!readied&&!faults);
    boot_state(PLL_ON,1);
    /* Open: from the running state, gates closed and resets asserted, pins, resets released, analog setup, the I2C
     * interrupt, the sensor clock. */
    assert(ss_csi_camera_open(0,25000000u,&camera)==1&&owner_starts&&readied&&clock_held&&pins_held);
    const int before=pin_writes;
    assert(s_line(NULL,1,OV5640_PWDN_LINE,0,now_us)==-1&&s_pwdn(NULL,1,0,now_us)==-1);
    assert(s_release(NULL,1,now_us)==-1&&pin_writes==before);
    printf("open order %s\n",trace);
    assert(!strcmp(trace,"hPrcaimS"));
    /* The CSIC CCU as the vendor leaves it for this route (apps/os/camera.c, ccu_open): mode 3, combo and parser 0,
     * ISP0 and ISP1 clock and bridge bits, POST0 with VIPP0 and BK0. */
    assert(ccu_open_for_route());
    /* PLL_VIDEO0 found at 324 MHz is used as it is: no PLL write. */
    {
        struct ss_csi_camera_info found;
        assert(ss_csi_camera_info(&found)==1&&found.pll==1&&found.sensor_id==0x5640u&&
               (os_owner_rd(PLL_VIDEO0)&UINT32_C(0xfc70ffe2))==PLL_WORD_324);
    }
    assert(get(CSI_CLK)==(BIT(31)|UINT32_C(5)<<24)&&get(ISP_CLK)==(BIT(31)|UINT32_C(4)<<24));
    assert(get(CSI_MASTER(1))==BIT(31)&&(get(MBUS_ENABLES)&0x300u)==0x300u&&get(CSI_BGR)==(BIT(0)|BIT(16)));
    assert((get(TOP)&UINT32_C(0x67001f0f))==0xb0f&&!get(PORT(0))&&!get(DMA)&&!gic_dma&&gic_i2c&&pwdn_level==1);
    assert(ss_csi_camera_open(0,25000000u,&camera)==1&&ss_csi_camera_open(1,25000000u,&camera)==-1);
    /* The inventory: the sensor's sizes the receiver takes, as NV16. */
    struct sunstone_camera_mode m;
    unsigned modes=0,vga=0;
    while(camera.ops->enumerate(camera.context,modes,&m)==1){
        printf("mode %u: %ux%u NV16 interval %u/%u\n",modes,m.width,m.height,m.interval_num,m.interval_den);
        assert(m.format==SUNSTONE_CAMERA_NV16&&m.interval_num&&m.interval_den);
        if(m.width==640&&m.height==480){vga=1;assert(m.interval_den/m.interval_num>=29u);}
        ++modes;
    }
    assert(modes>=8&&vga);
    assert(ss_csi_camera_start_auto(&m,now_us+2000000u)==-1&&!held_memory);
    assert(ss_csi_camera_start_manual(&m,100,32,now_us+2000000u)==-1&&!held_memory);
    assert(cstart(641,480)==-1&&!held_memory);
    /* VGA has 30,000 lines/s. Reject 503.75 and 3375.25 lines before rounding. */
    m=(struct sunstone_camera_mode){640,480,SUNSTONE_CAMERA_NV16,2015,120000};
    assert(camera.ops->start(camera.context,&m,now_us+2000000u)==-1&&!held_memory);
    m.interval_num=13501;
    assert(camera.ops->start(camera.context,&m,now_us+2000000u)==-1&&!held_memory);
    m.interval_num=1;m.interval_den=26; /* 1153.846 lines */
    assert(ss_csi_camera_current_mode(&m)==-1);
    memset(trace,0,sizeof trace);events=0;
    assert(camera.ops->start(camera.context,&m,now_us+2000000u)==1&&held_memory&&attached&&sensor_streaming);
    assert((sensor[0x380e]*256+sensor[0x380f])==1154&&cam.frame_us==38467);
    /* At VGA the filter steps span 250 lines at 60 Hz and 300 at 50 Hz. */
    assert(sensor[0x3a0d]==4&&sensor[0x3a0e]==3);
    assert(ss_csi_camera_current_mode(&m)==1&&m.interval_num==577&&m.interval_den==15000);
    /* A start adds the time its caller's deadline leaves. */
    assert(last_extra==2000000u);
    printf("start order %s\n",trace);
    assert(!strcmp(trace,"ISdps"));
    struct ss_csi_camera_info info;
    assert(ss_csi_camera_info(&info)==1&&!info.fault&&info.width==640&&info.height==480&&info.slots==SLOTS);
    printf("settle %u cycles at %u Hz, link %u Hz, pixel %u Hz, deskew %u, frame %u us, %u I2C transfers\n",
        info.settle,info.csi_hz,info.link_hz,info.pixel_hz,info.deskew,cam.frame_us,i2c_transfers);
    /* Settle inside the D-PHY window 85 ns + 6 UI to 145 ns + 10 UI at the top clock. */
    {
        const double ui=1.0/(2.0*info.link_hz),cycles=info.settle/(double)CSI_HZ;
        assert(cycles>85e-9+6*ui&&cycles<145e-9+10*ui);
    }
    assert((get(PHY(0)+0x28)&UINT32_C(0x00ff030f))==(0x300u|info.settle<<16)&&get(PORT(0)+4)==0x10&&
        (get(PHY(0)+0x18)>>20&31u)==2u&&get(PORT(0)+0x108)==0x1e&&(get(PARSER(0)+0xc)&3u)==2u);
    assert(get(PARSER(0)+0x28)==640u<<16&&get(PARSER(0)+0x2c)==480u<<16);
    assert(get(DMA+0x210)==640u<<16&&get(DMA+0x238)==(640u<<16|640u)&&get(DMA_INT_EN)==DMA_EVENTS);
    assert(get(VIPP+0x50)==(uint32_t)(maps[1].iova>>2)&&get(ROUTE+0x40)==0&&get(ROUTE+0xa0)==4);
    {
        uint8_t ref[1024];
        a733_vipp_unity_parameters(ref,640,480);
        assert(!memcmp(physical(maps[1].iova,1024),ref,1024));
    }
    assert(sensor[0x3808]==640>>8&&sensor[0x3809]==(640&255)&&sensor[0x380a]==480>>8&&sensor[0x380b]==(480&255));
    /* Frames, each released before the next. */
    struct sunstone_camera_frame f;
    for(unsigned i=1;i<=3;++i){
        assert(cnext(&f)==1);
        assert(f.sequence==i&&f.bytes[0]==640u*480u&&f.bytes[1]==640u*480u&&f.stride[0]==640&&f.stride[1]==640);
        assert(f.plane[0]>=pool&&f.plane[1]==f.plane[0]+640u*480u&&fnv(&f)==expected(i,640u*480u));
        assert(camera.ops->release(camera.context,f.token,0)==1&&camera.ops->release(camera.context,f.token,0)==-1);
    }
    assert(invalidates==3);
    /* Hold every frame the ring gives: the DMA then repeats its slot, drops those frames and never writes a held one. */
    struct sunstone_camera_frame kept[SLOTS];
    holding=0;
    while(holding<SLOTS){
        const int r=cnext(&kept[holding]);
        if(r!=1){assert(r==0);break;}
        held_y[holding]=(uint64_t)(uintptr_t)kept[holding].plane[0];
        ++holding;
    }
    assert(holding==SLOTS-1);  /* one slot stays with the DMA, which rewrites it */
    for(unsigned i=0;i<3;++i)produce();
    assert(ss_csi_camera_info(&info)==1&&info.dropped>=3);
    for(unsigned h=0;h<holding;++h)assert(camera.ops->release(camera.context,kept[h].token,0)==1);
    holding=0;
    /* After the blocked reader times out, the first available frame must not wake it. */
    const unsigned expired=wakes;
    produce();
    assert(wakes==expired);
    /* A queued frame keeps the time and drop count from its own interrupt,
     * even while later frames start without reporting their end. */
    const uint64_t completed=now_us,dropped=info.dropped;
    for(unsigned i=0;i<2*SLOTS;++i){now_us+=cam.frame_us;put(DMA_STATUS,get(DMA_STATUS)|DMA_VSYNC);os_camera_irq();}
    assert(cnext(&f)==1&&fnv(&f)==expected(frames_made,640u*480u));
    assert(f.completed_us==completed&&f.dropped==dropped);
    assert(camera.ops->release(camera.context,f.token,0)==1);
    assert(cnext(&f)==1&&fnv(&f)==expected(frames_made,640u*480u)&&camera.ops->release(camera.context,f.token,0)==1);
    assert(ss_csi_camera_info(&info)==1&&info.dropped-dropped==2*SLOTS);
    assert(f.completed_us==now_us&&f.dropped==info.dropped);
    for(unsigned k=0,n=0;k<SLOTS;++k){n+=cam.state[k]==FREE;if(k==SLOTS-1)assert(n==SLOTS-1);}
    /* Stop: path disabled, sensor down, IOMMU detached, memory returned; then a second start works. */
    assert(camera.ops->stop(camera.context,0)==1&&!sensor_streaming&&pwdn_level==1&&!attached&&!held_memory&&!gic_dma);
    assert(!(get(PORT(0))&1u)&&!(get(DMA+0x200)&1u)&&!(get(VIPP)&3u)&&!(get(PHY(0))&1u)&&sensor[0x300e]==0x40);
    assert(cnext(&f)==-1);
    m.interval_num=504;m.interval_den=30000;
    assert(camera.ops->start(camera.context,&m,now_us+2000000u)==1);
    assert(sensor[0x380e]*256+sensor[0x380f]==504&&sensor[0x3a0d]==2&&sensor[0x3a0e]==1);
    assert(camera.ops->stop(camera.context,0)==1);
    available=UINT64_C(20)<<20;
    assert(cstart(2592,1944)==1&&cnext(&f)==1&&f.bytes[0]==2592u*1944u&&f.bytes[1]==f.bytes[0]);
    assert(ss_csi_camera_info(&info)==1&&info.slots==2&&maps[1].physical==maps[0].physical+maps[0].bytes);
    held_y[0]=(uintptr_t)f.plane[0];holding=1;
    produce();
    assert(ss_csi_camera_info(&info)==1&&info.dropped==1);
    assert(camera.ops->release(camera.context,f.token,0)==1);
    holding=0;
    assert(cnext(&f)==1&&f.sequence==3&&camera.ops->stop(camera.context,0)==1);
    available=POOL_BYTES;
    assert(cstart(1280,720)==1&&cnext(&f)==1&&f.bytes[0]==1280u*720u);
    const uint64_t stale=f.token;
    assert(camera.ops->stop(camera.context,0)==1);
    assert(cstart(640,480)==1);
    assert(ss_csi_camera_current_mode(&m)==1&&m.interval_num==1&&m.interval_den==30);
    const unsigned prior=wakes;
    produce();  /* No next call yet in this stream. */
    assert(wakes==prior&&cnext(&f)==1&&f.sequence==1);
    assert(camera.ops->release(camera.context,stale,0)==-1&&camera.ops->release(camera.context,f.token,0)==1);
    during_wait=competing_next;
    assert(cnext(&f)==1&&wakes==prior+1&&camera.ops->release(camera.context,f.token,0)==1);
    produce();  /* The last successful next has returned. */
    assert(wakes==prior+1&&cnext(&f)==1&&camera.ops->release(camera.context,f.token,0)==1);
    assert(camera.ops->next(camera.context,&f,now_us)==0);
    produce();
    assert(wakes==prior+1&&cnext(&f)==1&&camera.ops->release(camera.context,f.token,0)==1);
    wait_error=1;
    assert(cnext(&f)==-1);
    wait_error=0;
    produce();
    assert(wakes==prior+1&&cnext(&f)==1&&camera.ops->release(camera.context,f.token,0)==1);
    during_wait=restart_stream;
    assert(cnext(&f)==-1&&stop_wakes==1&&wakes==prior+1);
    dma_mask_fails=1;
    during_wait=restart_stream;
    assert(cnext(&f)==-1&&stop_wakes==2&&wakes==prior+1);
    assert(cnext(&f)==1&&f.sequence==1&&camera.ops->stop(camera.context,0)==1);
    /* A stop of the OS ends a stream and closes the camera. The application's memory is not given back. */
    assert(cstart(640,480)==1&&cnext(&f)==1&&end()==1&&cam.phase==CLOSED&&!sensor_streaming&&!attached&&!clock_held&&!pins_held);
    held_memory=0;
    assert(end()==1&&ss_csi_camera_open(0,25000000u,&camera)==1&&cstart(640,480)==1&&camera.ops->stop(camera.context,0)==1);
    /* Close: everything back to reset with its clock gated, leases returned. */
    assert(ss_csi_camera_close()==1&&!clock_held&&!pins_held&&!gic_i2c&&!engine_on);
    /* The CSIC CCU enables closed before the reset, the clock-mode word left at its reset value. */
    assert(ccu_at_reset[0]==3u&&!ccu_at_reset[1]&&!ccu_at_reset[2]&&!ccu_at_reset[3]);
    assert(!(get(CSI_BGR)&(BIT(0)|BIT(16)))&&!(get(VIDEO_IN_BGR)&BIT(16))&&!(get(CSI_CLK)&BIT(31))&&
        !(get(CSI_MASTER(1))&BIT(31))&&!(get(MBUS_ENABLES)&0x300u)&&!(get(twi11.bgr)&(BIT(0)|BIT(16))));
    assert(ss_csi_camera_close()==1);
    /* A DMA error ends the stream: next fails with the status, stop still returns everything. */
    boot_state(PLL_ON,1);
    assert(ss_csi_camera_open(0,25000000u,&camera)==1&&cstart(640,480)==1);
    inject_error=frames_made+2;
    assert(cnext(&f)==1&&camera.ops->release(camera.context,f.token,0)==1);
    assert(cnext(&f)==-1&&ss_csi_camera_info(&info)==1&&info.fault==F_STREAM&&(info.fault_detail&BIT(6)));
    assert(camera.ops->stop(camera.context,0)==1&&!held_memory&&ss_csi_camera_close()==1);
    inject_error=0;
    /* Timeout on the first address, then disappearance after the first ID byte.
     * Neither failure allows a new transaction or a successful open. */
    for(unsigned byte=0;byte<2;++byte){
        boot_state(PLL_ON,1);
        fail_id_transfer=i2c_transfers+1+byte;
        assert(ss_csi_camera_open(0,25000000u,&camera)==-1&&i2c_transfers==fail_id_transfer);
        assert(ss_csi_camera_info(&info)==1&&info.fault==F_SENSOR_BUS&&!info.sensor_id);
        assert(info.fault_detail==(byte?(0x20u<<8|A733_I2C_NACK_ADDRESS):A733_I2C_TIMEOUT));
        assert(cam.phase==CLOSED&&!clock_held&&!pins_held&&!gic_i2c&&!engine_on&&!sensor_writes);
    }
    fail_id_transfer=0;
    /* No sensor answers: start fails, the sensor stays powered down and the memory and mappings are returned. */
    sensor_model=MODEL_NONE;boot_state(PLL_ON,1);
    assert(ss_csi_camera_open(0,25000000u,&camera)==1&&camera.ops->enumerate(camera.context,0,&m)==0&&cstart(640,480)==-1);
    assert(ss_csi_camera_info(&info)==1&&info.fault==F_SENSOR_BUS&&!info.sensor_id&&!held_memory&&!attached&&pwdn_level==1&&!gic_dma);
    assert(cam.phase==OPEN&&ss_csi_camera_close()==1&&!clock_held);
    /* Unknown chip ID at 0x36: not identified, no register writes, start fails cleanly. */
    sensor_model=MODEL_BAD_ID;boot_state(PLL_ON,1);
    assert(ss_csi_camera_open(0,25000000u,&camera)==1&&camera.ops->enumerate(camera.context,0,&m)==0&&!sensor_writes);
    assert(cstart_fmt(640,480,SUNSTONE_CAMERA_SBGGR10)==-1&&!sensor_writes&&!held_memory&&!attached);
    assert(ss_csi_camera_close()==1&&!clock_held);
    /* OV5647: both active-high PWDN (bare sensor wiring) and active-low PWDN / active-high enable (RPi Camera v1.3). */
    test_ov5647(MODEL_OV5647,"pwdn-active-high");
    test_ov5647(MODEL_OV5647_RPI,"rpi-v1.3-active-high-enable");
    capture_app=1;
    boot_state(PLL_ON,1);
    if(!setjmp(app_done))camera_capture_main();
    preview_requested=1;
    boot_state(PLL_ON,1);
    if(!setjmp(app_done))camera_capture_main();
    capture_app=preview_requested=0;
    {
        /* Right-hand BGGR cell of a four-column image, ending at the last pixel. */
        const uint16_t raw[]={0,0,12,110,0,0,211,601};
        const struct sunstone_camera_mode mode={2,2,SUNSTONE_CAMERA_SBGGR10,0,0};
        struct sunstone_camera_frame f={.plane={(const uint8_t *)(raw+2)},.stride={8},.bytes={sizeof raw-4}};
        uint8_t dst[4]={0};
        assert(ss_csi_raw_mean_milli(&mode,&f)==233500);
        assert(ss_csi_preview(&mode,&f,100,600,dst,3)==-1&&!dst[3]);
        assert(ss_csi_preview(&mode,&f,100,600,dst,4)==1);
        assert(dst[0]==0&&dst[1]==31&&dst[2]==255&&dst[3]==255);
        assert(ss_csi_rgb8_planar(&mode,&f,2,dst,3)==1);
        assert(dst[0]==150&&dst[1]==40&&dst[2]==3&&dst[3]==255);
        --f.bytes[0];
        assert(ss_csi_raw_mean_milli(&mode,&f)==-1&&ss_csi_preview(&mode,&f,100,600,dst,4)==-1);
        assert(ss_csi_rgb8_planar(&mode,&f,2,dst,3)==-1);
    }
    {
        /* Two 4x4 blocks with one padding word between rows. Only the
         * bottom right red site of the second block is illuminated. */
        const uint16_t raw[]={ 4, 8,12,16, 0,0,0,   0, 1023,
                              20,24,28,32, 0,0,0,   0, 1023,
                              36,40,44,48, 0,0,0,   0, 1023,
                              52,56,60,64, 0,0,0,1023};
        const struct sunstone_camera_mode mode={8,4,SUNSTONE_CAMERA_SBGGR10,0,0};
        const struct sunstone_camera_frame f={.plane={(const uint8_t *)raw},.stride={18},.bytes={sizeof raw}};
        uint8_t dst[6]={0};
        assert(ss_csi_rgb8_planar(&mode,&f,4,dst,5)==-1&&!dst[0]);
        assert(ss_csi_rgb8_planar(&mode,&f,4,dst,6)==1);
        assert(!memcmp(dst,(uint8_t[]){11,63,8,0,6,0},6));
    }
    sensor_model=MODEL_OV5640;
    /* PLL_VIDEO0 off, or running at another rate as a fractional PLL with its 4X gate closed: open brings it to 324 MHz
     * (the module-clock assertion in os_owner_update) before the resets are released, and close turns it off again. */
    static const int cold[2]={PLL_OFF,PLL_OTHER};
    for(unsigned i=0;i<2;++i){
        boot_state(cold[i],1);
        assert(ss_csi_camera_open(0,25000000u,&camera)==1&&!strcmp(trace,"hvPrcaimS"));
        assert(ss_csi_camera_info(&info)==1&&info.pll==2&&info.pll_lock_us>=30u+6u+20u&&info.pll_lock_us<200u);
        assert((os_owner_rd(PLL_VIDEO0)&UINT32_C(0xfc70ffe2))==PLL_WORD_324&&!(get(PLL_VIDEO0+12)&UINT32_C(0x0a000000)));
        assert(cstart(640,480)==1&&cnext(&f)==1&&camera.ops->release(camera.context,f.token,0)==1);
        assert(camera.ops->stop(camera.context,0)==1&&ss_csi_camera_close()==1);
        /* A failed open can also need every clock update from cold start through teardown. */
        assert(owner.bound_us>=OS_OWNER_POWER_US+ccu_writes*OS_OWNER_LOCK_US+9u*OS_OWNER_LEASE_US+
               2u*TWI_SETTLE_US+150000u);
        assert(!(get(PLL_VIDEO0)&UINT32_C(0xbc000000))&&(get(PLL_VIDEO0)&BIT(30))&&!clock_held);
    }
    /* A lock that never comes: open fails after the vendor's 100 reads, the PLL is turned off again, nothing is held. */
    boot_state(PLL_OFF,1);pll_locks=0;
    assert(ss_csi_camera_open(0,25000000u,&camera)==-1&&ss_csi_camera_info(&info)==1&&info.fault==F_PLL);
    assert(!(get(PLL_VIDEO0)&UINT32_C(0xbc000000))&&!clock_held&&!pins_held&&cam.phase==CLOSED);
    /* A CSIC CCU that ignores writes: the open stops at the first enable that does not read back (POST0, step 3, the
     * word read 0) before any PHY access, and returns everything. */
    boot_state(PLL_ON,1);ccu_dead=1;
    assert(ss_csi_camera_open(0,25000000u,&camera)==-1&&ss_csi_camera_info(&info)==1&&info.fault==F_CSIC_CCU);
    printf("dead CSIC CCU: fault %u detail %#x, trace %s\n",info.fault,info.fault_detail,trace);
    assert(info.fault_detail==3u<<24&&!strchr(trace,'a')&&!clock_held&&!pins_held&&cam.phase==CLOSED);
    /* The VI domain off and its master gates shut at boot: the row turns the domain on before any CCU write, and the
     * open opens the gates. */
    boot_state(PLL_ON,0);put(AHB_GATES,0);put(MBUS_GATES,0);
    assert(ss_csi_camera_open(0,25000000u,&camera)==1&&vi_on&&(get(AHB_GATES)&BIT(2))&&(get(MBUS_GATES)&BIT(24)));
    assert(ss_csi_camera_close()==1);
    /* The owner refuses the row: refused before any CCU write or lease. */
    boot_state(PLL_ON,0);domain_refused=1;
    assert(ss_csi_camera_open(0,25000000u,&camera)==-1&&ss_csi_camera_info(&info)==1&&info.fault==F_POWER&&
        info.fault_detail==5u<<24&&!ccu_writes&&!clock_held&&!vi_on);
    /* A start that fails while the DMA still writes: the memory and its mappings are kept. */
    sensor_model=MODEL_NONE;boot_state(PLL_ON,1);
    assert(ss_csi_camera_open(0,25000000u,&camera)==1);put(DMA_ACTIVE,1);
    assert(cstart(640,480)==-1&&held_memory&&attached&&cam.phase==RETAINED);
    /* What the camera keeps is this device's fault: reported once, and the service then offers no camera. */
    assert(faults==1&&fault_step==cam.info.fault&&ss_csi_camera_open(0,25000000u,&camera)==-1);
    puts("PASS camera-service");
    return 0;
}
