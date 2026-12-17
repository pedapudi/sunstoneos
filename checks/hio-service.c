/* Exercise the real header service with modeled time, registers and admission. */
#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include "a733_clock_leases.h"
#include "a733_counter_clock.h"
#include "a733_pins.h"
#include "sunstone_app.h"
#include "../apps/os/os-task.h"
#include "../apps/os/device-owner.h"

#define SUNSTONE_OS_H
#define SUNSTONE_OS_APPLICATION_H
#define SUNSTONE_OS_SPACE_H
#define SUNSTONE_BOARD_APPLICATION_PRIVATE_H

#define pdFALSE 0
#define portYIELD_FROM_ISR(x) ((void)(x))
static struct { struct { struct a733_counter_clock counter; struct a733_clock_leases clocks;
    struct a733_pins pins; } shared; } providers;

void os_hio_task(void *);
void board_fail_at(uint32_t site,uint32_t value,const void *caller)
{(void)site;(void)value;(void)caller;abort();}
TaskHandle_t xTaskGetCurrentTaskHandle(void){return (void *)1;}
static int hio_started;
static int os_service_open(enum os_service s){(void)s;hio_started=1;return 0;}
static int readied;
static void os_service_ready(enum os_service s){(void)s;readied=1;}
static void os_application_wake_task_from_isr(TaskHandle_t t,long *w)
{(void)t;*w=0;}
static int os_application_wait_ready(uint64_t t,int (*p)(void *),void *c){(void)t;(void)p;(void)c;return 1;}
#include "../apps/os/hio.c"

static _Alignas(4096) StackType_t owner_stack[2048];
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
/* The owner's calls run in line; the queue itself is apps/os/device-owner.c (checks/device-owner.c). */
int os_owner_call(struct os_owner *o,unsigned op,void *arg){assert(o==&owner);return dispatch(op,arg);}
/* The device owner's start, open and fault (apps/os/device-owner.c, checked by checks/device-owner.c): a service that has
 * reported a fault refuses every open, and is ready only after an open that succeeded. */
static unsigned faults,fault_step;
int os_owner_start(struct os_owner *o){(void)o;return !faults&&os_service_open(OS_SERVICE_HIO)>=0;}
/* The time the call adds to the owner's bound, which the caller certifies its wait to (device-owner.h). */
static uint64_t last_extra;
int os_owner_call_for(struct os_owner *o,unsigned op,void *arg,uint64_t extra){last_extra=extra;return os_owner_call(o,op,arg);}
int os_owner_open_for(struct os_owner *o,unsigned op,void *arg,uint64_t extra)
{
    if(!os_owner_start(o))return -1;
    const int r=os_owner_call_for(o,op,arg,extra);
    if(r==1)os_service_ready(OS_SERVICE_HIO);
    return r;
}
int os_owner_open(struct os_owner *o,unsigned op,void *arg){return os_owner_open_for(o,op,arg,0);}
void os_owner_fault(struct os_owner *o,unsigned step,uint32_t detail){(void)o;(void)detail;if(!faults){faults=1;fault_step=step;}}
void os_owner_begin(struct os_owner *o){(void)o;}
struct os_owner_call *os_owner_next(struct os_owner *o){(void)o;abort();}
unsigned os_owner_call_op(const struct os_owner_call *c){(void)c;abort();}
void *os_owner_call_arg(const struct os_owner_call *c){(void)c;abort();}
void os_owner_finish(struct os_owner_call *c,int result){(void)c;(void)result;abort();}
void os_owner_closed(struct os_owner *o,int result){(void)o;(void)result;abort();}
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
int gicv3_spi_mask(const struct gicv3_spi *g){assert(g->intid==PIO_INTID);return 1;}
int gicv3_spi_rearm(const struct gicv3_spi *g){assert(g->intid==PIO_INTID);return 1;}
int os_owner_clock(uint64_t owner_id,a733_clock_mask_t shared,a733_clock_mask_t exclusive,struct a733_clock_token *token)
{(void)owner_id;(void)shared;(void)exclusive;(void)token;abort();}
int os_owner_clock_release(struct a733_clock_token *token){(void)token;abort();}
int os_owner_update(uintptr_t a,uint32_t mask,uint32_t value){(void)a;(void)mask;(void)value;abort();}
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
enum a733_pins_result a733_pins_irq_enable(struct a733_pins *pins,const struct a733_pin_lease_banked *lease,
    unsigned bank,uint32_t mask,unsigned enable,uint64_t t)
{(void)pins;(void)lease;(void)bank;(void)mask;(void)enable;(void)t;return manager();}
enum a733_pins_result a733_pins_irq_ack(struct a733_pins *pins,const struct a733_pin_lease_banked *lease,
    unsigned bank,uint32_t mask,uint64_t t)
{(void)pins;(void)lease;(void)bank;(void)mask;(void)t;return manager();}
enum a733_pins_result a733_pins_write_outputs(struct a733_pins *pins,const struct a733_pin_lease_banked *lease,
    unsigned bank,uint32_t mask,uint32_t levels,uint64_t t)
{(void)pins;(void)lease;(void)bank;(void)mask;(void)levels;(void)t;abort();}
enum a733_pins_result a733_pins_set_pull_banked(struct a733_pins *pins,const struct a733_pin_lease_banked *lease,
    unsigned bank,unsigned pin,unsigned pull,uint64_t t)
{(void)pins;(void)lease;(void)bank;(void)pin;(void)pull;(void)t;abort();}

uint32_t os_owner_rd(uintptr_t a)
{
    if(a==bank_base(A733_PIN_D)+0x54)return pending;
    if(a==bank_base(A733_PIN_D)+0x10)return ticks>=gpio_rise?BIT(9):0;
    if(a==CER)return cer;
    if(a==CIER)return cier;
    if(a==CISR)return ticks>=fall_at?BIT(1):0;
    if(a==CCR(0))return ticks>=rise_at?BIT(4):0;
    if(a==CRLR(0))return (uint32_t)((rise_at-fall_at)/slots[0].prescale);
    return 0;
}
void os_owner_wr(uintptr_t a,uint32_t v)
{
    if(a==CER)cer=v;
    else if(a==CIER)cier=v;
    else if(a==bank_base(A733_PIN_D)+0x54)pending&=~v;
}
int main(void)
{
    struct a733_pin_handoff pins={0};
    pins.authorized[A733_PIN_D]=BIT(3);
    for(unsigned i=0;i<sizeof(header_pins)/sizeof(header_pins[0]);++i)
        header_pins[i]=(struct sunstone_header_pin){.header=i+1,.bank=A733_PIN_D,.pin=i,.pwm_channel=UINT8_MAX};
    header_pins[0].pwm_channel=0;
    /* Position 0 is the board's off-header pin (the fan's PD5): a slot like any other. */
    header_pins[8]=(struct sunstone_header_pin){.header=0,.bank=A733_PIN_D,.pin=8,.pwm_channel=5,.pwm_function=7};
    assert(os_hio_pins(&pins)&&slot_count==10&&header_bytes==10*sizeof(*slots));
    {size_t fan;assert(slot_of(SS_PWM_FAN,&fan)&&fan==8&&!slot_of(9,&fan));}
    /* A pin that another class also routes (D3 here) is still a header pin: the first open leases it. */
    assert(slots[3].pin==&header_pins[3]&&slots[9].pin==&header_pins[9]&&(pins.authorized[A733_PIN_D]&0x3ffu)==0x3ffu);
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
    assert(ss_gpio_open(10,&cfg)==-1&&hio_started&&!readied);
    available_bytes=(uint64_t)cfg.events*sizeof(struct ss_gpio_event);
    assert(ss_gpio_open(10,&cfg)==1&&edge_bytes==available_bytes&&readied);
    assert(ss_gpio_close(10)==1);
    /* The events are a ring the application takes from. Four places: the first four edges are recorded and the next two
     * are lost, because the application has taken none. */
    cfg.events=4;available_bytes=4*sizeof(struct ss_gpio_event);
    assert(ss_gpio_open(10,&cfg)==1&&edge_bytes==available_bytes);
    struct ss_gpio_event event;
    uint32_t lost;
    for(unsigned i=0;i<6;++i){pending=BIT(9);os_hio_irq();}
    assert(ss_gpio_lost(10,&lost)==1&&lost==2);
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

    atomic_store(&slots[0].phase,PWM_OPEN);
    slots[0].flags=SS_PWM_CAPTURE;
    slots[0].prescale=32;
    ticks=0;fall_at=500000;rise_at=600000;
    struct ss_pwm_capture result;
    assert(ss_pwm_capture(1,&result,700000)==1&&result.status==0&&result.low_lock==3125&&!result.cier);
    /* A capture waits for a falling and then a rising edge, each for the ticks it gave. */
    assert(last_extra==2u*700000u/24u);
    slots[0].prescale=1;
    ticks=0;
    assert(ss_pwm_capture(1,&result,700000)==1&&result.status==2&&!result.cier&&ticks<rise_at);
    /* A capture whose own bound ends before the fall. */
    ticks=0;
    assert(ss_pwm_capture(1,&result,20000)==1&&result.status==1&&!result.cier&&ticks<fall_at);
    /* A pin that cannot be given back is this device's fault: reported once, and the service then offers no pin. */
    const struct ss_gpio_config input={.mode=SS_GPIO_INPUT};
    assert(!faults&&ss_gpio_open(5,&input)==1);
    release_error=1;
    assert(ss_gpio_close(5)==-1&&faults==1&&fault_step==slots[4].fault);
    release_error=0;
    assert(ss_gpio_open(6,&input)==-1);
    assert(munmap(slots,header_bytes)==0);
    puts("Header I/O: ten declared pins, 65,537 GPIO events, read-only application view, long watch and PWM capture, duration and timer limits, full-duty PWM periods passed");
    return 0;
}
