#include "ov5640.h"
#include "a733_camera_application.h"
/* SPDX-License-Identifier: GPL-2.0-only */
/* The native binding and real controllers execute against modeled MMIO/cache
 * and task identity. This fixture supplies no physical qualification evidence. */
#define _GNU_SOURCE
#define PMIC_MODEL_NO_MAIN
#include "a733-pmic.c"
#include "a733_camera_native.h"
#include "a733_platform_locks.h"
#include "a733_counter_clock.h"
#include "a733_memory_reservations.h"
#include "aarch64_device_memory.h"
#include "dma_address_width.h"
#include "task.h"
#include <sys/mman.h>
#include <stdlib.h>

static struct pmic_model pm;
static struct a733_gpu_resource_client pck_client;
static struct a733_camera_native camera;
static struct a733_media_clock media;
static struct a733_platform_locks locks;
static struct a733_counter_clock counter;
static struct a733_rail_token supply;
static struct a733_camera_boot_record boot;
static struct device_memory_pool pool;
static struct device_memory_allocation pool_records[2];
static uint32_t common[0x2000/4],parser[0x1000/4],route[0x100/4],vipp[0x140/4],dma[0x1000/4],mmu[0x20000/4];
enum { DEEP_SLOTS = 7 };
static uint8_t sensor[65536],device_image[2*DEEP_SLOTS*A733_CAMERA_SLOT_BYTES];
static struct a733_camera_dma_slot metadata[DEEP_SLOTS];
static unsigned camera_port;
#define TWI_BASE (camera_port?A733_TWI9_BASE:A733_TWI11_BASE)
#define PARSER_BASE (0x05820000u+camera_port*0x1000u)
#define PORT_BASE (0x05811000u+camera_port*0x400u)
#define PWDN_PIN (camera_port?10u:6u)
static unsigned wire,selected,frames,cache_syncs,io_count,writes,stops,mode,fills,busy_seen;
static unsigned reading_bus,block_writes,longest_block,rearms,scap_writes,checked_frame;
static uint64_t pwdn_released,identity_read,busy_until;
#define STREAM ((mode>=21 && mode<=24) || mode==28)
#define STREAM_SLOTS (mode==28?DEEP_SLOTS:A733_CAMERA_DIAGNOSTIC_STREAM_SLOTS)
#define IMAGE_BYTES A733_CAMERA_IMAGE_BYTES(STREAM?STREAM_SLOTS:1u)
#define EXPECTED_TABLE_BYTES A733_CAMERA_TABLE_BYTES_FOR_SLOTS(STREAM?STREAM_SLOTS:1u)
static uint64_t next_frame,frame_end,status_at,max_status_gap;
static unsigned latched[2],writing_frame;
static void stream_engine(void);
static FILE *trace; /* Optional record of every modeled register write. */
/* Modes 15-18 discard two images before the readable one. Mode 16 changes
 * DMA status, mode 17 reports a packet during the quiet interval and mode 18
 * drops the SCAP rewrite; each must fault during the first rearm. */
#define DISCARDS ((mode>=15 && mode<=18) || mode==24?2u:0u)
/* Physical base of the device pool, whose CPU alias stays at 0x48000000.
 * Mode 19 places the camera allocation at 6 GiB; mode 20 makes it cross
 * 2^34, which the IOMMU entries cannot encode. */
#define POOL_PHYSICAL (mode==19?UINT64_C(0x180000000):mode==20?UINT64_C(0x3ffff0000):UINT64_C(0x48000000))
static uint8_t payload(unsigned frame,unsigned plane,unsigned i){return (uint8_t)(i*17+plane*31+frame*101);}
static void *const camera_task=(void *)0x1234;
static unsigned preparation=1,reject_camera;
#define WORD(a) (*pmic_model_word(&pm,(a)))

/* Modes 12/13 model another task inside the rail registry. Mode 12
 * leaves after a bounded interval; mode 13 never leaves before the deadline. */
int a733_counter_clock_now(void *context,uint64_t *out)
{
    assert(context==&counter);*out=++pm.now;if(STREAM)stream_engine();
    if(busy_until && pm.now>=busy_until+20){atomic_store(&pm.rails.busy,0);busy_until=0;}
    return 1;
}
int a733_smp_device_preparation_admitted(void){return preparation;}
struct device_memory_pool *a733_memory_reservations_init(void){return &pool;}
int a733_camera_model_current(void *task){return task==camera_task && !pm.worker;}
TaskHandle_t xQueueGetMutexHolder(QueueHandle_t q)
{
    unsigned held=q==locks.mutex[0]?pm.register_held:pm.i2c_held;
    return held?(TaskHandle_t)camera_task:NULL;
}
_Noreturn void platform_panic(const char *file,unsigned line){fprintf(stderr,"assert %s:%u\n",file,line);abort();}
int a733_platform_lock_enter(struct a733_platform_locks *p,enum a733_platform_lock which,uint64_t d)
{
    assert(p==&locks && !pm.worker && d>pm.now);
    if(atomic_load(&locks.retained) || pm.register_held || pm.i2c_held)return 0;
    if(which==A733_PLATFORM_REGISTER_LOCK)pm.register_held=1;else pm.i2c_held=1;return 1;
}
void a733_platform_lock_leave(struct a733_platform_locks *p,enum a733_platform_lock which)
{
    assert(p==&locks);
    if(which==A733_PLATFORM_REGISTER_LOCK){assert(pm.register_held);pm.register_held=0;}
    else {assert(pm.i2c_held);pm.i2c_held=0;}
}
int a733_platform_lock_retain(struct a733_platform_locks *p,enum a733_platform_lock which)
{assert(p==&locks);atomic_fetch_or(&p->retained,1u<<which);return 1;}
static uint32_t *camera_word(uintptr_t a)
{
    if(a>=0x05810000 && a<0x05812000)return &common[(a-0x05810000)/4];
    if(a>=PARSER_BASE && a<PARSER_BASE+0x1000)return &parser[(a-PARSER_BASE)/4];
    if(a>=0x05800800 && a<0x05800900)return &route[(a-0x05800800)/4];
    if(a>=0x05910000 && a<0x05910140)return &vipp[(a-0x05910000)/4];
    if(a>=0x05830000 && a<0x05831000)return &dma[(a-0x05830000)/4];
    if(a>=A733_IOMMU_BASE && a<A733_IOMMU_BASE+0x20000)return &mmu[(a-A733_IOMMU_BASE)/4];
    return pmic_model_word(&pm,a);
}
static void emit(void)
{
    assert(camera.capture.packets_granted && parser[3]==1 && frames==camera.discarded);
    /* Every image starts from a published fill, never from an earlier image. */
    for(size_t i=0;i<IMAGE_BYTES;i++)assert(device_image[i]==A733_CAMERA_NATIVE_FILL);
    assert((route[0x40/4]&15)==4u*camera_port && (route[0xa0/4]&15)==4);
    assert((vipp[0]&3)==3 && (vipp[0x40/4]&1));
    assert((dma[0]&1) && (dma[0x200/4]&1));
    assert(mmu[0x14/4]==1 && mmu[0x10014/4]==1 && !mmu[0x604/4]);
    /* The route parameter and plane registers hold device addresses below
     * 4 GiB; the IOMMU translates each to its span's physical address. */
    uint64_t physical,parameters=(uint64_t)vipp[0x50/4]<<2;
    assert(parameters==camera.capture.config.memory[0].iova && parameters+8192<=A733_IOMMU_IOVA_LIMIT);
    assert(a733_iommu_translate(&camera.capture.tables,parameters,A733_IOMMU_READ,&physical)==1);
    assert(physical==camera.capture.config.memory[0].physical);
    for(unsigned plane=0;plane<2;plane++){
        uint64_t address=(uint64_t)dma[(plane?0x228:0x220)/4]<<2;
        assert(address==camera.capture.config.memory[plane+1].iova && address+A733_CAMERA_SLOT_BYTES<=A733_IOMMU_IOVA_LIMIT);
        assert(a733_iommu_translate(&camera.capture.tables,address,A733_IOMMU_WRITE,&physical)==1);
        assert(physical==camera.capture.config.memory[plane+1].physical);
        assert(a733_iommu_translate(&camera.capture.tables,address+(A733_CAMERA_NATIVE_PLANE_BYTES-1),A733_IOMMU_WRITE,&physical)==1);
        /* Mode 14 models a short frame without any DMA error status. */
        for(unsigned i=0;i<(mode==14?400u*640:A733_CAMERA_NATIVE_PLANE_BYTES);i++)device_image[plane*(A733_CAMERA_SLOT_BYTES)+i]=payload(frames,plane,i);
    }
    ++frames;if(mode!=3)parser[3]=0;
    parser[0x44/4]=1;common[(0x1118+camera_port*0x400)/4]=3;vipp[0x30/4]=0x100;vipp[0x40/4]&=~4u;
    dma[0x254/4]=mode==2?7:3;
    if(mode==6)mmu[0xb0/4]=1;
}
static void stream_engine(void)
{
    if(!next_frame || sensor[0x4202] || sensor[0x300e]!=0x45)return;
    if(writing_frame && pm.now>=frame_end){
        for(unsigned plane=0;plane<2;++plane){
            unsigned slot=latched[plane];
            assert(camera.capture.dma.ring.slots[slot].state<A733_SLOT_SYNC);
            for(unsigned i=0;i<A733_CAMERA_NATIVE_PLANE_BYTES;++i)device_image[(plane*STREAM_SLOTS+slot)*A733_CAMERA_SLOT_BYTES+i]=payload(frames,plane,i);
        }
        ++frames;dma[0x254/4]|=2;writing_frame=0;
    }
    if(pm.now>=next_frame){
        assert(!writing_frame && (parser[3]&3)==2);
        for(unsigned plane=0;plane<2;++plane){
            uint64_t address=(uint64_t)dma[(plane?0x228:0x220)/4]<<2;
            uint64_t base=camera.capture.config.memory[plane+1].iova;
            assert(address>=base && (address-base)%A733_CAMERA_SLOT_BYTES==0 && (address-base)/A733_CAMERA_SLOT_BYTES<STREAM_SLOTS);
            latched[plane]=(unsigned)((address-base)/A733_CAMERA_SLOT_BYTES);
            assert(camera.capture.dma.ring.slots[latched[plane]].state<A733_SLOT_SYNC);
        }
        dma[0x254/4]|=0x80;writing_frame=1;uint64_t period=(uint64_t)camera.capture.config.mode.htotal*camera.capture.config.mode.vtotal*1000000/camera.capture.config.mode.pixel_hz;
        frame_end=next_frame+period*3/4;next_frame+=period;
    }
}
/* The previous image stays in the CPU planes until the rearm refills them. */
static void rearm_checks(uintptr_t a,uint32_t *word,int store,uint32_t value)
{
    enum a733_capture_state c=camera.capture.state;
    if(STREAM || c<A733_CAPTURE_REARM_QUIET)return;
    if(checked_frame!=frames){
        const uint8_t *cpu=(const uint8_t *)(camera.extent.cpu+EXPECTED_TABLE_BYTES+8192);
        for(unsigned p=0;p<2;p++)for(unsigned i=0;i<A733_CAMERA_NATIVE_PLANE_BYTES;i++)assert(cpu[p*(A733_CAMERA_SLOT_BYTES)+i]==payload(frames-1,p,i));
        checked_frame=frames;++rearms;
        if(mode==16)dma[0x254/4]|=0x20;
    }
    if(mode==17 && c==A733_CAPTURE_REARM_DMA)common[(0x1118+camera_port*0x400)/4]|=4; /* Frame start. */
    assert(sensor[0x4202]==15 && sensor[0x300e]==0x40);
    assert(!(parser[3]&3) || (c==A733_CAPTURE_REARM_RECEIVER && camera.capture.receiver.index==4));
    if(store && a==0x05830254)assert(c==A733_CAPTURE_REARM_DMA && value==*word && value==3);
    if(store && a==PARSER_BASE+0xc){
        assert(c==A733_CAPTURE_REARM_RECEIVER && camera.capture.receiver.index==3 && value==1);
        assert(pm.now-camera.capture.quiet_from>=A733_CAPTURE_QUIET_US && !common[(0x1118+camera_port*0x400)/4] && !parser[0x44/4]);
        ++scap_writes;
    }
}
uint32_t a733_camera_model_load(uintptr_t a)
{
    assert(!(a&3));++io_count;
    if(a>=0x05800000 && a<0x05840000)rearm_checks(a,camera_word(a),0,0);
    if((mode==12 || mode==13) && !busy_seen && camera.state==A733_CAMERA_NATIVE_CAPTURE &&
       a>=0x05830000 && a<0x05831000){
        atomic_store(&pm.rails.busy,1);
        busy_seen=1;busy_until=mode==12?pm.now+40:0;
    }
    if(a==0x05810004 && (common[1]&2))common[1]=(common[1]&0x1f7)|8|((common[1]&0x1f0)<<12);
    if(STREAM && a==0x05830254 && camera.capture.dma.state==A733_CAM_DMA_STREAMING){
        if(status_at && pm.now-status_at>max_status_gap)max_status_gap=pm.now-status_at;
        status_at=pm.now;
    }
    return *camera_word(a);
}
void a733_camera_model_store(uintptr_t a,uint32_t value)
{
    assert(!(a&3));++io_count;
    /* Shared analog setup reads every local block while quiet. After the
     * handoff, writes may target only the selected local receiver and clock. */
    if(camera.capture.local_granted){
        uintptr_t other_phy=0x05810100u+(1u-camera_port)*0x100u;
        uintptr_t other_port=0x05811000u+(1u-camera_port)*0x400u;
        uintptr_t other_parser=0x05820000u+(1u-camera_port)*0x1000u;
        assert(!(a>=other_phy && a<other_phy+0x100));
        assert(!(a>=other_port && a<other_port+0x400));
        assert(!(a>=other_parser && a<other_parser+0x1000));
    }
    assert(a!=(camera_port?A733_TWI11_BGR:A733_TWI9_BGR));
    assert(!(a>=(camera_port?A733_TWI11_BASE:A733_TWI9_BASE) &&
             a<(camera_port?A733_TWI11_BASE:A733_TWI9_BASE)+0x400));
    assert(a!=0x02003804u+4u*(1u-camera_port));
    ++writes;if(trace)fprintf(trace,"%08lx %08x\n",(unsigned long)a,value);
    if(a>=0x05800000 && a<0x05840000)rearm_checks(a,camera_word(a),1,value);
    if(a==TWI_BASE+0xc && value!=0x40){
        assert(pm.i2c_held && !pm.register_held);
        unsigned data=WORD(TWI_BASE+8),status=0;
        /* A write sends any number of data bytes to auto-incremented registers;
         * a read restarts after the register address and returns one byte. */
        if(value==0x68){assert(wire==0 || (wire==4 && !reading_bus));status=wire?0x10:8;reading_bus=wire!=0;++wire;}
        else if(value==0x48){
            if(wire==1){assert(data==0x78);status=0x18;}
            else if(wire==2){selected=data<<8;status=0x28;}
            else if(wire==3){selected|=data;status=0x28;}
            else if(!reading_bus){
                assert(wire<4+OV5640_BLOCK_BYTES);sensor[selected]=(uint8_t)data;status=0x28;
                if(selected==0x4202 && !data && sensor[0x300e]==0x45){
                    if(STREAM)next_frame=pm.now+1000;else emit();
                }
                ++selected;
            }
            else if(wire==5){assert(data==0x79);status=0x40;}
            else if(wire==6){WORD(TWI_BASE+8)=sensor[selected];status=0x58;
                if(selected==0x300a && !identity_read)identity_read=pm.now;}
            else assert(0);
            ++wire;
        }else{
            assert(value==0x58 && (reading_bus?wire==7:wire>=5));++stops;
            if(!reading_bus && wire>5){++block_writes;if(wire-4>longest_block)longest_block=wire-4;}
            wire=0;reading_bus=0;
            WORD(a)=0x40;WORD(TWI_BASE+0x10)=0xf8;return;
        }
        WORD(a)=0x48;WORD(TWI_BASE+0x10)=mode==1 && wire==2?0x38:status;
        if(mode==8 && wire==2)atomic_store(&pm.clocks.failed,1);return;
    }
    if(a==0x05830000+0x254 || a==0x05910030 || a==PORT_BASE+0x118 || a==PARSER_BASE+0x44)
        *camera_word(a)&=~value;
    else if(a==PARSER_BASE+0xc && mode==18 && frames)return; /* SCAP rewrite lost. */
    else *camera_word(a)=value;
}
int aarch64_device_cache(enum aarch64_cache_op op,uintptr_t a,size_t bytes)
{
    assert(camera.memory.generation && bytes && !(a&63) && !(bytes&63));
    assert(a>=camera.extent.cpu && bytes<=camera.extent.cpu+camera.extent.bytes-a);
    if(STREAM && op==AARCH64_CACHE_INVALIDATE){
        uintptr_t offset=a-camera.extent.cpu-EXPECTED_TABLE_BYTES-8192;
        size_t plane_bytes=STREAM_SLOTS*A733_CAMERA_SLOT_BYTES;
        unsigned plane=(unsigned)(offset/plane_bytes),slot=(unsigned)((offset%plane_bytes)/A733_CAMERA_SLOT_BYTES);
        assert(plane<2 && slot<STREAM_SLOTS && offset%A733_CAMERA_SLOT_BYTES==0 && bytes==A733_CAMERA_NATIVE_PLANE_BYTES);
        assert(camera.capture.dma.ring.slots[slot].state==A733_SLOT_SYNC);
        assert(!writing_frame || latched[plane]!=slot);
        assert(((uint64_t)dma[(plane?0x228:0x220)/4]<<2)!=camera.capture.config.memory[plane+1].iova+slot*A733_CAMERA_SLOT_BYTES);
        ++cache_syncs;if(mode==23)return 0;
        memcpy((void *)a,device_image+offset,bytes);return 1;
    }
    if(op==AARCH64_CACHE_INVALIDATE){
        assert(frames==camera.discarded+1 && camera.capture.scanned && camera.capture.fenced);
        assert(a==camera.extent.cpu+EXPECTED_TABLE_BYTES+8192 && bytes==IMAGE_BYTES);++cache_syncs;
        if(mode==4)return 0;
        memcpy((void *)a,device_image,bytes);
        if(mode==5)atomic_store(&pm.clocks.failed,1);
        if(mode==9)pm.pins.failed=1; /* Model another PIO writer, before post-cache lock. */
    }else{
        /* After an image only the rearm may clean the planes again. */
        assert(!frames || (op==AARCH64_CACHE_CLEAN_INVALIDATE && camera.capture.state==A733_CAPTURE_REARM_DMA &&
            camera.capture.dma.state==A733_CAM_DMA_REARM && !(dma[0x254/4]) && sensor[0x4202]==15));
        if(op==AARCH64_CACHE_CLEAN_INVALIDATE && a==camera.extent.cpu+EXPECTED_TABLE_BYTES+8192){
            /* The fill reaches memory before publication; the device starts from it. */
            assert(bytes==IMAGE_BYTES);
            for(size_t i=0;i<bytes;i++)assert(((uint8_t *)a)[i]==A733_CAMERA_NATIVE_FILL);
            memcpy(device_image,(void *)a,bytes);++fills;
        }
    }
    return 1;
}
static int pin_read(void *v,uintptr_t a,uint32_t *out)
{assert(v==&pm && pm.register_held);*out=WORD(a);return 1;}
static int pin_write(void *v,uintptr_t a,uint32_t x)
{
    assert(v==&pm && pm.register_held);
    for(unsigned b=A733_PIN_B;b<=A733_PIN_K;b++){
        uintptr_t base=A733_PINS_BASE+0x80+b*0x80;
        if(a==base+0x14){WORD(base+0x10)|=x;goto done;}
        if(a==base+0x18){WORD(base+0x10)&=~x;goto done;}
    }
    WORD(a)=x;
done:
    if(camera.state==A733_CAMERA_NATIVE_CAPTURE && !pwdn_released &&
       !(WORD(A733_PINS_BASE+0x80+A733_PIN_E*0x80+0x10)&(1u<<PWDN_PIN)))pwdn_released=pm.now;
    return 1;
}
static int generic_read(void *v,uintptr_t a,uint32_t *out)
{assert(v==&pm);*out=a733_camera_model_load(a);return 1;}
static int generic_write(void *v,uintptr_t a,uint32_t x)
{assert(v==&pm && pm.register_held);a733_camera_model_store(a,x);return 1;}
static int media_auth(void *v,const struct a733_media_clock_config *c,const struct a733_clock_token *t,
    const struct a733_gpu_resource_lease *p)
{
    assert(v==&pm && c->handoff==boot.lease && c->owner==boot.owner && p->token==pck_client.lease.token);
    assert(a733_clock_token_status(&pm.clocks,t)==A733_CLOCK_OK);return 1;
}
static void media_retain(void *v){assert(v==&pm && pm.register_held);atomic_fetch_or(&locks.retained,1);}
static void pin_config(unsigned bank,unsigned pin,struct a733_pin_config c)
{
    struct a733_pin_fields f;assert(a733_pin_fields_banked(bank,pin,&f));
    WORD(f.mux_address)=(WORD(f.mux_address)&~(15u<<f.mux_shift))|((uint32_t)c.function<<f.mux_shift);
    WORD(f.pull_address)=(WORD(f.pull_address)&~(3u<<f.pull_shift))|((uint32_t)c.pull<<f.pull_shift);
    WORD(f.drive_address)=(WORD(f.drive_address)&~(3u<<f.drive_shift))|((uint32_t)c.drive<<f.drive_shift);
}
static int provider_outside(void *v,const void *p,size_t bytes)
{return !(reject_camera && p==&camera) && pmic_model_outside(v,p,bytes);}
static void setup(void)
{
    pm.now=100;
    WORD(0x07090160)=0x10000002;WORD(0x070101ac)=1;
    WORD(0x02002000)=0xf8000000u|(99u<<8)|(99u<<16);
    WORD(0x020020a0)=0xfe000000u|(99u<<8)|(1u<<20)|(2u<<16)|(4u<<2);
    WORD(0x02002120)=0xf8000000u|(53u<<8)|(3u<<20);
    WORD(0x02003908)=0x0fff0fff;WORD(0x02003988)=0x0fff0000;
    WORD(0x02003910)=0x00770077;WORD(0x02003990)=0x00770000;
    WORD(0x02002500)=0x03000003;WORD(0x02002580)=0x83000001;WORD(0x02002588)=0x81000001;
    WORD(0x020025c0)=0x010000ff;WORD(0x020025e0)=0x41055803;WORD(0x020025e4)=0x40302;
    for(unsigned i=0;i<10;i++){WORD(0x07060000+i*0x1000)=8;WORD(0x07060008+i*0x1000)=8;}
    WORD(0x0701019c)=0x10001;WORD(0x07025000)=0x22;WORD(0x07025014)=0x11;WORD(0x07025024)=5;
    WORD(0x0708300c)=0x40;WORD(0x07083010)=0xf8;WORD(0x07083014)=0x28;WORD(0x07083020)=0x30;
    WORD(0x07083200)=0xf81000;WORD(0x07083210)=0x80c0;WORD(0x07083218)=0x100010;
    pm.pmic[0x0e]=3;pm.pmic[0x10]=0xff;pm.pmic[0x21]=0xff;
    pm.pmic[0x12]=23;pm.pmic[0x20]=0xff;pm.pmic[0x2b]=13;pm.pmic[0x2e]=13;
    WORD(TWI_BASE+0x10)=0xf8;WORD(TWI_BASE+0x20)=0x30;
    WORD(TWI_BASE+0x200)=0xf81000;WORD(TWI_BASE+0x210)=0x80c0;WORD(TWI_BASE+0x218)=0x100010;
    sensor[0x300a]=0x56;sensor[0x300b]=0x40;common[0]=0x360500;common[1]=0xa5;
    for(unsigned i=1;i<=3;i++)common[i*0x100/4]=0x40000;
    locks.initialized=1;locks.now=a733_counter_clock_now;locks.context=&counter;
    locks.mutex[0]=(void *)1;locks.mutex[1]=(void *)2;
    static struct a733_clock_holder clock_holders[4];
    assert(a733_clock_leases_init(&pm.clocks,a733_counter_clock_now,&counter,A733_CLOCK_HOLDERS(clock_holders)));
    struct a733_gpu_resource_ops gpu={pmic_model_now,generic_read,pmic_model_gpu_write,pmic_model_gpu_rail};
    pck_client=(struct a733_gpu_resource_client){.id=2};
    assert(a733_gpu_resources_init_clients(&pm.gpu,&gpu,&pm,&pck_client,1));
    struct a733_rail_binding binding={&pm.clocks,&pm.gpu,900,a733_counter_clock_now,&counter};
    static struct a733_rail_holder rail_holders[2];
    assert(a733_rail_leases_init(&pm.rails,&binding,A733_RAIL_HOLDERS(rail_holders)));
    struct a733_pins_operations pins={pmic_model_pin_enter,pmic_model_pin_leave,pmic_model_now,pin_read,pin_write};
    struct a733_pin_handoff handoff={0};
    for(unsigned b=1;b<A733_PIN_BANKS;b++)handoff.authorized[b]=a733_pin_bank_mask(b);
    for(unsigned i=0;i<2;i++)handoff.latch[i]=(struct a733_pin_latch_handoff){100+i,900,a733_pin_bank_mask(A733_PIN_L+i),0};
    assert(a733_pins_init_banks(&pm.pins,&pins,&pm,&handoff));
    struct a733_pmic_config pc={777,888,{{2,1,1},{2,1,1}}};
    struct a733_pmic_ops po={pmic_model_now,pmic_model_current,pmic_model_enter,pmic_model_leave,
        pmic_model_retain,pmic_model_read,pmic_model_write,provider_outside,pmic_model_registers_enter,pmic_model_registers_leave};
    assert(a733_pmic_init(&pm.provider,&pc,&po,&pm,&pm.clocks,&pm.rails,&pm.pins));
    assert(a733_pmic_identity(&pm.provider,&pm.lifetime)==A733_PMIC_READY);
    while(a733_pmic_live(&pm.provider,&pm.lifetime)!=A733_PMIC_READY)assert(pmic_model_step(&pm)!=A733_PMIC_RETAINED);
    boot=(struct a733_camera_boot_record){.version=1,.bytes=sizeof(boot),.owner=50,.epoch=2,.generation=3,
        .lease=99,.deadline_us=STREAM?60000000:1000000,.build={1,2,3,4},.evidence={5,6,7,8},.proof=A733_CAMERA_REQUIRED_PROOF,
        .origin=A733_CAMERA_COLD_RESET,.excluded_masters=A733_IOMMU_REAL_MASTERS,.powered_masters=A733_IOMMU_REAL_MASTERS,
        .raw_trim=0xb00,.parameter_guard_bytes=4096,.plane_guard_bytes=4096,.apb1=0,.apb1_hz=24000000,
        .settle=20,.deskew=camera_port?7:2,.reset_bank=A733_PIN_G,.reset_pin=10,.test_pattern=mode==10,.discard_frames=(uint8_t)DISCARDS,
        .rails={A733_RAIL_DCDC1,A733_RAIL_BLDO2,A733_RAIL_BLDO5},.programmed_uv={3300000,1800000,1800000}};
    for(unsigned i=0;i<15;i++)boot.inherited[i]=(struct a733_pin_config){15,0,0};
    boot.inherited[11].function=boot.inherited[14].function=1;
    for(unsigned i=0;i<10;i++)pin_config(A733_PIN_K,i+10u*camera_port,boot.inherited[i]);
    for(unsigned i=10;i<14;i++)pin_config(A733_PIN_E,
        camera_port?(i<12?i-1:i+2):i-5,boot.inherited[i]);
    pin_config(A733_PIN_G,10,boot.inherited[14]);WORD(A733_PINS_BASE+0x80+A733_PIN_E*0x80+0x10)=1u<<PWDN_PIN;
    if(mode==11){boot.pwdn_only=1;boot.reset_bank=boot.reset_pin=0;boot.inherited[14]=(struct a733_pin_config){0};}
    a733_rail_mask_t rails=0;for(unsigned i=0;i<3;i++)rails|=A733_RAIL_BIT(boot.rails[i]);
    assert(a733_rail_acquire(&pm.rails,boot.owner,rails,0,boot.deadline_us,&supply)==A733_RAIL_PENDING);
    while(a733_rail_poll(&pm.rails,&supply)!=A733_RAIL_READY){}
    uint64_t token;struct a733_gpu_power_resources ready;
    assert(a733_gpu_resources_acquire(&pm.gpu,2,A733_GPU_RESOURCE_PCK,boot.deadline_us,&token,&ready)==A733_GPU_RESOURCE_OK);
    struct a733_gpu_resource_lease lease=pck_client.lease;
    struct a733_media_clock_config mc={.owner=boot.owner,.handoff=boot.lease,.deadline_us=boot.deadline_us,
        .groups=A733_MEDIA_VI|A733_MEDIA_IOMMU,.camera_mclk_mask=2u<<camera_port,
        .fabric={0x03000003,0x83000001,0x81000001},.rate_hz={150000000,300000000,300000000}};
    struct a733_media_clock_ops mo={pmic_model_now,media_auth,pmic_model_pin_enter,pmic_model_pin_leave,
        media_retain,generic_read,generic_write};
    assert(a733_media_clock_init(&media,&mc,&mo,&pm,&pm.clocks,&pm.gpu,2,&lease));
    size_t pool_bytes=EXPECTED_TABLE_BYTES+8192+IMAGE_BYTES+A733_CAMERA_PAGE_ROUND(A733_CAMERA_FRAME_BYTES)>2097152?0x2000000:0x200000;
    void *ram=mmap((void *)0x48000000,pool_bytes,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0);
    assert(ram==(void *)0x48000000);assert(device_memory_pool_init(&pool,(uintptr_t)ram,POOL_PHYSICAL,pool_bytes,
        pool_records,sizeof(pool_records)/sizeof(pool_records[0])));
    struct a733_camera_native_config config={&boot,&media,&pm.clocks,&pm.pins,&pm.rails,&supply,&pm.provider,&locks,camera_task};
    struct device_memory_pool old_pool=pool;
    assert(a733_camera_native_init(ram,&config)==0 && !memcmp(&pool,&old_pool,sizeof(pool)));
    /* Out-of-range selectors and a PWDN-only record naming reset wiring refuse
     * before any allocation; so does a reset profile without its reset pin. */
    struct a733_camera_boot_record good=boot;
    const unsigned bad_masks[]={0,1,6,8};
    for(unsigned i=0;i<sizeof(bad_masks)/sizeof(bad_masks[0]);++i){
        media.config.camera_mclk_mask=bad_masks[i];
        assert(a733_camera_native_init(&camera,&config)==0 && !camera.self);
    }
    media.config.camera_mclk_mask=2u<<camera_port;
    boot.settle=0;assert(a733_camera_native_init(&camera,&config)==0 && !camera.self);boot=good;
    boot.deskew=0;assert(a733_camera_native_init(&camera,&config)==0 && !camera.self);boot=good;
    boot.deskew=32;assert(a733_camera_native_init(&camera,&config)==0 && !camera.self);boot=good;
    for(unsigned i=0;i<14;i++){
        boot.pwdn_only=0;boot.inherited[14].function=1;
        boot.reset_bank=i<10?A733_PIN_K:A733_PIN_E;
        boot.reset_pin=i<10?i+10u*camera_port:camera_port?(i<12?i-1:i+2):i-5;
        assert(a733_camera_native_init(&camera,&config)==0 && !camera.self);boot=good;
    }
    boot.test_pattern=2;assert(a733_camera_native_init(&camera,&config)==0 && !camera.self);boot=good;
    boot.pwdn_only=2;assert(a733_camera_native_init(&camera,&config)==0 && !camera.self);boot=good;
    boot.discard_frames=A733_CAMERA_NATIVE_DISCARD_LIMIT+1;assert(a733_camera_native_init(&camera,&config)==0 && !camera.self);boot=good;
    if(boot.pwdn_only){
        boot.reset_bank=A733_PIN_G;boot.reset_pin=10;assert(a733_camera_native_init(&camera,&config)==0);boot=good;
        boot.inherited[14].function=1;assert(a733_camera_native_init(&camera,&config)==0);boot=good;
    }else{
        boot.reset_bank=boot.reset_pin=0;assert(a733_camera_native_init(&camera,&config)==0);boot=good;
    }
    assert(!memcmp(&pool,&old_pool,sizeof(pool)) && !camera.self);
    for(unsigned i=0;i<sizeof(camera);i++)assert(!((uint8_t *)ram)[i]);
    reject_camera=1;assert(a733_camera_native_init(&camera,&config)==0 && !camera.self);
    reject_camera=0;
    if(mode==20){
        /* Refused before the fill, any table byte or register access; the
         * extent stays device owned and the constructor faults. */
        struct device_memory_extent e;enum device_memory_state state;unsigned before=io_count;
        assert(a733_camera_native_init(&camera,&config)==-1 && camera.state==A733_CAMERA_NATIVE_FAULT);
        assert(device_memory_describe(&pool,camera.memory,&e,&state) && state==DEVICE_MEMORY_DEVICE);
        assert(e.physical==POOL_PHYSICAL && e.physical+e.bytes>A733_IOMMU_PHYSICAL_LIMIT && io_count==before && !fills);
        for(size_t i=0;i<A733_CAMERA_NATIVE_BYTES;i++)assert(!((uint8_t *)ram)[i]);
        return;
    }
    if(STREAM){
        boot.version=2;boot.proof=A733_CAMERA_SUPERVISED_PROOF;
        assert(!a733_camera_native_supervised_stream_init(&camera,&config,metadata,UINT32_MAX));
        assert(a733_camera_native_supervised_stream_init(&camera,&config,metadata,STREAM_SLOTS)==1);
    }else assert(a733_camera_native_init(&camera,&config)==1);
    preparation=0;
    assert(camera.extent.physical==POOL_PHYSICAL && camera.extent.cpu==(uintptr_t)ram);
    pm.worker=1;assert(a733_camera_native_poll(&camera)==-1 && camera.state==A733_CAMERA_NATIVE_CLOCK && !camera.entered);pm.worker=0;
}
/* The second concrete consumer uses S_TWI1 and an eight-bit register address.
 * This small bus model exercises only that changed width and cancellation. */
struct short_bus { uint32_t words[0x308/4]; uint64_t now; unsigned held,current,retained,step,stops,busy,nak,nacked,write; };
static int short_now(void *v,uint64_t *t){*t=++((struct short_bus *)v)->now;return 1;}
static int short_current(void *v){return ((struct short_bus *)v)->current;}
static int short_auth(void *v){return !((struct short_bus *)v)->retained;}
static int short_enter(void *v,uint64_t d){struct short_bus *b=v;assert(!b->held && b->now<d);if(b->busy){--b->busy;return 0;}b->held=1;return 1;}
static void short_leave(void *v){struct short_bus *b=v;assert(b->held);b->held=0;}
static void short_retain(void *v){++((struct short_bus *)v)->retained;}
static int short_read(void *v,uintptr_t a,uint32_t *x){struct short_bus *b=v;assert(b->held && a>=0x07084000 && a<0x07084308);*x=b->words[(a-0x07084000)/4];return 1;}
static int short_write(void *v,uintptr_t a,uint32_t x)
{
    struct short_bus *b=v;assert(b->held && a>=0x07084000 && a<0x07084010);
    unsigned o=(unsigned)(a-0x07084000);
    if(o==8){b->words[2]=x;return 1;}
    assert(o==12);
    static const unsigned data[]={0,0x44,0x40,0,0x45,0};
    static const unsigned command[]={0x68,0x48,0x48,0x68,0x48,0x48};
    static const unsigned status[]={8,0x18,0x28,0x10,0x40,0x58};
    /* A written byte not acknowledged (0x30 after the data byte) is ended with a STOP, then the transfer fails. */
    if(b->write){
        static const unsigned wstatus[]={8,0x18,0x28,0x30};
        if(x==0x58){assert(b->step==4);b->words[3]=0x40;b->words[4]=0xf8;++b->stops;return 1;}
        assert(b->step<4 && x==(b->step?0x48u:0x68u));
        b->words[3]=0x48;b->words[4]=wstatus[b->step++];return 1;
    }
    /* An address NACK (status 0x20 after the write address) is ended with a STOP and the transfer starts again. */
    if(x==0x58&&b->nak&&b->step==2){b->nak=0;b->step=0;b->words[3]=0x40;b->words[4]=0xf8;++b->stops;++b->nacked;return 1;}
    if(x==0x58){assert(b->step==6);b->words[3]=0x40;b->words[4]=0xf8;++b->stops;return 1;}
    assert(b->step<6 && x==command[b->step]);
    if(data[b->step])assert(b->words[2]==data[b->step]);
    b->words[3]=0x48;b->words[4]=b->nak&&b->step==1?0x20:status[b->step];++b->step;
    if(b->step==6)b->words[2]=0xa5;return 1;
}
static void short_case(void)
{
    struct short_bus b={.current=1,.busy=1};b.words[3]=0x40;b.words[4]=0xf8;b.words[5]=0x28;b.words[8]=0x30;
    struct a733_twi s={0};struct a733_twi_ops o={short_now,short_auth,short_enter,short_leave,short_retain,short_read,short_write,short_current};
    assert(a733_twi_init_controller(&s,&o,&b,0x28,A733_TWI_R1,1));
    assert(a733_twi_request(&s,0x22,0x100,1,0,1000)==-1 && s.state==A733_TWI_READY);
    assert(a733_twi_request(&s,0x22,0x40,1,0,1000)==0);
    assert(a733_twi_poll(&s)==0 && s.state==A733_TWI_BEGIN && !b.held && !b.retained);
    int result=0;for(unsigned i=0;i<30 && !result;i++)result=a733_twi_poll(&s);
    uint8_t x=0;assert(result==1 && b.stops==1 && !b.held);
    assert(a733_twi_take(&s,&x)==1 && x==0xa5);
    b.step=0;b.nak=1;x=0;assert(a733_twi_request(&s,0x22,0x40,1,0,1500)==0);
    result=0;for(unsigned i=0;i<60 && !result;i++)result=a733_twi_poll(&s);
    assert(result==1 && b.nacked==1 && s.nacks==1 && b.stops==3 && !b.held && !b.retained);
    assert(a733_twi_take(&s,&x)==1 && x==0xa5);
    {   /* A data NACK: a separate engine on the same model, so the cases below keep theirs. */
        struct short_bus w={.current=1,.write=1};w.words[3]=0x40;w.words[4]=0xf8;w.words[5]=0x28;w.words[8]=0x30;
        struct a733_twi e={0};assert(a733_twi_init_controller(&e,&o,&w,0x28,A733_TWI_R1,1));
        assert(a733_twi_request(&e,0x22,0x0c,0,1,1000)==0);
        int r=0;for(unsigned i=0;i<30 && !r;i++)r=a733_twi_poll(&e);
        assert(r==-1 && w.stops==1 && w.retained==1 && !w.held && e.state==A733_TWI_FAULT);
    }
    b.step=0;assert(a733_twi_request(&s,0x22,0x40,1,0,2000)==0);
    assert(a733_twi_poll(&s)==0 && b.held);assert(a733_twi_poll(&s)==0);
    b.current=0;enum a733_twi_state before=s.state;
    assert(a733_twi_retain(&s)==-1 && s.state==before && !b.retained);
    assert(a733_twi_poll(&s)==-1 && s.state==before);
    b.current=1;assert(a733_twi_retain(&s)==-1 && s.state==A733_TWI_FAULT && b.retained==1 && b.held);
    assert(a733_twi_retain(&s)==-1 && a733_twi_poll(&s)==-1 && b.retained==1 && b.stops==3);
    puts("PASS S_TWI1 byte address, copied result, an address NACK STOPped and started again, a data NACK STOPped then failed, wrong-task refusal and retained cancellation");
}
static void routing_checks(void)
{
    assert(camera.capture.receiver.config.port==camera_port && camera.capture.receiver.config.parser==camera_port);
    assert(camera.capture.receiver.config.deskew==boot.deskew);
    assert(camera.capture.route.config.parser==camera_port && camera.twi.base==TWI_BASE);
    assert(camera.pin.masks[A733_PIN_K]==(0x3ffu<<(10u*camera_port)));
    assert(camera.pin.masks[A733_PIN_E]==(camera_port?((3u<<9)|(3u<<14)):(15u<<5)));
    assert((camera.twi_clock.exclusive&(camera_port?A733_CLOCK_TWI9:A733_CLOCK_TWI11))!=0);
    assert(WORD(camera_port?A733_TWI9_BGR:A733_TWI11_BGR)==0x10001);
    assert(WORD(0x02003804u+camera_port*4u)==0x80000000);
    for(unsigned i=0;i<14;i++){
        unsigned bank=i<10?A733_PIN_K:A733_PIN_E;
        unsigned pin=i<10?i+camera_port*10:camera_port?(i<12?i-1:i+2):i-5;
        unsigned function=i<11?2:i==11?1:8;
        struct a733_pin_fields f;assert(a733_pin_fields_banked(bank,pin,&f));
        assert(((WORD(f.mux_address)>>f.mux_shift)&15u)==function);
    }
}
static void stream_case(void)
{
    struct a733_camera_application adapter={0};struct sunstone_camera endpoint;
    struct sunstone_camera_mode selected;
    assert(a733_camera_application_init(&adapter,&camera,&endpoint)==1);
    assert(endpoint.ops->enumerate(endpoint.context,0,&selected)==1 && selected.format==SUNSTONE_CAMERA_NV16);
    assert(endpoint.ops->enumerate(endpoint.context,1,&selected)==0);

    assert(camera.extent.bytes==EXPECTED_TABLE_BYTES+8192+IMAGE_BYTES);
    struct sunstone_camera_mode incompatible=selected;incompatible.format=SUNSTONE_CAMERA_YUYV;
    assert(endpoint.ops->start(endpoint.context,&incompatible,boot.deadline_us)==-1);
    int result=0;
    while(!result){
        result=endpoint.ops->start(endpoint.context,&selected,boot.deadline_us);
        if(!pm.i2c_held || pm.provider.held)assert(pmic_model_step(&pm)!=A733_PMIC_RETAINED);
        pm.now+=1000;
        if(camera.capture.sensor.wait_until>pm.now)pm.now=camera.capture.sensor.wait_until;
        assert(pm.now<boot.deadline_us);
    }
    assert(result==1);
    assert(a733_camera_native_stream_irq_enable(&camera)==1 && dma[0x250/4]==A733_CAMERA_DMA_EVENTS);
    if(mode==28){
        /* Exercise the independently leased application view through the
         * deeper ring, including a slot beyond the smaller profile. */
        unsigned visited=0;
        while(!visited){
            struct sunstone_camera_frame view;
            int got=endpoint.ops->next(endpoint.context,&view,boot.deadline_us);
            assert(got>=0 && pm.now<boot.deadline_us);pm.now+=1000;
            if(!got)continue;
            assert(view.plane[0] && view.plane[1] && !view.spans && !view.span_count);
            assert(view.bytes[0]==A733_CAMERA_NATIVE_PLANE_BYTES && view.stride[0]==A733_CAMERA_WIDTH);
            assert(camera.capture.dma.ring.slots[adapter.slot].state==A733_SLOT_HELD);
            assert(endpoint.ops->release(endpoint.context,view.token+1,boot.deadline_us)==-1);
            assert(endpoint.ops->release(endpoint.context,view.token,boot.deadline_us)==1);
            assert(endpoint.ops->release(endpoint.context,view.token,boot.deadline_us)==-1);
            visited=adapter.slot>=4;
        }
    }
    const uint8_t *planes[2]={NULL,NULL};
    int ready=0;
    while(!ready && result>=0){
        if(mode==22 && frames)dma[0x254/4]|=4;
        result=a733_camera_native_poll(&camera);
        if(result==1){
            ready=a733_camera_native_stream_snapshot(&camera,planes);
            assert(ready>=0);
        }
        if(!ready)assert(!planes[0] && !planes[1]);
        pm.now+=1000;assert(pm.now<boot.deadline_us);
    }
    if(mode==22 || mode==23){
        assert(!ready && result<0 && camera.state==A733_CAMERA_NATIVE_FAULT);
    }else{
        routing_checks();
        assert(ready && !camera.capture.dma.ring.held && max_status_gap<camera.capture.status_us);
        uintptr_t base=camera.extent.cpu+camera.table_bytes+8192;
        size_t offset=(uintptr_t)planes[0]-base;
        assert(offset%A733_CAMERA_SLOT_BYTES==0);
        unsigned slot=(unsigned)(offset/A733_CAMERA_SLOT_BYTES);
        assert(slot<STREAM_SLOTS && planes[1]==planes[0]+camera.plane_bytes);
        assert(camera.capture.dma.ring.active!=slot && camera.capture.dma.ring.next!=slot);
        assert(camera.capture.state==A733_CAPTURE_SENSOR_STOP);
        unsigned sequence=camera.capture.dma.ring.slots[slot].sequence;
        if(mode!=28)assert(sequence==DISCARDS+1);
        for(unsigned i=0;i<100 && camera.state!=A733_CAMERA_NATIVE_FAULT;++i){
            (void)a733_camera_native_poll(&camera);pm.now+=1000;
        }
        assert(camera.state==A733_CAMERA_NATIVE_FAULT && sensor[0x4202]==15 && sensor[0x300e]==0x40);
        assert(!camera.capture.quiet && !camera.capture.drained && (parser[3]&3)==2);
        for(unsigned plane=0;plane<2;++plane)for(unsigned i=0;i<A733_CAMERA_NATIVE_PLANE_BYTES;++i)
            assert(planes[plane][i]==payload(sequence-1,plane,i));
    }
    unsigned before=io_count;assert(a733_camera_native_poll(&camera)==-1 && io_count==before);
    struct sunstone_camera_frame dead;
    assert(endpoint.ops->next(endpoint.context,&dead,boot.deadline_us)==-1 && io_count==before);
    assert(endpoint.ops->stop(endpoint.context,boot.deadline_us)==-1 && io_count==before);
    assert(camera.memory.generation && !device_memory_release(&pool,camera.memory));
    printf("PORT %u register_accesses=%u register_writes=%u cache_acquisitions=%u\n",camera_port,io_count,writes,cache_syncs);
    printf("PASS native stream frames=%u snapshot=%d max_status_gap_us=%llu retained=1 drain=0\n",
        frames,ready,(unsigned long long)max_status_gap);
}
int main(int argc,char **argv)
{
    assert(argc>=2 && argc<=4);mode=(unsigned)strtoul(argv[1],NULL,10);assert(mode<=28);
    unsigned trace_arg=2;
    if(argc>2 && !strcmp(argv[2],"cam2")){camera_port=1;trace_arg=3;}
    if(mode==7){short_case();return 0;}
    if((unsigned)argc>trace_arg)assert((trace=fopen(argv[trace_arg],"w")));
    setup();
    if(mode==25){
        unsigned before=io_count;media.config.camera_mclk_mask=2u<<(1u-camera_port);
        assert(a733_camera_native_poll(&camera)==-1 && io_count==before && camera.state==A733_CAMERA_NATIVE_FAULT);
        assert(camera.memory.generation && !device_memory_release(&pool,camera.memory));
        puts("PASS changed connector refused before media preparation, memory retained");return 0;
    }
    if(mode==27)WORD(A733_PINS_BASE+0x80+A733_PIN_E*0x80+0x10)&=~(1u<<PWDN_PIN);
    if(STREAM){stream_case();return 0;}
    if(mode==20){puts("PASS native camera scenario20, allocation across 2^34 refused before the fill");return 0;}
    /* One 4 MiB window and one leaf word per page: parameters 2, planes 2 x 76. */
    unsigned windows=0,leaves=0;
    for(unsigned i=0;i<EXPECTED_TABLE_BYTES/4;i++)
        if(camera.capture.tables.words[i])++*(i<4096?&windows:&leaves);
    assert(windows==(8192u+2u*A733_CAMERA_SLOT_BYTES+4194303u)/4194304u &&
        leaves==2u+2u*A733_CAMERA_SLOT_BYTES/4096u);
    int r=0;
    for(unsigned polls=0;r==0 && polls<40000;polls++){
        assert(!pm.worker);
        if(camera.state==A733_CAMERA_NATIVE_TWI && !camera.twi_native.self){
            struct a733_twi_native_config c={&pm.clocks,camera.twi_clock,&pm.pins,camera.pin,
                &pm.rails,&camera.rail,&locks,camera_task,boot.apb1,boot.apb1_hz,camera_port?A733_TWI_MAIN9:A733_TWI_MAIN11};
            assert(a733_twi_native_init(&camera.twi_native,&c));
            pm.worker=1;assert(a733_twi_native_prepare(&camera.twi_native,boot.deadline_us)==-1 && !camera.twi_native.deadline);pm.worker=0;
        }
        unsigned prior=camera.state;r=a733_camera_native_poll(&camera);
        if(r<0)fprintf(stderr,"failed prior%u snapshot%u rail%u pinsfailed%u twifault%u held%u\n",prior,camera.snapshot,camera.index,pm.pins.failed,camera.twi_native.fault,camera.twi_native.held);
        if((!pm.i2c_held || pm.provider.held) && r>=0)assert(pmic_model_step(&pm)!=A733_PMIC_RETAINED);
        pm.now+=10;
        /* Advance the model clock over the source-defined sensor delay. No
         * controller operation is skipped and no physical timing is inferred. */
        if(r==0 && camera.capture.sensor.wait_until>pm.now)pm.now=camera.capture.sensor.wait_until;
        /* Cross the rearm quiet intervals in 10 ms steps, so an early exit
         * from either interval is still observed before the SCAP write. */
        if(r==0 && (camera.capture.state==A733_CAPTURE_REARM_QUIET || camera.capture.state==A733_CAPTURE_REARM_WAIT))pm.now+=10000;
        if(camera.state==A733_CAMERA_NATIVE_CAPTURE && camera.discarded){
            struct device_memory_lease none={0};assert(a733_camera_native_copy(&camera,0,0,none,0,1)==-1);
        }
    }
    fprintf(stderr,"camera result%d state%u capture%u analog%u iommu%u sensor%u route%u receiver%u dma%u TWI%u/status%x time%llu frames%u\n",r,camera.state,camera.capture.state,camera.capture.analog.state,camera.capture.iommu.state,camera.capture.sensor.state,camera.capture.route.state,camera.capture.receiver.state,camera.capture.dma.state,camera.twi.state,camera.twi.last_status,(unsigned long long)pm.now,frames);
    unsigned nominal=!mode || mode==10 || mode==11 || mode==12 || mode==14 || mode==15 || mode==19 || mode==26;
    assert(sensor[0x503d]==(mode==10?0x84:0) && busy_seen==(mode==12 || mode==13));
    if(nominal){
        /* PWDN release to identity keeps 1 ms + 20 ms with or without RESETB. */
        assert(fills==1+DISCARDS && rearms==DISCARDS && scap_writes==DISCARDS && camera.discarded==DISCARDS);
        assert(pwdn_released && identity_read && identity_read-pwdn_released>=21000);
        /* Plain consecutive configuration entries reach the sensor in blocks. */
        assert(block_writes && longest_block==OV5640_BLOCK_BYTES);
        if(SUNSTONE_CAMERA_SIZE==3)assert(block_writes==36);
        unsigned claimed=0;for(unsigned b=0;b<A733_PIN_BANKS;b++)claimed+=(unsigned)__builtin_popcount(camera.pin.masks[b]);
        assert(claimed==(mode==11?14u:15u) && !camera.pin.masks[A733_PIN_G]==(mode==11));
    }
    if(!nominal){
        assert(r==-1 && camera.state==A733_CAMERA_NATIVE_FAULT);
        unsigned before=io_count;assert(a733_camera_native_poll(&camera)==-1 && io_count==before);
        assert(camera.capture.state!=A733_CAPTURE_READABLE);
        if(mode==1 || mode==8)assert(pm.i2c_held && !stops && !frames);
        if(mode==2)assert(frames==1 && !cache_syncs && camera.capture.dma.state==A733_CAM_DMA_FAULT);
        if(mode==3)assert(frames==1 && !cache_syncs && !camera.capture.fenced && parser[3]==1);
        if(mode==4 || mode==5 || mode==9)assert(frames==1 && cache_syncs==1);
        if(mode==6)assert(frames==1 && !cache_syncs && camera.capture.iommu.state==A733_IOMMU_FAULT);
        if(mode==13)assert(!frames && pm.now>=boot.deadline_us && atomic_load(&pm.rails.busy));
        /* A rearm fault keeps every lease and mapping and never rewrites SCAP. */
        if(mode>=16 && mode<=18)assert(frames==1 && cache_syncs==1 && rearms==1 && scap_writes==(mode==18) && camera.discarded==1 &&
            camera.capture.state==A733_CAPTURE_FAULT && camera.capture.dma.owner==A733_CAMERA_DEVICE &&
            camera.capture.dma.token && camera.capture.receiver.token && camera.capture.route.token &&
            camera.capture.sensor.token && camera.capture.token);
        if(mode==16)assert(camera.capture.dma.state==A733_CAM_DMA_FAULT && fills==1);
        if(mode==17)assert(camera.capture.receiver.state==A733_CSI_FAULT && fills==2);
        if(mode==18)assert(camera.capture.receiver.state==A733_CSI_FAULT && fills==2 && !(parser[3]&3));
    }else{
        routing_checks();
        assert(r==1 && frames==1+DISCARDS && cache_syncs==1+DISCARDS && camera.capture.state==A733_CAPTURE_READABLE);
        struct device_memory_extent e;enum device_memory_state state;
        assert(device_memory_describe(&pool,camera.memory,&e,&state) && state==DEVICE_MEMORY_DEVICE);
        assert(!device_memory_release(&pool,camera.memory));
        assert(a733_camera_capture_open_retained(&camera.capture,boot.deadline_us)==-1);
        assert(a733_camera_dma_close(&camera.capture.dma,boot.deadline_us)==-1);
        struct device_memory_lease output;struct device_memory_extent payload;
        assert(device_memory_acquire(&pool,boot.owner,A733_CAMERA_FRAME_BYTES,&output,&payload));
        assert(a733_camera_native_copy(&camera,0,0,output,0,A733_CAMERA_NATIVE_PLANE_BYTES)==1);
        assert(a733_camera_native_copy(&camera,1,0,output,A733_CAMERA_NATIVE_PLANE_BYTES,A733_CAMERA_NATIVE_PLANE_BYTES)==1);
        if(mode==26){
            unsigned before=io_count;media.config.camera_mclk_mask=2u<<(1u-camera_port);
            assert(a733_camera_native_copy(&camera,0,0,output,0,1)==-1 && io_count==before);
            media.config.camera_mclk_mask=2u<<camera_port;
        }
        /* A short frame leaves the fill, never earlier memory, in unwritten rows. */
        unsigned written=mode==14?400u*640:A733_CAMERA_NATIVE_PLANE_BYTES;
        for(unsigned p=0;p<2;p++)for(unsigned i=0;i<A733_CAMERA_NATIVE_PLANE_BYTES;i++)
            assert(((uint8_t *)payload.cpu)[p*A733_CAMERA_NATIVE_PLANE_BYTES+i]==(i<written?(uint8_t)(i*17+p*31+DISCARDS*101):A733_CAMERA_NATIVE_FILL));
        if(mode==12)assert(!busy_until && !atomic_load(&pm.rails.busy));
        assert(a733_camera_native_copy(&camera,0,(A733_CAMERA_NATIVE_PLANE_BYTES-1),output,0,2)==-1);
        assert(a733_camera_native_copy(&camera,0,0,camera.memory,0,1)==-1);
        assert(camera.capture.route.state==A733_ROUTE_ARMED && camera.capture.receiver.state==A733_CSI_ARMED);
        assert(camera.capture.iommu.state==A733_IOMMU_ACTIVE && camera.capture.sensor.state==CAMERA_SENSOR_READY);
    }
    if(mode==26){
        unsigned before=io_count;media.config.camera_mclk_mask=2u<<(1u-camera_port);
        assert(a733_camera_native_poll(&camera)==-1 && io_count==before && camera.state==A733_CAMERA_NATIVE_FAULT);
        assert(!device_memory_release(&pool,camera.memory));
    }
    if(mode==27)assert(!frames && !stops && camera.state==A733_CAMERA_NATIVE_FAULT);
    if(trace)assert(!fclose(trace));
    printf("PASS native camera scenario%u, frames%u, cache acquisitions%u, IOMMU windows%u, leaf words%u, register writes%u\n",
        mode,frames,cache_syncs,windows,leaves,writes);
    return 0;
}
