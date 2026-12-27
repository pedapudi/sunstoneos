/* Header GPIO and PWM service (include/sunstone_gpio.h, include/sunstone_pwm.h, docs/designs/header-gpio-pwm.md): the OS owner
 * of the 40-pin header pins that the board description offers, in every image.
 *
 * The owner task (apps/os/device-owner.h), on core 0 where the shared interrupts are routed, does every register operation: it
 * takes the pin lease and the pin's configuration, the PWM0 clock lease and channel registers, and gives them back at close. A
 * call sleeps until the owner has run it. The edge interrupt does no more than a handler must: it acknowledges the pending bits of the
 * leased pins, stamps each edge with the system counter, optionally queues it and wakes the application.
 *
 * A pin is held by this service from open until close, and never touched otherwise. The pad is restored to the state it
 * inherited at close (the pin manager's release). PWM0 is held as a whole while any channel is open (the clock lease reserves
 * the controller), and returned to the gate and reset state it had when the last channel closes. */
#ifdef SUNSTONE_SYSINFO
#include "os_obs_devices.h"
#include "ss_obs_path.h"
#endif
#include "os.h"
#include "os-task.h"
#include "sunstone_task_capacity.h"
#include "application.h"
#include "board.h"
#include "a733_pins.h"
#include "a733_clock_leases.h"
#include "a733_clock_reference.h"
#include "gicv3_spi.h"
#include "device-owner.h"
#include "owner-memory.h"
#include "os_space.h"
#include "sunstone_board.h"
#include "sunstone_deadline.h"
#include "sunstone_gpio.h"
#include "sunstone_pwm.h"
#include "sunstone_crumb.h"
#include <stdatomic.h>
#include <string.h>

#define PIO UINT32_C(0x02000000)
#define PWM0 UINT32_C(0x02527000)
#define BGR UINT32_C(0x02002784)
#define GICD UINT32_C(0x03400000)
#define BGR_GATE UINT32_C(1)
#define BGR_RESET UINT32_C(0x10000)
#define BGR_ON (BGR_GATE|BGR_RESET)
#define PIO_INTID 105u         /* GPIOD, non-secure (manual 3.4: 105) */
#define OWNER_BASE UINT64_C(0x4849450000000000)   /* "HIO" in the high bytes; the slot is added */
#define TICKS_PER_US 24u
/* PWM0 registers (manual 18.7.7) */
#define PIER (PWM0+0x00)
#define CIER (PWM0+0x10)
#define CISR (PWM0+0x14)
#define PCGR (PWM0+0x40)
#define PER (PWM0+0x80)
#define CER (PWM0+0xc0)
#define PCCR(n) (PWM0+0x20+4u*((n)/2u))
#define PCR(n) (PWM0+0x100+0x40u*(n))
#define PPR(n) (PWM0+0x104+0x40u*(n))
#define CCR(n) (PWM0+0x110+0x40u*(n))
#define CRLR(n) (PWM0+0x114+0x40u*(n))
#define CFLR(n) (PWM0+0x118+0x40u*(n))
#define BIT(n) (UINT32_C(1)<<(n))

enum phase { CLOSED, OPENING, GPIO_OPEN, PWM_OPEN, FAULT, PWM_DISABLED };
enum op { OP_OPEN_GPIO, OP_OPEN_PWM, OP_CLOSE, OP_READ, OP_WRITE, OP_PULL, OP_PWM_SET, OP_PWM_INFO, OP_PWM_CAPTURE, OP_WATCH, OP_COUNT, OP_INFO };
enum fault_step { F_NONE, F_MEMORY=1, F_PINS, F_CLOCK, F_GATE, F_CONTROLLER, F_PWM, F_GIC, F_CLOSE_PINS, F_CLOSE_CLOCK, F_CLOSE_GATE,
                  F_CLOSE_PWM, F_IRQ, F_PULL, F_OUTPUT };

struct slot {
#ifdef SUNSTONE_SYSINFO
    struct os_obs_device obs;
#endif
    const struct sunstone_header_pin *pin;
    atomic_uint phase;
    struct a733_pin_lease_banked lease;
    struct a733_pin_request_banked request;
    uint32_t result_acquire,result_write,result_irq,result_release;   /* the last pin-manager results: 255 not called */
    union { struct ss_gpio_config config; struct ss_pwm_config pwm; };
    uint64_t output_until; /* Owner only. Zero means no pending return to config.level. */
    uint32_t fault,fault_detail;
    /* The optional ring holds records [event_taken, event_count). A full ring advances only event_lost.
     * Without a ring event_count counts every serviced edge. */
    struct ss_gpio_event *events;
    uint32_t event_capacity;
    _Atomic uint64_t event_count,event_taken,event_lost,last_ticks;
    /* PWM */
    uint32_t prescale,period_ticks,active_ticks;
    void *memory;
};
struct call {
    size_t slot;
    uint32_t a,b;
    uint64_t until;
    const void *in;
    void *out;
    uint32_t *taken;        /* OP_WATCH */
};
static struct slot *slots;
static size_t slot_count;
static atomic_uint event_seq,edge_mask,pwm_users;
static atomic_uint strays,irq_entries;
static struct a733_clock_token pwm_clock;
/* The longest fixed call is an open or a close (device-owner.h bound_us): the leases of the pin and of the PWM clock and
 * their return, the register-lock updates of the PWM controller's gate and reset, and the period registers' settles
 * (100 samples every 5 us, twice). A watch or a capture adds the time its caller gives it. */
#define HIO_BOUND_US (4u*OS_OWNER_LEASE_US+6u*OS_OWNER_LOCK_US+2u*100u*5u)
static struct os_owner owner={.bound_us=HIO_BOUND_US};
static StaticTask_t owner_tcb;
SS_LINKED_TASKS(hio, owner_tcb);

static uint64_t lease_now(void)
{
    uint64_t t=0;
    return a733_counter_clock_now(&providers.shared.counter,&t)==1?t:0;
}
static uint32_t rd(uintptr_t a){return os_owner_rd(a);}
static void wr(uintptr_t a,uint32_t v){os_owner_wr(a,v);}
static void delay_us(uint64_t us){os_owner_sleep_us(us);}
/* The pin manager answers BUSY while another task is inside it: the call is made again until the limit. */
static int settled(enum a733_pins_result r,uint64_t limit)
{
    if(r!=A733_PINS_BUSY||lease_now()>=limit)return 1;
    delay_us(50);return 0;
}
#define PINS(limit, call) ({enum a733_pins_result r_;do r_=(call);while(!settled(r_,limit));r_;})
static uintptr_t bank_base(unsigned bank)
{
    return bank<A733_PIN_L?PIO+0x80u+0x80u*bank:A733_PINS_R_BASE+0x30u*(bank-A733_PIN_L);
}

/* --- the board's pins ----------------------------------------------------------------------------------------------- */
/* The pins of the board description, before the pin manager exists. Declaring a pin only lets an owner lease it: a
 * header pin that another class also routes (an I2C bus, a UART) goes to whichever opens it first, and the other's open
 * is refused by the pin manager while that lease is held. */
int os_hio_pins(struct a733_pin_handoff *pins)
{
    if(!pins)return 0;
    const struct sunstone_board_description *board=sunstone_board_orangepi_zero3w();
    if(!board->header_pin_count)return 1;
    if(board->header_pin_count>SIZE_MAX/sizeof(*slots))return 0;
    /* The SDK reads the event store pointer and counters directly from EL0. */
    slots=os_owner_memory(board->header_pin_count*sizeof(*slots),0,OS_MEMORY_CACHED);
    if(!slots)return 0;
    for(size_t i=0;i<board->header_pin_count;++i){
        const struct sunstone_header_pin *h=&board->header_pins[i];
        if(!a733_pin_descriptor(h->bank,h->pin))continue;
        pins->authorized[h->bank]|=BIT(h->pin);
        if(h->bank==A733_PIN_D)pins->irq_banks|=BIT(A733_PIN_D);
        slots[i].pin=h;
        atomic_init(&slots[i].phase,CLOSED);
        atomic_init(&slots[i].event_count,0);
        atomic_init(&slots[i].event_taken,0);
        atomic_init(&slots[i].event_lost,0);
        atomic_init(&slots[i].last_ticks,0);
        slots[i].result_acquire=slots[i].result_write=slots[i].result_irq=slots[i].result_release=255u;
    }
    slot_count=board->header_pin_count;
    return 1;
}

/* --- failure -------------------------------------------------------------------------------------------------------- */
/* A refused operation can record a fault and return to CLOSED. Interrupts
 * also report failures; the observer copies the two fault words as a pair. */
static void note(struct slot *s,unsigned step,uint32_t detail)
{
    if(!s->fault){
        s->fault=step;s->fault_detail=detail;
#ifdef SUNSTONE_SYSINFO
        os_obs_port_fault(&s->obs,step,detail);
#endif
    }
}
/* A pin, the PWM gate or its clock could not be returned to what it was: this device is unavailable (os_owner_fault). */
static void fail(struct slot *s,unsigned step,uint32_t detail)
{
    note(s,step,detail);
    atomic_store_explicit(&s->phase,FAULT,memory_order_release);
    os_owner_fault(&owner,s->fault,s->fault_detail);
}
/* --- the edge interrupt --------------------------------------------------------------------------------------------- */
void os_hio_irq(void)
{
    const uint64_t ticks=ss_counter_ticks();
    atomic_fetch_add_explicit(&irq_entries,1,memory_order_relaxed);
    const uintptr_t base=bank_base(A733_PIN_D);
    const uint32_t status=rd(base+0x54),mine=status&atomic_load_explicit(&edge_mask,memory_order_acquire);
    if(status&~mine){atomic_fetch_add_explicit(&strays,1,memory_order_relaxed);wr(base+0x54,status&~mine);}
    if(!mine)return;
    wr(base+0x54,mine);                      /* write one to clear */
    const uint32_t level=rd(base+0x10);
    BaseType_t woken=pdFALSE;
    uint32_t remaining=mine;
    for(size_t i=0;remaining&&i<slot_count;++i){
        struct slot *s=&slots[i];
        if(!s->pin||s->pin->bank!=A733_PIN_D||!(remaining&BIT(s->pin->pin)))continue;
        remaining&=~BIT(s->pin->pin);
        atomic_store_explicit(&s->last_ticks,ticks,memory_order_relaxed);
        const uint64_t n=atomic_load_explicit(&s->event_count,memory_order_relaxed);
        if(s->events){
            if(n-atomic_load_explicit(&s->event_taken,memory_order_acquire)>=s->event_capacity){
                atomic_fetch_add_explicit(&s->event_lost,1,memory_order_relaxed);
                continue;
            }
            s->events[n%s->event_capacity]=(struct ss_gpio_event){ticks,(level>>s->pin->pin)&1u,(uint32_t)n};
        }
        atomic_store_explicit(&s->event_count,n+1,memory_order_release);
    }
    atomic_fetch_add_explicit(&event_seq,1,memory_order_release);
    _Static_assert(sizeof(woken)==sizeof(long),"BaseType_t is long");
    os_application_changed_from_isr(WAIT_GPIO,(long *)&woken);
    portYIELD_FROM_ISR(woken);
}

/* --- owner: pins ---------------------------------------------------------------------------------------------------- */
static int acquire_pin(struct slot *s,size_t index,unsigned function,unsigned pull,unsigned drive,unsigned level,unsigned irq_mode)
{
    const struct sunstone_header_pin *h=s->pin;
    s->request=(struct a733_pin_request_banked){.bank=h->bank,.pin=h->pin,
        .desired={.function=(uint8_t)function,.pull=(uint8_t)pull,.drive=(uint8_t)drive},.output_value=(uint8_t)level,.irq_mode=(uint8_t)irq_mode};
    const uint64_t limit=lease_now()+50000;
    const enum a733_pins_result r=PINS(limit,a733_pins_acquire_banked(&providers.shared.pins,OWNER_BASE+index+1,&s->request,1,&s->lease,limit));
    s->result_acquire=(uint32_t)r;
    if(r!=A733_PINS_OK){
        /* RECOVERY means a write may have happened: the pin manager retains the lease, and so does this slot. */
        if(r==A733_PINS_RECOVERY)fail(s,F_PINS,(uint32_t)r);else note(s,F_PINS,(uint32_t)r);
        return 0;
    }
    return 1;
}
static int release_pin(struct slot *s)
{
    const uint64_t limit=lease_now()+50000;
    const enum a733_pins_result r=PINS(limit,a733_pins_release_banked(&providers.shared.pins,&s->lease,1,limit));
    s->result_release=(uint32_t)r;
    if(r!=A733_PINS_OK){fail(s,F_CLOSE_PINS,(uint32_t)r);return 0;}
    return 1;
}
static int gic_line(int on)
{
    struct gicv3_spi g={GICD,PIO_INTID};
    if(on){
        int r=0;
        for(unsigned t=0;t<100&&!r;++t){r=gicv3_spi_rearm(&g);if(r<0)break;if(!r)delay_us(10);}
        return r;
    }
    return gicv3_spi_mask(&g);
}
static void close_gpio(struct slot *);
static void open_gpio(struct slot *s,size_t index,const struct ss_gpio_config *c)
{
    atomic_store_explicit(&s->phase,OPENING,memory_order_release);
    s->config=*c;s->events=NULL;s->event_capacity=0;s->result_write=s->result_irq=s->result_release=255u;
    atomic_store_explicit(&s->event_count,0,memory_order_relaxed);atomic_store_explicit(&s->event_taken,0,memory_order_relaxed);
    atomic_store_explicit(&s->event_lost,0,memory_order_relaxed);
    atomic_store_explicit(&s->last_ticks,0,memory_order_relaxed);
    if(c->mode==SS_GPIO_EDGE&&c->events){
        if(os_memory_held_acquire((uint64_t)c->events*sizeof(struct ss_gpio_event),SS_MEMORY_READ|SS_MEMORY_WRITE,&s->memory)!=SS_MEMORY_OK)
            {note(s,F_MEMORY,0);atomic_store_explicit(&s->phase,CLOSED,memory_order_release);return;}
        s->events=s->memory;s->event_capacity=c->events;
    }
    const unsigned function=c->mode==SS_GPIO_INPUT?0:c->mode==SS_GPIO_OUTPUT?1:14;
    if(!acquire_pin(s,index,function,c->pull,c->drive,c->level&1u,c->edge)){
        if(s->memory){(void)os_memory_held_release(s->memory);s->memory=NULL;}
        if(atomic_load_explicit(&s->phase,memory_order_acquire)!=FAULT)atomic_store_explicit(&s->phase,CLOSED,memory_order_release);
        return;
    }
    if(c->mode==SS_GPIO_EDGE){
        const uint32_t mask=BIT(s->pin->pin);
        const uint64_t limit=lease_now()+OS_OWNER_LEASE_US;
        s->result_irq=PINS(limit,a733_pins_irq_ack(&providers.shared.pins,&s->lease,s->pin->bank,mask,limit));
        if(s->result_irq==A733_PINS_OK){
            /* Publish the ring after clearing stale status. The first edge can
             * interrupt irq_enable before the caller sees GPIO_OPEN. */
            if(!atomic_fetch_or_explicit(&edge_mask,mask,memory_order_release)){
                const int r=gic_line(1);
                if(r!=1){note(s,F_GIC,(uint32_t)r);close_gpio(s);return;}
            }
            s->result_irq=PINS(limit,a733_pins_irq_enable(&providers.shared.pins,&s->lease,s->pin->bank,mask,1,limit));
        }
        if(s->result_irq!=A733_PINS_OK){note(s,F_IRQ,s->result_irq);close_gpio(s);return;}
    }
    atomic_store_explicit(&s->phase,GPIO_OPEN,memory_order_release);
}
static void close_edge(struct slot *s)
{
    const uint32_t mask=BIT(s->pin->pin);
    const uint32_t previous=atomic_fetch_and_explicit(&edge_mask,~mask,memory_order_release);
    if(!(previous&mask))return;
    const uint64_t limit=lease_now()+OS_OWNER_LEASE_US;
    (void)PINS(limit,a733_pins_irq_enable(&providers.shared.pins,&s->lease,s->pin->bank,mask,0,limit));
    if(previous==mask)(void)gic_line(0);
}
static int write_output(struct slot *s,unsigned level,uint64_t until)
{
    const uint32_t mask=BIT(s->pin->pin);
    const uint64_t limit=lease_now()+OS_OWNER_LEASE_US;
    /* A timed command can expire while waiting for the register lock or
     * verifying the pin. Keep the lease budget for readback after the write. */
    const uint64_t start_before=until&&until<limit?until:limit;
    s->result_write=PINS(start_before,a733_pins_write_outputs_before(&providers.shared.pins,
                         &s->lease,s->pin->bank,mask,level?mask:0,start_before,limit));
    if(s->result_write==A733_PINS_RECOVERY){
        /* The pin manager retains an uncertain latch and refuses further writes. */
        s->output_until=0;
        fail(s,F_OUTPUT,s->result_write);
    }
    if(s->result_write!=A733_PINS_OK)return -1;
    s->output_until=until;
    return 1;
}
static int restore_output(struct slot *s)
{
    if(!s->output_until||write_output(s,s->config.level,0)==1)return 1;
    if(s->output_until){
        s->output_until=0;
        fail(s,F_OUTPUT,s->result_write);
    }
    return 0;
}
static uint64_t expire_outputs(void)
{
    uint64_t next=OS_NO_DEADLINE_US;
    for(size_t i=0;i<slot_count;++i){
        struct slot *s=&slots[i];
        if(!s->output_until)continue;
        if(sunstone_deadline_now_us()>=s->output_until)(void)restore_output(s);
        else if(s->output_until<next)next=s->output_until;
    }
    return next;
}
static void close_gpio(struct slot *s)
{
    if(!restore_output(s))return;
    if(s->config.mode==SS_GPIO_EDGE)close_edge(s);
    if(!release_pin(s))return;
    /* The application reads the events without a call: the pin is closed to it before its store goes. */
    atomic_store_explicit(&s->phase,CLOSED,memory_order_release);
    s->events=NULL;
    if(s->memory){(void)os_memory_held_release(s->memory);s->memory=NULL;}
}

/* --- owner: PWM ----------------------------------------------------------------------------------------------------- */
/* Round to the 24 MHz tick: a prescale K+1 of 1 to 256 and a period of 1 to 65535 ticks of it, so
 * that an active time of the full period fits the 16-bit active field; the active time rounds to the
 * same tick. 0 if the request cannot be made. */
#define PERIOD_TICKS 65535u
static int plan(uint32_t period_ns,uint32_t duty_ns,uint32_t *prescale,uint32_t *period,uint32_t *active)
{
    if(!period_ns||duty_ns>period_ns)return 0;
    const uint64_t total=((uint64_t)period_ns*TICKS_PER_US+500u)/1000u;
    if(!total||total>PERIOD_TICKS*256u)return 0;
    const uint32_t k=(uint32_t)((total+PERIOD_TICKS-1u)/PERIOD_TICKS);
    const uint32_t ticks=(uint32_t)((total+k/2u)/k);
    const uint32_t act=(uint32_t)((((uint64_t)duty_ns*TICKS_PER_US+500u)/1000u+k/2u)/k);
    if(!ticks||act>ticks)return 0;
    *prescale=k;*period=ticks;*active=act;
    return 1;
}
static int period_ready(unsigned n)
{
    for(unsigned t=0;t<100;++t){if(!(rd(PCR(n))&BIT(11)))return 1;delay_us(5);}
    return 0;
}
static void pwm_controller_close(struct slot *s,int gate)
{
    if(atomic_load_explicit(&pwm_users,memory_order_acquire))return;
    if(gate&&!os_owner_update(BGR,BGR_ON,0)){fail(s,F_CLOSE_GATE,0);return;}
    if(!os_owner_clock_release(&pwm_clock))fail(s,F_CLOSE_CLOCK,0);
}
static int pwm_controller_open(struct slot *s)
{
    if(atomic_load_explicit(&pwm_users,memory_order_acquire))return 1;
    /* A queued open must not replace a lease retained after failed cleanup. */
    if(pwm_clock.id||!os_owner_clock(OWNER_BASE,A733_CLOCK_FABRIC|A733_CLOCK_REF|A733_CLOCK_OSC,A733_CLOCK_PWM0,&pwm_clock)){
        note(s,F_CLOCK,0);return 0;}
    /* The controller must be unused: gate and reset closed, and every control register at its reset value. */
    const uint32_t found=rd(BGR);
    if(found&BGR_ON){note(s,F_GATE,found);pwm_controller_close(s,0);return 0;}
    if(!os_owner_update(BGR,BGR_GATE,BGR_GATE)){note(s,F_GATE,1);goto off;}
    delay_us(10);
    if(!os_owner_update(BGR,BGR_RESET,BGR_RESET)){note(s,F_GATE,2);goto off;}
    delay_us(10);
    if(rd(PER)||rd(PCGR)||rd(CER)||rd(PIER)||rd(CIER)||rd(PCCR(0))||rd(PCCR(2))||rd(PCCR(4))){
        note(s,F_CONTROLLER,rd(PER)|rd(PCGR)<<8);goto off;}
    return 1;
off:
    pwm_controller_close(s,1);
    return 0;
}
static int pwm_program(struct slot *s,int running,uint32_t prescale,uint32_t period,uint32_t active)
{
    const unsigned ch=s->pin->pwm_channel;
    const uint32_t pcr=(s->pwm.flags&SS_PWM_ACTIVE_HIGH?BIT(8):0)|(prescale-1u);
    const uint32_t ppr=((period-1u)<<16)|active;
    if(!period_ready(ch))return 0;
    wr(PCR(ch),pcr);
    if(!running)wr(PCGR,rd(PCGR)|BIT(ch));      /* the period registers are written once the channel's clock gate is open */
    if(!period_ready(ch))return 0;
    wr(PPR(ch),ppr);
    if((rd(PCR(ch))&~BIT(11))!=pcr||rd(PPR(ch))!=ppr)return 0;
    s->prescale=prescale;s->period_ticks=period;s->active_ticks=active;
    return 1;
}
static void open_pwm(struct slot *s,size_t index,const struct ss_pwm_config *c)
{
    uint32_t k,period,active;
    if(!plan(c->period_ns,c->duty_ns,&k,&period,&active))return;
    atomic_store_explicit(&s->phase,OPENING,memory_order_release);
    const unsigned ch=s->pin->pwm_channel;
    s->pwm=*c;
    if(!pwm_controller_open(s))goto done;
    if(!pwm_program(s,0,k,period,active)){note(s,F_PWM,1);goto unwind;}
    /* The pad takes the PWM function with the channel still disabled, then the channel starts. */
    if(!acquire_pin(s,index,s->pin->pwm_function,0,1,0,0))goto unwind;
    atomic_fetch_add_explicit(&pwm_users,1,memory_order_acq_rel);
    wr(PER,rd(PER)|BIT(ch));
    if(c->flags&SS_PWM_CAPTURE){
        wr(CCR(ch),BIT(4)|BIT(3)|BIT(2)|BIT(1));    /* clear both latch flags, trigger on both edges */
        wr(CISR,3u<<(2u*ch));
        wr(CER,rd(CER)|BIT(ch));
    }
    s->memory=NULL;
    atomic_store_explicit(&s->phase,PWM_OPEN,memory_order_release);
    return;
unwind:
    wr(PCGR,rd(PCGR)&~BIT(ch));
    pwm_controller_close(s,1);
done:
    if(atomic_load_explicit(&s->phase,memory_order_acquire)!=FAULT)atomic_store_explicit(&s->phase,CLOSED,memory_order_release);
}
static void close_pwm(struct slot *s)
{
    const unsigned ch=s->pin->pwm_channel;
    if(s->pwm.flags&SS_PWM_CAPTURE){wr(CER,rd(CER)&~BIT(ch));wr(CIER,rd(CIER)&~(3u<<(2u*ch)));wr(CCR(ch),BIT(4)|BIT(3));}
    if(!release_pin(s))return;                     /* the pad returns to its inherited function first */
    wr(PER,rd(PER)&~BIT(ch));
    wr(PCGR,rd(PCGR)&~BIT(ch));
    if(rd(PER)&BIT(ch)){fail(s,F_CLOSE_PWM,1);return;}
    atomic_fetch_sub_explicit(&pwm_users,1,memory_order_acq_rel);
    pwm_controller_close(s,1);
    if(atomic_load_explicit(&s->phase,memory_order_acquire)!=FAULT)atomic_store_explicit(&s->phase,CLOSED,memory_order_release);
}

/* --- owner: commands ------------------------------------------------------------------------------------------------ */
static int pad_level(const struct slot *s){return (int)((rd(bank_base(s->pin->bank)+0x10)>>s->pin->pin)&1u);}
static uint64_t sample_deadline(uint64_t start,uint64_t duration)
{
    /* The caller's own duration bounds the sampling; a stop ends it early (sample_expired). */
    return duration<UINT64_MAX-start?start+duration:UINT64_MAX;
}
static int sample_expired(uint64_t now,uint64_t limit)
{return now>=limit||os_quiesce_requested(&owner.quiesce);}
static int run(unsigned op,const struct call *c)
{
    struct slot *s=&slots[c->slot];
    const unsigned phase=atomic_load_explicit(&s->phase,memory_order_acquire);
    const unsigned open=phase==GPIO_OPEN||phase==PWM_OPEN;
    /* These two diagnostics can occupy the owner for a caller-chosen duration. */
    if(op==OP_WATCH||op==OP_PWM_CAPTURE)
        for(size_t i=0;i<slot_count;++i)if(slots[i].output_until)return -1;
    switch(op){
    case OP_OPEN_GPIO:
        if(phase==GPIO_OPEN)return !c->a&&!memcmp(&s->config,c->in,sizeof s->config)?1:-1;
        if(phase!=CLOSED)return -1;
        open_gpio(s,c->slot,c->in);
        return atomic_load_explicit(&s->phase,memory_order_acquire)==GPIO_OPEN?1:-1;
    case OP_OPEN_PWM:
        if(phase==PWM_OPEN)return memcmp(&s->pwm,c->in,sizeof s->pwm)?-1:1;
        if(phase!=CLOSED)return -1;
        open_pwm(s,c->slot,c->in);
        return atomic_load_explicit(&s->phase,memory_order_acquire)==PWM_OPEN?1:-1;
    case OP_CLOSE:
        if(phase==CLOSED)return 1;
        if(c->a==GPIO_OPEN&&phase==GPIO_OPEN)close_gpio(s);
        else if(c->a==PWM_OPEN&&(phase==PWM_OPEN||phase==PWM_DISABLED))close_pwm(s);
        else return -1;
        return atomic_load_explicit(&s->phase,memory_order_acquire)==CLOSED?1:-1;
    case OP_READ:
        if(!open)return -1;
        *(uint32_t *)c->out=(uint32_t)pad_level(s);
        return 1;
    case OP_WRITE:
        if(phase!=GPIO_OPEN||s->config.mode!=SS_GPIO_OUTPUT)return -1;
        return write_output(s,c->a,c->until);
    case OP_PULL:{
        if(phase!=GPIO_OPEN||s->config.mode==SS_GPIO_OUTPUT||c->a>2)return -1;
        const uint64_t limit=lease_now()+50000;
        if(PINS(limit,a733_pins_set_pull_banked(&providers.shared.pins,&s->lease,s->pin->bank,s->pin->pin,c->a,limit))!=A733_PINS_OK)return -1;
        s->config.pull=c->a;
        return 1;}
    case OP_PWM_SET:{
        if(phase!=PWM_OPEN)return -1;
        uint32_t k,period,active;
        if(!plan(c->a,c->b,&k,&period,&active))return -1;
        const unsigned ch=s->pin->pwm_channel;
        const int restart=k!=s->prescale;
        if(restart)wr(PER,rd(PER)&~BIT(ch));
        if(!pwm_program(s,1,k,period,active)){
            /* A partial update leaves the pin and clock leased until close. */
            if(!restart)wr(PER,rd(PER)&~BIT(ch));
            if(rd(PER)&BIT(ch)){
                /* The enable bit did not clear. Gate only this channel. */
                wr(PCGR,rd(PCGR)&~BIT(ch));
                fail(s,F_CLOSE_PWM,1);
            }else{
                note(s,F_PWM,2);
                atomic_store_explicit(&s->phase,PWM_DISABLED,memory_order_release);
            }
            return -1;
        }
        if(restart)wr(PER,rd(PER)|BIT(ch));
        s->pwm.period_ns=c->a;s->pwm.duty_ns=c->b;
        return 1;}
    case OP_PWM_INFO:{
        if(phase!=PWM_OPEN)return -1;
        const unsigned ch=s->pin->pwm_channel;
        struct ss_pwm_info *o=c->out;
        o->channel=ch;o->prescale=s->prescale;o->period_ticks=s->period_ticks;o->active_ticks=s->active_ticks;
        o->period_ns=(uint32_t)(((uint64_t)s->period_ticks*s->prescale*1000u+12u)/TICKS_PER_US);
        o->duty_ns=(uint32_t)(((uint64_t)s->active_ticks*s->prescale*1000u+12u)/TICKS_PER_US);
        o->per=rd(PER);o->pcr=rd(PCR(ch));o->ppr=rd(PPR(ch));o->pcgr=rd(PCGR);
        return 1;}
    case OP_PWM_CAPTURE:{
        /* The falling edge reloads the timer and the rising edge latches the low time
         * (A733 User Manual V1.00, sections 18.7.5.4 and 18.7.8.30).
         * The owner polls here, for the duration of the call, although PWM0 has an interrupt (GIC_SPI 35, INTID 67). The
         * latch is the 16-bit counter, so a rising edge more than 65536 prescaled counts after the falling edge latches a
         * wrapped value; the loops below bound that from the last poll that saw the falling edge still clear, which is
         * within one read of the edge. An interrupt wait would know the edge only as late as the interrupt's latency, and
         * the bound would then widen by that latency, which no board run has measured (docs/designs/header-gpio-pwm.md).
         * The call is a diagnostic of the pad's waveform, bounded by the caller's timeout. */
        if(phase!=PWM_OPEN||!(s->pwm.flags&SS_PWM_CAPTURE))return -1;
        const unsigned ch=s->pin->pwm_channel;
        struct ss_pwm_capture *o=c->out;
        *o=(struct ss_pwm_capture){0};
        const uint32_t fall_bit=BIT(2u*ch+1u),all=3u<<(2u*ch);
        uint64_t earliest_fall=ss_counter_ticks();
        uint64_t limit=sample_deadline(earliest_fall,c->a);
        if(sample_expired(earliest_fall,limit)){o->status=1u;return 1;}
        wr(CER,rd(CER)|BIT(ch));
        wr(CIER,(rd(CIER)&~all)|fall_bit);
        wr(CISR,all);wr(CCR(ch),rd(CCR(ch))|BIT(4)|BIT(3));
        for(;;){
            const uint64_t t=ss_counter_ticks();
            if(sample_expired(t,limit)){o->status=1u;goto capture_done;}
            if(rd(CISR)&fall_bit)break;
            earliest_fall=t;
        }
        wr(CISR,all);wr(CCR(ch),rd(CCR(ch))|BIT(4)|BIT(3));
        /* The preceding status observation bounds when the 16-bit counter could have
         * reloaded. Stop before its latch could contain a wrapped count. */
        const uint64_t start=ss_counter_ticks();
        const uint64_t span=(UINT16_MAX+1u)*s->prescale;
        const uint64_t elapsed=start-earliest_fall;
        const uint64_t remaining=elapsed<span?span-elapsed:0;
        limit=sample_deadline(start,remaining<c->a?remaining:c->a);
        for(;;){
            const uint32_t flags=rd(CCR(ch));
            if(sample_expired(ss_counter_ticks(),limit)){o->status=2u;goto capture_done;}
            if(flags&BIT(4))break;
        }
        o->low_lock=rd(CRLR(ch))&UINT16_MAX;
    capture_done:
        wr(CIER,rd(CIER)&~all);wr(CISR,all);wr(CCR(ch),rd(CCR(ch))|BIT(4)|BIT(3));
        o->cer=rd(CER);o->cier=rd(CIER);
        return 1;}
    case OP_WATCH:{
        if(!open)return -1;
        struct ss_gpio_edge *edges=c->out;
        const uintptr_t dat=bank_base(s->pin->bank)+0x10u;
        const unsigned pin=s->pin->pin;
        const uint64_t end=sample_deadline(ss_counter_ticks(),(uint64_t)c->b*TICKS_PER_US);
        uint32_t last=(rd(dat)>>pin)&1u;
        const uint64_t first=ss_counter_ticks();
        if(sample_expired(first,end)){*c->taken=0;return 1;}
        edges[0]=(struct ss_gpio_edge){first,last,0};
        uint32_t n=1;
        while(n<c->a){
            const uint32_t v=(rd(dat)>>pin)&1u;
            const uint64_t t=ss_counter_ticks();
            if(sample_expired(t,end))break;
            if(v!=last){edges[n++]=(struct ss_gpio_edge){t,v,0};last=v;}
        }
        *c->taken=n;
        return 1;}
    case OP_COUNT:{
        if(phase!=GPIO_OPEN||s->config.mode!=SS_GPIO_EDGE)return -1;
        /* The owner and GPIOD interrupt share core 0. Read all three values between interrupts. */
        taskENTER_CRITICAL();
        const uint64_t n=atomic_load_explicit(&s->event_count,memory_order_relaxed);
        const uint64_t lost=atomic_load_explicit(&s->event_lost,memory_order_relaxed);
        const uint64_t ticks=atomic_load_explicit(&s->last_ticks,memory_order_relaxed);
        taskEXIT_CRITICAL();
        *(struct ss_gpio_tally *)c->out=(struct ss_gpio_tally){.edges=n+lost,.last_ticks=ticks,.lost=lost};
        return 1;}
    case OP_INFO:{
        struct ss_gpio_info *o=c->out;
        const uintptr_t base=bank_base(s->pin->bank);
        const unsigned pin=s->pin->pin;
        struct a733_pin_fields fields;
        if(!a733_pin_fields_banked(s->pin->bank,pin,&fields))return -1;
        const uintptr_t irq=s->pin->bank<A733_PIN_L?base+0x40u:A733_PINS_R_BASE+0x200u+0x20u*(s->pin->bank-A733_PIN_L);
        *o=(struct ss_gpio_info){.phase=phase,.fault=s->fault,.fault_detail=s->fault_detail,
            .acquire=s->result_acquire,.write=s->result_write,.irq=s->result_irq,.release=s->result_release,
            .interrupts=atomic_load_explicit(&irq_entries,memory_order_relaxed),.strays=atomic_load_explicit(&strays,memory_order_relaxed),
            .events=(uint32_t)atomic_load_explicit(&s->event_count,memory_order_relaxed),.lost=(uint32_t)atomic_load_explicit(&s->event_lost,memory_order_relaxed),
            .mux=rd(fields.mux_address),.pull=rd(fields.pull_address),.dat=rd(base+0x10),
            .eint_cfg=rd(irq+4u*(pin/8u)),.eint_ctl=rd(irq+0x10),.eint_sta=rd(irq+0x14)};
        return 1;}
    default:return -1;
    }
}
#ifdef SUNSTONE_SYSINFO
static void observe_slot(unsigned i)
{
    if(i>=slot_count)return;
    struct slot *s=&slots[i];
    unsigned phase=atomic_load_explicit(&s->phase,memory_order_acquire);
    os_obs_port_state(&s->obs,phase==PWM_OPEN?GPIO_OPEN:phase==PWM_DISABLED?FAULT:phase);
}
int os_hio_obs_start(void)
{
    const struct sunstone_board_description *board=sunstone_board_orangepi_zero3w();
    for(unsigned i=0;i<slot_count;++i){
        char name[sizeof("header-4294967295")]="header-";
        os_obs_append_u64(name+sizeof("header-")-1,board->header_pins[i].header);
        if(!os_obs_device_register(&slots[i].obs,name,OS_OBS_HEADER,owner.task && slots[i].pin,1))return 0;
    }
    return 1;
}
#endif
static int dispatch(unsigned op,void *arg)
{
    const struct call *c=arg;
    const int r=run(op,c);
#ifdef SUNSTONE_SYSINFO
    observe_slot((unsigned)c->slot);
#endif
    return r;
}
/* Every pin closed; one that could not be is left as it is, and the stop records it. */
static int close_all(void)
{
    int all=1;
    for(size_t i=0;i<slot_count;++i){
        struct slot *s=&slots[i];
        const unsigned phase=atomic_load_explicit(&s->phase,memory_order_acquire);
        if(phase==GPIO_OPEN)close_gpio(s);else if(phase==PWM_OPEN||phase==PWM_DISABLED)close_pwm(s);
#ifdef SUNSTONE_SYSINFO
        observe_slot((unsigned)i);
#endif
        if(atomic_load_explicit(&s->phase,memory_order_acquire)!=CLOSED)all=0;
    }
    return all?1:-1;
}
void os_hio_task(void *unused)
{
    (void)unused;
    os_owner_begin(&owner);
    for(int stop;;){
        struct os_owner_call *const call=os_owner_next_until(&owner,expire_outputs(),&stop);
        if(call)os_owner_finish(call,dispatch(os_owner_call_op(call),os_owner_call_arg(call)));
        else if(stop)os_owner_closed(&owner,close_all());
    }
}
/* Every image starts the owner: it touches no pin until an open, and sleeps on its notification until then. */
int os_hio_start(void)
{
    if(!os_owner_register(&owner,OS_QUIESCE_HIO,OS_SERVICE_HIO))return 0;
    owner.priority=OS_PRIORITY_HIO;
    owner.task=os_guarded_task_create_affinity(os_hio_task,"os-hio",4096,NULL,owner.priority, &owner_tcb,1);
    return owner.task!=NULL;
}

/* --- application calls ---------------------------------------------------------------------------------------------- */
/* Its hardware is per pin: the first open of a pin starts the service. */
static int call(unsigned op,struct call c)
{
    /* The caller's own time: a watch samples for its window, a capture waits for the falling edge and then for the rising
     * one, each for the timeout it gave (in counter ticks). */
    const uint64_t extra=op==OP_WATCH?c.b:op==OP_PWM_CAPTURE?2u*(uint64_t)c.a/TICKS_PER_US:0;
    return op==OP_OPEN_GPIO||op==OP_OPEN_PWM?os_owner_open_for(&owner,op,&c,extra):os_owner_call_for(&owner,op,&c,extra);
}
static int slot_of(unsigned header,size_t *slot)
{
    for(size_t i=0;i<slot_count;++i){
        if(slots[i].pin&&slots[i].pin->header==header){*slot=i;return 1;}
    }
    return 0;
}
static int gpio_open(unsigned header,const struct ss_gpio_config *c,int claim)
{
    size_t i;
    if(!c||!slot_of(header,&i)||c->mode>SS_GPIO_EDGE||c->pull>2||c->drive>3||c->level>1||
       (c->mode==SS_GPIO_EDGE&&slots[i].pin->bank!=A733_PIN_D)||
       (c->mode==SS_GPIO_EDGE&&c->edge!=SS_GPIO_RISING&&c->edge!=SS_GPIO_FALLING&&c->edge!=SS_GPIO_BOTH))return -1;
    return call(OP_OPEN_GPIO,(struct call){.slot=i,.in=c,.a=claim});
}
int ss_gpio_open(unsigned header,const struct ss_gpio_config *c){return gpio_open(header,c,0);}
int ss_gpio_claim(unsigned header,const struct ss_gpio_config *c){return gpio_open(header,c,1);}
int ss_gpio_read(unsigned header,unsigned *level)
{
    size_t i;
    uint32_t value=0;
    if(!level||!slot_of(header,&i))return -1;
    const int r=call(OP_READ,(struct call){.slot=i,.out=&value});
    if(r==1)*level=value;
    return r;
}
int ss_gpio_write(unsigned header,unsigned level)
{
    size_t i;
    if(!slot_of(header,&i)||level>1)return -1;
    return call(OP_WRITE,(struct call){.slot=i,.a=level});
}
int ss_gpio_write_until(unsigned header,unsigned level,uint64_t until_us)
{
    size_t i;
    if(!header||!slot_of(header,&i)||level>1||!until_us||until_us>=OS_NO_DEADLINE_US)return -1;
    return call(OP_WRITE,(struct call){.slot=i,.a=level,.until=until_us});
}
int ss_gpio_pull(unsigned header,unsigned pull)
{
    size_t i;
    if(!slot_of(header,&i)||pull>2)return -1;
    return call(OP_PULL,(struct call){.slot=i,.a=pull});
}
int ss_gpio_event(unsigned header,uint32_t index,struct ss_gpio_event *event)
{
    size_t i;
    if(!event||!slot_of(header,&i))return -1;
    struct slot *s=&slots[i];
    if(atomic_load_explicit(&s->phase,memory_order_acquire)!=GPIO_OPEN||!s->events)return -1;
    /* The event numbers wrap at 2^32 as the sequence field does; the ring holds fewer than that. */
    const uint64_t head=atomic_load_explicit(&s->event_count,memory_order_acquire);
    uint64_t taken=atomic_load_explicit(&s->event_taken,memory_order_acquire);
    if((uint32_t)(index-(uint32_t)taken)>=(uint32_t)(head-taken))
        return (uint32_t)(index-(uint32_t)head)<UINT32_C(0x80000000)?0:-1;   /* not yet, or taken before */
    const uint64_t n=head-(uint32_t)((uint32_t)head-index);
    *event=s->events[n%s->event_capacity];
    /* The copy is made before the event and those before it are given back to the handler. */
    while(taken<n+1&&!atomic_compare_exchange_weak_explicit(&s->event_taken,&taken,n+1,memory_order_release,memory_order_acquire));
    return 1;
}
int ss_gpio_count(unsigned header,struct ss_gpio_tally *tally)
{
    size_t i;
    if(!tally||!slot_of(header,&i))return -1;
    return call(OP_COUNT,(struct call){.slot=i,.out=tally});
}
int ss_gpio_lost(unsigned header,uint32_t *lost)
{
    size_t i;
    if(!lost||!slot_of(header,&i))return -1;
    struct slot *s=&slots[i];
    if(atomic_load_explicit(&s->phase,memory_order_acquire)!=GPIO_OPEN||!s->events)return -1;
    *lost=(uint32_t)atomic_load_explicit(&s->event_lost,memory_order_relaxed);
    return 1;
}
int ss_gpio_watch(unsigned header,struct ss_gpio_edge *edges,uint32_t count,uint32_t window_us,uint32_t *taken)
{
    size_t i;
    if(!edges||!taken||!count||!window_us||!slot_of(header,&i))return -1;
    return call(OP_WATCH,(struct call){.slot=i,.a=count,.b=window_us,.out=edges,.taken=taken});
}
int ss_gpio_info(unsigned header,struct ss_gpio_info *info)
{
    size_t i;
    if(!info||!slot_of(header,&i))return -1;
    return call(OP_INFO,(struct call){.slot=i,.out=info});
}
static int pin_close(unsigned header,enum phase expected)
{
    size_t i;
    if(!slot_of(header,&i))return -1;
    return call(OP_CLOSE,(struct call){.slot=i,.a=expected});
}
int ss_gpio_close(unsigned header){return pin_close(header,GPIO_OPEN);}
int ss_pwm_close(unsigned header){return pin_close(header,PWM_OPEN);}
int ss_pwm_open(unsigned header,const struct ss_pwm_config *c)
{
    size_t i;
    if(!c||!slot_of(header,&i)||slots[i].pin->pwm_channel==UINT8_MAX||(c->flags&~(SS_PWM_ACTIVE_HIGH|SS_PWM_CAPTURE)))return -1;
    return call(OP_OPEN_PWM,(struct call){.slot=i,.in=c});
}
int ss_pwm_set(unsigned header,uint32_t period_ns,uint32_t duty_ns)
{
    size_t i;
    if(!slot_of(header,&i))return -1;
    return call(OP_PWM_SET,(struct call){.slot=i,.a=period_ns,.b=duty_ns});
}
int ss_pwm_info(unsigned header,struct ss_pwm_info *info)
{
    size_t i;
    if(!info||!slot_of(header,&i))return -1;
    return call(OP_PWM_INFO,(struct call){.slot=i,.out=info});
}
int ss_pwm_capture(unsigned header,struct ss_pwm_capture *capture,uint32_t timeout_ticks)
{
    size_t i;
    if(!capture||!timeout_ticks||!slot_of(header,&i))return -1;
    return call(OP_PWM_CAPTURE,(struct call){.slot=i,.a=timeout_ticks,.out=capture});
}
uint32_t ss_pin_events(void){return atomic_load_explicit(&event_seq,memory_order_acquire);}
static int changed(void *seen){return ss_pin_events()!=*(const uint32_t *)seen;}
void ss_pin_wait(uint32_t seen,uint32_t wait_us)
{
    const uint64_t until=sunstone_deadline_now_us()+(wait_us?wait_us:1);
    if(os_application_wait_event(WAIT_GPIO,until,changed,&seen)==SUNSTONE_DEADLINE_ERROR)ss_fail(0x759);
}
