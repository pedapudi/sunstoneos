/* Real serial.c lifecycle, with RTOS, lease providers and MMIO modeled. No byte-transfer or scheduler model. */
#include <assert.h>
#include <setjmp.h>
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
#define SUNSTONE_OS_H
#define SUNSTONE_OS_APPLICATION_H
#define SUNSTONE_BOARD_APPLICATION_PRIVATE_H
#define SUNSTONE_A733_PLATFORM_LOCKS_H
#define SUNSTONE_A733_MMIO_H

#define pdFALSE 0
#define portYIELD_FROM_ISR(x) ((void)(x))
static uint64_t clock_us;
static int retained_clock,retained_pins,mask_failure,mode_failure;
static unsigned clock_acquires,clock_releases,pin_acquires,pin_releases;
struct a733_platform_locks { unsigned held; };
enum a733_platform_lock { A733_PLATFORM_REGISTER_LOCK };
static struct { struct { struct a733_counter_clock counter; struct a733_clock_leases clocks;
    struct a733_pins pins; struct a733_platform_locks locks; } shared; } providers;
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
void os_serial_task(void *);
static uint32_t a733_mmio_read32_dsb_sy_both(uintptr_t);
static void a733_mmio_write32_dsb_sy_both(uintptr_t,uint32_t);
static int a733_platform_lock_enter(struct a733_platform_locks *l,enum a733_platform_lock k,uint64_t t)
{(void)k;assert(t>=clock_us);assert(!l->held);l->held=1;return 1;}
static void a733_platform_lock_leave(struct a733_platform_locks *l,enum a733_platform_lock k)
{(void)k;assert(l->held);l->held=0;}
TaskHandle_t xTaskGetCurrentTaskHandle(void){return (void *)1;}
static void xTaskNotifyGive(TaskHandle_t t){(void)t;}
static void vTaskSuspend(TaskHandle_t t){(void)t;abort();}
enum os_service { OS_SERVICE_SERIAL };
static unsigned pins_held;
static int serial_started;
static int os_service_started(enum os_service s){(void)s;return serial_started;}
static int os_service_open(enum os_service s){(void)s;serial_started=1;return 0;}
static void os_service_ready(enum os_service s){(void)s;}
static void os_application_wake_task(TaskHandle_t t){(void)t;}
static void os_application_wake_task_from_isr(TaskHandle_t t,long *w){(void)t;*w=0;}
static int os_application_wait_ready(uint64_t t,int (*p)(void *),void *c){(void)t;(void)p;(void)c;return 1;}
#include "../apps/os/serial.c"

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
    assert(!space&&!arg&&entry==os_serial_task&&!strcmp(name,"os-serial")&&priority==4&&affinity==1&&task==&owner_tcb);
    assert(reserved_words&&words==reserved_words&&stack==owner_stack);
    reserved_words=0;
    return task;
}

/* Sparse registers; UART reads implement idle FIFO and HALT update completion. */
static struct { uintptr_t address; uint32_t value; } registers[128];
static unsigned register_count;
static uint32_t *reg(uintptr_t a)
{for(unsigned i=0;i<register_count;++i)if(registers[i].address==a)return &registers[i].value;
 assert(register_count<128);registers[register_count].address=a;return &registers[register_count++].value;}
static uint32_t a733_mmio_read32_dsb_sy_both(uintptr_t a)
{
    if(a==OSC)return 0x10000002;
    if(a==CCU)return 0xf8000000|79u<<16|79u<<8;
    if(a>=0x02502000&&a<0x02503000){
        unsigned off=a-0x02502000;
        if(off==0x14)return 0x60;
        if(off==0x7c)return 6;
        if(off==0x80||off==0x84)return 0;
        if(off==0xa4)return *reg(a)&~4u;
    }
    return *reg(a);
}
static void a733_mmio_write32_dsb_sy_both(uintptr_t a,uint32_t v)
{if(mode_failure&&a==0x02502010&&(v&0x10)){*reg(a)=0;return;}*reg(a)=v;}
uint64_t ss_counter_ticks(void){return clock_us*24;}
uint64_t sunstone_deadline_now_us(void){return clock_us;}
/* The owner's idle wait, seconds long, ends run_owner; a settle inside an operation is microseconds long and takes the
 * notification of a stop that arrives during it. */
static jmp_buf idle_wait;
static int stop_during_settle;
int sunstone_deadline_wait_until(uint64_t t)
{
    if(t>clock_us+1000000)longjmp(idle_wait,1);
    if(stop_during_settle){stop_during_settle=0;atomic_store(&quiesce_wanted,1);}
    clock_us=t;return 1;
}
static void run_owner(void){if(!setjmp(idle_wait))owner_task_body();}
int sunstone_deadline_register(void){return 1;}
int a733_counter_clock_now(void *c,uint64_t *t){assert(c==&providers.shared.counter);*t=clock_us;return 1;}
void ss_fail(uint32_t s){(void)s;abort();}
int gicv3_spi_mask(const struct gicv3_spi *g){assert(g->intid==36);return 1;}
int gicv3_spi_masked(const struct gicv3_spi *g){(void)g;return mask_failure?-1:1;}
int gicv3_spi_rearm(const struct gicv3_spi *g){(void)g;return 1;}
enum a733_clock_result a733_clock_acquire(struct a733_clock_leases *l,uint64_t o,a733_clock_mask_t sh,
    a733_clock_mask_t ex,uint64_t t,struct a733_clock_token *token)
{(void)l;(void)t;assert(!retained_clock);assert(sh==A733_CLOCK_APB_UART&&ex==A733_CLOCK_UART2);
 retained_clock=1;++clock_acquires;*token=(struct a733_clock_token){.id=1,.owner=o};return A733_CLOCK_OK;}
enum a733_clock_result a733_clock_release(struct a733_clock_leases *l,const struct a733_clock_token *token,uint64_t t)
{(void)l;(void)t;assert(token->id==1&&retained_clock);assert(!retained_pins);assert(!(*reg(0x02002e08)&0x10001));
 retained_clock=0;++clock_releases;return A733_CLOCK_OK;}
int a733_pin_fields_banked(unsigned bank,unsigned pin,struct a733_pin_fields *f)
{assert(bank==A733_PIN_B&&pin<2);*f=(struct a733_pin_fields){0};return 1;}
enum a733_pins_result a733_pins_acquire_banked(struct a733_pins *p,uint64_t o,const struct a733_pin_request_banked *r,
    size_t n,struct a733_pin_lease_banked *lease,uint64_t t)
{(void)p;(void)t;assert(n==2&&r[0].pin==0&&r[1].pin==1&&r[0].desired.function==2);
 assert(!retained_pins&&retained_clock);if(pins_held)return A733_PINS_CONFLICT;retained_pins=1;++pin_acquires;lease->id=1;lease->owner=o;return A733_PINS_OK;}
enum a733_pins_result a733_pins_release_banked(struct a733_pins *p,struct a733_pin_lease_banked *l,unsigned q,uint64_t t)
{(void)p;(void)t;assert(l->id==1&&q&&retained_pins);assert(!(*reg(0x02002e08)&0x10001));
 retained_pins=0;++pin_releases;return A733_PINS_OK;}
int os_quiesce_register(struct os_quiesce *q){(void)q;return 1;}
int os_quiesce_fault(struct os_quiesce *q,uint32_t s,uint32_t v,const void *c)
{(void)s;(void)v;(void)c;atomic_store(&q->result,OS_QUIESCE_FAULT);return 1;}
static void reset_case(unsigned taken)
{
 memset(ports,0,sizeof(ports));memset(registers,0,sizeof(registers));register_count=0;
 retained_clock=retained_pins=mask_failure=mode_failure=0;free(memory_held);memory_held=NULL;
 clock_acquires=clock_releases=pin_acquires=pin_releases=memory_acquires=memory_releases=0;
 offered_mask=pinned_mask=0;atomic_store(&quiesce_wanted,0);atomic_store(&quiesced,0);
 /* The board's routes: UART2 on PB0 and PB1, the other six ports with no header pins. A header pin that another class
  * also routes is still declared: the first open leases it. taken: PB0 held by another lease when UART2 opens. */
 struct a733_pin_handoff pins={0};
 if(taken)pins.authorized[A733_PIN_B]=1u;
 pins_held=taken;
 assert(os_serial_pins(&pins)&&offered_mask==0x1fcu&&pinned_mask==0x4u);
 assert(pins.authorized[A733_PIN_B]==3u);
 assert(os_serial_start());
}
int main(void)
{
 if(SERIAL_SERVICE_RX_BYTES==3){
  reset_case(0);
  const struct ss_serial_format f={1500000,SS_SERIAL_LOOPBACK,8,0,2,3,0};
  assert(ss_serial_open(2,&f)==-1&&atomic_load(&ports[2].command)==NO_COMMAND);
  assert(!memory_acquires&&!clock_acquires&&!pin_acquires&&!register_count);
  puts("PASS real serial open refuses a non-power-of-two ring before memory, ownership or MMIO");return 0;
 }
 for(unsigned mode=0;mode<2;++mode){
  reset_case(0);struct port *p=&ports[2];p->format=(struct ss_serial_format){1500000,mode,8,0,2,SERIAL_SERVICE_RX_BYTES,4};
  assert(wire_format(p,&p->format,&p->wire));open_port(p,2);
  assert(atomic_load(&p->phase)==OPEN&&retained_clock&&memory_held&&p->stream.rx==memory_held);
  assert(memory_bytes_asked==SERIAL_SERVICE_RX_BYTES+4*sizeof(struct ss_serial_event));
  assert((uint8_t *)p->stream.trace==(uint8_t *)memory_held+SERIAL_SERVICE_RX_BYTES&&p->stream.trace_events==4);
  assert(retained_pins==(mode==SS_SERIAL_NORMAL));close_port(p);
  assert(atomic_load(&p->phase)==CLOSED&&!retained_clock&&!retained_pins&&!memory_held);
  assert(clock_acquires==1&&clock_releases==1&&memory_acquires==1&&memory_releases==1);
  assert(pin_acquires==(mode==SS_SERIAL_NORMAL)&&pin_releases==pin_acquires);
 }
 /* A port whose header pins another lease holds fails its open at the pin manager's conflict, and gives back the clock
  * and the memory it took. */
 reset_case(1);
 {struct port *q=&ports[2];q->format=(struct ss_serial_format){1500000,SS_SERIAL_NORMAL,8,0,2,SERIAL_SERVICE_RX_BYTES,0};
  assert(wire_format(q,&q->format,&q->wire));open_port(q,2);
  assert(atomic_load(&q->phase)==CLOSED&&q->open_failed&&!retained_clock&&!retained_pins&&!memory_held);
  assert(pin_acquires==0&&clock_releases==clock_acquires&&memory_releases==memory_acquires);}
 reset_case(0);struct port *p=&ports[2];p->format=(struct ss_serial_format){1500000,SS_SERIAL_LOOPBACK,8,0,2,SERIAL_SERVICE_RX_BYTES,0};
 assert(wire_format(p,&p->format,&p->wire));mode_failure=1;open_port(p,2);
 assert(atomic_load(&p->phase)==CLOSED&&p->open_failed&&!retained_clock&&!memory_held&&memory_releases==1);
 assert(clock_releases==1&&!(*reg(p->data->bgr)&0x10001));
 reset_case(0);p=&ports[2];p->format=(struct ss_serial_format){1500000,SS_SERIAL_NORMAL,8,0,2,SERIAL_SERVICE_RX_BYTES,0};
 assert(wire_format(p,&p->format,&p->wire));open_port(p,2);mask_failure=1;close_port(p);
 assert(atomic_load(&p->phase)==FAULT&&retained_clock&&retained_pins&&memory_held&&!memory_releases);
 assert((*reg(p->data->bgr)&0x10001)==0x10001&&clock_releases==0&&pin_releases==0);
 assert(quiesce_step(&serial_quiesce)==OS_QUIESCE_PENDING);run_owner();
 assert(quiesce_step(&serial_quiesce)==OS_QUIESCE_FAULT);
 /* A stop with one port faulted closes the other port, then reports the fault. */
 reset_case(0);p=&ports[2];p->format=(struct ss_serial_format){1500000,SS_SERIAL_NORMAL,8,0,2,SERIAL_SERVICE_RX_BYTES,0};
 assert(wire_format(p,&p->format,&p->wire));open_port(p,2);atomic_store(&ports[3].phase,FAULT);
 assert(quiesce_step(&serial_quiesce)==OS_QUIESCE_PENDING);run_owner();
 assert(atomic_load(&p->phase)==CLOSED&&!retained_clock&&!retained_pins&&!memory_held);
 assert(quiesce_step(&serial_quiesce)==OS_QUIESCE_FAULT);
 /* A request whose notification a settle of an open took is served before the owner sleeps. */
 reset_case(0);p=&ports[2];p->format=(struct ss_serial_format){1500000,SS_SERIAL_LOOPBACK,8,0,2,SERIAL_SERVICE_RX_BYTES,0};
 assert(wire_format(p,&p->format,&p->wire));atomic_store(&p->command,OPEN_COMMAND);stop_during_settle=1;run_owner();
 assert(!stop_during_settle&&atomic_load(&p->phase)==CLOSED&&!memory_held&&atomic_load(&quiesced));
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
 puts("PASS real serial service: loopback/header open-close with ring memory, header pins held elsewhere, partial-open rollback, "
      "failed-close retention, a stop beside a faulted port and a stop during an open");
}
