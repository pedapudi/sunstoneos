/* SPI service (include/sunstone_spi.h): the OS owner of the SPI controllers the board routes, an optional service that
 * starts on the first open.
 *
 * The owner task (apps/os/device-owner.h) opens and closes ports and starts each transfer. The controller's protocol is
 * the SPI engine (drivers/spi/a733_spi.c): a soft reset and configuration at begin, then per transfer the counts, chip
 * select, FIFO moves and completion checks. The engine is driven by the controller's interrupt while a transfer runs:
 * the handler moves up to one FIFO trigger's worth of bytes each way and re-enables only the sources the transfer still
 * needs (receive FIFO above its trigger, transmit FIFO at or below its trigger, transfer complete, errors). When the
 * engine leaves its active state the handler masks the controller's interrupts and wakes the owner, which waits out the
 * chip-select hold time and completes the transfer. No task polls the FIFO.
 *
 * Bring-up (manual 18.8.6, vendor spi3 node): the clock lease (the 24 MHz oscillator, exclusive SPIn), the controller held
 * in reset with its bus gate closed from whatever state boot left, the module clock word (source 24 MHz, M and N from
 * a733_spi_plan), reset released, gate opened, the engine's soft reset and configuration, then the pins and the
 * interrupt. Both FIFO triggers sit at half of the 64-byte FIFOs, so each interrupt moves 32 bytes each way and the
 * handler has 32 byte times to run before a FIFO overruns. */
#include "os.h"
#include "device-owner.h"
#include "os-task.h"
#include "sunstone_task_capacity.h"
#include "sunstone_deadline.h"
#include "sunstone_board.h"
#include "sunstone_spi.h"
#include "a733_spi.h"
#include "a733_pins.h"
#include "a733_clock_reference.h"
#include "a733_mmio.h"
#include <stdatomic.h>

#define CCU UINT32_C(0x02002000)
#define PORTS 5u
#define GCR 0x04u
#define IER 0x10u
#define ISR 0x14u
#define FCR 0x18u
#define FIFO_HALF UINT32_C(0x0020001f)     /* TX ready while at most 32 bytes wait; RX ready above 31 (manual 18.8.8.4) */
#define RX_READY UINT32_C(0x1)
#define TX_READY UINT32_C(0x10)
#define DONE UINT32_C(0x1000)
#define ERRORS UINT32_C(0x2700)
#define BGR_GATE UINT32_C(1)
#define BGR_RESET (UINT32_C(1)<<16)
#define CLOCK_MASK UINT32_C(0x87001f1f)
#define OWNER_BASE UINT64_C(0x5350490000000000)  /* "SPI", plus the port */

enum fault { F_NONE, F_CLOCK, F_SOURCE, F_RESET, F_BEGIN, F_PINS, F_GIC, F_SUBMIT, F_TRANSFER, F_TIMEOUT, F_CLOSE };
struct port {
    const struct sunstone_spi_route *route;
    struct a733_spi spi;
    struct a733_spi_plan plan;
    struct gicv3_spi gic;
    struct a733_clock_token clock;
    struct a733_pin_lease_banked pins;
    unsigned open;
    TaskHandle_t claimant;
    uint32_t interrupts, transfers, fault, fault_detail;
    atomic_uint active, ended;
};
static struct port ports[PORTS];
/* The longest fixed call is the open (device-owner.h bound_us): the leases of the clock and the pins and the stop that
 * returns them, the register-lock updates of the bring-up and the stop, and the engine's resets, which the open waits for
 * for two scheduler ticks. A bit rate's own share of the reset wait (bring_up) and a transfer's timeout come on top. */
#define SPI_BOUND_US (6u*OS_OWNER_LEASE_US+8u*OS_OWNER_LOCK_US+2u*(1000000u/configTICK_RATE_HZ))
static struct os_owner owner={.bound_us=SPI_BOUND_US};
static StaticTask_t owner_tcb;
SS_LINKED_TASKS(spi, owner_tcb);

/* --- the engine's access ------------------------------------------------------------------------------------------- */
static int read32(void *c,uintptr_t a,uint32_t *v){(void)c;*v=os_owner_rd(a);return 1;}
static int write32(void *c,uintptr_t a,uint32_t v){(void)c;os_owner_wr(a,v);return 1;}
static int read8(void *c,uintptr_t a,uint8_t *v){(void)c;*v=a733_mmio_read8(a);return 1;}
static int write8(void *c,uintptr_t a,uint8_t v){(void)c;a733_mmio_write8(a,v);return 1;}
static int now(void *c,uint64_t *t){(void)c;*t=sunstone_deadline_now_us();return 1;}
static const struct a733_spi_ops engine_ops={read32,write32,read8,write8,now};

/* --- interrupt ------------------------------------------------------------------------------------------------------ */
/* The sources the running transfer still needs. Level sources are cleared first: each re-asserts while its FIFO
 * condition holds. Transfer complete and the errors stay latched for the engine, which clears them. */
static void arm(struct port *p)
{
    const struct a733_spi_transfer *t=&p->spi.transfer;
    uint32_t sources=DONE|ERRORS;
    if(t->rx_bytes-p->spi.received>=32u)sources|=RX_READY;
    if(p->spi.sent<t->tx_bytes)sources|=TX_READY;
    os_owner_wr(p->plan.base+ISR,RX_READY|TX_READY);
    os_owner_wr(p->plan.base+IER,sources);
}
static void irq(struct port *p)
{
    ++p->interrupts;
    if(!atomic_load_explicit(&p->active,memory_order_acquire))return;
    const int state=a733_spi_poll(&p->spi,64);
    if(state==A733_SPI_ACTIVE){arm(p);return;}
    os_owner_wr(p->plan.base+IER,0);
    atomic_store_explicit(&p->active,0,memory_order_relaxed);
    atomic_store_explicit(&p->ended,1,memory_order_release);
    os_owner_notify_from_isr(&owner);
}
void os_spi_irq_3(void){irq(&ports[3]);}

/* --- owner ---------------------------------------------------------------------------------------------------------- */
static void note(struct port *p,unsigned step,uint32_t detail){if(!p->fault){p->fault=step;p->fault_detail=detail;}}
/* Only an open port can arm interrupts. A partial open may still have its bus gate closed.
 * A closed port with a clock lease retains its resources after a failure, even across queued calls. */
static int stop(struct port *p)
{
    atomic_store_explicit(&p->active,0,memory_order_release);
    if(p->open)os_owner_wr(p->plan.base+IER,0);
    p->open=0;
    if(!os_owner_gic_disable(&p->gic)||!os_owner_update(p->plan.reset,BGR_GATE|BGR_RESET,0)||
       !os_owner_pins_release(&p->pins)||!os_owner_clock_release(&p->clock)){
        note(p,F_CLOSE,0);
        os_owner_fault(&owner,p->fault,p->fault_detail);
        return 0;
    }
    p->spi=(struct a733_spi){0};
    return 1;
}
/* The engine's soft reset and FIFO reset raise no interrupt and clear themselves within a few module clocks, so begin
 * steps the engine with microsecond sleeps until it is ready. The engine faults any register access after the bound, so
 * the bound covers the owner's wakes as well as the resets. Each reset is taken to clear within 64 module clocks (an
 * assumption: the manual gives no time). The owner sees each one clear at its next wake. On core 0 that wake can wait up
 * to one scheduler tick behind an equal-priority owner (time slicing), so the bound is two resets and two ticks. A
 * higher-priority owner running longer than a tick at that moment would also end it; that is not bounded here, and it
 * shows as F_BEGIN, the same as a controller that never leaves reset. The board showed the earlier bound, 64 module
 * clocks plus 10 us, to be too short at 24 MHz (12 us), where the owner's first wake came after it. */
static int bring_up(struct port *p,const struct a733_spi_format *format)
{
    const uint64_t until=os_owner_now_us()+2u*64u*p->plan.divisor/24u+2u*(1000000u/configTICK_RATE_HZ);
    if(a733_spi_begin(&p->spi,&engine_ops,p,format,until)!=A733_SPI_RESETTING)return 0;
    for(;;){
        const int state=a733_spi_poll(&p->spi,64);
        if(state==A733_SPI_READY)return 1;
        if(state==A733_SPI_FAULT||state<0||os_owner_now_us()>=until)return 0;
        os_owner_sleep_us(1);
    }
}
static int ended(void *c){return (int)atomic_load_explicit(&((struct port *)c)->ended,memory_order_acquire);}

struct open_args {
    struct a733_spi_format format;
    struct a733_spi_plan plan;
    TaskHandle_t claimant;
};
static int open_op(void *a)
{
    const struct open_args *o=a;
    const unsigned port=o->format.port;
    struct port *p=&ports[port];
    if(p->claimant||(o->claimant&&p->open))return -1;
    if(p->clock.id&&(!p->open||!stop(p)))return -1;
    const struct sunstone_spi_route *r=p->route;
    p->plan=o->plan;
    /* Source 0 of the module clock is the 24 MHz system clock, the normalized PLL_REF. */
    if(!a733_clock_ref24_valid(os_owner_rd(0x07090160),os_owner_rd(CCU))){note(p,F_SOURCE,os_owner_rd(CCU));return -1;}
    if(!os_owner_clock(OWNER_BASE+port,A733_CLOCK_OSC|A733_CLOCK_REF|A733_CLOCK_FABRIC,A733_CLOCK_SPI0<<port,&p->clock)){
        note(p,F_CLOCK,0);return -1;}
    p->gic=(struct gicv3_spi){UINT32_C(0x03400000),p->plan.intid};
    /* From whatever boot left: interrupt off, reset asserted with the gate closed; then the clock word, the reset
     * released and the gate opened (manual 18.8.6.1). */
    if(!os_owner_gic_disable(&p->gic)){note(p,F_GIC,0);(void)stop(p);return -1;}
    if(!os_owner_update(p->plan.reset,BGR_GATE|BGR_RESET,0)||!os_owner_update(p->plan.clock,CLOCK_MASK,p->plan.clock_word)){
        note(p,F_RESET,os_owner_rd(p->plan.reset));(void)stop(p);return -1;}
    os_owner_sleep_us(10); /* the hold of the pinned CCU reset code (ccu_reset.c), as for the UARTs */
    if(!os_owner_update(p->plan.reset,BGR_RESET,BGR_RESET)||!os_owner_update(p->plan.reset,BGR_GATE,BGR_GATE)){
        note(p,F_RESET,os_owner_rd(p->plan.reset));(void)stop(p);return -1;}
    if(!bring_up(p,&o->format)){note(p,F_BEGIN,p->spi.state);(void)stop(p);return -1;}
    os_owner_wr(p->plan.base+FCR,FIFO_HALF);
    /* The pins last, once the controller drives its idle levels. Drive level 1 is the pads' reset value, which the vendor
     * device tree keeps for SPI3 (manual 18.14.6.59, PE_DRV0 default 0x11111111). */
    const uint8_t pins[4]={r->clock_pin,r->mosi_pin,r->miso_pin,r->cs_pin[o->format.cs]};
    struct a733_pin_request_banked requests[4];
    for(unsigned i=0;i<4;++i)
        requests[i]=(struct a733_pin_request_banked){.bank=r->bank,.pin=pins[i],.desired={.function=r->function,.pull=0,.drive=1}};
    int retained;
    if(!os_owner_pins(OWNER_BASE+port,requests,4,&p->pins,&retained)){
        note(p,F_PINS,(uint32_t)retained);
        if(retained)os_owner_fault(&owner,p->fault,p->fault_detail);
        else (void)stop(p);
        return -1;
    }
    if(!os_owner_gic_enable(&p->gic)){note(p,F_GIC,1);(void)stop(p);return -1;}
    p->claimant=o->claimant;p->open=1;
    return 1;
}

struct transfer_args { unsigned port; struct a733_spi_transfer t; uint32_t timeout_us; uint64_t start_before_us; TaskHandle_t task; };
static int transfer_op(void *a)
{
    struct transfer_args *x=a;
    struct port *p=&ports[x->port];
    if(!p->open||(p->claimant&&p->claimant!=x->task))return -1;
    const uint64_t start=os_owner_now_us();
    if(start>=x->start_before_us)return SS_SPI_EXPIRED;
    const uint64_t until=start+x->timeout_us;
    if(a733_spi_submit(&p->spi,&x->t,until)!=A733_SPI_SETUP){note(p,F_SUBMIT,p->spi.state);return -1;}
    for(;;){
        const int state=a733_spi_poll_until(&p->spi,64,x->start_before_us);
        if(state==A733_SPI_READY)return SS_SPI_EXPIRED;
        if(state==A733_SPI_COMPLETE){(void)a733_spi_reap(&p->spi);++p->transfers;return 1;}
        if(state==A733_SPI_FAULT||state<0){note(p,F_TRANSFER,p->spi.errors);(void)stop(p);return -1;}
        const uint64_t now=os_owner_now_us();
        if(now>=until)break;
        if(state==A733_SPI_SETUP||state==A733_SPI_HOLD){
            /* The chip-select times are counted from the engine's own clock reads. */
            const uint64_t wait=(uint64_t)(state==A733_SPI_SETUP?p->spi.format.setup_us:p->spi.format.hold_us)+1u;
            os_owner_sleep_us(wait<until-now?wait:until-now);
            continue;
        }
        /* ACTIVE: the interrupt runs the engine until it leaves ACTIVE. */
        atomic_store_explicit(&p->ended,0,memory_order_relaxed);
        taskENTER_CRITICAL();
        atomic_store_explicit(&p->active,1,memory_order_release);
        arm(p);
        taskEXIT_CRITICAL();
        if(!os_owner_wait(ended,p,until))break;
    }
    /* The transaction outlived its bound: the controller is reset, and the port must be opened again. The interrupt runs
     * on this core, so the critical section keeps it from running the engine while the owner stops it. */
    taskENTER_CRITICAL();
    atomic_store_explicit(&p->active,0,memory_order_release);
    os_owner_wr(p->plan.base+IER,0);
    taskEXIT_CRITICAL();
    note(p,F_TIMEOUT,p->spi.state);
    (void)stop(p);
    return -1;
}
struct close_args { unsigned port; TaskHandle_t task; };
static int close_op(const struct close_args *a)
{
    struct port *p=&ports[a->port];
    if(p->claimant&&p->claimant!=a->task)return -1;
    /* A transfer fault can stop the controller before its client closes.
     * Keep the claim until here so that close cannot stop a later user. */
    p->claimant=NULL;
    if(!p->open)return p->clock.id?-1:1;
    if(a733_spi_close(&p->spi,os_owner_now_us()+1000)!=A733_SPI_CLOSED)note(p,F_CLOSE,p->spi.state);
    return stop(p)?1:-1;
}
static int close_all(void)
{
    int ok=1;
    for(unsigned i=0;i<PORTS;++i)if(ports[i].clock.id&&close_op(&(struct close_args){i,ports[i].claimant})!=1)ok=-1;
    return ok;
}

/* The application's calls, by a direct call on their kind: the owner task is in every image, so an indirect call
 * there would have no linked target in an image whose application makes none (apps/os/device-owner.h). */
enum { CALL_OPEN, CALL_TRANSFER, CALL_CLOSE };
static int dispatch(unsigned call,void *arg)
{
    switch(call){
    case CALL_OPEN:return open_op(arg);
    case CALL_TRANSFER:return transfer_op(arg);
    case CALL_CLOSE:return close_op(arg);
    }
    return -1;
}
static void spi_task(void *unused)
{
    (void)unused;
    OS_OWNER_SERVE(&owner,dispatch,close_all());
}
int os_spi_task_privileged(void (*entry)(void *),void *context){return !context&&entry==spi_task;}
/* Every routed pin, before the pin manager exists; the service touches them only between an open and a close. */
int os_spi_pins(struct a733_pin_handoff *pins)
{
    if(!pins)return 0;
    const struct sunstone_board_description *board=sunstone_board_orangepi_zero3w();
    for(size_t i=0;i<board->spi_route_count;++i){
        const struct sunstone_spi_route *r=&board->spi_routes[i];
        if(r->port>=PORTS||ports[r->port].route||r->bank>=A733_PIN_BANKS)return 0;
        uint32_t mask=(UINT32_C(1)<<r->clock_pin)|(UINT32_C(1)<<r->mosi_pin)|(UINT32_C(1)<<r->miso_pin);
        for(unsigned c=0;c<2;++c)if(r->cs_pin[c]!=UINT8_MAX)mask|=UINT32_C(1)<<r->cs_pin[c];
        pins->authorized[r->bank]|=mask;
        ports[r->port].route=r;
    }
    return 1;
}
int os_spi_start(void)
{
    if(!os_owner_register(&owner,OS_QUIESCE_SPI,OS_SERVICE_SPI))return 0;
    owner.priority=OS_PRIORITY_SPI;
    owner.task=os_guarded_task_create_affinity(spi_task,"os-spi",4096,NULL,owner.priority,&owner_tcb,1);
    return owner.task!=NULL;
}

/* --- application calls ---------------------------------------------------------------------------------------------- */
static struct port *routed(unsigned port){return port<PORTS&&ports[port].route?&ports[port]:NULL;}
static int spi_open(unsigned port,const struct ss_spi_config *config,TaskHandle_t claimant)
{
    const struct port *p=routed(port);
    if(!p||!config)return -1;
    const struct ss_spi_config c=*config;
    if(c.cs>1||p->route->cs_pin[c.cs]==UINT8_MAX||c.mode>3||(c.flags&~(SS_SPI_LSB_FIRST|SS_SPI_CS_ACTIVE_HIGH)))return -1;
    struct open_args a={.claimant=claimant,.format={.port=port,.cs=c.cs,.mode=c.mode,
        .lsb_first=(c.flags&SS_SPI_LSB_FIRST)!=0,.active_high=(c.flags&SS_SPI_CS_ACTIVE_HIGH)!=0,
        .max_hz=c.max_hz,.setup_us=c.setup_us,.hold_us=c.hold_us}};
    if(a733_spi_plan(port,c.max_hz,&a.plan))return -1;
    /* The engine's two resets are taken to clear within 64 module clocks each (bring_up). */
    const uint64_t resets=2u*64u*a.plan.divisor/24u;
    return os_owner_open_for(&owner,CALL_OPEN,&a,resets);
}
int ss_spi_open(unsigned port,const struct ss_spi_config *config){return spi_open(port,config,NULL);}
int ss_spi_claim(unsigned port,const struct ss_spi_config *config)
{
    const TaskHandle_t task=xTaskGetCurrentTaskHandle();
    return task?spi_open(port,config,task):-1;
}
int ss_spi_transfer(unsigned port,const uint8_t *tx,uint32_t tx_bytes,uint8_t *rx,uint32_t rx_bytes,uint32_t flags,
    uint32_t timeout_us)
{
    return ss_spi_transfer_until(port,tx,tx_bytes,rx,rx_bytes,flags,timeout_us,UINT64_MAX);
}
int ss_spi_transfer_until(unsigned port,const uint8_t *tx,uint32_t tx_bytes,uint8_t *rx,uint32_t rx_bytes,uint32_t flags,
    uint32_t timeout_us,uint64_t start_before_us)
{
    if(!routed(port)||(flags&~SS_SPI_DUPLEX)||!timeout_us||(!tx_bytes&&!rx_bytes))return -1;
    enum a733_spi_transfer_kind kind;
    if(flags&SS_SPI_DUPLEX){if(tx_bytes!=rx_bytes)return -1;kind=A733_SPI_FULL_DUPLEX;}
    else kind=!rx_bytes?A733_SPI_WRITE:!tx_bytes?A733_SPI_READ:A733_SPI_WRITE_READ;
    struct transfer_args a={port,{.kind=kind,.tx=tx,.rx=rx,.tx_bytes=tx_bytes,.rx_bytes=rx_bytes},timeout_us,start_before_us,
        xTaskGetCurrentTaskHandle()};
    return os_owner_call_for(&owner,CALL_TRANSFER,&a,timeout_us);
}
int ss_spi_info(unsigned port,struct ss_spi_info *info)
{
    const struct port *p=routed(port);
    if(!p||!info)return -1;
    *info=(struct ss_spi_info){port,p->open?p->plan.actual_hz:0,p->plan.clock_word,p->interrupts,p->transfers,
        p->fault,p->fault_detail};
    return 1;
}
int ss_spi_close(unsigned port)
{
    if(!routed(port))return -1;
    struct close_args a={port,xTaskGetCurrentTaskHandle()};
    return os_owner_call(&owner,CALL_CLOSE,&a);
}
