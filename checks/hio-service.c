/* Exercise the real header service with modeled time, registers and admission. */
#define _GNU_SOURCE
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include "a733_clock_leases.h"
#include "a733_counter_clock.h"
#include "a733_pins.h"
#include "sunstone_app.h"
#include "../sdk/mpu6050/mpu6050.h"
#include "../apps/os/os-task.h"
#include "../apps/os/device-owner.h"

#define SUNSTONE_OS_H
#include "../apps/os/application.h"
#define SUNSTONE_OS_SPACE_H
#define SUNSTONE_BOARD_APPLICATION_PRIVATE_H

#define pdFALSE 0
#define portYIELD_FROM_ISR(x) ((void)(x))
static struct { struct { struct a733_counter_clock counter; struct a733_clock_leases clocks;
    struct a733_pins pins; } shared; } providers;

void os_hio_task(void *);
void board_fail_at(uint32_t site,uint32_t value,const void *caller)
{(void)site;(void)value;(void)caller;abort();}
#include "../apps/os/hio.c"

static uint32_t publications;
void os_application_changed_from_isr(enum wake_source source,long *woken)
{
    assert(source==WAIT_GPIO&&*woken==pdFALSE);
    ++publications;
    assert(ss_pin_events()==publications);
}
int os_application_wait_event(enum wake_source source,uint64_t until,int (*ready)(void *),void *context)
{
    assert(source==WAIT_GPIO&&until>sunstone_deadline_now_us());
    assert(!ready(context));
    os_hio_irq();
    assert(ready(context));
    return SUNSTONE_DEADLINE_NOTIFIED;
}
_Noreturn void ss_fail(uint32_t site){(void)site;abort();}

static _Alignas(4096) StackType_t owner_stack[4096];
static uint32_t reserved_words;
void *os_guarded_task_stack(uint32_t words)
{
    assert(!reserved_words&&words&&words<=sizeof(owner_stack)/sizeof(owner_stack[0]));
    reserved_words=words;
    return owner_stack;
}
TaskHandle_t os_task_create_static_affinity_set(const void *space,TaskFunction_t entry,const char *name,uint32_t words,
    void *arg,UBaseType_t priority,StackType_t *stack,StaticTask_t *task,UBaseType_t affinity)
{
    assert(!space&&!arg&&entry==os_hio_task&&!strcmp(name,"os-hio")&&priority==4&&affinity==1&&task==&owner_tcb);
    assert(reserved_words&&words==reserved_words&&stack==owner_stack);
    reserved_words=0;
    return task;
}
int os_owner_register(struct os_owner *o,enum os_quiesce_owner who,enum os_service service)
{assert(o==&owner&&who==OS_QUIESCE_HIO&&service==OS_SERVICE_HIO);return 1;}
int os_owner_call(struct os_owner *o,unsigned op,void *arg){assert(o==&owner);return dispatch(op,arg);}
#include "inline-owner.h"
void os_owner_fault(struct os_owner *o,unsigned step,uint32_t detail){(void)o;(void)detail;if(!faults){faults=1;fault_step=step;}}
int os_quiesce_requested(const struct os_quiesce *q){assert(q==&owner.quiesce);return 0;}

static uint64_t ticks, tick_step=1000, gpio_rise=UINT64_MAX, fall_at=UINT64_MAX, rise_at=UINT64_MAX;
static uint32_t pending, cer, cier;
static uint64_t header_bytes, edge_bytes, available_bytes;
static struct sunstone_header_pin header_pins[10];

const struct sunstone_board_description *sunstone_board_orangepi_zero3w(void)
{
    static const struct sunstone_board_description board={
        .header_pins=header_pins,.header_pin_count=sizeof(header_pins)/sizeof(header_pins[0])
    };
    return &board;
}
void *os_owner_memory(uint64_t bytes,uint64_t align,unsigned attributes)
{
    assert(!align&&attributes==OS_MEMORY_CACHED);
    header_bytes=bytes;
    void *table=mmap(NULL,bytes,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    assert(table!=MAP_FAILED);
    return table;
}
int os_memory_held_acquire(uint64_t bytes,unsigned access,void **base)
{
    assert(access==(SS_MEMORY_READ|SS_MEMORY_WRITE));
    edge_bytes=bytes;
    if(bytes>available_bytes)return SS_MEMORY_BUSY;
    *base=calloc(1,bytes);
    assert(*base);
    return SS_MEMORY_OK;
}
int os_memory_held_release(void *base){free(base);return SS_MEMORY_OK;}
uint64_t ss_counter_ticks(void){uint64_t now=ticks;ticks+=tick_step;return now;}
uint64_t sunstone_deadline_now_us(void){return ticks/TICKS_PER_US;}
uint64_t sunstone_deadline_counter(uint64_t until){return until*TICKS_PER_US;}
int sunstone_deadline_wait_until(uint64_t until){ticks=sunstone_deadline_counter(until);return 1;}
int sunstone_deadline_register(void){abort();}
int a733_counter_clock_now(void *c,uint64_t *t)
{assert(c==&providers.shared.counter);*t=sunstone_deadline_now_us();return 1;}
void os_owner_sleep_us(uint64_t us){ticks+=us*TICKS_PER_US;}
static int rearm=1,armed;
int gicv3_spi_mask(const struct gicv3_spi *g){assert(g->intid==PIO_INTID);armed=0;return 1;}
int gicv3_spi_rearm(const struct gicv3_spi *g){assert(g->intid==PIO_INTID&&!armed);armed=rearm==1;return rearm;}
static uint32_t bgr,per,pcgr,pcr,ppr;
static unsigned pwm_reads,pwm_writes;
static int gate_stuck,clock_stuck,enable_stuck;
int os_owner_clock(uint64_t owner_id,a733_clock_mask_t shared,a733_clock_mask_t exclusive,struct a733_clock_token *token)
{
    assert(owner_id==OWNER_BASE&&(shared&A733_CLOCK_OSC)&&exclusive==A733_CLOCK_PWM0&&!token->id);
    token->id=1;
    return 1;
}
int os_owner_clock_release(struct a733_clock_token *token)
{
    assert(token->id&&!gate_stuck);
    if(clock_stuck)return 0;
    token->id=0;
    return 1;
}
int os_owner_update(uintptr_t a,uint32_t mask,uint32_t value)
{
    assert(a==BGR&&pwm_clock.id);
    if(gate_stuck&&mask==BGR_ON)return 0;
    bgr=(bgr&~mask)|value;
    if(!bgr)per=pcgr=pcr=ppr=0;
    return 1;
}
/* Another task is inside the pin manager for this many calls. */
static unsigned busy_pins, leases;
static int release_error;
static enum a733_pins_result manager(void){if(busy_pins){--busy_pins;return A733_PINS_BUSY;}return A733_PINS_OK;}
enum a733_pins_result a733_pins_acquire_banked(struct a733_pins *pins,uint64_t owner,
    const struct a733_pin_request_banked *r,size_t n,struct a733_pin_lease_banked *lease,uint64_t t)
{(void)pins;(void)owner;(void)r;(void)n;(void)lease;(void)t;const enum a733_pins_result m=manager();leases+=m==A733_PINS_OK;return m;}
enum a733_pins_result a733_pins_release_banked(struct a733_pins *pins,
    struct a733_pin_lease_banked *lease,unsigned off,uint64_t t)
{(void)pins;(void)lease;(void)off;(void)t;if(release_error)return A733_PINS_RECOVERY;const enum a733_pins_result m=manager();leases-=m==A733_PINS_OK;return m;}
static unsigned edge_on_enable,interrupt_before_ack;
enum a733_pins_result a733_pins_irq_enable(struct a733_pins *pins,const struct a733_pin_lease_banked *lease,
    unsigned bank,uint32_t mask,unsigned enable,uint64_t t)
{
    (void)pins;(void)lease;(void)bank;(void)t;
    enum a733_pins_result r=manager();
    if(r==A733_PINS_OK&&enable&&edge_on_enable){
        assert(armed&&!(pending&mask));
        pending|=mask;
        os_hio_irq();
    }
    return r;
}
enum a733_pins_result a733_pins_irq_ack(struct a733_pins *pins,const struct a733_pin_lease_banked *lease,
    unsigned bank,uint32_t mask,uint64_t t)
{
    (void)pins;(void)lease;(void)bank;(void)t;
    if(interrupt_before_ack){
        interrupt_before_ack=0;
        os_hio_irq();
        return A733_PINS_BUSY;
    }
    enum a733_pins_result r=manager();
    if(r==A733_PINS_OK)pending&=~mask;
    return r;
}
static uint32_t levels_out;
static jmp_buf sleeping;
struct os_owner_call *os_owner_next_until(struct os_owner *o,uint64_t until,int *stop)
{
    assert(o==&owner);
    if(until==OS_NO_DEADLINE_US)longjmp(sleeping,1);
    assert(until>sunstone_deadline_now_us());
    *stop=0;
    sunstone_deadline_wait_until(until);
    return NULL;
}
enum a733_pins_result a733_pins_write_outputs_before(struct a733_pins *pins,const struct a733_pin_lease_banked *lease,
    unsigned bank,uint32_t mask,uint32_t levels,uint64_t start_before,uint64_t t)
{
    assert(pins==&providers.shared.pins&&lease&&bank==A733_PIN_D&&start_before<=t);
    if(sunstone_deadline_now_us()>=start_before)return A733_PINS_BUSY;
    enum a733_pins_result r=manager();
    if(r==A733_PINS_OK)levels_out=(levels_out&~mask)|levels;
    return r;
}
enum a733_pins_result a733_pins_set_pull_banked(struct a733_pins *pins,const struct a733_pin_lease_banked *lease,
    unsigned bank,unsigned pin,unsigned pull,uint64_t t)
{(void)pins;(void)lease;(void)bank;(void)pin;(void)pull;(void)t;abort();}

uint32_t os_owner_rd(uintptr_t a)
{
    if(a==BGR)return bgr;
    if(a>=PWM0&&a<PWM0+0x1000)++pwm_reads;
    if(a==PER)return per;
    if(a==PCGR)return pcgr;
    if(a==bank_base(A733_PIN_D)+0x54)return pending;
    if(a==bank_base(A733_PIN_D)+0x10)return ticks>=gpio_rise?BIT(9):0;
    if(a==PCR(0))return pcr;
    if(a==PPR(0))return ppr;
    if(a==0x07025010)return BIT(2);
    if(a==0x07025024)return 0x10;
    if(a==0x07025210)return BIT(9);
    if(a==CER)return cer;
    if(a==CIER)return cier;
    if(a==CISR)return ticks>=fall_at?BIT(1):0;
    if(a==CCR(0))return ticks>=rise_at?BIT(4):0;
    if(a==CRLR(0))return (uint32_t)((rise_at-fall_at)/slots[0].prescale);
    return 0;
}
void os_owner_wr(uintptr_t a,uint32_t v)
{
    if(a>=PWM0&&a<PWM0+0x1000)++pwm_writes;
    if(a==PER)per=enable_stuck?per:v;
    else if(a==PCGR)pcgr=v;
    else if(a==PCR(0))pcr=v;
    else if(a==PPR(0))ppr=v;
    else if(a==CER)cer=v;
    else if(a==CIER)cier=v;
    else if(a==bank_base(A733_PIN_D)+0x54)pending&=~v;
}
static void bank_routes(void)
{
    /* A GPIOD edge on line 2 must leave the input on PL2 alone. */
    const struct ss_gpio_config edge={.mode=SS_GPIO_EDGE},input={.mode=SS_GPIO_INPUT};
    assert(ss_gpio_open(16,&edge)==-1&&ss_gpio_open(16,&input)==1&&ss_gpio_open(3,&edge)==1);
    pending=BIT(2);
    os_hio_irq();
    struct ss_gpio_info info;
    unsigned level;
    assert(ss_gpio_read(16,&level)==1&&level==1);
    assert(ss_gpio_info(16,&info)==1&&!info.events&&info.pull==0x10&&info.eint_ctl==BIT(9));
    assert(ss_gpio_info(3,&info)==1&&info.events==1);
    assert(ss_gpio_close(16)==1&&ss_gpio_close(3)==1);
}

/* At 100 Hz the next sample is due 10 ms after the data-ready interrupt.
 * Set the indicator threshold to 10 degrees/s at 131 counts per degree/s. */
static int indicate_turn(const struct mpu6050_sample *sample)
{
    const unsigned turning = abs(sample->gyro[2]) >= 10 * 131;
    return ss_gpio_write_until(33, turning, sample->ticks / 24 + 10000);
}

static void timed_indicator(uint64_t irq_ticks)
{
    const struct mpu6050_sample sample={.ticks=irq_ticks,.gyro={0,0,1310}};
    assert(ss_gpio_claim(33,&(struct ss_gpio_config){.mode=SS_GPIO_OUTPUT,.level=0})==1);
    ticks=irq_ticks+2000*TICKS_PER_US; /* The application has already spent 2 ms. */
    assert(indicate_turn(&sample)==1&&levels_out==BIT(3));
    if(!setjmp(sleeping))os_hio_task(NULL);
    assert(sunstone_deadline_now_us()==irq_ticks/TICKS_PER_US+10000&&!levels_out);
    ticks+=TICKS_PER_US;
    assert(indicate_turn(&sample)==-1&&!levels_out&&expire_outputs()==OS_NO_DEADLINE_US);
    assert(ss_gpio_close(33)==1);
}

int main(void)
{
    struct a733_pin_handoff pins={0};
    pins.authorized[A733_PIN_D]=BIT(3);
    for(unsigned i=0;i<sizeof(header_pins)/sizeof(header_pins[0]);++i)
        header_pins[i]=(struct sunstone_header_pin){.header=i+1,.bank=A733_PIN_D,.pin=i,.pwm_channel=UINT8_MAX};
    header_pins[0].pwm_channel=0;
    header_pins[3].header=33; /* PD3 */
    header_pins[1]=(struct sunstone_header_pin){.header=16,.bank=A733_PIN_L,.pin=2,.pwm_channel=UINT8_MAX};
    /* Position 0 is the board's off-header pin (the fan's PD5): a slot like any other. */
    header_pins[8]=(struct sunstone_header_pin){.header=0,.bank=A733_PIN_D,.pin=8,.pwm_channel=5,.pwm_function=7};
    assert(os_hio_pins(&pins)&&slot_count==10&&header_bytes==10*sizeof(*slots));
    {size_t fan;assert(slot_of(SS_PWM_FAN,&fan)&&fan==8&&!slot_of(9,&fan));}
    /* A pin that another class also routes (D3 here) is still a header pin: the first open leases it. */
    assert(slots[3].pin==&header_pins[3]&&slots[9].pin==&header_pins[9]&&pins.authorized[A733_PIN_D]==0x3fdu);
    assert(pins.authorized[A733_PIN_L]==BIT(2)&&pins.irq_banks==BIT(A733_PIN_D));
    assert(os_hio_start()&&owner.task==&owner_tcb&&owner.bound_us>=4u*OS_OWNER_LEASE_US);

    /* A full-duty period whose tick count is a multiple of 65536: the active time must fit its 16-bit field, where 65536
     * would read as 0, always off. */
    static const uint32_t full[]={2730667,5461333,699000000};
    for(unsigned i=0;i<3;++i){
        uint32_t k,period,active;
        assert(plan(full[i],full[i],&k,&period,&active)&&k<=256&&active==period&&active<=0xffffu);
        /* Within half a prescaled tick, and half a tick of the 24 MHz clock, of the request. */
        const int64_t error=(int64_t)((uint64_t)period*k*1000u/24u)-(int64_t)full[i];
        assert(error<=(int64_t)(k+1u)*21&&error>=-(int64_t)(k+1u)*21);
    }
    struct ss_gpio_config cfg={.mode=SS_GPIO_EDGE,.edge=SS_GPIO_BOTH,.events=65537};
    /* An open that fails does not make the service ready. */
    available_bytes=0;
    assert(ss_gpio_open(10,&cfg)==-1&&owner_starts&&!readied);
    available_bytes=(uint64_t)cfg.events*sizeof(struct ss_gpio_event);
    assert(ss_gpio_open(10,&cfg)==1&&edge_bytes==available_bytes&&readied);
    assert(ss_gpio_close(10)==1);
    /* The events are a ring the application takes from. Four places: the first four edges are recorded and the next two
     * are lost, because the application has taken none. */
    cfg.events=4;available_bytes=4*sizeof(struct ss_gpio_event);
    assert(ss_gpio_claim(10,&cfg)==1&&edge_bytes==available_bytes);
    struct ss_gpio_event event;
    uint32_t lost;
    for(unsigned i=0;i<6;++i){
        pending=BIT(9);
        ss_pin_wait(ss_pin_events(),5000);
        assert(publications==i+1);
    }
    assert(ss_gpio_claim(10,&cfg)==-1&&ss_gpio_open(10,&cfg)==1);
    assert(ss_gpio_open(10,&(struct ss_gpio_config){.mode=SS_GPIO_EDGE,.edge=SS_GPIO_BOTH})==-1);
    assert(ss_gpio_lost(10,&lost)==1&&lost==2);
    struct ss_gpio_tally tally;
    assert(ss_gpio_count(10,&tally)==1&&tally.edges==6&&tally.lost==2&&tally.last_ticks==ticks-tick_step);
    assert(ss_gpio_event(10,4,&event)==0);
    /* Taking events 0 and 1 gives their places back: the next two edges are recorded, and none is lost. */
    assert(ss_gpio_event(10,0,&event)==1&&event.sequence==0&&ss_gpio_event(10,1,&event)==1&&event.sequence==1);
    assert(ss_gpio_event(10,1,&event)==-1);   /* taken */
    for(unsigned i=0;i<2;++i){pending=BIT(9);os_hio_irq();}
    assert(ss_gpio_lost(10,&lost)==1&&lost==2);
    for(unsigned i=2;i<6;++i)assert(ss_gpio_event(10,i,&event)==1&&event.sequence==i);
    assert(ss_gpio_event(10,6,&event)==0);
    /* Capture goes on for as long as the application takes: 100000 edges in bursts of three, none lost. */
    for(uint32_t i=6;i<100006;i+=3){
        for(unsigned k=0;k<3;++k){pending=BIT(9);os_hio_irq();}
        for(unsigned k=0;k<3;++k)assert(ss_gpio_event(10,i+k,&event)==1&&event.sequence==i+k);
    }
    assert(ss_gpio_lost(10,&lost)==1&&lost==2);
    /* A burst longer than the ring loses its tail; the event numbers go on from the last recorded one. */
    for(unsigned i=0;i<6;++i){pending=BIT(9);os_hio_irq();}
    assert(ss_gpio_lost(10,&lost)==1&&lost==4);
    assert(ss_gpio_event(10,100008,&event)==1&&event.sequence==100008);
    assert(ss_gpio_event(10,100010,&event)==1&&ss_gpio_event(10,100012,&event)==0);
    /* The numbers wrap at 2^32 with the sequence field. */
    atomic_store(&slots[9].event_count,UINT64_C(0xfffffffe));atomic_store(&slots[9].event_taken,UINT64_C(0xfffffffe));
    for(unsigned i=0;i<4;++i){pending=BIT(9);os_hio_irq();}
    assert(ss_gpio_event(10,0xfffffffe,&event)==1&&event.sequence==0xfffffffe);
    assert(ss_gpio_event(10,0xffffffff,&event)==1&&ss_gpio_event(10,0,&event)==1&&event.sequence==0&&ss_gpio_event(10,1,&event)==1);
    assert(ss_gpio_event(10,2,&event)==0&&ss_gpio_event(10,0xfffffffe,&event)==-1);

    struct ss_gpio_edge edges[2];
    uint32_t taken;
    ticks=0;gpio_rise=21*1000*TICKS_PER_US;
    assert(ss_gpio_watch(10,edges,2,30000,&taken)==1&&taken==2&&edges[1].level==1&&last_extra==30000);
    assert(edges[1].ticks>=gpio_rise);
    /* The caller's own duration bounds the watch: 20 ms ends before the rise at 21 ms. */
    ticks=0;
    assert(ss_gpio_watch(10,edges,2,20000,&taken)==1&&taken==1);
    assert(ss_gpio_close(10)==1);
    /* A count-only pin starts fresh, needs no ring and still wakes waiters. */
    cfg.events=0;available_bytes=0;edge_bytes=UINT64_MAX;
    assert(ss_gpio_open(10,&cfg)==1&&edge_bytes==UINT64_MAX);
    assert(ss_gpio_count(10,&tally)==1&&!tally.edges&&!tally.lost&&!tally.last_ticks);
    pending=BIT(9);ss_pin_wait(ss_pin_events(),5000);
    const uint64_t last=ticks;
    pending=BIT(9);os_hio_irq();
    assert(ss_gpio_count(10,&tally)==1&&tally.edges==2&&!tally.lost&&tally.last_ticks==last);
    assert(ss_gpio_event(10,0,&event)==-1&&ss_gpio_lost(10,&lost)==-1);
    timed_indicator(tally.last_ticks);
    assert(ss_gpio_close(10)==1&&ss_gpio_count(10,&tally)==-1);
    bank_routes();
    /* A failed interrupt setup releases the pin. On reopen, a shared
     * interrupt can expose stale status while acknowledgement is busy. */
    rearm=-1;
    assert(ss_gpio_open(3,&cfg)==-1&&!leases&&!armed&&!atomic_load(&edge_mask));
    rearm=1;
    assert(ss_gpio_open(3,&cfg)==1&&armed);
    const unsigned before=publications;
    pending=BIT(9);
    interrupt_before_ack=edge_on_enable=1;
    cfg.events=1;available_bytes=sizeof event;
    assert(ss_gpio_open(10,&cfg)==1&&!interrupt_before_ack);
    edge_on_enable=0;
    assert(publications==before+1&&ss_gpio_event(10,0,&event)==1&&event.ticks==ticks-tick_step);
    assert(ss_gpio_count(10,&tally)==1&&tally.edges==1&&!tally.lost);
    assert(ss_gpio_close(3)==1&&armed&&ss_gpio_close(10)==1&&!armed);
    /* The pin manager is busy with another task at each step: the open, the write of the interrupt enable and the close
     * wait for it. A refused step left the pin held for good, or ended the stop. */
    available_bytes=UINT64_C(1)<<20;cfg.events=16;
    busy_pins=1;assert(ss_gpio_open(10,&cfg)==1&&!busy_pins&&leases==1);
    for(unsigned k=1;k<4;++k){
        atomic_store(&slots[9].phase,GPIO_OPEN);busy_pins=k;
        assert(ss_gpio_close(10)==1&&!busy_pins&&!leases&&!atomic_load(&edge_mask));
        assert(ss_gpio_open(10,&cfg)==1&&leases==1);
    }
    /* The stop closes what is open, and once more finds nothing to close. */
    busy_pins=2;assert(close_all()==1&&!leases&&close_all()==1);
    available_bytes=0;
    cfg.events=UINT32_MAX;
    assert(ss_gpio_open(10,&cfg)==-1&&edge_bytes==(uint64_t)cfg.events*sizeof(event));

    const struct ss_pwm_config wave={85000000,42500000,SS_PWM_CAPTURE};
    assert(ss_pwm_open(1,&wave)==1&&slots[0].prescale==32&&per==1&&pcgr==1);
    const struct ss_gpio_config input={.mode=SS_GPIO_INPUT};
    assert(ss_gpio_open(1,&input)==-1&&ss_gpio_close(1)==-1);
    struct ss_pwm_info info;
    assert(ss_pwm_info(1,&info)==1&&info.period_ns==wave.period_ns&&info.per==1&&leases==1);
    pwm_reads=pwm_writes=0;
    assert(ss_pwm_set(1,10,20)==-1&&!pwm_reads&&!pwm_writes);
    assert(ss_pwm_set(1,wave.period_ns,wave.duty_ns)==1&&pwm_reads==4&&pwm_writes==2);
    assert(ss_pwm_open(1,&wave)==1);
    assert(ss_pwm_open(1,&(struct ss_pwm_config){wave.period_ns,wave.duty_ns+1,wave.flags})==-1);
    assert(ss_pwm_open(1,&(struct ss_pwm_config){wave.period_ns,wave.duty_ns,0})==-1);
    ticks=0;fall_at=500000;rise_at=600000;
    struct ss_pwm_capture result;
    assert(ss_pwm_capture(1,&result,700000)==1&&result.status==0&&result.low_lock==3125&&!result.cier);
    /* A capture waits for a falling and then a rising edge, each for the ticks it gave. */
    assert(last_extra==2u*700000u/24u);
    /* A busy period register must not restart the output at a new divider. */
    pcr|=BIT(11);
    assert(ss_pwm_set(1,1000000,500000)==-1&&!per&&ppr==info.ppr&&leases==1&&pwm_clock.id);
    assert(ss_pwm_info(1,&info)==-1&&ss_pwm_capture(1,&result,700000)==-1);
    assert(ss_pwm_open(1,&wave)==-1&&ss_gpio_close(1)==-1&&ss_pwm_close(1)==1);
    assert(!leases&&!pwm_clock.id&&!bgr&&ss_pwm_open(1,&wave)==1);
    pwm_reads=pwm_writes=0;
    assert(ss_pwm_set(1,1000000,500000)==1&&per==1&&pwm_reads==6&&pwm_writes==4);
    ticks=0;
    assert(ss_pwm_capture(1,&result,700000)==1&&result.status==2&&!result.cier&&ticks<rise_at);
    /* A capture whose own bound ends before the fall. */
    ticks=0;
    assert(ss_pwm_capture(1,&result,20000)==1&&result.status==1&&!result.cier&&ticks<fall_at);
    pcr|=BIT(11);
    assert(ss_pwm_set(1,1000000,200000)==-1&&!per&&close_all()==1&&!pwm_clock.id);
    /* Run the real owner without any further calls until its timer disarms. */
    ticks=100*TICKS_PER_US;
    struct ss_gpio_config output={.mode=SS_GPIO_OUTPUT,.level=1};
    assert(ss_gpio_open(6,&output)==1);
    assert(ss_gpio_write_until(6,1,100)==-1&&!levels_out);
    assert(ss_gpio_write_until(6,0,300)==1&&ss_gpio_write_until(6,0,500)==1);
    assert(ss_gpio_open(6,&(struct ss_gpio_config){.mode=SS_GPIO_OUTPUT})==-1);
    assert(ss_gpio_open(6,&output)==1&&!levels_out);
    busy_pins=1;
    assert(ss_gpio_write_until(6,1,120)==-1&&!levels_out);
    assert(ss_gpio_watch(6,edges,2,1000,&taken)==-1);
    if(!setjmp(sleeping))os_hio_task(NULL);
    assert(sunstone_deadline_now_us()==500&&levels_out==BIT(5));
    assert(ss_gpio_write_until(6,0,900)==1&&ss_gpio_write(6,0)==1);
    assert(expire_outputs()==OS_NO_DEADLINE_US&&!levels_out);
    assert(ss_gpio_write_until(6,0,900)==1&&ss_gpio_close(6)==1);
    assert(levels_out==BIT(5)&&expire_outputs()==OS_NO_DEADLINE_US);
    /* A pin that cannot be given back is this device's fault: reported once, and the service then offers no pin. */
    assert(!faults&&ss_gpio_open(5,&input)==1);
    assert(ss_pwm_close(5)==-1&&leases==1);
    release_error=1;
    assert(ss_gpio_close(5)==-1&&faults==1&&fault_step==slots[4].fault);
    release_error=0;
    assert(ss_gpio_open(6,&input)==-1);
    /* Independent startup faults. Leave an inherited gate alone. Retain
     * the clock on release failure or if our own gate cannot be closed. */
    faults=0;bgr=BGR_GATE;clock_stuck=1;
    assert(ss_pwm_open(SS_PWM_FAN,&wave)==-1&&faults&&pwm_clock.id&&bgr==BGR_GATE);
    assert(run(OP_OPEN_PWM,&(struct call){.slot=0,.in=&wave})==-1&&pwm_clock.id);
    faults=0;pwm_clock.id=0;bgr=clock_stuck=0;
    per=1;gate_stuck=1;
    assert(ss_pwm_open(1,&wave)==-1&&faults&&pwm_clock.id&&bgr==BGR_ON);
    assert(atomic_load(&slots[0].phase)==FAULT&&close_all()==-1&&pwm_clock.id);
    /* A stuck channel enable leaves both leases held, with its local clock gated. */
    faults=0;pwm_clock.id=0;bgr=per=gate_stuck=0;
    atomic_store(&slots[0].phase,CLOSED);
    const unsigned held=leases;
    assert(ss_pwm_open(1,&wave)==1&&per&&pcgr);
    pcr|=BIT(11);enable_stuck=1;
    assert(ss_pwm_set(1,1000000,500000)==-1&&faults&&per&&!pcgr);
    assert(ss_pwm_close(1)==-1&&pwm_clock.id&&leases==held+1);
    assert(munmap(slots,header_bytes)==0);
    puts("Header I/O: ten declared pins, 65,537 GPIO events, edge and overflow wake-ups, motion indicator expiry, long watch and PWM capture, duration and timer limits, full-duty PWM periods passed");
    return 0;
}
