/* GPADC service (include/sunstone_adc.h): the OS owner of GPADC0, an optional service that starts on the first open.
 *
 * The owner task (apps/os/device-owner.h) does every register operation. An open takes the controller from whatever
 * state it is in: reset asserted with the gate closed, then the manual's initialization (A733 manual 18.12.6.1): reset
 * released, gate opened, acquisition time and sample divider, continuous mode, the channels, and ADC_EN last. Every
 * other register keeps its reset value, which is what the converter needs: auto-calibration on (GP_CTRL bit 23), the
 * per-channel rate bypassed (GP_SMP_BYP 1), the normal ADC selected (GP_ADC_SEL_EN 0) and the internal reference LDO
 * (GP_RVLT_SEL 1). The data interrupt is enabled only until every selected channel has converted once; its handler
 * then disables it and wakes the owner, so the open returns with a real conversion in every data register and the
 * converter raises no interrupt afterwards. A read copies the data registers.
 *
 * The controller's 24 MHz clock, GPADC0_24M (CCU+0xfc0), is shared with the thermal sensor, a core service that
 * ensures it is enabled at boot and holds it shared: this service only leases it shared and never writes it. The bus
 * clock is APB1, as boot left it. The pads are dedicated analog inputs with no pin function to select. */
#include "os.h"
#include "device-owner.h"
#include "os-task.h"
#include "sunstone_task_capacity.h"
#include "sunstone_deadline.h"
#include "sunstone_adc.h"
#include "a733_clock_reference.h"
#include <stdatomic.h>

#define CCU UINT32_C(0x02002000)
#define GPADC24M (CCU+0xfc0)
#define BGR (CCU+0xfc4)
#define BGR_GATE UINT32_C(1)
#define BGR_RESET (UINT32_C(1)<<16)
#define ADC UINT32_C(0x02521000)
#define SR_CON (ADC+0x00)
#define CTRL (ADC+0x04)
#define CS_EN (ADC+0x08)
#define DATA_INTC (ADC+0x28)
#define DATA_INTS (ADC+0x38)
#define CH_DATA(n) (ADC+0x80+4*(n))
#define CTRL_EN (UINT32_C(1)<<16)
#define CTRL_MODE (UINT32_C(3)<<18)
#define CTRL_CONTINUOUS (UINT32_C(2)<<18)
#define ALL ((UINT32_C(1)<<SS_ADC_CHANNELS)-1)
#define INTID 70u          /* GIC SPI 38 (A733 device tree gpadc@2521000) */
#define OWNER_ID UINT64_C(0x4144430000000001)  /* "ADC" */
/* Manual 18.12.5.2 and 18.12.8.1: CLK_IN 24 MHz; TACQ (n+1) cycles, more than 10 RC with C 6.4 pF; a conversion takes
 * 13 cycles; the sample period (n+1) cycles must exceed TACQ + 13 + 3. The defaults are the reset values. */
#define CONVERT_CYCLES 13u
#define DEFAULT_ACQUIRE 48u   /* 0x2f + 1: 2 us */
#define DEFAULT_PERIOD 480u   /* 0x1df + 1: 50 kHz */
#define CALIBRATION_ALLOWANCE_US 10000u  /* a guess, not derived: see the first-conversion wait in open_op */

/* The longest call is the open (device-owner.h bound_us): the clock lease, the register-lock updates of the bring-up and of
 * the stop that undoes it, the stop's lease return, and the wait for the first conversions: the converter's calibration,
 * then each channel once at the slowest sample period (65536 cycles of the 24 MHz clock). */
#define ADC_BOUND_US (3u*OS_OWNER_LEASE_US+6u*OS_OWNER_LOCK_US+CALIBRATION_ALLOWANCE_US+(SS_ADC_CHANNELS*65536u+23u)/24u)
enum fault { F_NONE, F_CLOCK, F_SOURCE, F_RESET, F_GIC, F_FIRST, F_CLOSE };
static struct os_owner owner={.bound_us=ADC_BOUND_US};
static StaticTask_t owner_tcb;
SS_LINKED_TASKS(adc, owner_tcb);
static const struct gicv3_spi line={UINT32_C(0x03400000),INTID};
static struct {
    struct a733_clock_token clock;
    uint32_t channels, acquire, period, first_us, fault, fault_detail;
    unsigned open;
    atomic_uint live, seen;
} adc;

void os_adc_irq(void)
{
    const uint32_t status=os_owner_rd(DATA_INTS)&ALL;
    os_owner_wr(DATA_INTS,status);
    if(!atomic_load_explicit(&adc.live,memory_order_acquire)){os_owner_wr(DATA_INTC,0);return;}
    const uint32_t want=adc.channels;
    const uint32_t seen=atomic_fetch_or_explicit(&adc.seen,status&want,memory_order_acq_rel)|(status&want);
    if(seen==want){
        os_owner_wr(DATA_INTC,0);
        atomic_store_explicit(&adc.live,0,memory_order_release);
        os_owner_notify_from_isr(&owner);
    }
}

static void note(unsigned step,uint32_t detail){if(!adc.fault){adc.fault=step;adc.fault_detail=detail;}}
/* The controller could not be returned to reset with its gate closed and its lease given back: it may still convert. */
static int unsafe(void){os_owner_fault(&owner,adc.fault,adc.fault_detail);return 0;}
/* Hold the controller in reset with its gate closed: from boot, after a close, and before every open. */
static int hold_reset(void)
{
    if(!os_owner_gic_disable(&line)){note(F_GIC,0);return 0;}
    if(!os_owner_update(BGR,BGR_GATE|BGR_RESET,0)){note(F_RESET,os_owner_rd(BGR));return 0;}
    return 1;
}
static int stop(void)
{
    atomic_store_explicit(&adc.live,0,memory_order_release);
    adc.open=0;
    /* Even a failed update may have released reset or opened the gate before readback. */
    if(adc.clock.id&&!hold_reset())return unsafe();
    if(!os_owner_clock_release(&adc.clock)){note(F_CLOSE,0);return unsafe();}
    return 1;
}
static int all_seen(void *unused)
{(void)unused;return atomic_load_explicit(&adc.seen,memory_order_acquire)==adc.channels;}

struct open_args { uint32_t channels, ohms; };
static int open_op(void *p)
{
    const struct open_args *a=p;
    /* More than 10 R C cycles: R * 6.4 pF * 10 * 24 MHz = R * 1536 / 10^6, plus one for "more than". */
    const uint64_t needed=(uint64_t)a->ohms*1536u/1000000u+1u;
    const uint32_t acquire=needed>DEFAULT_ACQUIRE?(uint32_t)needed:DEFAULT_ACQUIRE;
    const uint32_t minimum=acquire+CONVERT_CYCLES+3u+1u;
    const uint32_t period=minimum>DEFAULT_PERIOD?minimum:DEFAULT_PERIOD;
    if(!a->channels||(a->channels&~ALL)||period>65536u)return -1;
    if(adc.open&&!stop())return -1;
    a733_clock_mask_t shared;
    if(!os_owner_apb1_hz(&shared)){note(F_SOURCE,os_owner_rd(CCU+0x518));return -1;}
    if(!os_owner_clock(OWNER_ID,shared|A733_CLOCK_GPADC24M,A733_CLOCK_GPADC,&adc.clock)){note(F_CLOCK,0);return -1;}
    /* The thermal service ensures GPADC0_24M is enabled at boot from SYS_CLK24M or direct 24 MHz DCXO. */
    const uint32_t source=os_owner_rd(GPADC24M);
    if(!a733_clock_gpadc24m_valid(source,os_owner_rd(UINT32_C(0x07090160)))){note(F_SOURCE,source);(void)stop();return -1;}
    if(!hold_reset()){(void)stop();return -1;}
    /* Manual 18.12.6.1 steps 1 and 2: release the reset, then open the gate. */
    os_owner_sleep_us(2);
    if(!os_owner_update(BGR,BGR_RESET,BGR_RESET)||!os_owner_update(BGR,BGR_GATE,BGR_GATE)){
        note(F_RESET,os_owner_rd(BGR));(void)stop();return -1;}
    adc.channels=a->channels;adc.acquire=acquire;adc.period=period;
    atomic_store_explicit(&adc.seen,0,memory_order_relaxed);
    os_owner_wr(SR_CON,(period-1u)<<16|(acquire-1u));
    os_owner_wr(CTRL,(os_owner_rd(CTRL)&~(CTRL_MODE|CTRL_EN))|CTRL_CONTINUOUS);
    os_owner_wr(CS_EN,a->channels);
    os_owner_wr(DATA_INTS,ALL);
    os_owner_wr(DATA_INTC,a->channels);
    atomic_store_explicit(&adc.live,1,memory_order_release);
    if(!os_owner_gic_enable(&line)){note(F_GIC,1);(void)stop();return -1;}
    const uint64_t started=os_owner_now_us();
    os_owner_wr(CTRL,os_owner_rd(CTRL)|CTRL_EN);
    /* The wait for the first conversions ends on their interrupt; the bound only detects a converter that never
     * converts. It has two parts.
     * Derived: in continuous mode the converter takes one sample per period of the 24 MHz clock, channel by channel
     * (manual 18.12.5.2; ADC_FIRST_DLY keeps its reset 0, so no sample is skipped), so the first value of every
     * selected channel is in by channels x period cycles, rounded up to the next microsecond.
     * Not derived: the converter calibrates itself at enable (GP_CTRL bit 23, kept at its reset 1) and neither the
     * manual nor any board record gives that duration. CALIBRATION_ALLOWANCE_US is a guess: 10 ms is about 18000
     * conversion times (0.542 us each), with no basis for saying how close it is to the real figure.
     * first_conversion_us reports what each open took, so the first board run can replace the guess with a measured
     * value and a stated margin. */
    const uint64_t round_us=((uint64_t)__builtin_popcount(a->channels)*period+23u)/24u;
    if(!os_owner_wait(all_seen,NULL,started+CALIBRATION_ALLOWANCE_US+round_us)){
        note(F_FIRST,atomic_load_explicit(&adc.seen,memory_order_acquire));(void)stop();return -1;}
    adc.first_us=(uint32_t)(os_owner_now_us()-started);
    adc.open=1;
    return 1;
}
struct read_args { uint32_t channels; uint16_t *code; };
static int read_op(void *p)
{
    const struct read_args *a=p;
    if(!adc.open||!a->channels||(a->channels&~adc.channels))return -1;
    for(unsigned n=0;n<SS_ADC_CHANNELS;++n)
        if(a->channels&(1u<<n))a->code[n]=(uint16_t)(os_owner_rd(CH_DATA(n))&0xfffu);
    return 1;
}
static int close_op(void *unused)
{
    (void)unused;
    if(adc.open){os_owner_wr(CTRL,os_owner_rd(CTRL)&~CTRL_EN);os_owner_wr(CS_EN,0);}
    return stop()?1:-1;
}

/* The application's calls, by a direct call on their kind: the owner task is in every image, so an indirect call
 * there would have no linked target in an image whose application makes none (apps/os/device-owner.h). */
enum { CALL_OPEN, CALL_READ, CALL_CLOSE };
static int dispatch(unsigned call,void *arg)
{
    switch(call){
    case CALL_OPEN:return open_op(arg);
    case CALL_READ:return read_op(arg);
    case CALL_CLOSE:return close_op(arg);
    }
    return -1;
}
static void adc_task(void *unused)
{
    (void)unused;
    OS_OWNER_SERVE(&owner,dispatch,close_op(NULL));
}
int os_adc_task_privileged(void (*entry)(void *),void *context){return !context&&entry==adc_task;}
/* The analog inputs are dedicated pads: there is no pin to declare. */
int os_adc_pins(struct a733_pin_handoff *pins){(void)pins;return 1;}
int os_adc_start(void)
{
    if(!os_owner_register(&owner,OS_QUIESCE_ADC,OS_SERVICE_ADC))return 0;
    owner.priority=OS_PRIORITY_ADC;
    owner.task=os_guarded_task_create_affinity(adc_task,"os-adc",2048,NULL,owner.priority,&owner_tcb,1);
    return owner.task!=NULL;
}

int ss_adc_open(uint32_t channels,uint32_t source_ohms)
{
    struct open_args a={channels,source_ohms};
    return os_owner_open(&owner,CALL_OPEN,&a);
}
int ss_adc_read(uint32_t channels,uint16_t code[SS_ADC_CHANNELS])
{
    if(!code)return -1;
    struct read_args a={channels,code};
    return os_owner_call(&owner,CALL_READ,&a);
}
int ss_adc_info(struct ss_adc_info *info)
{
    if(!info)return -1;
    *info=(struct ss_adc_info){adc.open?adc.channels:0,adc.acquire,adc.period,adc.first_us,adc.fault,adc.fault_detail};
    return 1;
}
int ss_adc_close(void)
{
    return os_owner_call(&owner,CALL_CLOSE,NULL);
}
