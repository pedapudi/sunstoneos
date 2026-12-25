/* Real serial.c with its owner, RTOS, lease providers and MMIO modeled. The owner's queue and stop are apps/os/device-owner.c
 * (checks/device-owner.py); the calls run in line. The half-duplex case injects TX interrupts and models a final shift-register delay. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "a733_clock_leases.h"
#include "a733_counter_clock.h"
#include "a733_pins.h"
#include "sunstone_app.h"
#include "sunstone_serial.h"
#include "../apps/os/os-task.h"
#include "../apps/os/device-owner.h"
#define SUNSTONE_OS_H
#define SUNSTONE_OS_APPLICATION_H
#define SUNSTONE_BOARD_APPLICATION_PRIVATE_H

#define pdFALSE 0
static unsigned yields, incoming, first_read, idle_queries, shift_delay;
#define portYIELD_FROM_ISR(x) (yields += !!(x))
static uint64_t clock_us,shift_until,enable_until;
static int enabled,interrupt_fault,late_refill;
static int retained_clock,retained_pins,mask_failure,mode_failure;
static unsigned clock_acquires,clock_releases,pin_acquires,pin_releases;
#ifndef SERIAL_SERVICE_RX_BYTES
#define SERIAL_SERVICE_RX_BYTES 8
#endif
/* The memory service (apps/os/memory.c), modeled: the ring and the trace of an open, held until its close. */
static unsigned memory_acquires,memory_releases;
static void *memory_held;
static uint64_t memory_bytes_asked;
static int os_memory_held_acquire(uint64_t bytes,unsigned access,void **base)
{assert(!memory_held&&access==(SS_MEMORY_READ|SS_MEMORY_WRITE)&&bytes);memory_bytes_asked=bytes;memory_held=calloc(1,bytes);assert(memory_held);
 ++memory_acquires;*base=memory_held;return SS_MEMORY_OK;}
static int os_memory_held_release(void *base)
{assert(base&&base==memory_held);free(memory_held);memory_held=NULL;++memory_releases;return SS_MEMORY_OK;}
TaskHandle_t xTaskGetCurrentTaskHandle(void){return (void *)1;}
static unsigned pins_held;
static int serial_started;
static int os_service_open(enum os_service s){(void)s;serial_started=1;return 0;}
static int readied;
static void os_service_ready(enum os_service s){(void)s;readied=1;}
static unsigned wakes;
static void os_application_serial_changed(void){++wakes;}
static void os_application_serial_changed_from_isr(long *w)
{
    ++wakes;*w=0;
    if(first_read){
        uint8_t byte;
        assert(ss_serial_read(2,&byte,1)==1 && byte==first_read);
        first_read=0;*w=1;
    }
}
#include "../apps/os/serial.c"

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
    assert(!space&&!arg&&entry==os_serial_task&&!strcmp(name,"os-serial")&&priority==4&&affinity==1&&task==&owner_tcb);
    assert(reserved_words&&words==reserved_words&&stack==owner_stack);
    reserved_words=0;
    return task;
}
int os_owner_register(struct os_owner *o,enum os_quiesce_owner who,enum os_service service)
{assert(o==&owner&&who==OS_QUIESCE_SERIAL&&service==OS_SERVICE_SERIAL);return 1;}
/* The owner's calls run in line. */
int os_owner_call(struct os_owner *o,unsigned op,void *arg){assert(o==&owner);if(op==CALL_TX_IDLE)++idle_queries;return dispatch(op,arg);}
/* The device owner's start, open and fault (apps/os/device-owner.c, checked by checks/device-owner.c): a service that has
 * reported a fault refuses every open, and is ready only after an open that succeeded. */
static unsigned faults,fault_step;
int os_owner_start(struct os_owner *o){(void)o;return !faults&&os_service_open(OS_SERVICE_SERIAL)>=0;}
/* The time the call adds to the owner's bound, which the caller certifies its wait to (device-owner.h). */
static uint64_t last_extra;
int os_owner_call_for(struct os_owner *o,unsigned op,void *arg,uint64_t extra){last_extra=extra;return os_owner_call(o,op,arg);}
int os_owner_open_for(struct os_owner *o,unsigned op,void *arg,uint64_t extra)
{
    if(!os_owner_start(o))return -1;
    const int r=os_owner_call_for(o,op,arg,extra);
    if(r==1)os_service_ready(OS_SERVICE_SERIAL);
    return r;
}
int os_owner_open(struct os_owner *o,unsigned op,void *arg){return os_owner_open_for(o,op,arg,0);}
void os_owner_fault(struct os_owner *o,unsigned step,uint32_t detail){(void)o;(void)detail;if(!faults){faults=1;fault_step=step;}}
void os_owner_begin(struct os_owner *o){(void)o;}
struct os_owner_call *os_owner_next_until(struct os_owner *o,uint64_t until,int *stop){(void)o;(void)until;(void)stop;abort();}
int os_owner_settle(int (*ready)(void *),void *context,uint64_t until,uint64_t step_us)
{while(!ready(context)){if(clock_us>=until)return 0;clock_us+=step_us;}return 1;}
unsigned os_owner_call_op(const struct os_owner_call *c){(void)c;abort();}
void *os_owner_call_arg(const struct os_owner_call *c){(void)c;abort();}
void os_owner_finish(struct os_owner_call *c,int result){(void)c;(void)result;abort();}
void os_owner_closed(struct os_owner *o,int result){(void)o;(void)result;abort();}
static int stopping;
int os_quiesce_requested(const struct os_quiesce *q){assert(q==&owner.quiesce);return stopping;}
enum os_quiesce_result os_quiesce_result(const struct os_quiesce *q){(void)q;return OS_QUIESCE_PENDING;}
static unsigned fault_records;
static uint32_t fault_site,fault_value;
int os_quiesce_fault(struct os_quiesce *q,uint32_t s,uint32_t v,const void *c)
{(void)q;(void)c;if(!fault_records++){fault_site=s;fault_value=v;}return 1;}

/* Sparse registers; UART reads implement idle FIFO and HALT update completion. */
static struct { uintptr_t address; uint32_t value; } registers[128];
static unsigned register_count;
static uint32_t *reg(uintptr_t a)
{for(unsigned i=0;i<register_count;++i)if(registers[i].address==a)return &registers[i].value;
 assert(register_count<128);registers[register_count].address=a;return &registers[register_count++].value;}
uint32_t os_owner_rd(uintptr_t a)
{
    if(a==OSC)return 0x10000002;
    if(a==CCU)return 0xf8000000|79u<<16|79u<<8;
    if(a>=0x02502000&&a<0x02503000){
        unsigned off=a-0x02502000;
        if(off==0 && incoming)return incoming--;
        if(off==0x14)return (clock_us<shift_until?0x20:0x60)|!!incoming;
        if(off==0x7c)return 6;
        if(off==0x80||off==0x84)return off==0x84?incoming:0;
        if(off==0xa4)return *reg(a)&~4u;
    }
    return *reg(a);
}
void os_owner_wr(uintptr_t a,uint32_t v)
{
    if(a==0x02002e08&&!(v&0x10000))*reg(0x0250200c)=0; /* UART2 reset clears LCR. */
    if(mode_failure&&a==0x02502010&&(v&0x10)){*reg(a)=0;return;}
    *reg(a)=v;
}
int os_owner_update(uintptr_t a,uint32_t mask,uint32_t value)
{os_owner_wr(a,(os_owner_rd(a)&~mask)|(value&mask));return (os_owner_rd(a)&mask)==(value&mask);}
uint64_t ss_counter_ticks(void){return clock_us*24;}
uint64_t sunstone_deadline_now_us(void){return clock_us;}
uint64_t os_owner_now_us(void){return clock_us;}
void os_owner_sleep_us(uint64_t us){clock_us+=us;}
int sunstone_deadline_wait_until(uint64_t t){clock_us=t;return 1;}
int sunstone_deadline_register(void){return 1;}
void ss_fail(uint32_t s){(void)s;abort();}
int gicv3_spi_mask(const struct gicv3_spi *g){(void)g;return 1;}
int os_owner_gic_disable(const struct gicv3_spi *g){assert(g->intid==36);return !mask_failure;}
int os_owner_gic_enable(const struct gicv3_spi *g){(void)g;return 1;}
int os_owner_clock(uint64_t o,a733_clock_mask_t sh,a733_clock_mask_t ex,struct a733_clock_token *token)
{assert(!retained_clock);assert(sh==A733_CLOCK_APB_UART&&ex==A733_CLOCK_UART2);
 retained_clock=1;++clock_acquires;*token=(struct a733_clock_token){.id=1,.owner=o};return 1;}
int os_owner_clock_release(struct a733_clock_token *token)
{assert(token->id==1&&retained_clock);assert(!retained_pins);assert(!(*reg(0x02002e08)&0x10001));
 retained_clock=0;++clock_releases;*token=(struct a733_clock_token){0};return 1;}
int os_owner_pins(uint64_t o,const struct a733_pin_request_banked *r,unsigned n,struct a733_pin_lease_banked *lease,int *retained)
{*retained=0;assert(n==2&&r[0].pin==0&&r[1].pin==1&&r[0].desired.function==2);
 assert(!retained_pins&&retained_clock);if(pins_held)return 0;retained_pins=1;++pin_acquires;lease->id=1;lease->owner=o;return 1;}
int os_owner_pins_release(struct a733_pin_lease_banked *l)
{assert(l->id==1&&retained_pins);assert(!(*reg(0x02002e08)&0x10001));
 retained_pins=0;++pin_releases;*l=(struct a733_pin_lease_banked){0};return 1;}
int a733_pin_fields_banked(unsigned bank,unsigned pin,struct a733_pin_fields *f)
{assert(bank==A733_PIN_B&&pin<2);*f=(struct a733_pin_fields){0};return 1;}
void os_owner_notify_from_isr(const struct os_owner *o){assert(o==&owner);}
uint32_t ss_serial_events(void){return wakes;}
void ss_serial_wait(uint32_t seen,uint32_t wait_us)
{
 assert(enabled&&seen==wakes&&wait_us&&ports[2].tx_deadline_us==enable_until);
 assert(wait_us==enable_until-clock_us&&ss_serial_close(2)==-1);
 if(late_refill&&ports[2].stream.tx_done)clock_us=enable_until;
 *reg(0x02502008)=interrupt_fault?7:2;
 os_serial_irq_uart2();
 if(late_refill){
  assert(ports[2].stream.tx_done==256&&*reg(0x02502000)=='a');
  if(clock_us<enable_until)clock_us+=10;
  else assert(ports[2].stream.tx_result.status==SS_SERIAL_TX_TIMEOUT&&!(*reg(0x02502004)&2));
  return;
 }
 if(atomic_load(&ports[2].stream.tx_state)==TX_DONE&&!interrupt_fault){
  assert(ss_serial_write_result(2,&(struct ss_serial_tx_result){0})==-1);
  assert(*reg(0x02502000)=='x');
  shift_until=clock_us+87+shift_delay;  /* ceil(10 bits * 16 * divisor 13 / 24 MHz) */
 }
}
int ss_sleep_until(uint64_t until){assert(enabled&&until>clock_us&&until<=enable_until);clock_us=until;return 1;}
int ss_gpio_write_until(unsigned header,unsigned level,uint64_t until)
{
 assert(header==7&&level==1&&!enabled&&clock_us<until);
 assert(ss_serial_write(2,"y",1,100)==0&&ss_serial_close(2)==-1);
 enabled=1;enable_until=until;return 1;
}
int ss_gpio_write(unsigned header,unsigned level)
{
 assert(header==7&&level==0&&enabled&&(clock_us>=shift_until||clock_us>=enable_until));
 assert(ss_serial_write(2,"y",1,100)==(interrupt_fault?-1:0));
 assert(ss_serial_close(2)==-1);
 enabled=0;return 1;
}
static void reset_case(unsigned taken)
{
 memset(ports,0,sizeof(ports));memset(registers,0,sizeof(registers));register_count=0;
 retained_clock=retained_pins=mask_failure=mode_failure=0;free(memory_held);memory_held=NULL;
 clock_acquires=clock_releases=pin_acquires=pin_releases=memory_acquires=memory_releases=0;
 offered_mask=pinned_mask=0;stopping=0;fault_records=0;serial_started=readied=0;faults=0;
 /* taken: PB0 held by another lease when UART2 opens. */
 struct a733_pin_handoff pins={0};
 if(taken)pins.authorized[A733_PIN_B]=1u;
 pins_held=taken;
 assert(os_serial_pins(&pins)&&offered_mask==0x1fcu&&pinned_mask==0x44u);
 assert(pins.authorized[A733_PIN_B]==3u&&pins.authorized[A733_PIN_E]==3u);
 const struct sunstone_serial_route *u=route_of(6);
 assert(u->bank==A733_PIN_E&&u->function==8&&u->tx_pin==0&&u->rx_pin==1&&u->header_tx==24&&u->header_rx==23);
 assert(os_serial_start()&&owner.bound_us>=4u*OS_OWNER_LEASE_US+2u*50000u);
}
static void open_in_line(struct port *p,unsigned n,unsigned mode,unsigned baud,unsigned rx)
{
 const struct ss_serial_format f={baud,mode,8,0,2,rx,mode==SS_SERIAL_LOOPBACK?4:0};
 p->format=f;assert(wire_format(p,&p->format,&p->wire));open_port(p,n);
}
int main(void)
{
 if(SERIAL_SERVICE_RX_BYTES==3){
  reset_case(0);
  const struct ss_serial_format f={1500000,SS_SERIAL_LOOPBACK,8,0,2,3,0};
  assert(ss_serial_open(2,&f)==-1&&!serial_started);
  assert(!memory_acquires&&!clock_acquires&&!pin_acquires&&!register_count);
  puts("PASS real serial open refuses a non-power-of-two ring before memory, ownership or MMIO");return 0;
 }
 for(unsigned mode=0;mode<2;++mode){
  reset_case(0);struct port *p=&ports[2];p->format=(struct ss_serial_format){1500000,mode,8,0,2,SERIAL_SERVICE_RX_BYTES,4};
  assert(wire_format(p,&p->format,&p->wire));open_port(p,2);
  assert(atomic_load(&p->phase)==OPEN&&retained_clock&&memory_held&&p->stream.rx==memory_held);
  assert(memory_bytes_asked==SERIAL_SERVICE_RX_BYTES+4*sizeof(struct ss_serial_event));
  assert((uint8_t *)p->stream.trace==(uint8_t *)memory_held+SERIAL_SERVICE_RX_BYTES&&p->stream.trace_events==4);
  assert(retained_pins==(mode==SS_SERIAL_NORMAL));assert(close_port(p)==1);
  assert(atomic_load(&p->phase)==CLOSED&&!retained_clock&&!retained_pins&&!memory_held);
  assert(clock_acquires==1&&clock_releases==1&&memory_acquires==1&&memory_releases==1);
  assert(pin_acquires==(mode==SS_SERIAL_NORMAL)&&pin_releases==pin_acquires);
 }
 /* The public calls: open returns 1 when done, repeating it on an open port changes nothing, close returns 1. */
 reset_case(0);
 {const struct ss_serial_format f={1500000,SS_SERIAL_LOOPBACK,8,0,2,SERIAL_SERVICE_RX_BYTES,0};
  assert(ss_serial_open(2,&f)==1&&ss_serial_open(2,&f)==1&&clock_acquires==1&&serial_started);
  struct ss_serial_format other=f;
  other.trace=1;
  assert(ss_serial_open(2,&other)==-1&&ss_serial_open(2,&f)==1&&clock_acquires==1);
  assert(ss_serial_read(2,(uint8_t[4]){0},4)==0);
  struct ss_serial_state st;assert(ss_serial_control(2,SS_SERIAL_SAMPLE,0,&st)==1&&ss_serial_control(2,SS_SERIAL_SAMPLE,0,NULL)==-1);
  assert(ss_serial_close(2)==1&&ss_serial_close(2)==1&&ss_serial_read(2,(uint8_t[4]){0},4)==-1);
  assert(ss_serial_control(2,SS_SERIAL_FLUSH,0,NULL)==-1&&ss_serial_write(2,"x",1,1000)==-1);}
 /* A write is started by the owner, ends by the interrupt or fails at its time: the owner's loop ends it, wakes the
  * application, and a second write waits for the first's result to be collected (0). */
 reset_case(0);
 {const struct ss_serial_format f={1500000,SS_SERIAL_LOOPBACK,8,0,2,SERIAL_SERVICE_RX_BYTES,0};
  struct port *p=&ports[2];assert(ss_serial_open(2,&f)==1);
  clock_us=1000;
  assert(expire_writes()==OS_NO_DEADLINE_US);
  assert(ss_serial_write(2,"abc",3,500)==1&&ss_serial_write(2,"abc",3,500)==0);
  struct ss_serial_tx_result r;assert(ss_serial_write_result(2,&r)==0);
  assert(expire_writes()==1500&&atomic_load(&p->stream.tx_state)==TX_SENDING);
  clock_us=1500;wakes=0;
  assert(expire_writes()==OS_NO_DEADLINE_US&&wakes==1&&ss_serial_write_result(2,&r)==1&&r.status==SS_SERIAL_TX_TIMEOUT);
  assert(ss_serial_write_result(2,&r)==-1);
  /* Consume the first byte at the wake, before the next FIFO read. */
  *reg(0x02502008)=12;incoming=first_read=1;wakes=yields=0;
  os_serial_irq_uart2();
  assert(!first_read && wakes==1 && yields==1 && !ss_serial_read(2,(uint8_t[1]){0},1));
  *reg(0x02502008)=4;incoming=first_read=3;wakes=yields=0;
  os_serial_irq_uart2();
  uint8_t tail[2];
  assert(!first_read && wakes==2 && yields==1 && ss_serial_read(2,tail,2)==2 && tail[0]==2 && tail[1]==1);
  /* Two FIFO loads and one empty interrupt produce one completion wake. */
  uint8_t data[257]={0};
  assert(ss_serial_write(2,data,sizeof data,5000)==1);
  *reg(0x02502008)=2;wakes=0;
  os_serial_irq_uart2();os_serial_irq_uart2();
  assert(!wakes&&ss_serial_write_result(2,&r)==0);
  os_serial_irq_uart2();
  assert(wakes==1&&ss_serial_write_result(2,&r)==1&&r.status==SS_SERIAL_TX_OK&&r.accepted==sizeof data);
  /* A write still running at the close ends with a timeout, and the close leaves the port free. */
  assert(ss_serial_write(2,"abc",3,500)==1&&ss_serial_close(2)==1&&atomic_load(&p->stream.tx_state)==TX_FREE);}
 /* FIFO empty precedes shift-register empty. A timeout must drop enable even with a stop bit pending.
  * A second request must not expose the tail. A faulted port must return the borrowed buffer. */
 reset_case(0);
 {const struct ss_serial_format f={115200,SS_SERIAL_NORMAL,8,0,2,SERIAL_SERVICE_RX_BYTES,0};
  assert(ss_serial_open(2,&f)==1);
  idle_queries=0;
  assert(ss_serial_rs485_write(2,7,"x",1,500)==1&&!enabled&&clock_us==shift_until&&idle_queries==1);
  /* If the shifter is still busy, the estimate alone must not release the driver. */
  shift_delay=15;idle_queries=0;
  assert(ss_serial_rs485_write(2,7,"x",1,500)==1&&!enabled&&clock_us>=shift_until&&idle_queries==2);
  shift_delay=0;
  assert(ss_serial_rs485_write(2,7,"x",1,30)==-1&&!enabled&&clock_us==enable_until);
  assert(ss_serial_rs485_write(2,7,"x",1,500)==-1&&!enabled&&clock_us<shift_until);
  /* The serial owner is still busy when a second TX interrupt arrives at expiry. */
  clock_us=shift_until;late_refill=1;
  char frame[257];memset(frame,'a',256);frame[256]='b';
  assert(ss_serial_rs485_write(2,7,frame,sizeof frame,50000)==-1&&!enabled&&clock_us==enable_until);
  assert(ss_serial_close(2)==1);
  assert(ss_serial_open(2,&f)==1);
  late_refill=0;interrupt_fault=1;
  assert(ss_serial_rs485_write(2,7,"x",1,500)==-1&&!enabled&&atomic_load(&ports[2].phase)==FAULT);
  assert(atomic_load(&ports[2].stream.tx_state)==TX_FREE);
  interrupt_fault=0;
  puts("PASS RS-485 reservation through final shift, close refusal, late refill blocked, timeout and interrupt fault");}
 /* A port whose header pins another lease holds fails its open at the pin manager, tells the caller (-1), and gives back
  * the clock and the memory it took. */
 reset_case(1);
 {const struct ss_serial_format f={1500000,SS_SERIAL_NORMAL,8,0,2,SERIAL_SERVICE_RX_BYTES,0};
  struct port *q=&ports[2];
  assert(ss_serial_open(2,&f)==-1&&atomic_load(&q->phase)==CLOSED&&q->fault==F_PINS&&!retained_clock&&!retained_pins&&!memory_held);
  /* An open that fails starts the service and does not make it ready; a refusal is no fault. */
  assert(serial_started&&!readied&&!faults);
  assert(pin_acquires==0&&clock_releases==clock_acquires&&memory_releases==memory_acquires);}
 reset_case(0);struct port *p=&ports[2];
 {const struct ss_serial_format f={1500000,SS_SERIAL_LOOPBACK,8,0,2,SERIAL_SERVICE_RX_BYTES,0};
  mode_failure=1;assert(ss_serial_open(2,&f)==-1);
  assert(atomic_load(&p->phase)==CLOSED&&!retained_clock&&!memory_held&&memory_releases==1);
  assert(clock_releases==1&&!(*reg(p->data->bgr)&0x10001)&&p->fault==F_MODE);}
 /* A close that fails retains the port and its resources; the call returns -1, and the stop reports it. */
 reset_case(0);p=&ports[2];
 open_in_line(p,2,SS_SERIAL_NORMAL,1500000,SERIAL_SERVICE_RX_BYTES);mask_failure=1;
 assert(call(CALL_CLOSE,(struct call){.port=2})==-1&&close_all()==-1);
 /* The owner reports the port's fault once, between calls, and the service then offers no port. */
 report_faults();report_faults();
 assert(faults==1&&fault_step==F_CLOSE_GIC&&ss_serial_open(2,&(struct ss_serial_format){1500000,SS_SERIAL_NORMAL,8,0,2,SERIAL_SERVICE_RX_BYTES,0})==-1);
 assert(atomic_load(&p->phase)==FAULT&&retained_clock&&retained_pins&&memory_held&&!memory_releases);
 assert((*reg(p->data->bgr)&0x10001)==0x10001&&clock_releases==0&&pin_releases==0);
 assert(fault_records==1&&fault_site==(SUNSTONE_CRUMB_FAIL_RETURN|SUNSTONE_CRUMB_FAIL_BOARD<<12|0x951));
 assert(fault_value==(2u|F_CLOSE_GIC<<8));
 /* A stop with one port faulted closes the other port, then reports the fault. */
 reset_case(0);p=&ports[2];
 open_in_line(p,2,SS_SERIAL_NORMAL,1500000,SERIAL_SERVICE_RX_BYTES);atomic_store(&ports[3].phase,FAULT);ports[3].fault=F_ISR;
 assert(close_all()==-1);
 assert(atomic_load(&p->phase)==CLOSED&&!retained_clock&&!retained_pins&&!memory_held);
 assert(fault_records==1&&fault_value==(3u|F_ISR<<8));
 /* A stop with nothing wrong closes every open port and records nothing. */
 reset_case(0);p=&ports[2];
 open_in_line(p,2,SS_SERIAL_LOOPBACK,1500000,SERIAL_SERVICE_RX_BYTES);
 assert(close_all()==1&&atomic_load(&p->phase)==CLOSED&&!fault_records&&!retained_clock&&!memory_held);
 /* A stop arriving while calls are queued is the owner's (device-owner.c): a call after it returns -1 without the port. */
 /* The parent of S_UART0 and S_UART1 is APBS1 (R_CCU+0x10): the raw oscillator (source 0) or SYS_CLK24M (source 4, which the boot
  * code leaves selected), each undivided; the RC oscillator, a divided clock or another source is refused. UART2's APB_UART takes
  * source 0 only. */
 reset_case(0);
 static const struct {uintptr_t reg;unsigned port;uint32_t value;int valid;} parents[]={
  {0x07010010,7,0x00000000,1},{0x07010010,7,0x04000000,1},{0x07010010,7,0x02000000,0},{0x07010010,7,0x04000001,0},
  {0x07010010,7,0x03000000,0},{0x02002538,2,0x00000000,1},{0x02002538,2,0x04000000,0}};
 for(unsigned i=0;i<sizeof(parents)/sizeof(parents[0]);++i){
  *reg(parents[i].reg)=parents[i].value;
  assert(ports[parents[i].port].data->parent_register==parents[i].reg);
  assert(parent_valid(&ports[parents[i].port])==parents[i].valid);
 }
 puts("PASS real serial service: loopback/header open-close with ring memory, the calls' results, a write's time, header pins held "
      "elsewhere, partial-open rollback, failed-close retention and a stop beside a faulted port");
}
