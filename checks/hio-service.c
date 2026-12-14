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

#define SUNSTONE_OS_H
#define SUNSTONE_OS_APPLICATION_H
#define SUNSTONE_OS_SPACE_H
#define SUNSTONE_BOARD_APPLICATION_PRIVATE_H
#define SUNSTONE_A733_PLATFORM_LOCKS_H
#define SUNSTONE_A733_MMIO_H

#define pdFALSE 0
#define portYIELD_FROM_ISR(x) ((void)(x))
#define A733_PLATFORM_REGISTER_LOCK 0
static struct { struct { struct a733_counter_clock counter; struct a733_clock_leases clocks;
    struct a733_pins pins; unsigned locks; } shared; } providers;

void os_hio_task(void *);
void board_fail_at(uint32_t site,uint32_t value,const void *caller)
{(void)site;(void)value;(void)caller;abort();}
static uint32_t a733_mmio_read32_dsb_sy_both(uintptr_t);
static void a733_mmio_write32_dsb_sy_both(uintptr_t, uint32_t);
static int a733_platform_lock_enter(unsigned *p,int k,uint64_t t)
{(void)p;(void)k;(void)t;return 1;}
static void a733_platform_lock_leave(unsigned *p,int k){(void)p;(void)k;}
TaskHandle_t xTaskGetCurrentTaskHandle(void){return (void *)1;}
static void xTaskNotifyGive(TaskHandle_t t){(void)t;}
static void vTaskSuspend(TaskHandle_t t){(void)t;abort();}
enum os_service { OS_SERVICE_HIO };
static int hio_started;
static int os_service_started(enum os_service s){(void)s;return hio_started;}
static int os_service_open(enum os_service s){(void)s;hio_started=1;return 0;}
static void os_service_ready(enum os_service s){(void)s;}
static void os_application_wake_task(TaskHandle_t t){(void)t;}
static int application_space, wake_space;
static void os_application_wake_task_from_isr(TaskHandle_t t,long *w)
{(void)t;assert(application_space==wake_space);*w=0;}
static int os_application_wait_unless(uint64_t t,int (*p)(void)){(void)t;(void)p;return 1;}
struct os_space_irq_state { uint64_t ttbr, daif; };
static struct os_space_irq_state os_space_enter_kernel(void);
static void os_space_leave_kernel(struct os_space_irq_state);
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
int os_quiesce_register(struct os_quiesce *q){assert(q==&hio_quiesce);return 1;}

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
    assert(!align&&attributes==OS_MEMORY_EL0_READ);
    header_bytes=bytes;
    void *table=mmap(NULL,bytes,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    assert(table!=MAP_FAILED);
    return table;
}
static void map_header(int app)
{
    assert(mprotect(slots,header_bytes,app?PROT_READ:PROT_READ|PROT_WRITE)==0);
    application_space=app;
}
static struct os_space_irq_state os_space_enter_kernel(void)
{
    if(!application_space)return (struct os_space_irq_state){0};
    map_header(0);
    return (struct os_space_irq_state){.ttbr=1};
}
static void os_space_leave_kernel(struct os_space_irq_state saved)
{
    if(saved.ttbr)map_header(1);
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
int os_quiesce_fault(struct os_quiesce *q,uint32_t site,uint32_t value,const void *caller)
{(void)q;(void)site;(void)value;(void)caller;abort();}
int gicv3_spi_mask(const struct gicv3_spi *g){assert(g->intid==PIO_INTID);return 1;}
int gicv3_spi_rearm(const struct gicv3_spi *g){assert(g->intid==PIO_INTID);return 1;}
enum a733_clock_result a733_clock_acquire(struct a733_clock_leases *l,uint64_t owner,a733_clock_mask_t sh,
    a733_clock_mask_t ex,uint64_t t,struct a733_clock_token *token)
{(void)l;(void)owner;(void)sh;(void)ex;(void)t;(void)token;abort();}
enum a733_clock_result a733_clock_release(struct a733_clock_leases *l,const struct a733_clock_token *token,uint64_t t)
{(void)l;(void)token;(void)t;abort();}
enum a733_pins_result a733_pins_acquire_banked(struct a733_pins *pins,uint64_t owner,
    const struct a733_pin_request_banked *r,size_t n,struct a733_pin_lease_banked *lease,uint64_t t)
{(void)pins;(void)owner;(void)r;(void)n;(void)lease;(void)t;return A733_PINS_OK;}
enum a733_pins_result a733_pins_release_banked(struct a733_pins *pins,
    struct a733_pin_lease_banked *lease,unsigned off,uint64_t t)
{(void)pins;(void)lease;(void)off;(void)t;return A733_PINS_OK;}
enum a733_pins_result a733_pins_irq_enable(struct a733_pins *pins,const struct a733_pin_lease_banked *lease,
    unsigned bank,uint32_t mask,unsigned enable,uint64_t t)
{(void)pins;(void)lease;(void)bank;(void)mask;(void)enable;(void)t;return A733_PINS_OK;}
enum a733_pins_result a733_pins_irq_ack(struct a733_pins *pins,const struct a733_pin_lease_banked *lease,
    unsigned bank,uint32_t mask,uint64_t t)
{(void)pins;(void)lease;(void)bank;(void)mask;(void)t;return A733_PINS_OK;}
enum a733_pins_result a733_pins_write_outputs(struct a733_pins *pins,const struct a733_pin_lease_banked *lease,
    unsigned bank,uint32_t mask,uint32_t levels,uint64_t t)
{(void)pins;(void)lease;(void)bank;(void)mask;(void)levels;(void)t;abort();}
enum a733_pins_result a733_pins_set_pull_banked(struct a733_pins *pins,const struct a733_pin_lease_banked *lease,
    unsigned bank,unsigned pin,unsigned pull,uint64_t t)
{(void)pins;(void)lease;(void)bank;(void)pin;(void)pull;(void)t;abort();}

static uint32_t a733_mmio_read32_dsb_sy_both(uintptr_t a)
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
static void a733_mmio_write32_dsb_sy_both(uintptr_t a,uint32_t v)
{
    if(a==CER)cer=v;
    else if(a==CIER)cier=v;
    else if(a==bank_base(A733_PIN_D)+0x54)pending&=~v;
}
static void complete(void)
{
    assert(atomic_load(&command_state)==CMD_SUBMITTED);
    command.result=run_command();
    atomic_store(&command_state,CMD_DONE);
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
    assert(os_hio_start()&&owner==&owner_tcb);

    struct ss_gpio_config cfg={.mode=SS_GPIO_EDGE,.edge=SS_GPIO_BOTH,.events=65537};
    available_bytes=(uint64_t)cfg.events*sizeof(struct ss_gpio_event);
    assert(ss_gpio_open(10,&cfg)==0);
    complete();
    assert(ss_gpio_open(10,&cfg)==1&&edge_bytes==available_bytes);
    atomic_store(&slots[9].event_count,cfg.events-1);
    wake_space=1;
    map_header(1);
    pending=BIT(9);
    os_hio_irq();
    assert(application_space);
    struct ss_gpio_event event;
    assert(ss_gpio_event(10,cfg.events-1,&event)==1&&event.sequence==cfg.events-1);
    pending=BIT(9);
    os_hio_irq();
    assert(application_space);
    uint32_t lost;
    assert(ss_gpio_lost(10,&lost)==1&&lost==1);
    wake_space=0;
    map_header(0);
    pending=BIT(9);
    os_hio_irq();
    assert(ss_gpio_lost(10,&lost)==1&&lost==2);

    struct ss_gpio_edge edges[2];
    uint32_t taken;
    ticks=0;gpio_rise=21*1000*TICKS_PER_US;
    assert(ss_gpio_watch(10,edges,2,30000,&taken)==0);
    complete();
    assert(ss_gpio_watch(10,edges,2,30000,&taken)==1&&taken==2&&edges[1].level==1);
    assert(edges[1].ticks>=gpio_rise);
    /* The caller's own duration bounds the watch: 20 ms ends before the rise at 21 ms. */
    ticks=0;
    assert(ss_gpio_watch(10,edges,2,20000,&taken)==0);
    complete();
    assert(ss_gpio_watch(10,edges,2,20000,&taken)==1&&taken==1);
    assert(ss_gpio_close(10)==0);
    complete();
    assert(ss_gpio_close(10)==1);
    cfg.events=UINT32_MAX;
    assert(ss_gpio_open(10,&cfg)==0);
    complete();
    assert(ss_gpio_open(10,&cfg)==-1&&edge_bytes==(uint64_t)cfg.events*sizeof(event));

    atomic_store(&slots[0].phase,PWM_OPEN);
    slots[0].flags=SS_PWM_CAPTURE;
    slots[0].prescale=32;
    ticks=0;fall_at=500000;rise_at=600000;
    struct ss_pwm_capture result;
    assert(ss_pwm_capture(1,&result,700000)==0);
    complete();
    assert(ss_pwm_capture(1,&result,700000)==1&&result.status==0&&result.low_lock==3125&&!result.cier);
    slots[0].prescale=1;
    ticks=0;
    assert(ss_pwm_capture(1,&result,700000)==0);
    complete();
    assert(ss_pwm_capture(1,&result,700000)==1&&result.status==2&&!result.cier&&ticks<rise_at);
    /* A capture whose own bound ends before the fall. */
    ticks=0;
    assert(ss_pwm_capture(1,&result,20000)==0);
    complete();
    assert(ss_pwm_capture(1,&result,20000)==1&&result.status==1&&!result.cier&&ticks<fall_at);
    assert(munmap(slots,header_bytes)==0);
    puts("Header I/O: ten declared pins, 65,537 GPIO events, read-only application view, long watch and PWM capture, duration and timer limits passed");
    return 0;
}
