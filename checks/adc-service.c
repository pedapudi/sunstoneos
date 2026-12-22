/* Exercise the real GPADC service (apps/os/adc.c) against a model of the controller and its CCU registers: the
 * bring-up order (reset asserted from whatever state, released, gate opened, configuration, ADC_EN last), the derived
 * acquisition time and sample period, the first-conversion interrupt, reads, refusals and close. The owner's calls run
 * in line here; the queue itself is apps/os/device-owner.c. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "FreeRTOS.h"
#include "task.h"

#define SUNSTONE_OS_H
#define vTaskSuspend(t) abort()
#include "../apps/os/os-services.h"
static int started, readied;
static int os_service_open(enum os_service s){(void)s;started=1;return 0;}
static void os_service_ready(enum os_service s){(void)s;readied=1;}
#define OS_NO_DEADLINE_US (UINT64_MAX/24)
struct a733_pin_handoff;
#include "../apps/os/adc.c"

void platform_panic(const char *file,unsigned line){fprintf(stderr,"panic %s:%u\n",file,line);abort();}
TaskHandle_t xTaskGetCurrentTaskHandle(void){return (void *)1;}
int sunstone_deadline_register(void){return 1;}
void *os_guarded_task_stack(uint32_t words){(void)words;static StackType_t stack[2048];return stack;}
TaskHandle_t os_task_create_static_affinity_set(const void *space,TaskFunction_t entry,const char *name,uint32_t words,
    void *arg,UBaseType_t priority,StackType_t *stack,StaticTask_t *task,UBaseType_t affinity)
{
    (void)words;(void)stack;
    assert(!space&&entry==adc_task&&!strcmp(name,"os-adc")&&!arg&&priority==4&&affinity==1&&task==&owner_tcb);
    return task;
}

/* --- the model ------------------------------------------------------------------------------------------------------ */
static uint64_t now_us;
static uint32_t bgr, gpadc24m=UINT32_C(0x80000000), xo_ctrl0=UINT32_C(0x10000002), apb1=0, sr_con=UINT32_C(0x01df002f), ctrl=UINT32_C(0x00800000);
static uint32_t cs_en, intc, ints, data[SS_ADC_CHANNELS];
static int gic_enabled, clock_held, converts=1, reset_pulses, release_fails;
static uint32_t fail_readback;
static uint32_t trace[16];static unsigned traced;
static void record(uint32_t step){assert(traced<16);trace[traced++]=step;}
uint32_t os_owner_rd(uintptr_t a)
{
    switch(a){
    case CCU:return 0x80000000u;                       /* the model's reference PLL word, checked by the stub below */
    case CCU+0x518:return apb1;
    case GPADC24M:return gpadc24m;
    case BGR:return bgr;
    case SR_CON:return sr_con;
    case CTRL:return ctrl;
    case CS_EN:return cs_en;
    case DATA_INTC:return intc;
    case DATA_INTS:return ints;
    default:
        if(a>=CH_DATA(0)&&a<CH_DATA(SS_ADC_CHANNELS))return data[(a-CH_DATA(0))/4];
        if(a==0x07090160)return xo_ctrl0;
        fprintf(stderr,"read %#lx\n",(unsigned long)a);abort();
    }
}
static int in_reset(void){return !(bgr&BGR_RESET);}
void os_owner_wr(uintptr_t a,uint32_t v)
{
    if(a!=BGR)assert(!in_reset()&&(bgr&BGR_GATE));
    switch(a){
    case SR_CON:sr_con=v;record(1);break;
    case CTRL:
        assert(!(ctrl&CTRL_EN)||!(v&CTRL_EN)||((v^ctrl)&~CTRL_EN)==0);
        if(v&CTRL_EN&&!(ctrl&CTRL_EN))record(5);else record(2);
        ctrl=v;break;
    case CS_EN:cs_en=v;record(3);break;
    case DATA_INTC:intc=v;if(v)record(4);break;
    case DATA_INTS:ints&=~v;break;
    default:fprintf(stderr,"write %#lx\n",(unsigned long)a);abort();
    }
}
int os_owner_update(uintptr_t a,uint32_t mask,uint32_t value)
{
    assert(a==BGR);
    const uint32_t next=(bgr&~mask)|(value&mask);
    if(!(bgr&BGR_RESET)&&(next&BGR_RESET)){++reset_pulses;record(6);}
    if(!(bgr&BGR_GATE)&&(next&BGR_GATE)){assert(next&BGR_RESET);record(7);}
    if(!(next&BGR_RESET)){
        /* Reset returns every controller register to its reset value. */
        sr_con=UINT32_C(0x01df002f);ctrl=UINT32_C(0x00800000);cs_en=intc=ints=0;memset(data,0,sizeof data);
    }
    bgr=next;
    /* The CCU write can take effect even if its readback fails. */
    if(mask==fail_readback){fail_readback=0;return 0;}
    return 1;
}
uint64_t os_owner_now_us(void){return now_us;}
void os_owner_sleep_us(uint64_t us){now_us+=us;}
/* The converter: once enabled with the interrupt on, every selected channel converts and the handler runs. */
static uint64_t wait_span;
int os_owner_wait(int (*ready)(void *),void *context,uint64_t until)
{
    wait_span=until-now_us;
    if(!ready(context)&&converts&&(ctrl&CTRL_EN)&&gic_enabled){
        now_us+=37;
        for(unsigned n=0;n<SS_ADC_CHANNELS;++n)if(cs_en&(1u<<n)){data[n]=100u*n+7u;ints|=1u<<n;}
        if(ints&intc)os_adc_irq();
    }
    if(ready(context))return 1;
    now_us=until;return 0;
}
void os_owner_notify_from_isr(const struct os_owner *o){assert(o==&owner);}
int os_owner_clock(uint64_t id,a733_clock_mask_t shared,a733_clock_mask_t exclusive,struct a733_clock_token *t)
{
    assert(id==OWNER_ID&&!clock_held&&(shared&A733_CLOCK_GPADC24M)&&exclusive==A733_CLOCK_GPADC);
    clock_held=1;t->id=1;return 1;
}
int os_owner_clock_release(struct a733_clock_token *t)
{
    if(!t->id)return 1;
    assert(clock_held&&!gic_enabled&&bgr==0);
    if(release_fails)return 0;
    clock_held=0;t->id=0;return 1;
}
uint32_t os_owner_apb1_hz(a733_clock_mask_t *shared){*shared=A733_CLOCK_FABRIC;return apb1==0?24000000u:0;}
int os_owner_gic_enable(const struct gicv3_spi *g){assert(g->intid==70);gic_enabled=1;return 1;}
int os_owner_gic_disable(const struct gicv3_spi *g){assert(g->intid==70);gic_enabled=0;return 1;}
int os_owner_call(struct os_owner *o,unsigned op,void *arg){assert(o==&owner&&o->task);return dispatch(op,arg);}
/* The device owner's start, open and fault (apps/os/device-owner.c, checked by checks/device-owner.c): a service that has
 * reported a fault refuses every open, and is ready only after an open that succeeded. */
static unsigned faults,fault_step;
int os_owner_start(struct os_owner *o){(void)o;return !faults&&os_service_open(OS_SERVICE_ADC)>=0;}
/* The time the call adds to the owner's bound, which the caller certifies its wait to (device-owner.h). */
static uint64_t last_extra;
int os_owner_call_for(struct os_owner *o,unsigned op,void *arg,uint64_t extra){last_extra=extra;return os_owner_call(o,op,arg);}
int os_owner_open_for(struct os_owner *o,unsigned op,void *arg,uint64_t extra)
{
    if(!os_owner_start(o))return -1;
    const int r=os_owner_call_for(o,op,arg,extra);
    if(r==1)os_service_ready(OS_SERVICE_ADC);
    return r;
}
int os_owner_open(struct os_owner *o,unsigned op,void *arg){return os_owner_open_for(o,op,arg,0);}
void os_owner_fault(struct os_owner *o,unsigned step,uint32_t detail){(void)o;(void)detail;if(!faults){faults=1;fault_step=step;}}
void os_owner_begin(struct os_owner *o){(void)o;}
/* The owner task itself never runs in the model: the calls run in line. */
struct os_owner_call *os_owner_next(struct os_owner *o){(void)o;abort();}
unsigned os_owner_call_op(const struct os_owner_call *c){(void)c;abort();}
void *os_owner_call_arg(const struct os_owner_call *c){(void)c;abort();}
void os_owner_finish(struct os_owner_call *c,int result){(void)c;(void)result;abort();}
void os_owner_closed(struct os_owner *o,int result){(void)o;(void)result;abort();}
int os_owner_register(struct os_owner *o,enum os_quiesce_owner who,enum os_service service)
{assert(o==&owner&&who==OS_QUIESCE_ADC&&service==OS_SERVICE_ADC);return 1;}

int main(void)
{
    assert(os_adc_start()==1);
    /* Its calls are certified to the open's bound: its leases, the register locks and the first conversions. */
    assert(owner.bound_us>=CALIBRATION_ALLOWANCE_US+3u*OS_OWNER_LEASE_US);
    /* Boot left the controller running (gate open, reset released, enabled): the open restarts it from reset. */
    bgr=BGR_GATE|BGR_RESET;ctrl|=CTRL_EN|CTRL_CONTINUOUS;cs_en=1;
    /* An open that is refused does not make the service ready. */
    assert(ss_adc_open(0,0)==-1&&started&&!readied);
    assert(ss_adc_open(0xf,10100)==1&&started&&readied&&clock_held);
    static const uint32_t order[]={6,7,1,2,3,4,5};
    assert(traced==sizeof order/sizeof *order&&!memcmp(trace,order,sizeof order));
    assert(reset_pulses==1&&sr_con==UINT32_C(0x01df002f)&&cs_en==0xf&&!intc&&gic_enabled);
    assert((ctrl&(CTRL_MODE|CTRL_EN|(1u<<23)))==(CTRL_CONTINUOUS|CTRL_EN|(1u<<23)));
    uint16_t code[SS_ADC_CHANNELS]={0};
    assert(ss_adc_read(0x5,code)==1&&code[0]==7&&code[2]==207&&code[1]==0);
    assert(ss_adc_read(0x10,code)==-1);
    struct ss_adc_info info;
    assert(ss_adc_info(&info)==1&&info.channels==0xf&&info.acquire_cycles==48&&info.period_cycles==480&&
        info.first_conversion_us==37&&!info.fault);
    /* A 1 MOhm source: 10 RC = 64 us = 1536 cycles, so 1537; the period exceeds TACQ + 13 + 3. */
    traced=0;
    assert(ss_adc_open(0x10,1000000)==1&&reset_pulses==2);
    assert(sr_con==((1554u-1u)<<16|(1537u-1u))&&cs_en==0x10);
    assert(ss_adc_read(0x10,code)==1&&code[4]==407);
    /* Refusals: no channel, a channel that does not exist, a resistance beyond the 16-bit period field. */
    assert(ss_adc_open(0,0)==-1&&ss_adc_open(0x80,0)==-1&&ss_adc_open(1,50000000)==-1);
    /* Close: converter disabled, reset held with the gate closed, lease returned; a read is then refused. */
    assert(ss_adc_close()==1&&!clock_held&&bgr==0&&!gic_enabled&&ss_adc_read(1,code)==-1);
    assert(ss_adc_close()==1);
    /* A converter that never converts: the open fails at its bound, holds the reset and returns the lease. */
    converts=0;
    assert(ss_adc_open(1,0)==-1&&!clock_held&&bgr==0&&!gic_enabled);
    /* Its bound: the calibration allowance plus one channel at the 480-cycle period, 20 us at 24 MHz. */
    assert(wait_span==10000u+20u);
    assert(ss_adc_info(&info)==1&&info.fault==F_FIRST&&info.channels==0);
    converts=1;
    /* GPADC0_24M not running from a valid 24 MHz source: refused before any controller write. */
    gpadc24m=0;
    assert(ss_adc_open(1,0)==-1&&!clock_held&&!faults);
    /* Direct DCXO (mux 1, 0x81000000) is valid when XO_CTRL0 reports 24 MHz, and refused on 26 MHz. */
    gpadc24m=UINT32_C(0x81000000);xo_ctrl0=UINT32_C(0x10008002); /* 26 MHz */
    assert(ss_adc_open(1,0)==-1&&!clock_held&&!faults);
    xo_ctrl0=UINT32_C(0x10000002); /* 24 MHz */
    traced=0;
    assert(ss_adc_open(1,0)==1&&clock_held&&ss_adc_close()==1&&!clock_held);
    /* A divider other than 1 or another mux is refused. */
    gpadc24m=UINT32_C(0x80000001);
    assert(ss_adc_open(1,0)==-1&&!clock_held&&!faults);
    gpadc24m=UINT32_C(0x82000000);
    assert(ss_adc_open(1,0)==-1&&!clock_held&&!faults);
    gpadc24m=UINT32_C(0x80000000);traced=0;
    fail_readback=BGR_RESET;
    assert(ss_adc_open(1,0)==-1&&!fail_readback&&!clock_held&&!faults&&traced==1);
    fail_readback=BGR_GATE;
    assert(ss_adc_open(1,0)==-1&&!fail_readback&&!clock_held&&!faults&&traced==3);
    /* A controller that cannot be returned to reset with its lease given back is this device's fault: reported once, and
     * the service then offers no device. */
    assert(ss_adc_open(1,0)==1&&clock_held);
    release_fails=1;
    assert(ss_adc_close()==-1&&faults==1&&fault_step==adc.fault);
    release_fails=0;
    fail_readback=BGR_RESET|BGR_GATE;
    assert(ss_adc_close()==-1&&!fail_readback&&clock_held);
    assert(ss_adc_open(1,0)==-1&&ss_adc_close()==1&&!clock_held&&faults==1);
    puts("PASS adc-service");
    return 0;
}
