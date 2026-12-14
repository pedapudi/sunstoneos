/* Serial class service (include/sunstone_serial.h, docs/designs/serial-class.md): the OS owner of the UART controllers
 * UART2 to UART6 and S_UART0 to S_UART1, in every image. The application gives the format, the receive ring's size and the
 * trace's at open; the board description says which ports exist and which reach the header.
 *
 * One owner task, on core 0 where the shared interrupts are routed, does every register operation that is not a byte
 * transfer: it takes the clock lease (and, in normal mode, the pin lease), brings the controller out of reset, configures
 * it through the one UART driver (drivers/uart/a733_uart.c), unmasks its interrupt, starts a write, runs a diagnostic
 * control and tears the port down. The controller interrupt moves the bytes: it reads the receive FIFO into the port's
 * ring, writes the pending transmit span into the TX FIFO, stamps the event with the system counter and wakes the
 * application task. No task sits between the interrupt and the application, and nothing polls: the owner sleeps on its
 * notification and on the precise timer (sunstone_deadline). The owner calls the driver only inside a kernel critical
 * section, the interrupt handler calls it with the port live, so the driver object needs no lock. The handler and
 * everything it reaches are C built with -mgeneral-regs-only, which every OS image's C sources get from sunstone-os-settings
 * (checks/serial-irq-regs.py reads the linked image to show that no FP or vector register is used on the path). The only waits
 * on hardware bits are the microsecond settles at open and close (reset hold, line-control update, transmitter empty),
 * as in the I2C class. A port is held by this service from open until close, and never touched otherwise. */
#ifdef SUNSTONE_SYSINFO
#include "os_obs_devices.h"
#endif
#include "os.h"
#include "sunstone_stack_callbacks.h"
#include "os-task.h"
#include "sunstone_task_capacity.h"
#include "application.h"
#include "../board/application.h"
#include "a733_uart.h"
#include "a733_uart_bus.h"
#include "a733_uart_stream.h"
#include "a733_clock_reference.h"
#include "a733_platform_locks.h"
#include "a733_mmio.h"
#include "gicv3_spi.h"
#include "quiesce.h"
#include "sunstone_board.h"
#include "sunstone_deadline.h"
#include "sunstone_serial.h"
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
#define ISR_BOUND_US 5000u     /* a whole 256-byte FIFO drained or filled in one handler stays far inside this */
#define CALL_US 20000u         /* an owner-side driver call under the critical section */
/* Register offsets (manual 18.10.5) that the diagnostics read directly. */
#define REG_IER 0x04u
#define REG_LCR 0x0cu
#define REG_MCR 0x10u
#define REG_USR 0x7cu
#define REG_HALT 0xa4u
#define LSR_TEMT 0x40u

enum phase { CLOSED, OPENING, OPEN, CLOSING, FAULT };
enum command { NO_COMMAND, OPEN_COMMAND, CLOSE_COMMAND };
#define TX_FREE A733_STREAM_TX_FREE
#define TX_SUBMITTED A733_STREAM_TX_SUBMITTED
#define TX_SENDING A733_STREAM_TX_SENDING
#define TX_TAIL A733_STREAM_TX_TAIL
#define TX_DONE A733_STREAM_TX_DONE
enum control_state { CTL_FREE, CTL_SUBMITTED, CTL_DONE };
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
    atomic_uint phase,command,live,control_state;
    struct ss_serial_format format;
    uint32_t fault,fault_detail,inherited_bgr,inherited_parent,open_failed;
    struct a733_uart_stream stream;   /* the interrupt's work: receive ring, write, trace (drivers/uart/a733_uart_stream.c) */
    const void *tx_data;              /* a write the application has submitted and the owner has not started */
    uint32_t tx_length,tx_timeout_us;
    uint64_t tx_deadline_us;
    uint32_t control_op,control_arg;
    int32_t control_status;
    struct ss_serial_state control_state_out;
    atomic_uint strays;
    TaskHandle_t waiter;
    /* The receive ring and the trace, which the application reads: memory the OS takes at open, held until close. */
    uint8_t *memory;
    struct a733_uart_byte scratch[FIFO_MAX];   /* the interrupt's copy of one FIFO, which only EL1 touches */
};
static struct port ports[A733_UART_PORT_COUNT];
static TaskHandle_t owner;
static StaticTask_t owner_tcb;
SS_LINKED_TASKS(serial, owner_tcb);
static atomic_uint quiesce_wanted,quiesced,event_seq;
/* The ports the board description lists, and those of them it routes to header pins (os_serial_pins). */
static unsigned offered_mask,pinned_mask;

static uint64_t now_us(void){return sunstone_deadline_now_us();}
static uint64_t lease_now(void)
{
    uint64_t t=0;
    return a733_counter_clock_now(&providers.shared.counter,&t)==1?t:0;
}
static uint32_t rd(uintptr_t a){return a733_mmio_read32_dsb_sy_both(a);}
static void wr(uintptr_t a,uint32_t v){a733_mmio_write32_dsb_sy_both(a,v);}
/* The driver's register and time callbacks: the port's own registers, and the system counter in microseconds. */
static int uart_read(void *c,uintptr_t a,uint32_t *v){(void)c;*v=rd(a);return 1;}
static int uart_write(void *c,uintptr_t a,uint32_t v){(void)c;wr(a,v);return 1;}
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
int os_serial_task_privileged(void (*entry)(void *),void *context)
{return !context&&entry==os_serial_task;}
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
static int update(uintptr_t a,uint32_t mask,uint32_t value)
{
    uint32_t next=(rd(a)&~mask)|(value&mask);
    wr(a,next);
    return (rd(a)&mask)==(value&mask);
}

/* --- interrupt ------------------------------------------------------------------------------------------------------ */
/* An interrupt cause the stream could not serve retains the port: the line is masked, the first failure recorded and the
 * application woken. */
static void isr_fault(struct port *p,int state)
{
    (void)gicv3_spi_mask(&p->gic);
    fail(p,F_ISR,(uint32_t)state&0xff);
    BaseType_t woken=pdFALSE;
    os_application_wake_task_from_isr(p->waiter,(long *)&woken);
    portYIELD_FROM_ISR(woken);
}
/* A receive cause is known, the FIFO not yet drained: wake the reader now, so that its processing overlaps the drain (the
 * bytes reach the ring one at a time). The wake after the drain follows in irq(). */
static void early_wake(void *context)
{
    struct port *p=context;
    atomic_fetch_add_explicit(&event_seq,1,memory_order_release);
    BaseType_t woken=pdFALSE;
    os_application_wake_task_from_isr(p->waiter,(long *)&woken);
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
    const int served=a733_uart_stream_irq(&p->stream,ticks);
    if(served<0){p->yield=0;isr_fault(p,p->uart.state);return;}
    if(!served){p->yield=0;return;}
    atomic_fetch_add_explicit(&event_seq,1,memory_order_release);
    BaseType_t woken=pdFALSE;
    _Static_assert(sizeof(woken)==sizeof(long),"BaseType_t is long");
    os_application_wake_task_from_isr(p->waiter,(long *)&woken);
    if(p->yield){p->yield=0;woken=!pdFALSE;}
    portYIELD_FROM_ISR(woken);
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
    const uint32_t v=rd(p->data->parent_register),osc=rd(OSC);
    p->inherited_parent=v;
    if(v&UINT32_C(0x0300001f))return 0;
    const uint32_t source=v>>24;
    if(p->data->parent==A733_UART_PARENT_APB_UART)return source==0&&a733_clock_ref24_valid(osc,rd(CCU));
    if(source==4)return a733_clock_ref24_valid(osc,rd(CCU));
    return source==0&&(osc&(UINT32_C(1)<<28|UINT32_C(2)))==(UINT32_C(1)<<28|UINT32_C(2))&&a733_clock_dcxo_hz(osc)==CLOCK_HZ;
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
/* Poll a condition at short intervals on the precise timer, to a deadline. The conditions are controller bits that settle
 * within microseconds and raise no interrupt. */
static int settle(int (*condition)(struct port *),struct port *p,uint64_t deadline)
{
    while(!condition(p)){if(now_us()>=deadline)return 0;delay_us(20);}
    return 1;
}
static int configured(struct port *p)
{
    if(a733_uart_poll(&p->uart)<0||p->uart.state==A733_UART_FAULT)return 1;   /* stop waiting; the caller checks the state */
    return p->uart.state==A733_UART_READY;
}
static int line_idle(struct port *p)
{
    uint32_t lsr=0;
    if(a733_uart_line_status(&p->uart,counter_us()+CALL_US,&lsr)!=A733_UART_READY)return 1;
    return (lsr&LSR_TEMT)!=0;
}
static int drained(struct port *p)
{
    const int s=a733_uart_poll(&p->uart);
    return s==A733_UART_DRAINED||s==A733_UART_FAULT||s<0;
}
/* How far an open got, and so how far a teardown must go back. */
enum stage { S_NONE, S_CLOCK, S_PINS, S_GATE, S_RESET, S_UART, S_IRQ };
static void reset_off(struct port *p,uint64_t limit,int *ok)
{
    *ok=lock(limit);
    if(!*ok)return;
    *ok=update(p->data->bgr,p->data->reset,0);
    unlock();
}
/* Undo an open, or close a port, back to the leases: the interrupt masked, the FIFOs empty and the line idle, the
 * controller reset and its gate closed, the pins and the clock returned. A step that fails leaves the port retained
 * (FAULT) with its resources; 1 when the port is CLOSED. */
static int teardown(struct port *p,enum stage stage,uint64_t limit,uint64_t wall)
{
    struct a733_uart *u=&p->uart;
    if(stage>=S_IRQ){
        atomic_store_explicit(&p->live,0,memory_order_release);
        int r=gicv3_spi_mask(&p->gic);
        for(unsigned tries=0;r==1&&tries<200;++tries){
            r=gicv3_spi_masked(&p->gic);
            if(r==1)break;
            if(r==0)delay_us(10);
        }
        if(r!=1){fail(p,F_CLOSE_GIC,(uint32_t)r);return 0;}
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
        if(s!=A733_UART_READY||!settle(line_idle,p,wall)){fail(p,F_CLOSE_LINE,(uint32_t)s);return 0;}
        taskENTER_CRITICAL();
        s=a733_uart_flush(u,counter_us()+CALL_US);
        if(s==A733_UART_READY)s=a733_uart_drain(u,counter_us()+CALL_US);
        taskEXIT_CRITICAL();
        if(s<0||s==A733_UART_FAULT||(s==A733_UART_DRAINING&&!settle(drained,p,wall))||u->state!=A733_UART_DRAINED)
            {fail(p,F_CLOSE_LINE,0x100u|(uint32_t)u->state);return 0;}
    }
    if(stage>=S_RESET){
        int ok;
        reset_off(p,limit,&ok);
        if(!ok){fail(p,F_CLOSE_GATE,1);return 0;}
        delay_us(10);
    }
    if(stage>=S_GATE){
        if(!lock(limit)){fail(p,F_CLOSE_GATE,2);return 0;}
        int ok=update(p->data->bgr,p->data->gate|p->data->reset,0);
        unlock();
        if(!ok){fail(p,F_CLOSE_GATE,3);return 0;}
    }
    if(stage>=S_PINS&&(p->format.mode==SS_SERIAL_NORMAL)){
        enum a733_pins_result r=a733_pins_release_banked(&providers.shared.pins,&p->pins,1,limit);
        if(r!=A733_PINS_OK){fail(p,F_CLOSE_PINS,(uint32_t)r);return 0;}
    }
    if(stage>=S_CLOCK){
        if(a733_clock_release(&providers.shared.clocks,&p->clock,limit)!=A733_CLOCK_OK){fail(p,F_CLOSE_CLOCK,0);return 0;}
        p->clock=(struct a733_clock_token){0};
    }
    atomic_store_explicit(&p->live,0,memory_order_release);
    atomic_store_explicit(&p->stream.tx_state,TX_FREE,memory_order_release);
    atomic_store_explicit(&p->control_state,CTL_FREE,memory_order_release);
    /* No interrupt can reach the ring any more: the line is masked and the controller is in reset. */
    if(p->memory){(void)os_memory_held_release(p->memory);p->memory=NULL;}
    atomic_store_explicit(&p->phase,CLOSED,memory_order_release);
    return 1;
}
/* An open that cannot finish is undone, and the application is told once: the port returns to CLOSED with the first
 * failure recorded. Only a teardown that itself fails retains the port. */
static void abandon(struct port *p,enum stage stage,unsigned step,uint32_t detail)
{
    note(p,step,detail);
    p->open_failed=1;
    (void)teardown(p,stage,lease_now()+50000,now_us()+50000);
}
#define ABANDON(step,detail) do{abandon(p,stage,(step),(detail));return;}while(0)
static void open_port(struct port *p,unsigned n)
{
    atomic_store_explicit(&p->phase,OPENING,memory_order_release);
    enum stage stage=S_NONE;
    const uint64_t owner_id=OWNER_BASE+n+1,limit=lease_now()+50000,wall=now_us()+50000;
    const int normal=p->format.mode==SS_SERIAL_NORMAL;
    /* The ring and the trace first: the application reads them, so they come from the ledger mapped for it. They are mapped read-write:
     * the controller interrupt writes them from core 0, where it can interrupt an application task whose address space is the current
     * one, and an EL0 read-only mapping is read-only to EL1 as well (the application is trusted, docs/memory-protection.md). */
    void *memory=NULL;
    if(os_memory_held_acquire(memory_bytes(&p->format),SS_MEMORY_READ|SS_MEMORY_WRITE,&memory)!=SS_MEMORY_OK)ABANDON(F_MEMORY,0);
    p->memory=memory;
    if(!parent_valid(p))ABANDON(F_PARENT,rd(p->data->parent_register));
    enum a733_clock_result c=A733_CLOCK_BUSY;
    while(c==A733_CLOCK_BUSY&&lease_now()<limit){
        c=a733_clock_acquire(&providers.shared.clocks,owner_id,p->shared,p->scope,limit,&p->clock);
        if(c==A733_CLOCK_BUSY)delay_us(50);
    }
    if(c!=A733_CLOCK_OK)ABANDON(F_CLOCK,(uint32_t)c);
    stage=S_CLOCK;
    if(rd(p->data->parent_register)!=p->inherited_parent)ABANDON(F_PARENT,rd(p->data->parent_register));
    /* The controller must be unused: gate and reset closed, nothing running. An enabled controller is refused, not reset. */
    if(!lock(limit))ABANDON(F_GATE,1);
    p->inherited_bgr=rd(p->data->bgr);
    const uint32_t both=p->data->gate|p->data->reset;
    int ok=!(p->inherited_bgr&both);
    unlock();
    if(!ok)ABANDON(F_GATE,p->inherited_bgr);
    /* The interrupt line stays masked and unpended until the controller is configured. */
    int r=gicv3_spi_mask(&p->gic);
    for(unsigned tries=0;r==1&&tries<200;++tries){
        r=gicv3_spi_masked(&p->gic);
        if(r==1)break;
        if(r==0)delay_us(10);
    }
    if(r!=1)ABANDON(F_GIC,(uint32_t)r);
    if(normal){
        /* The header pins, with the inherited configuration as the expectation, then the UART function. Loopback takes none. */
        const struct sunstone_serial_route *rp=p->route;
        int valid=1;
        const unsigned pin[2]={rp->tx_pin,rp->rx_pin};
        for(unsigned i=0;i<2;++i){
            struct a733_pin_config was=inherited_pin(rp->bank,pin[i],&valid);
            p->requests[i]=(struct a733_pin_request_banked){.bank=rp->bank,.pin=pin[i],.expected=was,
                .desired={.function=rp->function,.pull=1,.drive=0}};
        }
        if(!valid)ABANDON(F_PINS,0xffff);
        enum a733_pins_result pr=A733_PINS_BUSY;
        while(pr==A733_PINS_BUSY&&lease_now()<limit){
            pr=a733_pins_acquire_banked(&providers.shared.pins,owner_id,p->requests,2,&p->pins,limit);
            if(pr==A733_PINS_BUSY)delay_us(50);
        }
        /* RECOVERY means a write may have happened: the pin manager retains the lease, and so does this port. */
        if(pr==A733_PINS_RECOVERY){fail(p,F_PINS,(uint32_t)pr);return;}
        if(pr!=A733_PINS_OK)ABANDON(F_PINS,(uint32_t)pr);
        stage=S_PINS;
    }
    /* Gate on with reset still asserted, a hold, then reset released (the sequence of the platform binding). */
    if(!lock(limit))ABANDON(F_GATE,2);
    ok=update(p->data->bgr,both,p->data->gate);
    unlock();
    stage=S_GATE;
    if(!ok)ABANDON(F_GATE,3);
    delay_us(10);
    if(!lock(limit))ABANDON(F_GATE,4);
    ok=update(p->data->bgr,both,both);
    unlock();
    stage=S_RESET;
    if(!ok)ABANDON(F_RESET,rd(p->data->bgr));
    /* Controller configuration: divisor, line control and FIFOs, then the interrupt enables the driver sets at READY. */
    p->uart=(struct a733_uart){0};
    SS_STACK_TABLE(a733_uart_ops.read32,uart_ops,read32);
    SS_STACK_TABLE(a733_uart_ops.write32,uart_ops,write32);
    SS_STACK_TABLE(a733_uart_ops.now_us,uart_ops,now_us);
    int s=a733_uart_begin(&p->uart,&uart_ops,p,&p->wire,counter_us()+CALL_US*5);
    if(s<0||s==A733_UART_FAULT)ABANDON(F_BEGIN,(uint32_t)s&0xff);
    stage=S_UART;
    while(p->uart.state==A733_UART_CONFIGURING){
        if(!settle(configured,p,wall))ABANDON(F_BEGIN,0x100u);
    }
    if(p->uart.state!=A733_UART_READY)ABANDON(F_BEGIN,0x200u|(uint32_t)p->uart.state);
    if(!normal){
        s=a733_uart_mode(&p->uart,A733_UART_MODE_LOOPBACK,counter_us()+CALL_US);
        if(s!=A733_UART_READY||p->uart.mode!=A733_UART_MODE_LOOPBACK)ABANDON(F_MODE,(uint32_t)s&0xff);
    }
    /* The interrupt: live first, then the line (which the teardown masks from here on). */
    a733_uart_stream_init(&p->stream,&p->uart,p->memory,p->format.rx_bytes,p->scratch,
        p->format.trace?(struct ss_serial_event *)(p->memory+p->format.rx_bytes):NULL,p->format.trace);
    p->stream.early=SS_STACK_BIND(a733_uart_stream.early,early_wake);p->stream.early_context=p;p->yield=0;
    atomic_store_explicit(&p->live,1,memory_order_release);
    stage=S_IRQ;
    r=0;
    for(unsigned tries=0;tries<100&&!r;++tries){
        r=gicv3_spi_rearm(&p->gic);
        if(r<0)break;
        if(!r)delay_us(10);
    }
    if(r<=0)ABANDON(F_GIC,(uint32_t)r|0x100u);
    atomic_store_explicit(&p->phase,OPEN,memory_order_release);
}

/* --- owner: transfers, diagnostics, close --------------------------------------------------------------------------- */
/* End the write in flight, whatever its state: the interrupt is disarmed inside the critical section, so none can end it
 * at the same moment. */
static void notify(struct port *p)
{
    atomic_fetch_add_explicit(&event_seq,1,memory_order_release);
    os_application_wake_task(p->waiter);
}
static void finish_write(struct port *p,int32_t status)
{
    taskENTER_CRITICAL();
    if(a733_uart_stream_write_end(&p->stream,status))(void)a733_uart_tx_irq(&p->uart,0,counter_us()+CALL_US);
    taskEXIT_CRITICAL();
    notify(p);
}
static void start_write(struct port *p)
{
    p->tx_deadline_us=now_us()+p->tx_timeout_us;
    taskENTER_CRITICAL();
    const int s=a733_uart_stream_write(&p->stream,p->tx_data,p->tx_length,ss_counter_ticks());
    taskEXIT_CRITICAL();
    if(s!=A733_UART_READY){
        note(p,F_TX,(uint32_t)s&0xff);
        finish_write(p,SS_SERIAL_TX_FAULT);
    }
}
static void run_control(struct port *p)
{
    struct a733_uart *u=&p->uart;
    const uint64_t deadline=counter_us()+CALL_US;
    struct ss_serial_state st={0};
    int s=A733_UART_READY;
    taskENTER_CRITICAL();
    switch(p->control_op){
    case SS_SERIAL_RX_IRQ:s=a733_uart_rx_irq(u,p->control_arg,deadline);break;
    case SS_SERIAL_HOLD_TX:s=a733_uart_hold_tx(u,p->control_arg,deadline);break;
    case SS_SERIAL_FLUSH:
        s=a733_uart_flush(u,deadline);
        a733_uart_stream_discard(&p->stream);
        break;
    case SS_SERIAL_SAMPLE:{
        unsigned tx=0,rx=0;
        s=a733_uart_levels(u,deadline,&tx,&rx)==1?A733_UART_READY:-1;
        if(s==A733_UART_READY)s=a733_uart_line_status(u,deadline,&st.lsr);
        st.tx_level=tx;st.rx_level=rx;
        st.usr=rd(p->data->base+REG_USR);st.lcr=rd(p->data->base+REG_LCR);st.mcr=rd(p->data->base+REG_MCR);
        st.ier=rd(p->data->base+REG_IER);st.halt=rd(p->data->base+REG_HALT);st.line_errors=u->errors;
        break;}
    case SS_SERIAL_TRACE_CLEAR:
        a733_uart_stream_trace_clear(&p->stream);
        break;
    default:s=-1;break;
    }
    taskEXIT_CRITICAL();
    if(s==A733_UART_FAULT)note(p,F_CONTROL,p->control_op);
    p->control_status=s==A733_UART_READY?1:-1;
    p->control_state_out=st;
    atomic_store_explicit(&p->control_state,CTL_DONE,memory_order_release);
    notify(p);
}
static void close_port(struct port *p)
{
    atomic_store_explicit(&p->phase,CLOSING,memory_order_release);
    const unsigned t=atomic_load_explicit(&p->stream.tx_state,memory_order_acquire);
    if(t==TX_SENDING||t==TX_TAIL)finish_write(p,SS_SERIAL_TX_TIMEOUT);
    (void)teardown(p,S_IRQ,lease_now()+50000,now_us()+50000);
}

/* --- owner: loop ---------------------------------------------------------------------------------------------------- */
static void owner_task_body(void)
{
    for(;;){
        uint64_t next=now_us()+10000000;
        int all_closed=1;
        const int quit=atomic_load_explicit(&quiesce_wanted,memory_order_acquire);
        for(unsigned n=0;n<A733_UART_PORT_COUNT;++n){
            struct port *p=&ports[n];
            if(!(offered_mask&(1u<<n)))continue;
            unsigned phase=atomic_load_explicit(&p->phase,memory_order_acquire);
            unsigned command=atomic_exchange_explicit(&p->command,NO_COMMAND,memory_order_acq_rel);
            if(phase==CLOSED&&command==OPEN_COMMAND&&!quit){
                open_port(p,n);phase=atomic_load_explicit(&p->phase,memory_order_acquire);notify(p);
            }else if(phase==OPEN&&(command==CLOSE_COMMAND||quit)){
                close_port(p);phase=atomic_load_explicit(&p->phase,memory_order_acquire);notify(p);
            }
            if(phase==OPEN){
                if(atomic_load_explicit(&p->control_state,memory_order_acquire)==CTL_SUBMITTED)run_control(p);
                if(atomic_load_explicit(&p->stream.tx_state,memory_order_acquire)==TX_SUBMITTED)start_write(p);
                const unsigned t=atomic_load_explicit(&p->stream.tx_state,memory_order_acquire);
                if(t==TX_SENDING||t==TX_TAIL){
                    if(now_us()>=p->tx_deadline_us)finish_write(p,SS_SERIAL_TX_TIMEOUT);
                    else if(p->tx_deadline_us<next)next=p->tx_deadline_us;
                }
            }
#ifdef SUNSTONE_SYSINFO
            unsigned state=atomic_load_explicit(&p->phase,memory_order_acquire);
            os_obs_port_state(&p->obs,state);
#endif
            if(phase!=CLOSED)all_closed=0;
        }
        if(quit&&all_closed)atomic_store_explicit(&quiesced,1,memory_order_release);
        if(now_us()<next)(void)sunstone_deadline_wait_until(next);
    }
}
void os_serial_task(void *unused)
{
    (void)unused;
    if(sunstone_deadline_register()!=1)for(;;)vTaskSuspend(NULL);
    owner_task_body();
}

/* --- quiesce and start ---------------------------------------------------------------------------------------------- */
static enum os_quiesce_result quiesce_step(struct os_quiesce *q)
{
    for(unsigned n=0;n<A733_UART_PORT_COUNT;++n)
        if((offered_mask&(1u<<n))&&atomic_load_explicit(&ports[n].phase,memory_order_acquire)==FAULT){
            (void)os_quiesce_fault(q,SUNSTONE_CRUMB_FAIL_RETURN|SUNSTONE_CRUMB_FAIL_BOARD<<12|0x951,
                n|ports[n].fault<<8|ports[n].fault_detail<<16,SUNSTONE_CRUMB_HERE());
            return OS_QUIESCE_FAULT;
        }
    if(atomic_load_explicit(&quiesced,memory_order_acquire))return OS_QUIESCE_DONE;
    atomic_store_explicit(&quiesce_wanted,1,memory_order_release);
    if(owner)xTaskNotifyGive(owner);
    return OS_QUIESCE_PENDING;
}
static struct os_quiesce serial_quiesce={.owner=OS_QUIESCE_SERIAL,.order=OS_QUIESCE_DEVICES,.step=quiesce_step};
/* Every image starts the owner: it touches no controller until an open, and sleeps on its notification until then. */
int os_serial_start(void)
{
    SS_STACK_TARGET(os_quiesce.step, quiesce_step);
    SS_STACK_TARGET(os_quiesce.expired, 0);
    if(!os_quiesce_register(&serial_quiesce))return 0;
    for(unsigned n=0;n<A733_UART_PORT_COUNT;++n){
        if(!(offered_mask&(1u<<n)))continue;
        struct port *p=&ports[n];
        p->data=a733_uart_port_data(n);p->route=route_of(n);p->scope=scope_of(n);
        p->shared=p->data->parent==A733_UART_PARENT_APB_UART?A733_CLOCK_APB_UART:A733_CLOCK_APBS1;
        p->gic=(struct gicv3_spi){GICD,p->data->intid};
    }
    owner=os_guarded_task_create_affinity(os_serial_task,"os-serial",2048,NULL,4, &owner_tcb,1);
    return owner!=NULL;
}

/* --- application calls ---------------------------------------------------------------------------------------------- */
static struct port *serving(unsigned n)
{
    if(n>=A733_UART_PORT_COUNT||!(offered_mask&(1u<<n))||atomic_load_explicit(&quiesce_wanted,memory_order_acquire))return NULL;
    /* The class's hardware is per port: the first call marks the service started. */
    if(!os_service_started(OS_SERVICE_SERIAL)){(void)os_service_open(OS_SERVICE_SERIAL);os_service_ready(OS_SERVICE_SERIAL);}
    return &ports[n];
}
static void kick(void){if(owner)xTaskNotifyGive(owner);}
int ss_serial_open(unsigned n,const struct ss_serial_format *f)
{
    struct port *p=serving(n);
    if(!p||!f)return -1;
    switch(atomic_load_explicit(&p->phase,memory_order_acquire)){
    case OPEN:return 1;
    case FAULT:case CLOSING:return -1;
    case OPENING:return 0;
    default:break;
    }
    if(p->open_failed&&atomic_load_explicit(&p->command,memory_order_acquire)==NO_COMMAND){p->open_failed=0;return -1;}
    struct a733_uart_format wire;
    if(f->mode>SS_SERIAL_LOOPBACK||(f->mode==SS_SERIAL_NORMAL&&!(pinned_mask&(1u<<n)))||!f->baud||
       !a733_uart_stream_rx_valid(f->rx_bytes)||f->trace>(UINT64_MAX-f->rx_bytes)/sizeof(struct ss_serial_event)||
       !wire_format(p,f,&wire))return -1;
    unsigned none=NO_COMMAND;
    p->format=*f;p->wire=wire;p->waiter=xTaskGetCurrentTaskHandle();
    if(atomic_compare_exchange_strong_explicit(&p->command,&none,OPEN_COMMAND,memory_order_acq_rel,memory_order_acquire))kick();
    return 0;
}
int ss_serial_write(unsigned n,const void *data,uint32_t length,uint32_t timeout_us)
{
    struct port *p=serving(n);
    if(!p||!data||!length||!timeout_us)return -1;
    const unsigned phase=atomic_load_explicit(&p->phase,memory_order_acquire);
    if(phase==FAULT)return -1;
    if(phase!=OPEN||atomic_load_explicit(&p->stream.tx_state,memory_order_acquire)!=TX_FREE)return 0;
    p->tx_data=data;p->tx_length=length;p->tx_timeout_us=timeout_us;p->waiter=xTaskGetCurrentTaskHandle();
    atomic_store_explicit(&p->stream.tx_state,TX_SUBMITTED,memory_order_release);
    kick();
    return 1;
}
int ss_serial_write_result(unsigned n,struct ss_serial_tx_result *out)
{
    struct port *p=serving(n);
    if(!p||!out)return -1;
    const unsigned t=atomic_load_explicit(&p->stream.tx_state,memory_order_acquire);
    if(t==TX_DONE){
        *out=p->stream.tx_result;
        atomic_store_explicit(&p->stream.tx_state,TX_FREE,memory_order_release);
        return 1;
    }
    return t==TX_FREE?-1:0;
}
int ss_serial_read(unsigned n,void *buffer,uint32_t capacity)
{
    struct port *p=serving(n);
    if(!p||(!buffer&&capacity)||atomic_load_explicit(&p->phase,memory_order_acquire)!=OPEN)return -1;
    return (int)a733_uart_stream_read(&p->stream,buffer,capacity);
}
int ss_serial_event(unsigned n,uint32_t index,struct ss_serial_event *event)
{
    struct port *p=serving(n);
    if(!p||!event||atomic_load_explicit(&p->phase,memory_order_acquire)!=OPEN)return -1;
    if(index>=atomic_load_explicit(&p->stream.events,memory_order_acquire))return 0;
    *event=p->stream.trace[index];
    return 1;
}
uint32_t ss_serial_events(void){return atomic_load_explicit(&event_seq,memory_order_acquire);}
static atomic_uint wait_seen;
static int changed(void){return atomic_load_explicit(&event_seq,memory_order_acquire)!=atomic_load_explicit(&wait_seen,memory_order_relaxed);}
void ss_serial_wait(uint32_t seen,uint32_t wait_us)
{
    const uint64_t until=now_us()+(wait_us?wait_us:1);
    atomic_store_explicit(&wait_seen,seen,memory_order_relaxed);
    if(os_application_wait_unless(until,changed)==SUNSTONE_DEADLINE_ERROR)ss_fail(0x759);
}
int ss_serial_info(unsigned n,struct ss_serial_info *info)
{
    struct port *p=n<A733_UART_PORT_COUNT&&(offered_mask&(1u<<n))?&ports[n]:NULL;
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
    struct port *p=serving(n);
    if(!p||op<SS_SERIAL_RX_IRQ||op>SS_SERIAL_TRACE_CLEAR||(op==SS_SERIAL_SAMPLE&&!state))return -1;
    const unsigned phase=atomic_load_explicit(&p->phase,memory_order_acquire);
    if(phase==OPENING)return 0;
    if(phase!=OPEN||p->format.mode!=SS_SERIAL_LOOPBACK)return -1;
    const unsigned c=atomic_load_explicit(&p->control_state,memory_order_acquire);
    if(c==CTL_DONE){
        const int status=p->control_status;
        if(state)*state=p->control_state_out;
        atomic_store_explicit(&p->control_state,CTL_FREE,memory_order_release);
        return status;
    }
    if(c==CTL_SUBMITTED)return 0;
    p->control_op=op;p->control_arg=arg;p->waiter=xTaskGetCurrentTaskHandle();
    atomic_store_explicit(&p->control_state,CTL_SUBMITTED,memory_order_release);
    kick();
    return 0;
}
int ss_serial_close(unsigned n)
{
    struct port *p=n<A733_UART_PORT_COUNT&&(offered_mask&(1u<<n))?&ports[n]:NULL;
    if(!p)return -1;
    switch(atomic_load_explicit(&p->phase,memory_order_acquire)){
    case CLOSED:return 1;
    case FAULT:return -1;
    case CLOSING:return 0;
    default:break;
    }
    unsigned none=NO_COMMAND;
    p->waiter=xTaskGetCurrentTaskHandle();
    if(atomic_compare_exchange_strong_explicit(&p->command,&none,CLOSE_COMMAND,memory_order_acq_rel,memory_order_acquire))kick();
    return 0;
}

#ifdef SUNSTONE_SYSINFO
int os_serial_obs_start(void)
{
    for(unsigned i=0;i<A733_UART_PORT_COUNT;++i){
        if(!os_obs_device_register(&ports[i].obs,a733_uart_port_data(i)->name,OS_OBS_SERIAL,
                                   owner && (offered_mask&(1u<<i)),1))return 0;
    }
    return 1;
}
#endif
