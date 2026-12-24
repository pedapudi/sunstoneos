/* Header I2C class service (include/sunstone_i2c.h): the OS owner of the controllers TWI0 to TWI3 and S_TWI2, in every image.
 * The application names a bus and its rate at open; the board description's header routes say which buses exist.
 *
 * One owner task (apps/os/device-owner.h), on core 0 where the shared interrupts are routed, serves every bus. It does
 * every register operation that is not part of a transfer: open and close are calls of the owner, which takes the clock
 * and pin leases, brings a controller out of reset, programs its rate and unmasks its interrupt, or undoes that, and a
 * submit is a call that starts the transfer and returns. The transfer is the engine's (drivers/i2c/a733_i2c_bus.c): the
 * controller interrupt runs it and, when the last step ends, publishes the result and wakes the application task, so no
 * task sits between the interrupt and the application. The owner's own work is the transfer's deadline: it takes calls
 * with os_owner_next_until and aborts a transfer that outlives its bound. The owner and the interrupt handler share a bus
 * only inside a kernel critical section, so the engine needs no lock. A controller is held by this service from open
 * until close, and never touched otherwise. */
#ifdef SUNSTONE_SYSINFO
#include "os_obs_devices.h"
#endif
#include "os.h"
#include "device-owner.h"
#include "os-task.h"
#include "sunstone_task_capacity.h"
#include "application.h"
#include "board.h"
#include "a733_i2c_bus.h"
#include "a733_clock_reference.h"
#include "sunstone_board.h"
#include "sunstone_deadline.h"
#include "sunstone_i2c.h"
#include "sunstone_crumb.h"
#include <stdatomic.h>

_Static_assert(sizeof(struct ss_i2c_message)==sizeof(struct a733_i2c_message)&&
    offsetof(struct ss_i2c_message,address)==offsetof(struct a733_i2c_message,address)&&
    offsetof(struct ss_i2c_message,flags)==offsetof(struct a733_i2c_message,flags)&&
    offsetof(struct ss_i2c_message,data)==offsetof(struct a733_i2c_message,data)&&
    offsetof(struct ss_i2c_message,length)==offsetof(struct a733_i2c_message,length),"message layouts");
_Static_assert((int)SS_I2C_OK==(int)A733_I2C_OK&&(int)SS_I2C_NACK_ADDRESS==(int)A733_I2C_NACK_ADDRESS&&
    (int)SS_I2C_NACK_DATA==(int)A733_I2C_NACK_DATA&&(int)SS_I2C_ARBITRATION==(int)A733_I2C_ARBITRATION&&
    (int)SS_I2C_BUS_ERROR==(int)A733_I2C_BUS_ERROR&&(int)SS_I2C_TIMEOUT==(int)A733_I2C_TIMEOUT&&
    (int)SS_I2C_UNEXPECTED==(int)A733_I2C_UNEXPECTED,"status numbers");

#define GICD UINT32_C(0x03400000)
#define OWNER_BASE UINT64_C(0x4932430000000000)  /* "I2C" in the high bytes; the bus number is added */
/* The numbers the observer reports (os_obs_port_state). A bus is opened and closed within one call, so it has no
 * state in between. */
enum phase { CLOSED, OPEN=2, FAULT=4 };
enum transfer { FREE, ACTIVE, DONE };
/* First failure of a bus, for the evidence record: the step in the high half, a detail below. */
enum fault_step { F_NONE, F_PARENT=1, F_CLOCK, F_GATE, F_PINS, F_RESET, F_IDLE, F_GIC, F_START, F_CLOSE_GIC, F_CLOSE_IDLE,
    F_CLOSE_GATE, F_CLOSE_PINS, F_CLOSE_CLOCK, F_ABORT, F_TIME };
/* A call of the owner, by a direct call on its kind: the owner task is in every image, so an indirect call there would
 * have no linked target in an image whose application makes none (apps/os/device-owner.h). */
enum { CALL_OPEN, CALL_CLAIM, CALL_SUBMIT, CALL_CLOSE };
struct call_args {
    unsigned bus;
    uint32_t rate_hz,count,timeout_us;
    const struct ss_i2c_message *messages;
    TaskHandle_t waiter;
};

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
    /* The owner writes phase. DONE publishes the result to the submitting task. The task critical section
     * keeps a collection, a close and the next submit from clearing or replacing the same slot. */
    unsigned phase;
    atomic_uint transfer,live;
    uint32_t want_rate,rate,input_hz,word,fault,fault_detail;
    uint32_t inherited_bgr,inherited_parent,lines_open,lines_close,idle_starts,busy_starts;
    uint64_t deadline_us,started;
    struct ss_i2c_result result;
    TaskHandle_t waiter;
    atomic_uint strays;
};
static const uint32_t unsampled=SS_I2C_LINES_UNSAMPLED;
static struct bus buses[A733_I2C_BUS_COUNT];
static struct os_owner owner;
static StaticTask_t owner_tcb;
SS_LINKED_TASKS(i2c, owner_tcb);
/* The buses the board description routes to the header (os_i2c_pins). */
static unsigned routed_mask;

static uint32_t engine_read(void *c,uint32_t o){return os_owner_rd(((const struct bus *)c)->data->base+o);}
static void engine_write(void *c,uint32_t o,uint32_t v){os_owner_wr(((const struct bus *)c)->data->base+o,v);}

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

/* --- failure -------------------------------------------------------------------------------------------------------- */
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
/* A step that left the bus's resources held or its state unknown: the bus is retained, as it is, and this device is
 * unavailable (os_owner_fault); a stop reports it too. 0. The other buses go on. */
static int fail(struct bus *b,unsigned step,uint32_t detail)
{
    note(b,step,detail);
    atomic_store_explicit(&b->live,0,memory_order_release);
    b->phase=FAULT;
    os_owner_fault(&owner,b->fault,b->fault_detail);
    return 0;
}

/* --- interrupt ------------------------------------------------------------------------------------------------------ */
static TaskHandle_t publish_result(struct bus *b,struct ss_i2c_result result)
{
    /* Capture the recipient before DONE lets its task collect and clear the slot. */
    TaskHandle_t waiter=b->waiter;
    b->result=result;
    atomic_store_explicit(&b->transfer,DONE,memory_order_release);
    return waiter;
}
static TaskHandle_t publish_engine_result(struct bus *b)
{
    return publish_result(b,(struct ss_i2c_result){(int32_t)b->engine.result,b->engine.last_status,b->engine.index,0,
        b->started,ss_counter_ticks()});
}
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
    TaskHandle_t waiter=publish_engine_result(b);
    BaseType_t woken=pdFALSE;
    _Static_assert(sizeof(woken)==sizeof(long),"BaseType_t is long");
    os_application_wake_task_from_isr(waiter,(long *)&woken);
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
 * normalized PLL_REF. The register is read before the lease and compared after it. The rate is exact: a divider that
 * leaves a remainder is refused, since the controller's rate is computed from it. */
#define CCU UINT32_C(0x02002000)
static int parent(struct bus *b,uint32_t *hz,a733_clock_mask_t *shared)
{
    const uint32_t v=os_owner_rd(b->data->parent_register),xo=os_owner_rd(0x07090160),ref=os_owner_rd(CCU);
    const uint32_t divider=(v&31)+1;
    b->inherited_parent=v;
    if(b->data->parent==A733_I2C_PARENT_APB1){
        *hz=os_owner_apb1_hz(shared);
        return *hz&&((uint64_t)*hz*divider==24000000u||(uint64_t)*hz*divider==600000000u);
    }
    *shared=A733_CLOCK_APBS1;
    if(v&~UINT32_C(0x0700001f))return 0;
    uint32_t parent_hz;
    if(v>>24==0){if((xo&UINT32_C(0x10000002))!=UINT32_C(0x10000002))return 0;parent_hz=a733_clock_dcxo_hz(xo);}
    else if(v>>24==4){if(!a733_clock_ref24_valid(xo,ref))return 0;parent_hz=24000000;}
    else return 0;
    if(parent_hz%divider)return 0;
    *hz=parent_hz/divider;return 1;
}
/* Controller bits settle within microseconds and raise no interrupt: they are tested at 20 us to a bound. */
static int reset_done(void *b){return a733_i2c_engine_reset_done(&((struct bus *)b)->engine);}
static int idle(void *b){return a733_i2c_engine_idle(&((struct bus *)b)->engine);}
#define SETTLE(condition,b,until) os_owner_settle(condition,(b),(until),20)
static int controller_quiet(struct bus *b)
{
    const uintptr_t base=b->data->base;
    return !(os_owner_rd(base+A733_I2C_CNTR)&0xfc)&&os_owner_rd(base+A733_I2C_STAT)==A733_I2C_STAT_IDLE&&
        !(os_owner_rd(base+A733_I2C_DRV_CTRL)&0x80000003)&&!(os_owner_rd(base+A733_I2C_DRV_INT_CTRL)&3);
}
/* How far an open got, and so how far a teardown must go back. */
enum stage { S_NONE, S_CLOCK, S_PINS, S_RESET, S_GATE, S_IRQ };
#define BOUND_US 50000u
static void clear_transfer(struct bus *b)
{
    b->waiter=NULL;
    atomic_store_explicit(&b->transfer,FREE,memory_order_release);
}
/* Undo an open, or close a bus, back to the leases: the interrupt masked, the controller disabled and its gate and
 * reset closed, the pins and the clock returned. A step that fails leaves the bus retained (FAULT) with its resources;
 * 1 when the bus is CLOSED. */
static int teardown(struct bus *b,enum stage stage,int check_idle)
{
    if(stage>=S_IRQ){
        taskENTER_CRITICAL();
        os_owner_wr(b->data->base+A733_I2C_CNTR,A733_I2C_CNTR_BUS_EN);
        atomic_store_explicit(&b->live,0,memory_order_release);
        taskEXIT_CRITICAL();
        if(!os_owner_gic_disable(&b->gic))return fail(b,F_CLOSE_GIC,0);
    }
    if(stage>=S_GATE){
        if(check_idle){
            if(!SETTLE(idle,b,os_owner_now_us()+BOUND_US))
                return fail(b,F_CLOSE_IDLE,os_owner_rd(b->data->base+A733_I2C_LCR)<<8|os_owner_rd(b->data->base+A733_I2C_STAT));
            b->lines_close=a733_i2c_engine_lines_high(&b->engine);
        }
        os_owner_wr(b->data->base+A733_I2C_CNTR,0);
    }
    if(stage>=S_RESET&&!os_owner_update(b->data->bgr,b->data->gate|b->data->reset,0))return fail(b,F_CLOSE_GATE,2);
    if(stage>=S_PINS&&!os_owner_pins_release(&b->pins))return fail(b,F_CLOSE_PINS,0);
    if(stage>=S_CLOCK&&!os_owner_clock_release(&b->clock))return fail(b,F_CLOSE_CLOCK,0);
    atomic_store_explicit(&b->live,0,memory_order_release);
    taskENTER_CRITICAL();
    clear_transfer(b);
    taskEXIT_CRITICAL();
    b->phase=CLOSED;
    return 1;
}
/* An open that cannot finish is undone and the caller told: the bus returns to CLOSED with the first failure recorded.
 * Only a teardown that itself fails retains the bus. 0. */
static int abandon(struct bus *b,enum stage stage,unsigned step,uint32_t detail)
{
    note(b,step,detail);
    (void)teardown(b,stage,0);
    return 0;
}
#define ABANDON(step,detail) return abandon(b,stage,(step),(detail))
/* 1 once the bus is OPEN. */
static int open_bus(struct bus *b,unsigned n)
{
    enum stage stage=S_NONE;
    const uint64_t owner_id=OWNER_BASE+n+1,wall=os_owner_now_us()+BOUND_US;
    b->lines_open=b->lines_close=unsampled;
    uint32_t input;a733_clock_mask_t shared;
    if(!parent(b,&input,&shared))ABANDON(F_PARENT,os_owner_rd(b->data->parent_register));
    uint32_t actual;
    if(!a733_i2c_clock_word(input,b->want_rate,&b->word,&actual))ABANDON(F_PARENT,input);
    b->input_hz=input;b->rate=actual;
    if(!os_owner_clock(owner_id,shared,b->scope,&b->clock))ABANDON(F_CLOCK,0);
    stage=S_CLOCK;
    if(os_owner_rd(b->data->parent_register)!=b->inherited_parent)ABANDON(F_PARENT,os_owner_rd(b->data->parent_register));
    /* The exclusive clock lease makes the controller this owner's. Whatever a boot stage left running in it is stopped:
     * gate closed and reset asserted, so the bring-up below starts it from its reset state. */
    b->inherited_bgr=os_owner_rd(b->data->bgr);
    if(!os_owner_update(b->data->bgr,b->data->gate|b->data->reset,0))ABANDON(F_GATE,b->inherited_bgr);
    /* The pins, from whatever they hold, to pull-up and the controller function. */
    const unsigned pin[2]={b->route->scl_pin,b->route->sda_pin};
    for(unsigned i=0;i<2;++i)
        b->requests[i]=(struct a733_pin_request_banked){.bank=b->route->bank,.pin=pin[i],
            .desired={.function=b->route->function,.pull=1,.drive=0}};
    int retained;
    /* A lease the pin manager could not complete (a write may have happened) is retained by it, and so by this bus. */
    if(!os_owner_pins(owner_id,b->requests,2,&b->pins,&retained)){
        if(retained)return fail(b,F_PINS,1);
        ABANDON(F_PINS,0);
    }
    stage=S_PINS;
    /* Manual 18.11.6.1: reset low then high, then the gate, with the pins already in function. */
    const int released=os_owner_update(b->data->bgr,b->data->reset,b->data->reset);
    stage=S_RESET;
    if(!released)ABANDON(F_GATE,3);
    os_owner_sleep_us(2);
    const int gated=os_owner_update(b->data->bgr,b->data->gate,b->data->gate);
    stage=S_GATE;
    if(!gated)ABANDON(F_GATE,5);
    /* Bring-up of the controller: quiet registers first, then soft reset and the rate. */
    if(!controller_quiet(b))ABANDON(F_IDLE,os_owner_rd(b->data->base+A733_I2C_STAT));
    a733_i2c_engine_init(&b->engine,&(struct a733_i2c_io){engine_read,
        engine_write,b});
    a733_i2c_engine_reset(&b->engine);
    if(!SETTLE(reset_done,b,wall))ABANDON(F_RESET,os_owner_rd(b->data->base+A733_I2C_SRST));
    /* INT_EN stays set while idle: INT_FLAG, and so the interrupt line, rises only after a START request. */
    a733_i2c_engine_enable(&b->engine,b->word);
    if(!SETTLE(idle,b,wall))
        ABANDON(F_IDLE,os_owner_rd(b->data->base+A733_I2C_LCR)<<8|os_owner_rd(b->data->base+A733_I2C_STAT));
    b->lines_open=a733_i2c_engine_lines_high(&b->engine);
    /* The interrupt: live first, then the line (which the teardown masks from here on), then INT_EN. */
    atomic_store_explicit(&b->live,1,memory_order_release);
    stage=S_IRQ;
    if(!os_owner_gic_enable(&b->gic))ABANDON(F_GIC,0);
    os_owner_wr(b->data->base+A733_I2C_CNTR,A733_I2C_CNTR_BUS_EN|A733_I2C_CNTR_INT_EN);
    b->phase=OPEN;
    return 1;
}

/* --- owner: transfers and close ------------------------------------------------------------------------------------- */
/* Abort an active transfer: inside the critical section no interrupt can end it at the same moment. */
static void finish_aborted(struct bus *b)
{
    TaskHandle_t waiter=NULL;
    taskENTER_CRITICAL();
    if(atomic_load_explicit(&b->transfer,memory_order_relaxed)==ACTIVE&&a733_i2c_engine_abort(&b->engine))
        waiter=publish_engine_result(b);
    taskEXIT_CRITICAL();
    if(waiter)os_application_wake_task(waiter);
}
static int close_bus(struct bus *b)
{
    if(atomic_load_explicit(&b->transfer,memory_order_acquire)==ACTIVE)finish_aborted(b);
    return teardown(b,S_IRQ,1);
}
/* A transfer is started by the call that submits it and ended by the controller's interrupt; the owner enforces its
 * bound. 1 started, 0 the bus has a transfer in flight or an uncollected result (ask again after ss_i2c_wait). */
static int submit_op(const struct call_args *a)
{
    struct bus *b=&buses[a->bus];
    if(b->phase!=OPEN)return -1;
    if(atomic_load_explicit(&b->transfer,memory_order_acquire)!=FREE)return 0;
    /* A normal STOP can still be in progress. After abort, bus error or lost
     * arbitration, require evidence that the previous transaction has ended. */
    if(a733_i2c_engine_idle(&b->engine))++b->idle_starts;
    else {
        const enum a733_i2c_result last=b->engine.result;
        if(last!=A733_I2C_OK&&last!=A733_I2C_NACK_ADDRESS&&last!=A733_I2C_NACK_DATA)return -1;
        ++b->busy_starts;
    }
    TaskHandle_t waiter=NULL;
    taskENTER_CRITICAL();
    b->waiter=a->waiter;
    b->deadline_us=os_owner_now_us()+a->timeout_us;
    b->started=ss_counter_ticks();
    if(a733_i2c_engine_begin(&b->engine,(const struct a733_i2c_message *)a->messages,a->count))
        atomic_store_explicit(&b->transfer,ACTIVE,memory_order_release);
    else
        waiter=publish_result(b,(struct ss_i2c_result){(int32_t)SS_I2C_UNEXPECTED,0,0,0,b->started,b->started});
    taskEXIT_CRITICAL();
    if(waiter)os_application_wake_task(waiter);
    return 1;
}
/* The owner's own work: a transfer that outlived its bound ends with the engine's abort. */
static void abort_overdue(void)
{
    for(unsigned n=0;n<A733_I2C_BUS_COUNT;++n){
        struct bus *b=&buses[n];
        if((routed_mask&(1u<<n))&&b->phase==OPEN&&atomic_load_explicit(&b->transfer,memory_order_acquire)==ACTIVE&&
           os_owner_now_us()>=b->deadline_us)finish_aborted(b);
    }
}
static uint64_t next_deadline(void)
{
    uint64_t next=OS_NO_DEADLINE_US;
    for(unsigned n=0;n<A733_I2C_BUS_COUNT;++n){
        const struct bus *b=&buses[n];
        if((routed_mask&(1u<<n))&&b->phase==OPEN&&atomic_load_explicit(&b->transfer,memory_order_acquire)==ACTIVE&&
           b->deadline_us<next)next=b->deadline_us;
    }
    return next;
}
/* The stop: every open bus is closed, then the first retained one is reported, so that one bus's failure leaves the
 * others closed. 1 when every bus is CLOSED. */
static int close_all(void)
{
    for(unsigned n=0;n<A733_I2C_BUS_COUNT;++n)
        if((routed_mask&(1u<<n))&&buses[n].phase==OPEN)(void)close_bus(&buses[n]);
    for(unsigned n=0;n<A733_I2C_BUS_COUNT;++n)
        if((routed_mask&(1u<<n))&&buses[n].phase==FAULT){
            (void)os_quiesce_fault(&owner.quiesce,SUNSTONE_CRUMB_FAIL_RETURN|SUNSTONE_CRUMB_FAIL_BOARD<<12|0x911,
                n|buses[n].fault<<8|buses[n].fault_detail<<16,SUNSTONE_CRUMB_HERE());
            return -1;
        }
    return 1;
}
static int dispatch(unsigned call,void *arg)
{
    const struct call_args *a=arg;
    struct bus *b=&buses[a->bus];
    switch(call){
    case CALL_OPEN:
    case CALL_CLAIM:
        if(b->phase==FAULT)return -1;
        if(b->phase==OPEN)return call==CALL_OPEN&&a->rate_hz==b->want_rate?1:-1;
        b->want_rate=a->rate_hz;
        return open_bus(b,a->bus)?1:-1;
    case CALL_SUBMIT:return submit_op(a);
    case CALL_CLOSE:
        if(b->phase==FAULT)return -1;
        return b->phase==CLOSED||close_bus(b)?1:-1;
    }
    return -1;
}
static void i2c_task(void *unused)
{
    (void)unused;
    os_owner_begin(&owner);
    for(;;){
        int stop;
        struct os_owner_call *const call=os_owner_next_until(&owner,next_deadline(),&stop);
        if(stop)os_owner_closed(&owner,close_all());
        else if(call)os_owner_finish(call,dispatch(os_owner_call_op(call),os_owner_call_arg(call)));
        abort_overdue();
#ifdef SUNSTONE_SYSINFO
        for(unsigned n=0;n<A733_I2C_BUS_COUNT;++n)if(routed_mask&(1u<<n))os_obs_port_state(&buses[n].obs,buses[n].phase);
#endif
    }
}

/* Every image starts the owner: it touches no controller until an open, and sleeps on its notification until then. */
int os_i2c_start(void)
{
    /* The longest call is the open or the close (device-owner.h bound_us): the leases of the clock and the pins and their
     * return, the register-lock updates, and the wait for an idle bus (BOUND_US), which a failed open waits for too. A
     * transfer's own time is its timeout, which runs after the submit call has returned. */
    owner.bound_us=6u*OS_OWNER_LEASE_US+4u*OS_OWNER_LOCK_US+2u*BOUND_US;
    if(!os_owner_register(&owner,OS_QUIESCE_I2C,OS_SERVICE_I2C))return 0;
    for(unsigned n=0;n<A733_I2C_BUS_COUNT;++n){
        if(!(routed_mask&(1u<<n)))continue;
        struct bus *b=&buses[n];
        b->data=a733_i2c_bus_data(n);b->route=route_of(n);b->scope=scope_of(n);
        b->gic=(struct gicv3_spi){GICD,b->data->intid};
        b->lines_open=b->lines_close=unsampled;
    }
    owner.priority=OS_PRIORITY_I2C;
    owner.task=os_guarded_task_create_affinity(i2c_task,"os-i2c",4096,NULL,owner.priority, &owner_tcb,1);
    return owner.task!=NULL;
}

/* --- application calls ---------------------------------------------------------------------------------------------- */
static struct bus *routed(unsigned n){return n<A733_I2C_BUS_COUNT&&(routed_mask&(1u<<n))?&buses[n]:NULL;}
static int i2c_open(unsigned n,uint32_t rate_hz,unsigned op)
{
    struct bus *b=routed(n);
    if(!b||!rate_hz||rate_hz>b->data->max_rate_hz)return -1;
    struct call_args a={.bus=n,.rate_hz=rate_hz};
    return os_owner_open(&owner,op,&a);
}
int ss_i2c_open(unsigned n,uint32_t rate_hz){return i2c_open(n,rate_hz,CALL_OPEN);}
int ss_i2c_claim(unsigned n,uint32_t rate_hz){return i2c_open(n,rate_hz,CALL_CLAIM);}
int ss_i2c_submit(unsigned n,const struct ss_i2c_message *m,uint32_t count,uint32_t timeout_us)
{
    if(!routed(n)||!m||!count||!timeout_us)return -1;
    for(uint32_t i=0;i<count;++i)
        if(m[i].address>0x7f||(m[i].flags&~SS_I2C_READ)||((m[i].flags&SS_I2C_READ)&&!m[i].length)||(m[i].length&&!m[i].data))return -1;
    struct call_args a={.bus=n,.count=count,.timeout_us=timeout_us,.messages=m,.waiter=xTaskGetCurrentTaskHandle()};
    return os_owner_call(&owner,CALL_SUBMIT,&a);
}
int ss_i2c_result(unsigned n,struct ss_i2c_result *out)
{
    struct bus *b=routed(n);
    if(!b||!out)return -1;
    const TaskHandle_t caller=xTaskGetCurrentTaskHandle();
    struct ss_i2c_result result;
    int status=-1;
    taskENTER_CRITICAL();
    const unsigned t=atomic_load_explicit(&b->transfer,memory_order_acquire);
    if(t!=FREE&&b->waiter==caller){
        status=0;
        if(t==DONE){
            result=b->result;
            clear_transfer(b);
            status=1;
        }
    }
    taskEXIT_CRITICAL();
    if(status==1)*out=result;
    return status;
}
static int caller_can_return(void)
{
    const TaskHandle_t caller=xTaskGetCurrentTaskHandle();
    int ready=1;
    taskENTER_CRITICAL();
    for(unsigned n=0;n<A733_I2C_BUS_COUNT;++n){
        const struct bus *b=&buses[n];
        if(!(routed_mask&(1u<<n)))continue;
        const unsigned t=atomic_load_explicit(&b->transfer,memory_order_acquire);
        if(t==FREE||b->waiter!=caller)continue;
        if(t==DONE){
            ready=1;
            break;
        }
        ready=0;
    }
    taskEXIT_CRITICAL();
    return ready;
}
void ss_i2c_wait(uint32_t wait_us)
{
    const uint64_t until=sunstone_deadline_now_us()+(wait_us?wait_us:1);
    /* The wait registers before the predicate runs. A close that already discarded the caller's slot leaves
     * no transfer to wait for. A close that ends an active transfer after registration wakes its submitter. */
    if(os_application_wait_unless(until,caller_can_return)==SUNSTONE_DEADLINE_ERROR)ss_fail(0x758);
}
int ss_i2c_info(unsigned n,struct ss_i2c_info *info)
{
    struct bus *b=routed(n);
    if(!b||!info)return -1;
    *info=(struct ss_i2c_info){n,b->rate,b->input_hz,b->word,b->engine.interrupts,b->engine.spurious,
        atomic_load_explicit(&b->strays,memory_order_relaxed),b->data->intid,b->idle_starts,b->busy_starts,
        b->lines_open,b->lines_close,b->fault,b->fault_detail};
    return 1;
}
int ss_i2c_close(unsigned n)
{
    if(!routed(n))return -1;
    struct call_args a={.bus=n};
    return os_owner_call(&owner,CALL_CLOSE,&a);
}

#ifdef SUNSTONE_SYSINFO
int os_i2c_obs_start(void)
{
    for(unsigned i=0;i<A733_I2C_BUS_COUNT;++i){
        if(!os_obs_device_register(&buses[i].obs,a733_i2c_bus_data(i)->name,OS_OBS_I2C,
                                   owner.task && (routed_mask&(1u<<i)),1))return 0;
    }
    return 1;
}
#endif
