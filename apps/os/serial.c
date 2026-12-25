/* Serial class service (include/sunstone_serial.h, docs/designs/serial-class.md): the OS owner of the UART controllers
 * UART2 to UART6 and S_UART0 to S_UART1, in every image. The application gives the format, the receive ring's size and the
 * trace's at open; the board description says which ports exist and which reach the header.
 *
 * The device owner (apps/os/device-owner.h), one task on core 0 where the shared interrupts are routed, does every register
 * operation that is not a byte transfer, for all the ports in one queue: the application's open, close, control and the
 * start of a write are its calls. It takes the clock lease (and, in normal mode, the pin lease), brings the controller out
 * of reset, configures it through the one UART driver (drivers/uart/a733_uart.c), unmasks its interrupt, starts a write,
 * runs a diagnostic control and tears the port down. The bytes do not go through calls: the controller interrupt moves
 * them, reading the receive FIFO into the port's ring, writing the pending transmit span into the TX FIFO, stamping the
 * event with the system counter and waking tasks in ss_serial_wait. Applications read the ring and collect write results
 * without the owner. The owner has work of its own besides its calls, the time a write may take, so it serves its queue
 * with os_owner_next_until and sleeps on the precise timer to the earliest deadline of a write (sunstone_deadline). The owner calls
 * the driver only inside a kernel critical section, the interrupt handler calls it with the port live, so the driver
 * object needs no lock. The handler and everything it reaches are C built with -mgeneral-regs-only, which every OS image's C
 * sources get from sunstone-os-settings (checks/serial-irq-regs.py reads the linked image to show that no FP or vector
 * register is used on the path). The only waits on hardware bits are the microsecond settles at open and close (reset hold,
 * line-control update, transmitter empty), as in the I2C class. A port is held by this service from open until close, and
 * never touched otherwise.
 *
 * A port that fails after its first write is retained (FAULT) with its resources: its calls return -1, and a stop closes
 * the other ports and then reports it. One port's failure does not end the others, so the OS is not told of it before a stop. */
#ifdef SUNSTONE_SYSINFO
#include "os_obs_devices.h"
#endif
#include "os.h"
#include "os-task.h"
#include "sunstone_task_capacity.h"
#include "application.h"
#include "board.h"
#include "a733_uart.h"
#include "a733_uart_bus.h"
#include "a733_uart_stream.h"
#include "a733_clock_reference.h"
#include "device-owner.h"
#include "gicv3_spi.h"
#include "quiesce.h"
#include "sunstone_board.h"
#include "sunstone_deadline.h"
#include "sunstone_serial.h"
#include "sunstone_gpio.h"
#include "sunstone_crumb.h"
#include <stdatomic.h>
#include <string.h>

_Static_assert(sizeof(struct a733_uart_byte)==2,"scratch layout");
/* The deepest FIFO of the class's controllers (fifo_bytes in drivers/uart/a733_uart_bus.c: 256 bytes for UART2 to UART6,
 * 64 for S_UART0 and S_UART1): the interrupt's scratch holds one FIFO's bytes and their line status. */
#define FIFO_MAX 256u
#define CCU UINT32_C(0x02002000)
#define GICD UINT32_C(0x03400000)
#define OSC UINT32_C(0x07090160)
#define OWNER_BASE UINT64_C(0x5541525400000000)  /* "UART" in the high bytes; the port number is added */
#define BAUD_PPM 5000u
#define CLOCK_HZ 24000000u
#define CALL_US 20000u         /* an owner-side driver call under the critical section */
/* Register offsets (manual 18.10.5) that the diagnostics read directly. */
#define REG_IER 0x04u
#define REG_LCR 0x0cu
#define REG_MCR 0x10u
#define REG_USR 0x7cu
#define REG_HALT 0xa4u
#define LSR_TEMT 0x40u

/* The phases are the numbers the observation reports (apps/os/obs-devices.c). OPENING and CLOSING are the owner's alone, a
 * port's readers and the interrupt see only that it is not OPEN. */
enum phase { CLOSED, OPENING, OPEN, CLOSING, FAULT };
#define TX_FREE A733_STREAM_TX_FREE
#define TX_SENDING A733_STREAM_TX_SENDING
#define TX_TAIL A733_STREAM_TX_TAIL
#define TX_DONE A733_STREAM_TX_DONE
/* First failure of a port, for the evidence record: the step in the low byte, a detail above. */
enum fault_step { F_NONE, F_PARENT=1, F_CLOCK, F_GATE, F_PINS, F_RESET, F_BEGIN, F_MODE, F_GIC, F_CLOSE_GIC, F_CLOSE_LINE,
    F_CLOSE_GATE, F_CLOSE_PINS, F_CLOSE_CLOCK, F_ISR, F_TX, F_CONTROL, F_MEMORY };

struct port {
#ifdef SUNSTONE_SYSINFO
    struct os_obs_device obs;
#endif
    unsigned yield;   /* the early wake readied a task on this core: yield when the handler ends */
    const struct a733_uart_port_data *data;
    const struct sunstone_serial_route *route;
    struct gicv3_spi gic;
    a733_clock_mask_t scope,shared;
    struct a733_uart uart;
    struct a733_uart_format wire;
    struct a733_clock_token clock;
    struct a733_pin_lease_banked pins;
    struct a733_pin_request_banked requests[2];
    atomic_uint phase,live;
    struct ss_serial_format format;
    uint32_t fault,fault_detail,inherited_bgr,inherited_parent;
    struct a733_uart_stream stream;   /* the interrupt's work: receive ring, write, trace (drivers/uart/a733_uart_stream.c) */
    uint64_t tx_deadline_us;          /* owner and IRQ run on core 0 */
    atomic_uint rs485;                /* reserved from the idle check through driver release */
    atomic_uint strays;
    /* The receive ring and the trace, which the application reads: memory the OS takes at open, held until close. */
    uint8_t *memory;
    struct a733_uart_byte scratch[FIFO_MAX];   /* the interrupt's copy of one FIFO, which only EL1 touches */
};
static struct port ports[A733_UART_PORT_COUNT];
static struct os_owner owner;
static StaticTask_t owner_tcb;
SS_LINKED_TASKS(serial, owner_tcb);
/* The ports the board description lists, and those of them it routes to header pins (os_serial_pins). */
static unsigned offered_mask,pinned_mask;

/* The driver's register and time callbacks: the port's own registers, and the system counter in microseconds. */
static int uart_read(void *c,uintptr_t a,uint32_t *v){(void)c;*v=os_owner_rd(a);return 1;}
static int uart_write(void *c,uintptr_t a,uint32_t v){(void)c;os_owner_wr(a,v);return 1;}
static int uart_now(void *c,uint64_t *t){(void)c;*t=ss_counter_ticks()/24u;return 1;}
static const struct a733_uart_ops uart_ops={uart_read,uart_write,uart_now};
static uint64_t counter_us(void){return ss_counter_ticks()/24u;}

/* --- the routes ---------------------------------------------------------------------------------------------------- */
static const struct sunstone_serial_route *route_of(unsigned port)
{
    const struct sunstone_board_description *board=sunstone_board_orangepi_zero3w();
    for(size_t i=0;i<board->serial_route_count;++i)if(board->serial_routes[i].port==port)return &board->serial_routes[i];
    return NULL;
}
static a733_clock_mask_t scope_of(unsigned port)
{
    switch(port){
    case 2:return A733_CLOCK_UART2;
    case 3:return A733_CLOCK_UART3;
    case 4:return A733_CLOCK_UART4;
    case 5:return A733_CLOCK_UART5;
    case 6:return A733_CLOCK_UART6;
    case 7:return A733_CLOCK_S_UART0;
    case 8:return A733_CLOCK_S_UART1;
    default:return 0;
    }
}
/* The wire format of an open request, planned and validated; 0 if the controller cannot make it. */
static int wire_format(const struct port *p,const struct ss_serial_format *f,struct a733_uart_format *out)
{
    struct a733_uart_plan plan;
    *out=(struct a733_uart_format){p->data->port,f->data_bits,f->stop_half_bits,f->parity,0,CLOCK_HZ,f->baud,BAUD_PPM};
    return a733_uart_plan(out,&plan)==1;
}
/* The ports of the board description, and the header pins of each one routed there, before the pin manager exists. The
 * service touches a port's pins only between a normal-mode open and its close; loopback takes none. Declaring a pin only
 * lets an owner lease it: where another class routes the same header pin, whichever opens first holds its lease and the
 * other's open is refused by the pin manager until that lease is released. */
int os_serial_pins(struct a733_pin_handoff *pins)
{
    if(!pins)return 0;
    const struct sunstone_board_description *board=sunstone_board_orangepi_zero3w();
    for(size_t i=0;i<board->serial_route_count;++i){
        const struct sunstone_serial_route *r=&board->serial_routes[i];
        const struct a733_uart_port_data *data=a733_uart_port_data(r->port);
        if(r->port<2||r->port>=A733_UART_PORT_COUNT||(offered_mask&(1u<<r->port))||!data||!scope_of(r->port)||
           data->fifo_bytes>FIFO_MAX)return 0;
        offered_mask|=1u<<r->port;
        if(!r->function)continue;
        const uint32_t mask=(UINT32_C(1)<<r->tx_pin)|(UINT32_C(1)<<r->rx_pin);
        pins->authorized[r->bank]|=mask;
        pinned_mask|=1u<<r->port;
    }
    return 1;
}
/* The memory of an open: the receive ring, then the trace. */
static uint64_t memory_bytes(const struct ss_serial_format *f)
{return (uint64_t)f->rx_bytes+(uint64_t)f->trace*sizeof(struct ss_serial_event);}

/* --- failure and waiting -------------------------------------------------------------------------------------------- */
/* A refused operation can record a fault and return to CLOSED. Interrupts
 * also report failures; the observer copies the two fault words as a pair. */
static void note(struct port *p,unsigned step,uint32_t detail)
{
    if(!p->fault){
        p->fault=step;p->fault_detail=detail;
#ifdef SUNSTONE_SYSINFO
        os_obs_port_fault(&p->obs,step,detail);
#endif
    }
}
static void fail(struct port *p,unsigned step,uint32_t detail)
{
    note(p,step,detail);
    atomic_store_explicit(&p->live,0,memory_order_release);
    atomic_store_explicit(&p->phase,FAULT,memory_order_release);
}
/* --- interrupt ------------------------------------------------------------------------------------------------------ */
/* The first byte may already have readied a task on this core, even if
 * the rest of the drain faults or has nothing left to report. */
static void irq_end(struct port *p,int notify)
{
    BaseType_t woken=pdFALSE;
    _Static_assert(sizeof(woken)==sizeof(long),"BaseType_t is long");
    if(notify)os_application_serial_changed_from_isr((long *)&woken);
    if(p->yield){p->yield=0;woken=!pdFALSE;}
    if(woken)portYIELD_FROM_ISR(woken);
}
/* An interrupt cause the stream could not serve retains the port: the line is masked, the first failure recorded and the
 * application woken. */
static void isr_fault(struct port *p,int state)
{
    (void)gicv3_spi_mask(&p->gic);
    fail(p,F_ISR,(uint32_t)state&0xff);
    /* A retained port no longer participates in write expiry. Return its borrowed buffer now. */
    a733_uart_stream_write_end(&p->stream,SS_SERIAL_TX_FAULT);
    /* The owner reports the fault (report_faults). */
    os_owner_notify_from_isr(&owner);
    irq_end(p,1);
}
/* A trace entry or the first RX byte is visible while the drain continues. */
static void early_wake(void *context)
{
    struct port *p=context;
    BaseType_t woken=pdFALSE;
    os_application_serial_changed_from_isr((long *)&woken);
    if(woken)p->yield=1;
}
static void irq(unsigned n)
{
    struct port *p=&ports[n];
    const uint64_t ticks=ss_counter_ticks();
    if(!atomic_load_explicit(&p->live,memory_order_acquire)){
        /* Not ours to serve: never leave a level line unserved. */
        atomic_fetch_add_explicit(&p->strays,1,memory_order_relaxed);
        (void)gicv3_spi_mask(&p->gic);
        return;
    }
    /* A different port can keep the owner busy past this deadline. Never start another
     * FIFO fill in a late interrupt, even if the GPIO owner has already disabled the bus. */
    const int expired=(p->uart.ier&2u)&&ticks/24u>=p->tx_deadline_us&&
        a733_uart_stream_write_end(&p->stream,SS_SERIAL_TX_TIMEOUT);
    if(expired&&a733_uart_tx_irq(&p->uart,0,ticks/24u+CALL_US)!=A733_UART_READY){isr_fault(p,p->uart.state);return;}
    const int event=a733_uart_stream_irq(&p->stream,ticks);
    if(event<0){isr_fault(p,p->uart.state);return;}
    irq_end(p,event||expired);
}
void os_serial_irq_uart2(void){irq(2);}
void os_serial_irq_uart3(void){irq(3);}
void os_serial_irq_uart4(void){irq(4);}
void os_serial_irq_uart5(void){irq(5);}
void os_serial_irq_uart6(void){irq(6);}
void os_serial_irq_s_uart0(void){irq(7);}
void os_serial_irq_s_uart1(void){irq(8);}

/* --- owner: open ---------------------------------------------------------------------------------------------------- */
/* The parent clock must be what the driver's divisor assumes: 24 MHz with no divider. APB_UART takes source 0 and divider 0
 * (the normalized 24 MHz reference). APBS1 takes source 0 (the raw 24 MHz oscillator) or source 4 (SYS_CLK24M, the normalized
 * reference, which the boot code leaves selected: the same two sources apps/os/i2c.c accepts for S_TWI2). The register is
 * read before the lease and compared after it. */
static int parent_valid(struct port *p)
{
    const uint32_t v=os_owner_rd(p->data->parent_register),osc=os_owner_rd(OSC);
    p->inherited_parent=v;
    if(v&UINT32_C(0x0300001f))return 0;
    const uint32_t source=v>>24;
    if(p->data->parent==A733_UART_PARENT_APB_UART)return source==0&&a733_clock_ref24_valid(osc,os_owner_rd(CCU));
    if(source==4)return a733_clock_ref24_valid(osc,os_owner_rd(CCU));
    return source==0&&(osc&(UINT32_C(1)<<28|UINT32_C(2)))==(UINT32_C(1)<<28|UINT32_C(2))&&a733_clock_dcxo_hz(osc)==CLOCK_HZ;
}
/* Poll a condition at short intervals on the precise timer, to a deadline. The conditions are controller bits that settle
 * within microseconds and raise no interrupt. */
#define SETTLE(condition,p,deadline) os_owner_settle(condition,(p),(deadline),20)
static int configured(void *port)
{
    struct port *const p=port;
    if(a733_uart_poll(&p->uart)<0||p->uart.state==A733_UART_FAULT)return 1;   /* stop waiting; the caller checks the state */
    return p->uart.state==A733_UART_READY;
}
static int tx_idle(struct port *p)
{
    uint32_t lsr=0;
    if(a733_uart_line_status(&p->uart,counter_us()+CALL_US,&lsr)!=A733_UART_READY)return -1;
    return (lsr&LSR_TEMT)!=0;
}
static int line_idle(void *port){return tx_idle(port)!=0;}
static int drained(void *port)
{
    struct port *const p=port;
    const int s=a733_uart_poll(&p->uart);
    return s==A733_UART_DRAINED||s==A733_UART_FAULT||s<0;
}
/* How far an open got, and so how far a teardown must go back. */
enum stage { S_NONE, S_CLOCK, S_PINS, S_GATE, S_RESET, S_UART, S_IRQ };
/* Undo an open, or close a port, back to the leases: the interrupt masked, the FIFOs empty and the line idle, the
 * controller reset and its gate closed, the pins and the clock returned. A step that fails leaves the port retained
 * (FAULT) with its resources; 1 when the port is CLOSED. */
static int teardown(struct port *p,enum stage stage)
{
    struct a733_uart *u=&p->uart;
    const uint64_t wall=os_owner_now_us()+50000;
    if(stage>=S_IRQ){
        atomic_store_explicit(&p->live,0,memory_order_release);
        if(!os_owner_gic_disable(&p->gic)){fail(p,F_CLOSE_GIC,0);return 0;}
    }
    if(stage>=S_UART&&u->state==A733_UART_READY){
        /* Release a held transmitter, empty the FIFOs, let the character in the shift register finish, empty them again
         * (in loopback the last character lands in the receive FIFO), then the driver's drain proof. */
        int s=A733_UART_READY;
        taskENTER_CRITICAL();
        s=a733_uart_hold_tx(u,0,counter_us()+CALL_US);
        if(s==A733_UART_READY)s=a733_uart_tx_irq(u,0,counter_us()+CALL_US);
        if(s==A733_UART_READY)s=a733_uart_flush(u,counter_us()+CALL_US);
        taskEXIT_CRITICAL();
        if(s!=A733_UART_READY||!SETTLE(line_idle,p,wall)){fail(p,F_CLOSE_LINE,(uint32_t)s);return 0;}
        taskENTER_CRITICAL();
        s=a733_uart_flush(u,counter_us()+CALL_US);
        if(s==A733_UART_READY)s=a733_uart_drain(u,counter_us()+CALL_US);
        taskEXIT_CRITICAL();
        if(s<0||s==A733_UART_FAULT||(s==A733_UART_DRAINING&&!SETTLE(drained,p,wall))||u->state!=A733_UART_DRAINED)
            {fail(p,F_CLOSE_LINE,0x100u|(uint32_t)u->state);return 0;}
    }
    if(stage>=S_RESET){
        if(!os_owner_update(p->data->bgr,p->data->reset,0)){fail(p,F_CLOSE_GATE,os_owner_rd(p->data->bgr));return 0;}
        os_owner_sleep_us(10);
    }
    if(stage>=S_GATE&&!os_owner_update(p->data->bgr,p->data->gate|p->data->reset,0)){
        fail(p,F_CLOSE_GATE,os_owner_rd(p->data->bgr));return 0;}
    if(stage>=S_PINS&&(p->format.mode==SS_SERIAL_NORMAL)&&!os_owner_pins_release(&p->pins)){fail(p,F_CLOSE_PINS,0);return 0;}
    if(stage>=S_CLOCK&&!os_owner_clock_release(&p->clock)){fail(p,F_CLOSE_CLOCK,0);return 0;}
    atomic_store_explicit(&p->live,0,memory_order_release);
    atomic_store_explicit(&p->stream.tx_state,TX_FREE,memory_order_release);
    /* No interrupt can reach the ring any more: the line is masked and the controller is in reset. */
    if(p->memory){(void)os_memory_held_release(p->memory);p->memory=NULL;}
    atomic_store_explicit(&p->phase,CLOSED,memory_order_release);
    return 1;
}
/* An open that cannot finish is undone: the port returns to CLOSED with the first failure recorded, and the open returns
 * -1. Only a teardown that itself fails retains the port. */
static void abandon(struct port *p,enum stage stage,unsigned step,uint32_t detail)
{
    note(p,step,detail);
    (void)teardown(p,stage);
}
#define ABANDON(step,detail) do{abandon(p,stage,(step),(detail));return;}while(0)
static void open_port(struct port *p,unsigned n)
{
    atomic_store_explicit(&p->phase,OPENING,memory_order_release);
    enum stage stage=S_NONE;
    const uint64_t owner_id=OWNER_BASE+n+1,wall=os_owner_now_us()+50000;
    const int normal=p->format.mode==SS_SERIAL_NORMAL;
    /* The ring and the trace first: the application reads them, so they come from the ledger mapped for it. They are mapped read-write:
     * the controller interrupt writes them from core 0, where it can interrupt an application task whose address space is the current
     * one, and an EL0 read-only mapping is read-only to EL1 as well (the application is trusted, docs/memory-protection.md). */
    void *memory=NULL;
    if(os_memory_held_acquire(memory_bytes(&p->format),SS_MEMORY_READ|SS_MEMORY_WRITE,&memory)!=SS_MEMORY_OK)ABANDON(F_MEMORY,0);
    p->memory=memory;
    if(!parent_valid(p))ABANDON(F_PARENT,os_owner_rd(p->data->parent_register));
    if(!os_owner_clock(owner_id,p->shared,p->scope,&p->clock))ABANDON(F_CLOCK,0);
    stage=S_CLOCK;
    if(os_owner_rd(p->data->parent_register)!=p->inherited_parent)ABANDON(F_PARENT,os_owner_rd(p->data->parent_register));
    /* The exclusive clock lease makes the controller this owner's. Whatever a boot stage left running in it is stopped:
     * gate closed and reset asserted, so the bring-up below starts it from its reset state. */
    p->inherited_bgr=os_owner_rd(p->data->bgr);
    const uint32_t both=p->data->gate|p->data->reset;
    if(!os_owner_update(p->data->bgr,both,0))ABANDON(F_GATE,p->inherited_bgr);
    /* The interrupt line stays masked and unpended until the controller is configured. */
    if(!os_owner_gic_disable(&p->gic))ABANDON(F_GIC,0);
    if(normal){
        /* The header pins, from whatever they hold, to the UART function. Loopback takes none. */
        const struct sunstone_serial_route *rp=p->route;
        const unsigned pin[2]={rp->tx_pin,rp->rx_pin};
        for(unsigned i=0;i<2;++i)
            p->requests[i]=(struct a733_pin_request_banked){.bank=rp->bank,.pin=pin[i],
                .desired={.function=rp->function,.pull=1,.drive=0}};
        int retained;
        if(!os_owner_pins(owner_id,p->requests,2,&p->pins,&retained)){
            /* A lease the pin manager could not complete is retained by it, and so by this port. */
            if(retained){fail(p,F_PINS,1);return;}
            ABANDON(F_PINS,0);
        }
        stage=S_PINS;
    }
    /* Gate on with reset still asserted, a hold, then reset released (the sequence of the platform binding). */
    const int gated=os_owner_update(p->data->bgr,both,p->data->gate);
    stage=S_GATE;
    if(!gated)ABANDON(F_GATE,os_owner_rd(p->data->bgr));
    os_owner_sleep_us(10);
    const int released=os_owner_update(p->data->bgr,both,both);
    stage=S_RESET;
    if(!released)ABANDON(F_RESET,os_owner_rd(p->data->bgr));
    /* Controller configuration: divisor, line control and FIFOs, then the interrupt enables the driver sets at READY. */
    p->uart=(struct a733_uart){0};
    int s=a733_uart_begin(&p->uart,&uart_ops,p,&p->wire,counter_us()+CALL_US*5);
    if(s<0||s==A733_UART_FAULT)ABANDON(F_BEGIN,(uint32_t)s&0xff);
    stage=S_UART;
    while(p->uart.state==A733_UART_CONFIGURING){
        if(!SETTLE(configured,p,wall))ABANDON(F_BEGIN,0x100u);
    }
    if(p->uart.state!=A733_UART_READY)ABANDON(F_BEGIN,0x200u|(uint32_t)p->uart.state);
    if(!normal){
        s=a733_uart_mode(&p->uart,A733_UART_MODE_LOOPBACK,counter_us()+CALL_US);
        if(s!=A733_UART_READY||p->uart.mode!=A733_UART_MODE_LOOPBACK)ABANDON(F_MODE,(uint32_t)s&0xff);
    }
    /* The interrupt: live first, then the line (which the teardown masks from here on). */
    a733_uart_stream_init(&p->stream,&p->uart,p->memory,p->format.rx_bytes,p->scratch,
        p->format.trace?(struct ss_serial_event *)(p->memory+p->format.rx_bytes):NULL,p->format.trace);
    p->stream.early=early_wake;p->stream.early_context=p;p->yield=0;
    atomic_store_explicit(&p->live,1,memory_order_release);
    stage=S_IRQ;
    if(!os_owner_gic_enable(&p->gic))ABANDON(F_GIC,0x100u);
    atomic_store_explicit(&p->phase,OPEN,memory_order_release);
}

/* --- owner: transfers, diagnostics, close --------------------------------------------------------------------------- */
/* End the write in flight, whatever its state: the interrupt is disarmed inside the critical section, so none can end it
 * at the same moment. The application waits for the result in ss_serial_wait: it is woken. */
static void finish_write(struct port *p,int32_t status)
{
    taskENTER_CRITICAL();
    if(a733_uart_stream_write_end(&p->stream,status))(void)a733_uart_tx_irq(&p->uart,0,counter_us()+CALL_US);
    taskEXIT_CRITICAL();
    os_application_serial_changed();
}
/* Start a write: 1 started, 0 the port has a write or an uncollected result, -1 refused. */
static int start_write(struct port *p,const void *data,uint32_t length,uint32_t timeout_us,uint64_t until)
{
    if(atomic_load_explicit(&p->stream.tx_state,memory_order_acquire)!=TX_FREE)return 0;
    taskENTER_CRITICAL();
    const uint64_t ticks=ss_counter_ticks();
    if(until&&ticks/24u>=until){taskEXIT_CRITICAL();return -1;}
    p->tx_deadline_us=until?until:ticks/24u+timeout_us;
    const int s=a733_uart_stream_write(&p->stream,data,length,ticks);
    taskEXIT_CRITICAL();
    if(s!=A733_UART_READY){
        note(p,F_TX,(uint32_t)s&0xff);
        finish_write(p,SS_SERIAL_TX_FAULT);
    }
    return 1;
}
static int run_control(struct port *p,unsigned op,uint32_t arg,struct ss_serial_state *out)
{
    struct a733_uart *u=&p->uart;
    const uint64_t deadline=counter_us()+CALL_US;
    struct ss_serial_state st={0};
    int s=A733_UART_READY;
    taskENTER_CRITICAL();
    switch(op){
    case SS_SERIAL_RX_IRQ:s=a733_uart_rx_irq(u,arg,deadline);break;
    case SS_SERIAL_HOLD_TX:s=a733_uart_hold_tx(u,arg,deadline);break;
    case SS_SERIAL_FLUSH:
        s=a733_uart_flush(u,deadline);
        a733_uart_stream_discard(&p->stream);
        break;
    case SS_SERIAL_SAMPLE:{
        unsigned tx=0,rx=0;
        s=a733_uart_levels(u,deadline,&tx,&rx)==1?A733_UART_READY:-1;
        if(s==A733_UART_READY)s=a733_uart_line_status(u,deadline,&st.lsr);
        st.tx_level=tx;st.rx_level=rx;
        st.usr=os_owner_rd(p->data->base+REG_USR);st.lcr=os_owner_rd(p->data->base+REG_LCR);
        st.mcr=os_owner_rd(p->data->base+REG_MCR);st.ier=os_owner_rd(p->data->base+REG_IER);
        st.halt=os_owner_rd(p->data->base+REG_HALT);st.line_errors=u->errors;
        break;}
    case SS_SERIAL_TRACE_CLEAR:
        a733_uart_stream_trace_clear(&p->stream);
        break;
    default:s=-1;break;
    }
    taskEXIT_CRITICAL();
    if(s==A733_UART_FAULT)note(p,F_CONTROL,op);
    if(out)*out=st;
    return s==A733_UART_READY?1:-1;
}
static int close_port(struct port *p)
{
    atomic_store_explicit(&p->phase,CLOSING,memory_order_release);
    const unsigned t=atomic_load_explicit(&p->stream.tx_state,memory_order_acquire);
    if(t==TX_SENDING||t==TX_TAIL)finish_write(p,SS_SERIAL_TX_TIMEOUT);
    return teardown(p,S_IRQ);
}

/* --- the owner's calls ----------------------------------------------------------------------------------------------- */
enum { CALL_OPEN, CALL_WRITE, CALL_RS485_BEGIN, CALL_TX_IDLE, CALL_CONTROL, CALL_CLOSE };
struct call {
    unsigned port;
    const struct ss_serial_format *format;
    struct a733_uart_format wire;
    const void *data;
    uint32_t length,timeout_us,arg;
    uint64_t until;
    struct ss_serial_state *state;
};
static void observe(struct port *p)
{
#ifdef SUNSTONE_SYSINFO
    os_obs_port_state(&p->obs,atomic_load_explicit(&p->phase,memory_order_acquire));
#else
    (void)p;
#endif
}
static int run(unsigned op,const struct call *c)
{
    struct port *p=&ports[c->port];
    const unsigned phase=atomic_load_explicit(&p->phase,memory_order_acquire);
    switch(op){
    case CALL_OPEN:
        if(phase==OPEN)return memcmp(&p->format,c->format,sizeof p->format)?-1:1;
        if(phase!=CLOSED)return -1;
        p->format=*c->format;p->wire=c->wire;
        open_port(p,c->port);
        return atomic_load_explicit(&p->phase,memory_order_acquire)==OPEN?1:-1;
    case CALL_WRITE:
        if(phase!=OPEN)return -1;
        if(!c->until&&atomic_load_explicit(&p->rs485,memory_order_acquire))return 0;
        return start_write(p,c->data,c->length,c->timeout_us,c->until);
    case CALL_RS485_BEGIN:
        if(atomic_load_explicit(&p->rs485,memory_order_acquire))return -1;
        /* fall through */
    case CALL_TX_IDLE:{
        if(phase!=OPEN||p->format.mode!=SS_SERIAL_NORMAL||
           atomic_load_explicit(&p->stream.tx_state,memory_order_acquire)!=TX_FREE)return -1;
        taskENTER_CRITICAL();
        const int idle=tx_idle(p);
        if(idle==1&&op==CALL_RS485_BEGIN)atomic_store_explicit(&p->rs485,1,memory_order_release);
        taskEXIT_CRITICAL();
        return idle;}
    case CALL_CONTROL:
        return phase==OPEN&&p->format.mode==SS_SERIAL_LOOPBACK?run_control(p,c->arg>>16,c->arg&0xffff,c->state):-1;
    case CALL_CLOSE:
        if(phase==CLOSED)return 1;
        if(phase!=OPEN||atomic_load_explicit(&p->rs485,memory_order_acquire))return -1;
        return close_port(p)?1:-1;
    default:return -1;
    }
}
static int dispatch(unsigned op,void *arg)
{
    const struct call *c=arg;
    const int r=run(op,c);
    observe(&ports[c->port]);
    return r;
}
/* A stop closes every open port. A port that could not be closed, or had failed, stays as it is, and the first of them
 * is the stop's record: its number, its first failure and that failure's detail. */
static int close_all(void)
{
    int all=1;
    for(unsigned n=0;n<A733_UART_PORT_COUNT;++n){
        struct port *p=&ports[n];
        if(!(offered_mask&(1u<<n)))continue;
        if(atomic_load_explicit(&p->phase,memory_order_acquire)==OPEN)(void)close_port(p);
        observe(p);
        if(atomic_load_explicit(&p->phase,memory_order_acquire)==FAULT){
            if(all)(void)os_quiesce_fault(&owner.quiesce,SUNSTONE_CRUMB_FAIL_RETURN|SUNSTONE_CRUMB_FAIL_BOARD<<12|0x951,
                n|p->fault<<8|p->fault_detail<<16,SUNSTONE_CRUMB_HERE());
            all=0;
        }
    }
    return all?1:-1;
}
/* A port that failed (an interrupt cause the stream could not serve, or a step that left its resources held) is
 * unavailable: its service reports it once (os_owner_fault). */
static void report_faults(void)
{
    for(unsigned n=0;n<A733_UART_PORT_COUNT;++n){
        struct port *p=&ports[n];
        if((offered_mask&(1u<<n))&&atomic_load_explicit(&p->phase,memory_order_acquire)==FAULT)
            os_owner_fault(&owner,p->fault,p->fault_detail);
    }
}
/* Ends the writes whose time is up; when the earliest of the others ends, or OS_NO_DEADLINE_US with none. */
static uint64_t expire_writes(void)
{
    uint64_t next=OS_NO_DEADLINE_US;
    for(unsigned n=0;n<A733_UART_PORT_COUNT;++n){
        struct port *p=&ports[n];
        if(!(offered_mask&(1u<<n))||atomic_load_explicit(&p->phase,memory_order_acquire)!=OPEN)continue;
        const unsigned t=atomic_load_explicit(&p->stream.tx_state,memory_order_acquire);
        if(t!=TX_SENDING&&t!=TX_TAIL)continue;
        if(os_owner_now_us()>=p->tx_deadline_us)finish_write(p,SS_SERIAL_TX_TIMEOUT);
        else if(p->tx_deadline_us<next)next=p->tx_deadline_us;
    }
    return next;
}
/* The owner has work of its own between calls: a write that outlives its time fails at that time, with no call to carry it. */
void os_serial_task(void *unused)
{
    (void)unused;
    os_owner_begin(&owner);
    for(int stop;;){
        struct os_owner_call *const call=os_owner_next_until(&owner,expire_writes(),&stop);
        if(call)os_owner_finish(call,dispatch(os_owner_call_op(call),os_owner_call_arg(call)));
        else if(stop)os_owner_closed(&owner,close_all());
        report_faults();
    }
}

/* Every image starts the owner: it touches no controller until an open, and sleeps on its notification until then. */
int os_serial_start(void)
{
    /* The longest call is the open or the close (device-owner.h bound_us): the leases of the clock and the pins and their
     * return, the register-lock updates, the driver's calls (CALL_US each, nine at most between begin, mode and the
     * flushes) and the teardown's two settles of 50 ms, which a failed open runs too. A write's own time is its timeout,
     * which runs after the call has returned (expire_writes). */
    owner.bound_us=4u*OS_OWNER_LEASE_US+8u*OS_OWNER_LOCK_US+9u*CALL_US+2u*50000u;
    if(!os_owner_register(&owner,OS_QUIESCE_SERIAL,OS_SERVICE_SERIAL))return 0;
    for(unsigned n=0;n<A733_UART_PORT_COUNT;++n){
        if(!(offered_mask&(1u<<n)))continue;
        struct port *p=&ports[n];
        p->data=a733_uart_port_data(n);p->route=route_of(n);p->scope=scope_of(n);
        p->shared=p->data->parent==A733_UART_PARENT_APB_UART?A733_CLOCK_APB_UART:A733_CLOCK_APBS1;
        p->gic=(struct gicv3_spi){GICD,p->data->intid};
    }
    owner.priority=OS_PRIORITY_SERIAL;
    owner.task=os_guarded_task_create_affinity(os_serial_task,"os-serial",4096,NULL,owner.priority, &owner_tcb,1);
    return owner.task!=NULL;
}

/* --- application calls ---------------------------------------------------------------------------------------------- */
static struct port *port_of(unsigned n){return n<A733_UART_PORT_COUNT&&(offered_mask&(1u<<n))?&ports[n]:NULL;}
/* The class's hardware is per port: the first open of a port starts the service. */
static int call(unsigned op,struct call c)
{
    return op==CALL_OPEN?os_owner_open(&owner,op,&c):os_owner_call(&owner,op,&c);
}
int ss_serial_open(unsigned n,const struct ss_serial_format *f)
{
    struct port *p=port_of(n);
    struct a733_uart_format wire;
    if(!p||!f||f->mode>SS_SERIAL_LOOPBACK||(f->mode==SS_SERIAL_NORMAL&&!(pinned_mask&(1u<<n)))||!f->baud||
       !a733_uart_stream_rx_valid(f->rx_bytes)||f->trace>(UINT64_MAX-f->rx_bytes)/sizeof(struct ss_serial_event)||
       !wire_format(p,f,&wire))return -1;
    return call(CALL_OPEN,(struct call){.port=n,.format=f,.wire=wire});
}
int ss_serial_write(unsigned n,const void *data,uint32_t length,uint32_t timeout_us)
{
    if(!port_of(n)||!data||!length||!timeout_us)return -1;
    return call(CALL_WRITE,(struct call){.port=n,.data=data,.length=length,.timeout_us=timeout_us});
}
static int write_result(struct port *p,struct ss_serial_tx_result *out,unsigned rs485)
{
    if(!p||!out)return -1;
    if(atomic_load_explicit(&p->rs485,memory_order_acquire)!=rs485)return -1;
    const unsigned t=atomic_load_explicit(&p->stream.tx_state,memory_order_acquire);
    if(t!=TX_DONE)return t==TX_FREE?-1:0;
    /* A caller that began polling before the reservation can see its completion. */
    taskENTER_CRITICAL();
    const int ready=atomic_load_explicit(&p->rs485,memory_order_acquire)==rs485&&
                    atomic_load_explicit(&p->stream.tx_state,memory_order_acquire)==TX_DONE;
    if(ready){
        *out=p->stream.tx_result;
        atomic_store_explicit(&p->stream.tx_state,TX_FREE,memory_order_release);
    }
    taskEXIT_CRITICAL();
    return ready?1:-1;
}
int ss_serial_write_result(unsigned n,struct ss_serial_tx_result *out)
{
    return write_result(port_of(n),out,0);
}
int ss_serial_rs485_write(unsigned n,unsigned enable,const void *data,uint32_t length,uint32_t timeout_us)
{
    const uint64_t until=counter_us()+timeout_us;
    const struct call c={.port=n,.data=data,.length=length,.until=until};
    struct port *p=port_of(n);
    if(!p||!data||!length||!timeout_us||call(CALL_RS485_BEGIN,c)!=1)return -1;
    const int enabled=ss_gpio_write_until(enable,1,until)==1;
    int idle=-1;
    if(enabled&&call(CALL_WRITE,c)==1){
        /* Only the owner or IRQ can end the buffer loan. Both wake us, even on timeout or fault. */
        struct ss_serial_tx_result result;
        for(;;){
            const uint32_t seen=ss_serial_events();
            const int done=write_result(p,&result,1);
            if(done){
                if(done==1&&result.status==SS_SERIAL_TX_OK)idle=0;
                break;
            }
            const uint64_t now=counter_us();
            /* After expiry the owner may still need to disarm the IRQ and return the loan. */
            ss_serial_wait(seen,now<until?(uint32_t)(until-now):timeout_us);
        }
        /* At 24 MHz each half bit takes 8 divisor clocks. The first IRQ
         * precedes the first write. Skip premature queries, but only TEMT
         * proves the last stop bit left the shifter. A refill gap or a slow
         * shifter can make the actual end later. */
        if(!idle){
            const uint64_t half_bits=2u+2u*p->format.data_bits+(p->format.parity?2u:0u)+p->format.stop_half_bits;
            const uint64_t ticks=half_bits*8u*p->uart.plan.divisor*length;
            const uint64_t end=(result.first_ticks+ticks+23u)/24u;
            if(counter_us()<end&&!ss_sleep_until(end<until?end:until))idle=-1;
        }
        while(!idle&&counter_us()<until){
            idle=call(CALL_TX_IDLE,c);
            const uint64_t next=counter_us()+20;
            if(!idle&&!ss_sleep_until(next<until?next:until))break;
        }
    }
    const int ok=enabled&&ss_gpio_write(enable,0)==1&&idle==1&&counter_us()<until;
    atomic_store_explicit(&p->rs485,0,memory_order_release);
    os_application_serial_changed();
    return ok?1:-1;
}
int ss_serial_read(unsigned n,void *buffer,uint32_t capacity)
{
    struct port *p=port_of(n);
    if(!p||(!buffer&&capacity)||atomic_load_explicit(&p->phase,memory_order_acquire)!=OPEN)return -1;
    return (int)a733_uart_stream_read(&p->stream,buffer,capacity);
}
int ss_serial_event(unsigned n,uint32_t index,struct ss_serial_event *event)
{
    struct port *p=port_of(n);
    if(!p||!event||atomic_load_explicit(&p->phase,memory_order_acquire)!=OPEN)return -1;
    if(index>=atomic_load_explicit(&p->stream.events,memory_order_acquire))return 0;
    *event=p->stream.trace[index];
    return 1;
}
int ss_serial_info(unsigned n,struct ss_serial_info *info)
{
    struct port *p=port_of(n);
    if(!p||!info)return -1;
    *info=(struct ss_serial_info){.port=n,.mode=p->format.mode,.baud_request=p->format.baud,.baud_actual=p->uart.plan.actual_baud,
        .divisor=p->uart.plan.divisor,.fifo_bytes=p->data->fifo_bytes,.gic_intid=p->data->intid,.plan_fcr=p->uart.plan.fcr,
        .plan_lcr=p->uart.plan.lcr,.plan_mcr=p->uart.plan.mcr,.interrupts=p->stream.interrupts,.spurious=p->stream.spurious,
        .strays=atomic_load_explicit(&p->strays,memory_order_relaxed),.line_errors=p->uart.errors,.rx_dropped=p->stream.rx_dropped,
        .events=atomic_load_explicit(&p->stream.events,memory_order_relaxed),
        .events_dropped=atomic_load_explicit(&p->stream.events_dropped,memory_order_relaxed),.fault=p->fault,.fault_detail=p->fault_detail};
    memcpy(info->cause,p->stream.cause,sizeof(info->cause));
    return 1;
}
int ss_serial_control(unsigned n,unsigned op,uint32_t arg,struct ss_serial_state *state)
{
    if(!port_of(n)||op<SS_SERIAL_RX_IRQ||op>SS_SERIAL_TRACE_CLEAR||(op==SS_SERIAL_SAMPLE&&!state)||arg>0xffff)return -1;
    return call(CALL_CONTROL,(struct call){.port=n,.arg=op<<16|arg,.state=state});
}
int ss_serial_close(unsigned n)
{
    struct port *p=port_of(n);
    if(!p)return -1;
    if(atomic_load_explicit(&p->phase,memory_order_acquire)==CLOSED)return 1;
    return call(CALL_CLOSE,(struct call){.port=n});
}

#ifdef SUNSTONE_SYSINFO
int os_serial_obs_start(void)
{
    for(unsigned i=0;i<A733_UART_PORT_COUNT;++i){
        if(!os_obs_device_register(&ports[i].obs,a733_uart_port_data(i)->name,OS_OBS_SERIAL,
                                   owner.task && (offered_mask&(1u<<i)),1))return 0;
    }
    return 1;
}
#endif
