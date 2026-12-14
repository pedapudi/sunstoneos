/* Header I2C class service (include/sunstone_i2c.h): the OS owner of the controllers TWI0 to TWI3 and S_TWI2, in every image.
 * The application names a bus and its rate at open; the board description's header routes say which buses exist.
 *
 * One owner task, on core 0 where the shared interrupts are routed, does every register operation that is not part of a
 * transfer: it takes the clock and pin leases, brings a controller out of reset, programs its rate, unmasks its interrupt,
 * starts transfers and, at a deadline, aborts one. The controller interrupt runs the engine (drivers/i2c/a733_i2c_bus.c)
 * and, when the last step of a transfer ends, publishes the result and wakes the application task: no task sits between
 * the interrupt and the application. The owner sleeps on its notification and on the precise timer (sunstone_deadline),
 * never on the tick. The owner and the interrupt handler share a bus only inside a kernel critical section, so the
 * engine needs no lock. A controller is held by this service from open until close, and never touched otherwise. */
#ifdef SUNSTONE_SYSINFO
#include "os_obs_devices.h"
#endif
#include "os.h"
#include "sunstone_stack_callbacks.h"
#include "os-task.h"
#include "sunstone_task_capacity.h"
#include "application.h"
#include "../board/application.h"
#include "a733_i2c_bus.h"
#include "a733_clock_reference.h"
#include "a733_platform_locks.h"
#include "a733_mmio.h"
#include "gic-wait.h"
#include "quiesce.h"
#include "sunstone_board.h"
#include "sunstone_deadline.h"
#include "sunstone_i2c.h"
#include "sunstone_crumb.h"
#include <stdatomic.h>
#include <string.h>

_Static_assert(sizeof(struct ss_i2c_message)==sizeof(struct a733_i2c_message)&&
    offsetof(struct ss_i2c_message,address)==offsetof(struct a733_i2c_message,address)&&
    offsetof(struct ss_i2c_message,flags)==offsetof(struct a733_i2c_message,flags)&&
    offsetof(struct ss_i2c_message,data)==offsetof(struct a733_i2c_message,data)&&
    offsetof(struct ss_i2c_message,length)==offsetof(struct a733_i2c_message,length),"message layouts");
_Static_assert((int)SS_I2C_OK==(int)A733_I2C_OK&&(int)SS_I2C_NACK_ADDRESS==(int)A733_I2C_NACK_ADDRESS&&
    (int)SS_I2C_NACK_DATA==(int)A733_I2C_NACK_DATA&&(int)SS_I2C_ARBITRATION==(int)A733_I2C_ARBITRATION&&
    (int)SS_I2C_BUS_ERROR==(int)A733_I2C_BUS_ERROR&&(int)SS_I2C_TIMEOUT==(int)A733_I2C_TIMEOUT&&
    (int)SS_I2C_UNEXPECTED==(int)A733_I2C_UNEXPECTED,"status numbers");

#define CCU UINT32_C(0x02002000)
#define GICD UINT32_C(0x03400000)
#define OWNER_BASE UINT64_C(0x4932430000000000)  /* "I2C" in the high bytes; the bus number is added */
enum phase { CLOSED, OPENING, OPEN, CLOSING, FAULT };
enum command { NO_COMMAND, OPEN_COMMAND, CLOSE_COMMAND };
enum transfer { FREE, SUBMITTED, ACTIVE, DONE };
/* First failure of a bus, for the evidence record: the step in the high half, a detail below. */
enum fault_step { F_NONE, F_PARENT=1, F_CLOCK, F_GATE, F_PINS, F_RESET, F_IDLE, F_GIC, F_START, F_CLOSE_GIC, F_CLOSE_IDLE,
    F_CLOSE_GATE, F_CLOSE_PINS, F_CLOSE_CLOCK, F_ABORT, F_TIME };

struct bus {
#ifdef SUNSTONE_SYSINFO
    struct os_obs_device obs;
#endif
    const struct a733_i2c_bus_data *data;
    const struct sunstone_i2c_route *route;
    struct gicv3_spi gic;
    a733_clock_mask_t scope;
    struct a733_i2c_engine engine;
    struct a733_clock_token clock;
    struct a733_pin_lease_banked pins;
    struct a733_pin_request_banked requests[2];
    atomic_uint phase,command,transfer,live;
    uint32_t want_rate,rate,input_hz,word,fault,fault_detail;
    uint32_t inherited_bgr,inherited_parent,lines_open,lines_close,idle_starts,busy_starts;
    unsigned opened,open_failed;
    const struct ss_i2c_message *messages;
    uint32_t count,timeout_us;
    uint64_t deadline_us,started,finished;
    struct ss_i2c_result result;
    TaskHandle_t waiter;
    atomic_uint strays;
};
static const uint32_t unsampled=SS_I2C_LINES_UNSAMPLED;
static struct bus buses[A733_I2C_BUS_COUNT];
static TaskHandle_t owner;
static StaticTask_t owner_tcb;
SS_LINKED_TASKS(i2c, owner_tcb);
static atomic_uint quiesce_wanted,quiesced;
/* The buses the board description routes to the header (os_i2c_pins). */
static unsigned routed_mask;

static uint64_t now_us(void){return sunstone_deadline_now_us();}
static uint64_t lease_now(void)
{
    uint64_t t=0;
    return a733_counter_clock_now(&providers.shared.counter,&t)==1?t:0;
}
static uint32_t rd(uintptr_t a){return a733_mmio_read32_dsb_sy_both(a);}
static void wr(uintptr_t a,uint32_t v){a733_mmio_write32_dsb_sy_both(a,v);}
static uint32_t engine_read(void *c,uint32_t o){return rd(((const struct bus *)c)->data->base+o);}
static void engine_write(void *c,uint32_t o,uint32_t v){wr(((const struct bus *)c)->data->base+o,v);}

/* --- the routes ---------------------------------------------------------------------------------------------------- */
static const struct sunstone_i2c_route *route_of(unsigned bus)
{
    const struct sunstone_board_description *board=sunstone_board_orangepi_zero3w();
    for(size_t i=0;i<board->i2c_route_count;++i)if(board->i2c_routes[i].bus==bus)return &board->i2c_routes[i];
    return NULL;
}
static a733_clock_mask_t scope_of(unsigned bus)
{
    switch(bus){
    case A733_I2C_TWI0:return A733_CLOCK_TWI0;
    case A733_I2C_TWI1:return A733_CLOCK_TWI1;
    case A733_I2C_TWI2:return A733_CLOCK_TWI2;
    case A733_I2C_TWI3:return A733_CLOCK_TWI3;
    case A733_I2C_S_TWI2:return A733_CLOCK_S_TWI2;
    default:return 0;
    }
}
int os_i2c_task_privileged(void (*entry)(void *),void *context)
{return !context&&entry==os_i2c_task;}
/* The pins of every header route, before the pin manager exists. The service touches a bus's pins only between its open
 * and its close. Declaring a pin only lets an owner lease it: where another device routes the same pin (the I2S stream
 * takes PB8, which TWI1 also routes), whichever opens first holds the pin's lease and the other's open is refused by
 * the pin manager until that lease is released. */
int os_i2c_pins(struct a733_pin_handoff *pins)
{
    if(!pins)return 0;
    const struct sunstone_board_description *board=sunstone_board_orangepi_zero3w();
    for(size_t i=0;i<board->i2c_route_count;++i){
        const struct sunstone_i2c_route *r=&board->i2c_routes[i];
        const uint32_t mask=(UINT32_C(1)<<r->scl_pin)|(UINT32_C(1)<<r->sda_pin);
        if(r->bus>=A733_I2C_BUS_COUNT||(routed_mask&(1u<<r->bus))||!a733_i2c_bus_data(r->bus)||!scope_of(r->bus))return 0;
        pins->authorized[r->bank]|=mask;
        routed_mask|=1u<<r->bus;
    }
    return 1;
}

/* --- failure and waiting -------------------------------------------------------------------------------------------- */
/* A refused operation can record a fault and return to CLOSED. Interrupts
 * also report failures; the observer copies the two fault words as a pair. */
static void note(struct bus *b,unsigned step,uint32_t detail)
{
    if(!b->fault){
        b->fault=step;b->fault_detail=detail;
#ifdef SUNSTONE_SYSINFO
        os_obs_port_fault(&b->obs,step,detail);
#endif
    }
}
static void fail(struct bus *b,unsigned step,uint32_t detail)
{
    note(b,step,detail);
    atomic_store_explicit(&b->live,0,memory_order_release);
    atomic_store_explicit(&b->phase,FAULT,memory_order_release);
}
/* Sleep to an absolute time; 1 when the time has passed. */
static int sleep_until(uint64_t until)
{
    if(now_us()>=until)return 1;
    (void)sunstone_deadline_wait_until(until);
    return now_us()>=until;
}
static void delay_us(uint64_t d){uint64_t t=now_us()+d;while(!sleep_until(t));}
static int lock(uint64_t deadline)
{return a733_platform_lock_enter(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK,deadline)==1;}
static void unlock(void){a733_platform_lock_leave(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK);}
/* Read-modify-write one register under the common register lock, with readback. */
static int update(uintptr_t a,uint32_t mask,uint32_t value)
{
    uint32_t next=(rd(a)&~mask)|(value&mask);
    wr(a,next);
    return (rd(a)&mask)==(value&mask);
}

/* --- interrupt ------------------------------------------------------------------------------------------------------ */
static void irq(unsigned n)
{
    struct bus *b=&buses[n];
    if(!atomic_load_explicit(&b->live,memory_order_acquire)){
        /* Not ours to serve: never leave a level line unserved. */
        atomic_fetch_add_explicit(&b->strays,1,memory_order_relaxed);
        (void)gicv3_spi_mask(&b->gic);
        return;
    }
    if(!a733_i2c_engine_irq(&b->engine))return;
    b->finished=ss_counter_ticks();
    b->result=(struct ss_i2c_result){(int32_t)b->engine.result,b->engine.last_status,b->engine.index,0,b->started,b->finished};
    atomic_store_explicit(&b->transfer,DONE,memory_order_release);
    BaseType_t woken=pdFALSE;
    _Static_assert(sizeof(woken)==sizeof(long),"BaseType_t is long");
    os_application_wake_task_from_isr(b->waiter,(long *)&woken);
    portYIELD_FROM_ISR(woken);
}
void os_i2c_irq_twi0(void){irq(A733_I2C_TWI0);}
void os_i2c_irq_twi1(void){irq(A733_I2C_TWI1);}
void os_i2c_irq_twi2(void){irq(A733_I2C_TWI2);}
void os_i2c_irq_twi3(void){irq(A733_I2C_TWI3);}
void os_i2c_irq_s_twi2(void){irq(A733_I2C_S_TWI2);}

/* --- owner: open ---------------------------------------------------------------------------------------------------- */
/* The parent clock of the controller and its rate: APB1 (CCU+0x518) for the main controllers, APBS1 (R_CCU+0x10) for
 * S_TWI2. Both accept the 24 MHz oscillator; APB1 also accepts PERI0 (which the lease must then hold), APBS1 the
 * normalized PLL_REF. The register is read before the lease and compared after it. */
static int parent(struct bus *b,uint32_t *hz,a733_clock_mask_t *extra)
{
    const uint32_t v=rd(b->data->parent_register),xo=rd(0x07090160),ref=rd(CCU);
    *extra=0;
    b->inherited_parent=v;
    if(v&~UINT32_C(0x0700001f))return 0;
    const uint32_t source=v>>24,divider=(v&31)+1;
    uint32_t parent_hz;
    if(b->data->parent==A733_I2C_PARENT_APB1){
        if(source==0){if(!a733_clock_ref24_valid(xo,ref))return 0;parent_hz=24000000;}
        else if(source==3){
            if(!a733_clock_ref24_valid(xo,ref)||!a733_clock_peri0_valid(rd(CCU+0xa0)))return 0;
            parent_hz=600000000;*extra=A733_CLOCK_PERI0;
        }
        else return 0;
    }else{
        if(source==0){if((xo&UINT32_C(0x10000002))!=UINT32_C(0x10000002))return 0;parent_hz=a733_clock_dcxo_hz(xo);}
        else if(source==4){if(!a733_clock_ref24_valid(xo,ref))return 0;parent_hz=24000000;}
        else return 0;
    }
    if(parent_hz%divider)return 0;
    *hz=parent_hz/divider;return 1;
}
static struct a733_pin_config inherited_pin(unsigned bank,unsigned pin,int *ok)
{
    struct a733_pin_fields f;
    struct a733_pin_config c={0};
    if(!a733_pin_fields_banked(bank,pin,&f)){*ok=0;return c;}
    c.function=(rd(f.mux_address)>>f.mux_shift)&15;
    c.drive=(rd(f.drive_address)>>f.drive_shift)&15;
    c.pull=(rd(f.pull_address)>>f.pull_shift)&3;
    return c;
}
/* Poll a condition at short intervals on the precise timer, to a deadline. The conditions are controller bits that
 * settle within microseconds and raise no interrupt. */
static int settle(int (*condition)(struct bus *),struct bus *b,uint64_t deadline)
{
    while(!condition(b)){if(now_us()>=deadline)return 0;delay_us(20);}
    return 1;
}
static int reset_done(struct bus *b){return a733_i2c_engine_reset_done(&b->engine);}
static int idle(struct bus *b){return a733_i2c_engine_idle(&b->engine);}
static int controller_quiet(struct bus *b)
{
    const uintptr_t base=b->data->base;
    return !(rd(base+A733_I2C_CNTR)&0xfc)&&rd(base+A733_I2C_STAT)==A733_I2C_STAT_IDLE&&
        !(rd(base+A733_I2C_DRV_CTRL)&0x80000003)&&!(rd(base+A733_I2C_DRV_INT_CTRL)&3);
}
/* How far an open got, and so how far a teardown must go back. */
enum stage { S_NONE, S_CLOCK, S_PINS, S_RESET, S_GATE, S_IRQ };
/* Undo an open, or close a bus, back to the leases: the interrupt masked, the controller disabled and its gate and
 * reset closed, the pins and the clock returned. A step that fails leaves the bus retained (FAULT) with its resources;
 * 1 when the bus is CLOSED. */
static int teardown(struct bus *b,enum stage stage,int check_idle,uint64_t limit,uint64_t wall)
{
    if(stage>=S_IRQ){
        wr(b->data->base+A733_I2C_CNTR,A733_I2C_CNTR_BUS_EN);
        atomic_store_explicit(&b->live,0,memory_order_release);
        const int r=os_gic_mask_wait(&b->gic);
        if(r!=1){fail(b,F_CLOSE_GIC,(uint32_t)r);return 0;}
    }
    if(stage>=S_GATE){
        if(check_idle){
            if(!settle(idle,b,wall)){fail(b,F_CLOSE_IDLE,rd(b->data->base+A733_I2C_LCR)<<8|rd(b->data->base+A733_I2C_STAT));return 0;}
            b->lines_close=a733_i2c_engine_lines_high(&b->engine);
        }
        wr(b->data->base+A733_I2C_CNTR,0);
    }
    if(stage>=S_RESET){
        if(!lock(limit)){fail(b,F_CLOSE_GATE,1);return 0;}
        int ok=update(b->data->bgr,b->data->gate|b->data->reset,0);
        unlock();
        if(!ok){fail(b,F_CLOSE_GATE,2);return 0;}
    }
    if(stage>=S_PINS){
        enum a733_pins_result p=a733_pins_release_banked(&providers.shared.pins,&b->pins,1,limit);
        if(p!=A733_PINS_OK){fail(b,F_CLOSE_PINS,(uint32_t)p);return 0;}
    }
    if(stage>=S_CLOCK){
        if(a733_clock_release(&providers.shared.clocks,&b->clock,limit)!=A733_CLOCK_OK){fail(b,F_CLOSE_CLOCK,0);return 0;}
        b->clock=(struct a733_clock_token){0};
    }
    atomic_store_explicit(&b->live,0,memory_order_release);
    atomic_store_explicit(&b->transfer,FREE,memory_order_release);
    atomic_store_explicit(&b->phase,CLOSED,memory_order_release);
    return 1;
}
/* An open that cannot finish is undone, and the application is told once: the bus returns to CLOSED with the first
 * failure recorded. Only a teardown that itself fails retains the bus. */
static void abandon(struct bus *b,enum stage stage,unsigned step,uint32_t detail)
{
    note(b,step,detail);
    b->open_failed=1;
    (void)teardown(b,stage,0,lease_now()+50000,now_us()+50000);
}
#define ABANDON(step,detail) do{abandon(b,stage,(step),(detail));return;}while(0)
static void open_bus(struct bus *b,unsigned n)
{
    atomic_store_explicit(&b->phase,OPENING,memory_order_release);
    enum stage stage=S_NONE;
    const uint64_t owner_id=OWNER_BASE+n+1,limit=lease_now()+50000,wall=now_us()+50000;
    b->lines_open=b->lines_close=unsampled;
    uint32_t input;a733_clock_mask_t extra;
    if(!parent(b,&input,&extra))ABANDON(F_PARENT,rd(b->data->parent_register));
    uint32_t actual;
    if(!a733_i2c_clock_word(input,b->want_rate,&b->word,&actual))ABANDON(F_PARENT,input);
    b->input_hz=input;b->rate=actual;
    a733_clock_mask_t shared=extra|(b->data->parent==A733_I2C_PARENT_APB1?A733_CLOCK_FABRIC:A733_CLOCK_APBS1);
    enum a733_clock_result c=A733_CLOCK_BUSY;
    while(c==A733_CLOCK_BUSY&&lease_now()<limit){
        c=a733_clock_acquire(&providers.shared.clocks,owner_id,shared,b->scope,limit,&b->clock);
        if(c==A733_CLOCK_BUSY)delay_us(50);
    }
    if(c!=A733_CLOCK_OK)ABANDON(F_CLOCK,(uint32_t)c);
    stage=S_CLOCK;
    if(rd(b->data->parent_register)!=b->inherited_parent)ABANDON(F_PARENT,rd(b->data->parent_register));
    /* The controller must be unused: gate and reset closed, nothing running. An enabled controller is refused, not reset. */
    if(!lock(limit))ABANDON(F_GATE,1);
    b->inherited_bgr=rd(b->data->bgr);
    const uint32_t both=b->data->gate|b->data->reset;
    int ok=!(b->inherited_bgr&both);
    unlock();
    if(!ok)ABANDON(F_GATE,b->inherited_bgr);
    /* The pins, with the inherited configuration as the expectation, then pull-up and the controller function. */
    int valid=1;
    const unsigned pin[2]={b->route->scl_pin,b->route->sda_pin};
    for(unsigned i=0;i<2;++i){
        struct a733_pin_config was=inherited_pin(b->route->bank,pin[i],&valid);
        b->requests[i]=(struct a733_pin_request_banked){.bank=b->route->bank,.pin=pin[i],.expected=was,
            .desired={.function=b->route->function,.pull=1,.drive=0}};
    }
    if(!valid)ABANDON(F_PINS,0xffff);
    enum a733_pins_result p=A733_PINS_BUSY;
    while(p==A733_PINS_BUSY&&lease_now()<limit){
        p=a733_pins_acquire_banked(&providers.shared.pins,owner_id,b->requests,2,&b->pins,limit);
        if(p==A733_PINS_BUSY)delay_us(50);
    }
    /* RECOVERY means a write may have happened: the pin manager retains the lease, and so does this bus. */
    if(p==A733_PINS_RECOVERY){fail(b,F_PINS,(uint32_t)p);return;}
    if(p!=A733_PINS_OK)ABANDON(F_PINS,(uint32_t)p);
    stage=S_PINS;
    /* Manual 18.11.6.1: reset low then high, then the gate, with the pins already in function. */
    if(!lock(limit))ABANDON(F_GATE,2);
    ok=update(b->data->bgr,b->data->reset,b->data->reset);
    unlock();
    stage=S_RESET;
    if(!ok)ABANDON(F_GATE,3);
    delay_us(2);
    if(!lock(limit))ABANDON(F_GATE,4);
    ok=update(b->data->bgr,b->data->gate,b->data->gate);
    unlock();
    stage=S_GATE;
    if(!ok)ABANDON(F_GATE,5);
    /* Bring-up of the controller: quiet registers first, then soft reset and the rate. */
    if(!controller_quiet(b))ABANDON(F_IDLE,rd(b->data->base+A733_I2C_STAT));
    a733_i2c_engine_init(&b->engine,&(struct a733_i2c_io){SS_STACK_BIND(a733_i2c_io.read,engine_read),
        SS_STACK_BIND(a733_i2c_io.write,engine_write),b});
    a733_i2c_engine_reset(&b->engine);
    if(!settle(reset_done,b,wall))ABANDON(F_RESET,rd(b->data->base+A733_I2C_SRST));
    /* INT_EN stays set while idle: INT_FLAG, and so the interrupt line, rises only after a START request. */
    a733_i2c_engine_enable(&b->engine,b->word);
    if(!settle(idle,b,wall))ABANDON(F_IDLE,rd(b->data->base+A733_I2C_LCR)<<8|rd(b->data->base+A733_I2C_STAT));
    b->lines_open=a733_i2c_engine_lines_high(&b->engine);b->opened=1;
    /* The interrupt: live first, then the line (which the teardown masks from here on), then INT_EN. */
    atomic_store_explicit(&b->live,1,memory_order_release);
    stage=S_IRQ;
    int r=0;
    for(unsigned tries=0;tries<100&&!r;++tries){
        r=gicv3_spi_rearm(&b->gic);
        if(r<0)break;
        if(!r)delay_us(10);
    }
    if(r<=0)ABANDON(F_GIC,(uint32_t)r);
    wr(b->data->base+A733_I2C_CNTR,A733_I2C_CNTR_BUS_EN|A733_I2C_CNTR_INT_EN);
    atomic_store_explicit(&b->phase,OPEN,memory_order_release);
}

/* --- owner: close --------------------------------------------------------------------------------------------------- */
/* Abort an active transfer: inside the critical section no interrupt can end it at the same moment. */
static void finish_aborted(struct bus *b)
{
    taskENTER_CRITICAL();
    if(atomic_load_explicit(&b->transfer,memory_order_relaxed)==ACTIVE&&a733_i2c_engine_abort(&b->engine)){
        b->finished=ss_counter_ticks();
        b->result=(struct ss_i2c_result){(int32_t)b->engine.result,b->engine.last_status,b->engine.index,0,b->started,b->finished};
        atomic_store_explicit(&b->transfer,DONE,memory_order_release);
    }else if(atomic_load_explicit(&b->transfer,memory_order_relaxed)==ACTIVE)
        atomic_store_explicit(&b->transfer,DONE,memory_order_release);  /* the engine had ended it; the result is in place */
    taskEXIT_CRITICAL();
    os_application_wake_task(b->waiter);
}
static void close_bus(struct bus *b)
{
    atomic_store_explicit(&b->phase,CLOSING,memory_order_release);
    if(atomic_load_explicit(&b->transfer,memory_order_acquire)==ACTIVE)finish_aborted(b);
    (void)teardown(b,S_IRQ,1,lease_now()+50000,now_us()+50000);
}

/* --- owner: loop ---------------------------------------------------------------------------------------------------- */
static void start_transfer(struct bus *b)
{
    /* The previous STOP has long completed if the bus reads idle; a start before that is hardware-ordered, and counted. */
    if(a733_i2c_engine_idle(&b->engine))++b->idle_starts;else ++b->busy_starts;
    b->deadline_us=now_us()+b->timeout_us;
    b->started=ss_counter_ticks();
    atomic_store_explicit(&b->transfer,ACTIVE,memory_order_release);
    taskENTER_CRITICAL();
    int started=a733_i2c_engine_begin(&b->engine,(const struct a733_i2c_message *)b->messages,b->count);
    taskEXIT_CRITICAL();
    if(!started){
        b->result=(struct ss_i2c_result){(int32_t)SS_I2C_UNEXPECTED,0,0,0,b->started,b->started};
        atomic_store_explicit(&b->transfer,DONE,memory_order_release);
        os_application_wake_task(b->waiter);
    }
}
/* A close on one bus can consume a wake posted to another bus during RWP. */
static int request_pending(void)
{
    for(unsigned n=0;n<A733_I2C_BUS_COUNT;++n){
        if(!(routed_mask&(1u<<n)))continue;
        const struct bus *b=&buses[n];
        if(atomic_load_explicit(&b->command,memory_order_acquire)!=NO_COMMAND||
           (atomic_load_explicit(&b->phase,memory_order_acquire)==OPEN&&
            atomic_load_explicit(&b->transfer,memory_order_acquire)==SUBMITTED))return 1;
    }
    return 0;
}
static void owner_task_body(void)
{
    for(;;){
        uint64_t next=now_us()+10000000;
        int all_closed=1;
        const int quit=atomic_load_explicit(&quiesce_wanted,memory_order_acquire);
        for(unsigned n=0;n<A733_I2C_BUS_COUNT;++n){
            struct bus *b=&buses[n];
            if(!(routed_mask&(1u<<n)))continue;
            unsigned phase=atomic_load_explicit(&b->phase,memory_order_acquire);
            unsigned command=atomic_exchange_explicit(&b->command,NO_COMMAND,memory_order_acq_rel);
            if(phase==CLOSED&&command==OPEN_COMMAND&&!quit){
                open_bus(b,n);phase=atomic_load_explicit(&b->phase,memory_order_acquire);os_application_wake_task(b->waiter);
            }else if(phase==OPEN&&(command==CLOSE_COMMAND||quit)){
                close_bus(b);phase=atomic_load_explicit(&b->phase,memory_order_acquire);os_application_wake_task(b->waiter);
            }
            if(phase==OPEN){
                if(atomic_load_explicit(&b->transfer,memory_order_acquire)==SUBMITTED)start_transfer(b);
                if(atomic_load_explicit(&b->transfer,memory_order_acquire)==ACTIVE){
                    if(now_us()>=b->deadline_us)finish_aborted(b);
                    else if(b->deadline_us<next)next=b->deadline_us;
                }
            }
#ifdef SUNSTONE_SYSINFO
            unsigned state=atomic_load_explicit(&b->phase,memory_order_acquire);
            os_obs_port_state(&b->obs,state);
#endif
            if(phase!=CLOSED)all_closed=0;
        }
        if(quit&&all_closed)atomic_store_explicit(&quiesced,1,memory_order_release);
        if(quit!=atomic_load_explicit(&quiesce_wanted,memory_order_acquire)||request_pending())continue;
        if(now_us()<next)(void)sunstone_deadline_wait_until(next);
    }
}
void os_i2c_task(void *unused)
{
    (void)unused;
    if(sunstone_deadline_register()!=1){board_fail_at(SUNSTONE_CRUMB_FAIL_SITE(BOARD),0,SUNSTONE_CRUMB_HERE());for(;;)vTaskSuspend(NULL);}
    owner_task_body();
}

/* --- quiesce and start ---------------------------------------------------------------------------------------------- */
static enum os_quiesce_result quiesce_step(struct os_quiesce *q)
{
    for(unsigned n=0;n<A733_I2C_BUS_COUNT;++n)
        if((routed_mask&(1u<<n))&&atomic_load_explicit(&buses[n].phase,memory_order_acquire)==FAULT){
            (void)os_quiesce_fault(q,SUNSTONE_CRUMB_FAIL_RETURN|SUNSTONE_CRUMB_FAIL_BOARD<<12|0x911,
                n|buses[n].fault<<8|buses[n].fault_detail<<16,SUNSTONE_CRUMB_HERE());
            return OS_QUIESCE_FAULT;
        }
    if(atomic_load_explicit(&quiesced,memory_order_acquire))return OS_QUIESCE_DONE;
    atomic_store_explicit(&quiesce_wanted,1,memory_order_release);
    if(owner)xTaskNotifyGive(owner);
    return OS_QUIESCE_PENDING;
}
static struct os_quiesce i2c_quiesce={.owner=OS_QUIESCE_I2C,.order=OS_QUIESCE_DEVICES,.step=quiesce_step};
/* Every image starts the owner: it touches no controller until an open, and sleeps on its notification until then. */
int os_i2c_start(void)
{
    SS_STACK_TARGET(os_quiesce.step, quiesce_step);
    SS_STACK_TARGET(os_quiesce.expired, 0);
    if(!os_quiesce_register(&i2c_quiesce))return 0;
    for(unsigned n=0;n<A733_I2C_BUS_COUNT;++n){
        if(!(routed_mask&(1u<<n)))continue;
        struct bus *b=&buses[n];
        b->data=a733_i2c_bus_data(n);b->route=route_of(n);b->scope=scope_of(n);
        b->gic=(struct gicv3_spi){GICD,b->data->intid};
        b->lines_open=b->lines_close=unsampled;
    }
    owner=os_guarded_task_create_affinity(os_i2c_task,"os-i2c",2048,NULL,4, &owner_tcb,1);
    return owner!=NULL;
}

/* --- application calls ---------------------------------------------------------------------------------------------- */
static struct bus *serving(unsigned n)
{
    if(n>=A733_I2C_BUS_COUNT||!(routed_mask&(1u<<n))||atomic_load_explicit(&quiesce_wanted,memory_order_acquire))return NULL;
    /* The class's hardware is per bus: the first call marks the service started. */
    if(!os_service_started(OS_SERVICE_I2C)){(void)os_service_open(OS_SERVICE_I2C);os_service_ready(OS_SERVICE_I2C);}
    return &buses[n];
}
static void kick(void){if(owner)xTaskNotifyGive(owner);}
int ss_i2c_open(unsigned n,uint32_t rate_hz)
{
    struct bus *b=serving(n);
    if(!b||!rate_hz||rate_hz>b->data->max_rate_hz)return -1;
    switch(atomic_load_explicit(&b->phase,memory_order_acquire)){
    case OPEN:return 1;
    case FAULT:case CLOSING:return -1;
    case OPENING:return 0;
    default:break;
    }
    if(b->open_failed&&atomic_load_explicit(&b->command,memory_order_acquire)==NO_COMMAND){b->open_failed=0;return -1;}
    unsigned none=NO_COMMAND;
    b->want_rate=rate_hz;b->waiter=xTaskGetCurrentTaskHandle();
    if(atomic_compare_exchange_strong_explicit(&b->command,&none,OPEN_COMMAND,memory_order_acq_rel,memory_order_acquire))kick();
    return 0;
}
int ss_i2c_submit(unsigned n,const struct ss_i2c_message *m,uint32_t count,uint32_t timeout_us)
{
    struct bus *b=serving(n);
    if(!b||!m||!count||!timeout_us)return -1;
    const unsigned phase=atomic_load_explicit(&b->phase,memory_order_acquire);
    if(phase==FAULT)return -1;
    if(phase!=OPEN||atomic_load_explicit(&b->transfer,memory_order_acquire)!=FREE)return 0;
    for(uint32_t i=0;i<count;++i)
        if(m[i].address>0x7f||(m[i].flags&~SS_I2C_READ)||((m[i].flags&SS_I2C_READ)&&!m[i].length)||(m[i].length&&!m[i].data))return -1;
    b->messages=m;b->count=count;b->timeout_us=timeout_us;b->waiter=xTaskGetCurrentTaskHandle();
    atomic_store_explicit(&b->transfer,SUBMITTED,memory_order_release);
    kick();
    return 1;
}
int ss_i2c_result(unsigned n,struct ss_i2c_result *out)
{
    struct bus *b=serving(n);
    if(!b||!out)return -1;
    const unsigned t=atomic_load_explicit(&b->transfer,memory_order_acquire);
    if(t==DONE){
        *out=b->result;
        atomic_store_explicit(&b->transfer,FREE,memory_order_release);
        return 1;
    }
    return t==FREE?-1:0;
}
static int any_done(void)
{
    for(unsigned n=0;n<A733_I2C_BUS_COUNT;++n)
        if((routed_mask&(1u<<n))&&atomic_load_explicit(&buses[n].transfer,memory_order_acquire)==DONE)return 1;
    return 0;
}
void ss_i2c_wait(uint32_t wait_us)
{
    const uint64_t until=now_us()+(wait_us?wait_us:1);
    if(os_application_wait_unless(until,any_done)==SUNSTONE_DEADLINE_ERROR)ss_fail(0x758);
}
int ss_i2c_info(unsigned n,struct ss_i2c_info *info)
{
    struct bus *b=n<A733_I2C_BUS_COUNT&&(routed_mask&(1u<<n))?&buses[n]:NULL;
    if(!b||!info)return -1;
    *info=(struct ss_i2c_info){n,b->rate,b->input_hz,b->word,b->engine.interrupts,b->engine.spurious,
        atomic_load_explicit(&b->strays,memory_order_relaxed),b->data->intid,b->idle_starts,b->busy_starts,
        b->lines_open,b->lines_close,b->fault,b->fault_detail};
    return 1;
}
int ss_i2c_close(unsigned n)
{
    struct bus *b=n<A733_I2C_BUS_COUNT&&(routed_mask&(1u<<n))?&buses[n]:NULL;
    if(!b)return -1;
    switch(atomic_load_explicit(&b->phase,memory_order_acquire)){
    case CLOSED:return 1;
    case FAULT:return -1;
    case CLOSING:return 0;
    default:break;
    }
    unsigned none=NO_COMMAND;
    b->waiter=xTaskGetCurrentTaskHandle();
    if(atomic_compare_exchange_strong_explicit(&b->command,&none,CLOSE_COMMAND,memory_order_acq_rel,memory_order_acquire))kick();
    return 0;
}

#ifdef SUNSTONE_SYSINFO
int os_i2c_obs_start(void)
{
    for(unsigned i=0;i<A733_I2C_BUS_COUNT;++i){
        if(!os_obs_device_register(&buses[i].obs,a733_i2c_bus_data(i)->name,OS_OBS_I2C,
                                   owner && (routed_mask&(1u<<i)),1))return 0;
    }
    return 1;
}
#endif
