/* Exercise the real SPI service (apps/os/spi.c) and engine (drivers/spi/a733_spi.c) against a model of SPI3 with MOSI
 * looped to MISO: bring-up order from a running controller, the interrupt-driven FIFO moves of short and long
 * transfers in every kind, the source enables the handler leaves, a timeout's reset, refusals and close. The owner's
 * calls run in line; while the owner waits, the model clocks bytes and raises the interrupt. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "FreeRTOS.h"
#include "task.h"

#define configTICK_RATE_HZ 1000   /* include/FreeRTOSConfig.h; the protocol shim has no tick */
#define SUNSTONE_OS_H
#define SUNSTONE_A733_MMIO_H
#define vTaskSuspend(t) abort()
#include "../apps/os/os-services.h"
static uint8_t a733_mmio_read8(uintptr_t);
static void a733_mmio_write8(uintptr_t,uint8_t);
#include "../apps/os/spi.c"

void platform_panic(const char *file,unsigned line){fprintf(stderr,"panic %s:%u\n",file,line);abort();}
static TaskHandle_t caller=(void *)1;
TaskHandle_t xTaskGetCurrentTaskHandle(void){return caller;}
int sunstone_deadline_register(void){return 1;}
void *os_guarded_task_stack(uint32_t words){(void)words;static StackType_t stack[4096];return stack;}
TaskHandle_t os_task_create_static_affinity_set(const void *space,TaskFunction_t entry,const char *name,uint32_t words,
    void *arg,UBaseType_t priority,StackType_t *stack,StaticTask_t *task,UBaseType_t affinity)
{
    (void)words;(void)stack;
    assert(!space&&entry==spi_task&&!strcmp(name,"os-spi")&&!arg&&priority==4&&affinity==1&&task==&owner_tcb);
    return task;
}
static const struct sunstone_spi_route route={"spi3",3,A733_PIN_E,5,1,2,3,{0,4},23,19,21,{24,26}};
const struct sunstone_board_description *sunstone_board_orangepi_zero3w(void)
{
    static const struct sunstone_board_description board={.spi_routes=&route,.spi_route_count=1};
    return &board;
}

/* --- the model ------------------------------------------------------------------------------------------------------ */
#define BASE UINT32_C(0x02543000)
#define CLK (CCU+0xf20)
#define RST (CCU+0xf24)
enum failure { NONE, CLOCK_SETUP, GIC_MASK, RESET, RETURN_PINS, RETURN_CLOCK, RETAIN_PINS };
static enum failure failure;
static uint64_t now_us;
uint64_t sunstone_deadline_now_us(void){return now_us;}
uint64_t os_owner_now_us(void){return now_us;}
static uint32_t clk, bgr=BGR_GATE|BGR_RESET, gcr=0x83, tcr, ier, isr, fcr=0x00400001, mbc, mtc, bcc;
static uint8_t txf[64], rxf[64];static unsigned txn, rxn;
static uint32_t moved;    /* bytes clocked in the running exchange */
static int gic_enabled, clock_held, pins_held, stall_at=-1, overflows;
/* The soft reset stays set for a microsecond of model time, and every owner sleep wakes wake_us late: 900 us, just under
 * the one-tick wait behind an equal-priority owner that the bring-up bound allows for each wake. */
static uint64_t srst_clear_at, wake_us=900;
static unsigned irqs,accesses;
static void reset_controller(void){gcr=0;tcr=0;ier=0;isr=0x32;fcr=0x00400001;mbc=mtc=bcc=0;txn=rxn=0;moved=0;}
static void level(void)
{
    if(rxn>(fcr&0xffu))isr|=RX_READY;
    if(txn<=((fcr>>16)&0xffu))isr|=TX_READY;
}
static int live(void){return (bgr&BGR_RESET)&&(bgr&BGR_GATE);}
uint32_t os_owner_rd(uintptr_t a)
{
    ++accesses;
    if(a==CCU)return UINT32_C(0xf8636300);           /* PLL_REF N = M = 100: 24 MHz from the 24 MHz DCXO */
    if(a==0x07090160)return UINT32_C(0x10000002);    /* DCXO enabled and stable, 24 MHz */
    if(a==CLK)return clk;
    if(a==RST)return bgr;
    assert(live()&&a>=BASE&&a<BASE+0x1000);
    switch(a-BASE){
    case GCR:if((gcr&0x80000000u)&&now_us>=srst_clear_at)gcr&=~UINT32_C(0x80000000);return gcr;
    case 0x08:return tcr;
    case IER:return ier;
    case ISR:level();return isr;
    case FCR:return fcr;
    case 0x1c:return rxn|(uint32_t)txn<<16;
    case 0x400:return 0;
    case 0x88:return 0xe5;
    default:fprintf(stderr,"read %#lx\n",(unsigned long)a);abort();
    }
}
void os_owner_wr(uintptr_t a,uint32_t v)
{
    ++accesses;
    assert(live()&&a>=BASE&&a<BASE+0x1000);
    switch(a-BASE){
    case GCR:gcr=v;if(v&0x80000000u){txn=rxn=0;srst_clear_at=now_us+1u;}break;
    case 0x08:tcr=v;if(v&0x80000000u)moved=0;break;
    case IER:ier=v;break;
    case ISR:isr&=~v;break;
    case FCR:fcr=v&~UINT32_C(0x80008000);if(v&0x8000u)rxn=0;if(v&0x80000000u)txn=0;break;
    case 0x20:case 0x40:break;
    case 0x30:mbc=v;break;
    case 0x34:mtc=v;break;
    case 0x38:bcc=v;break;
    default:fprintf(stderr,"write %#lx\n",(unsigned long)a);abort();
    }
}
static uint8_t a733_mmio_read8(uintptr_t a)
{
    assert(a==BASE+0x300&&rxn);
    const uint8_t b=rxf[0];memmove(rxf,rxf+1,--rxn);return b;
}
static void a733_mmio_write8(uintptr_t a,uint8_t v)
{
    assert(a==BASE+0x200);
    if(txn==64){isr|=0x400;return;}
    txf[txn++]=v;
}
int os_owner_update(uintptr_t a,uint32_t mask,uint32_t value)
{
    ++accesses;
    if(a==CLK){if(failure==CLOCK_SETUP)return 0;clk=(clk&~mask)|(value&mask);return 1;}
    assert(a==RST&&!gic_enabled);
    if(failure==RESET)return 0;
    const uint32_t next=(bgr&~mask)|(value&mask);
    if((next&BGR_GATE)&&!(bgr&BGR_GATE))assert(next&BGR_RESET);           /* reset released before the gate opens */
    if((next&BGR_RESET)&&!(bgr&BGR_RESET))assert(clk&0x80000000u);      /* the clock word set while in reset */
    if(!(next&BGR_RESET))reset_controller();
    bgr=next;return 1;
}
void os_owner_sleep_us(uint64_t us){now_us+=us+wake_us;}
/* The wire: clock up to `bytes` bytes of the running exchange. Leading MTC bytes come from the TX FIFO (a stall when
 * it is empty); with DHB (TCR bit 8) the bytes received while sending are discarded. MOSI loops to MISO; dummy bytes
 * after the TX part read 0xa5. */
static void clock_bytes(unsigned bytes)
{
    while(bytes--&&(tcr&0x80000000u)&&moved<mbc){
        if(stall_at>=0&&moved==(uint32_t)stall_at)return;
        uint8_t out=0xa5;
        if(moved<mtc){if(!txn)return;out=txf[0];memmove(txf,txf+1,--txn);}
        if(!(moved<mtc&&(tcr&0x100u))){if(rxn==64){isr|=0x100;++overflows;}else rxf[rxn++]=out;}
        if(++moved==mbc){tcr&=~UINT32_C(0x80000000);isr|=DONE;}
    }
}
int os_owner_wait(int (*ready)(void *),void *context,uint64_t until)
{
    for(int rounds=0;rounds<100000;++rounds){
        if(ready(context))return 1;
        clock_bytes(32);
        now_us+=1;
        level();
        if(gic_enabled&&(isr&ier)){++irqs;os_spi_irq_3();}
        else if(!(tcr&0x80000000u)||stall_at>=0)break;
    }
    if(ready(context))return 1;
    now_us=until;return 0;
}
void os_owner_notify_from_isr(const struct os_owner *o){assert(o==&owner);}
int os_owner_clock(uint64_t id,a733_clock_mask_t shared,a733_clock_mask_t exclusive,struct a733_clock_token *t)
{
    assert(id==OWNER_BASE+3&&!clock_held&&(shared&A733_CLOCK_OSC)&&exclusive==A733_CLOCK_SPI3);
    clock_held=1;t->id=1;return 1;
}
int os_owner_clock_release(struct a733_clock_token *t)
{
    assert(t->id&&clock_held&&!pins_held&&!gic_enabled&&!bgr);
    if(failure==RETURN_CLOCK)return 0;
    clock_held=0;t->id=0;return 1;
}
int os_owner_pins(uint64_t id,const struct a733_pin_request_banked *r,unsigned n,struct a733_pin_lease_banked *l,int *retained)
{
    assert(id==OWNER_BASE+3&&n==4&&!pins_held&&live()&&(gcr&1));
    const unsigned want[4]={1,2,3,r[3].pin==4?4u:0u};   /* clock, MOSI, MISO, then CS0 or CS1 */
    for(unsigned i=0;i<4;++i)assert(r[i].bank==A733_PIN_E&&r[i].pin==want[i]&&r[i].desired.function==5&&r[i].desired.drive==1);
    *retained=failure==RETAIN_PINS;pins_held=1;l->id=1;return !*retained;
}
int os_owner_pins_release(struct a733_pin_lease_banked *l)
{
    if(!l->id)return 1;
    assert(pins_held&&!gic_enabled&&!bgr);
    if(failure==RETURN_PINS)return 0;
    pins_held=0;l->id=0;return 1;
}
int os_owner_gic_enable(const struct gicv3_spi *g){assert(g->intid==59);gic_enabled=1;return 1;}
int os_owner_gic_disable(const struct gicv3_spi *g){assert(g->intid==59&&!ier);if(failure==GIC_MASK)return 0;gic_enabled=0;return 1;}
int os_owner_call(struct os_owner *o,unsigned op,void *arg){assert(o==&owner&&o->task);return dispatch(op,arg);}
#include "inline-owner.h"
void os_owner_fault(struct os_owner *o,unsigned step,uint32_t detail){(void)o;(void)detail;if(!faults){faults=1;fault_step=step;}}
int os_owner_register(struct os_owner *o,enum os_quiesce_owner who,enum os_service service)
{assert(o==&owner&&who==OS_QUIESCE_SPI&&service==OS_SERVICE_SPI);return 1;}

static uint8_t tx[5000], rx[5000];
static void pattern(void){for(unsigned i=0;i<sizeof tx;++i)tx[i]=(uint8_t)(i*13u+(i>>8)+1u);memset(rx,0,sizeof rx);}
int main(void)
{
    struct a733_pin_handoff handoff={0};
    assert(os_spi_pins(&handoff)==1&&handoff.authorized[A733_PIN_E]==0x1f);
    assert(os_spi_start()==1&&owner.bound_us>=6u*OS_OWNER_LEASE_US);
    /* Boot left SPI3 running: the open resets it before anything else. */
    const struct ss_spi_config config={.max_hz=1000000,.mode=0,.cs=0};
    /* An open that is refused does not make the service ready. */
    const struct ss_spi_config no_chip={.max_hz=1000000,.cs=2};
    assert(ss_spi_open(3,&no_chip)==-1&&!owner_starts&&!readied);
    assert(ss_spi_open(3,&config)==1&&owner_starts&&clock_held&&pins_held&&gic_enabled);
    /* The open adds the engine's two resets at this rate (24 module clocks per bit), and a transfer its own timeout. */
    assert(last_extra==2u*64u*ports[3].plan.divisor/24u);
    assert(clk==ports[3].plan.clock_word&&ports[3].plan.actual_hz==1000000);
    assert(fcr==FIFO_HALF&&(gcr&3)==3);
    /* Full duplex: short (one FIFO) and long (many interrupts). */
    static const uint32_t sizes[]={1,16,64,65,4096,5000};
    for(unsigned i=0;i<sizeof sizes/sizeof *sizes;++i){
        pattern();irqs=0;
        assert(ss_spi_transfer(3,tx,sizes[i],rx,sizes[i],SS_SPI_DUPLEX,1000000)==1&&last_extra==1000000);
        assert(!memcmp(rx,tx,sizes[i])&&!overflows&&!ier);
        assert(sizes[i]<=64||irqs>=sizes[i]/32u-1u);
    }
    /* Command then response: the TX bytes are discarded on receive, the response reads the dummy bytes. */
    pattern();
    assert(ss_spi_transfer(3,tx,4,rx,300,0,1000000)==1);
    for(unsigned i=0;i<300;++i)assert(rx[i]==0xa5);
    assert(ss_spi_transfer(3,tx,200,NULL,0,0,1000000)==1&&ss_spi_transfer(3,NULL,0,rx,100,0,1000000)==1);
    struct ss_spi_info info;
    assert(ss_spi_info(3,&info)==1&&info.transfers==9&&info.rate_hz==1000000&&!info.fault);
    /* MCP2515 request-to-send. Expiry at dispatch never selects the chip.
     * A late setup wake must release CS without clocking the command. */
    const struct ss_spi_config can={.max_hz=10000000,.setup_us=1,.hold_us=1};
    uint8_t send=0x81;
    assert(ss_spi_open(3,&can)==1);
    uint64_t start=now_us;
    irqs=0;
    assert(ss_spi_transfer_until(3,&send,1,NULL,0,0,10000,start)==SS_SPI_EXPIRED&&now_us==start);
    assert(ss_spi_transfer_until(3,&send,1,NULL,0,0,10000,start+wake_us)==SS_SPI_EXPIRED);
    assert(now_us>=start+wake_us&&tcr==ports[3].spi.tcr&&!txn&&!moved&&!irqs);
    /* The deadline for the next command falls in its CS hold time. */
    uint64_t deadline=now_us+2*wake_us;
    assert(ss_spi_transfer_until(3,&send,1,NULL,0,0,10000,deadline)==1);
    assert(now_us>deadline&&moved==1&&irqs==1&&ss_spi_info(3,&info)==1&&info.transfers==10&&!info.fault);
    /* Refusals without I/O: no route, unequal duplex lengths, no bytes, a chip select the route lacks. */
    assert(ss_spi_transfer(2,tx,1,rx,1,SS_SPI_DUPLEX,1000)==-1&&ss_spi_transfer(3,tx,2,rx,1,SS_SPI_DUPLEX,1000)==-1);
    assert(ss_spi_transfer(3,NULL,0,NULL,0,0,1000)==-1);
    assert(ss_spi_open(3,&config)==1);
    const unsigned before=accesses;
    assert(ss_spi_open(3,&no_chip)==-1&&ss_spi_open(3,&(struct ss_spi_config){.max_hz=24000})==-1);
    assert(ss_spi_claim(3,&can)==-1&&accesses==before&&clock_held&&pins_held);
    assert(ss_spi_transfer(3,tx,1,rx,1,SS_SPI_DUPLEX,1000000)==1&&rx[0]==tx[0]);
    assert(ss_spi_info(3,&info)==1&&info.rate_hz==1000000);
    /* A transfer that stalls: at its bound the controller is reset and the port closed; a reopen works. */
    stall_at=100;pattern();
    assert(ss_spi_transfer(3,tx,512,rx,512,SS_SPI_DUPLEX,2000)==-1&&!clock_held&&!pins_held&&!gic_enabled&&!(bgr&BGR_RESET));
    assert(ss_spi_info(3,&info)==1&&info.fault==F_TIMEOUT);
    assert(ss_spi_transfer(3,tx,1,rx,1,SS_SPI_DUPLEX,1000)==-1);
    stall_at=-1;
    const struct ss_spi_config fast={.max_hz=24000000,.mode=3,.cs=1,.flags=SS_SPI_LSB_FIRST};
    /* As the loopback application does: open at 1 MHz, then again at 24 MHz without a close (bound then 2.1 ms). */
    assert(ss_spi_open(3,&config)==1);
    assert(ss_spi_open(3,&fast)==1&&ports[3].plan.actual_hz==24000000&&(tcr&0x1033u)==0x1013u);
    assert(ss_spi_info(3,&info)==1&&info.fault==F_TIMEOUT);   /* the first fault is still the stall's */
    pattern();
    assert(ss_spi_transfer(3,tx,4096,rx,4096,SS_SPI_DUPLEX,1000000)==1&&!memcmp(rx,tx,4096));
    /* Close: disabled, reset held with the gate closed, pins and clock returned. */
    assert(ss_spi_close(3)==1&&!clock_held&&!pins_held&&!gic_enabled&&bgr==0);
    assert(ss_spi_close(3)==1);
    /* The owner dispatches competing requests in order. Only the claimant
     * can transfer or release the port, even after a controller timeout. */
    assert(ss_spi_claim(3,&can)==1);
    caller=(void *)2;
    const unsigned claimed=accesses;
    assert(ss_spi_claim(3,&config)==-1&&ss_spi_open(3,&config)==-1);
    assert(ss_spi_transfer(3,&send,1,NULL,0,0,10000)==-1&&ss_spi_close(3)==-1&&accesses==claimed);
    caller=(void *)1;
    assert(ss_spi_transfer(3,&send,1,NULL,0,0,10000)==1);
    stall_at=0;
    assert(ss_spi_transfer(3,&send,1,NULL,0,0,10000)==-1&&!clock_held);
    stall_at=-1;
    assert(ss_spi_claim(3,&can)==-1&&ss_spi_close(3)==1);
    /* A stop of the OS closes every open port. */
    assert(ss_spi_claim(3,&config)==1&&close_all()==1&&!clock_held&&!pins_held&&!gic_enabled&&bgr==0);
    /* A partial open and a late interrupt must not touch the gated controller. */
    failure=CLOCK_SETUP;
    assert(ss_spi_open(3,&config)==-1&&!clock_held&&!pins_held&&!bgr&&!faults);
    os_spi_irq_3();
    /* Each failure starts with a fresh port. A queued call or OS shutdown must leave retained leases alone. */
    for(enum failure f=GIC_MASK;f<=RETAIN_PINS;++f){
        ports[3]=(struct port){.route=&route};
        faults=clock_held=pins_held=gic_enabled=0;
        failure=NONE;
        if(f!=RETAIN_PINS)assert(ss_spi_open(3,&config)==1);
        failure=f;
        if(f==RETAIN_PINS)assert(ss_spi_open(3,&config)==-1&&fault_step==F_PINS);
        else if(f==RESET){
            stall_at=100;
            assert(ss_spi_transfer(3,tx,512,rx,512,SS_SPI_DUPLEX,2000)==-1&&fault_step==F_TIMEOUT);
            assert(moved==100&&!ports[3].active);
            stall_at=-1;
        }else assert(ss_spi_close(3)==-1&&fault_step==F_CLOSE);
        assert(faults&&!ier&&gic_enabled==(f==GIC_MASK));
        assert(live()==(f==GIC_MASK||f==RESET||f==RETAIN_PINS));
        failure=NONE;
        assert(ss_spi_open(3,&config)==-1&&open_op(&(struct open_args){.format.port=3})==-1);
        assert(ss_spi_close(3)==-1&&close_all()==-1);
        assert(clock_held&&pins_held==(f!=RETURN_CLOCK));
    }
    puts("PASS spi-service");
    return 0;
}
