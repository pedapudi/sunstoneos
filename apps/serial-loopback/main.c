/* Serial class loopback qualification: on UART2 and on S_UART0, each at 115200 and at 1,500,000 baud, in the controller's
 * internal loop (no pin mux, no pin lease, the TX pad untouched), measure what the later serial drivers size their waits from:
 * the TX and RX FIFO depth, the overrun behaviour, the receive-trigger interrupt, the character-timeout interrupt and the
 * TX-empty interrupt, each timed against the 24 MHz system counter. The OS service does every register operation and the
 * controller interrupt moves every byte (apps/os/serial.c); this application sleeps on the class wait between steps.
 *
 * The result is the 32-byte header and one config_record per (port, baud) in the order run; apps/serial-loopback/host.py
 * decodes it and compares it with the prediction (docs/designs/serial-class.md). */
#include "sunstone_app.h"
#include "sunstone_serial.h"
#include "FreeRTOS.h"
#include "task.h"
#include "sunstone_task_capacity.h"
#include <string.h>

void serial_loopback_main(void);
void serial_loopback_init(void);

#define MAGIC UINT64_C(0x31504f4f4c524553)   /* "SERLOOP1" little-endian, checked by host.py */
#define VERSION 1u
#define CONFIGS 4u
#define KEPT_EVENTS 6u
#define MAX_FIFO 256u
/* The receive ring holds four of the deepest FIFOs, so an overrun case fills the FIFO, not the ring; the trace keeps the
 * events of the longest case. */
#define RX_BYTES 1024u
#define TRACE_EVENTS 64u

/* A case: bytes written, what the interrupts did, what came back. status bit 0 the write did not finish in time, bit 1 the
 * bytes did not all arrive in time, bit 2 a class call failed. */
struct case_record {
    uint32_t bytes, events, received, mismatches;
    uint32_t c2, c4, c6, c12, other, status;
    struct ss_serial_tx_result tx;
    uint32_t kept, reserved;
    struct ss_serial_event event[KEPT_EVENTS];
};
_Static_assert(sizeof(struct case_record)==40+40+8+KEPT_EVENTS*24,"case record size");
struct config_record {
    uint32_t port, baud_request, open_status, close_status, fifo_bytes, baud_actual, divisor, plan_fcr;
    uint32_t plan_lcr, plan_mcr, fault, fault_detail, interrupts, spurious, strays, line_errors;
    uint32_t rx_dropped, events_dropped, reserved[2];
    uint32_t cause[16];
    struct ss_serial_state idle, held, after;
    uint64_t open_ticks, close_ticks;
    struct case_record depth, trigger, timeout, thre8, thre40;
};
_Static_assert(sizeof(struct config_record)==16*4+4*4+16*4+3*sizeof(struct ss_serial_state)+16+5*sizeof(struct case_record),"config record size");
struct report {uint64_t magic;uint32_t version,records,records_expected,failed;uint64_t reserved;struct config_record record[CONFIGS];};
_Static_assert(sizeof(struct report)==32+CONFIGS*sizeof(struct config_record),"report size");
static struct report report;
/* The report is larger than the fixed 48-byte result record. */
const uint32_t ss_result_bytes = sizeof(struct report);
static uint8_t pattern[MAX_FIFO+16u];
static uint8_t received[MAX_FIFO+16u];

/* Wait for done() with the class sleep, to limit_us from now; the sleep ends at the next interrupt event or at the limit. */
static int until(int (*done)(void *),void *context,uint32_t limit_us)
{
    const uint64_t end=ss_counter_ticks()+(uint64_t)limit_us*24u;
    for(;;){
        const uint32_t seen=ss_serial_events();
        if(done(context))return 1;
        const uint64_t now=ss_counter_ticks();
        if(now>=end)return 0;
        const uint64_t remaining=(end-now)/24u;
        ss_serial_wait(seen,remaining?(uint32_t)remaining:1u);
    }
}
static int control(unsigned port,unsigned op,uint32_t arg,struct ss_serial_state *state)
{
    int r;
    while((r=ss_serial_control(port,op,arg,state))==0)ss_serial_wait(ss_serial_events(),2000);
    return r;
}
struct write_wait {unsigned port;struct ss_serial_tx_result *result;int status;};
static int write_done(void *context)
{
    struct write_wait *w=context;
    w->status=ss_serial_write_result(w->port,w->result);
    return w->status!=0;
}
struct read_wait {unsigned port;uint32_t want,have;};
static int read_done(void *context)
{
    struct read_wait *r=context;
    int n;
    while(r->have<r->want&&(n=ss_serial_read(r->port,received+r->have,r->want-r->have))>0)r->have+=(uint32_t)n;
    return r->have>=r->want;
}

/* The events the interrupts logged for the case, counted by cause, and the first few kept as they were. */
static void gather(struct case_record *c,unsigned port)
{
    struct ss_serial_info info;
    if(ss_serial_info(port,&info)!=1){c->status|=4;return;}
    c->events=info.events;
    for(uint32_t i=0;i<info.events;++i){
        struct ss_serial_event e;
        if(ss_serial_event(port,i,&e)!=1)break;
        switch(e.cause){case 2:++c->c2;break;case 4:++c->c4;break;case 6:++c->c6;break;case 12:++c->c12;break;default:++c->other;}
        if(c->kept<KEPT_EVENTS)c->event[c->kept++]=e;
    }
}
static StaticTask_t writer;
SS_LINKED_TASKS(writer, writer);
static StackType_t writer_stack[1024];
static struct {unsigned port;uint32_t count,wait_us;} burst;
static void send_trigger(void *arg)
{
    (void)arg;
    /* The reader collects the write result after receiving the burst. */
    (void)ss_serial_write(burst.port,pattern,burst.count,burst.wait_us);
    vTaskSuspend(NULL);
}

static void run_case(struct case_record *c,unsigned port,uint32_t count,uint32_t wait_us,uint32_t want_back)
{
    memset(c,0,sizeof(*c));
    c->bytes=count;
    if(control(port,SS_SERIAL_TRACE_CLEAR,0,NULL)!=1){c->status|=4;return;}
    struct read_wait r={port,want_back,0};
    memset(received,0,sizeof(received));
    const int split=c==&report.record[0].trigger;
    if(split){
        /* On core 2 the priority-1 writer can run only once the priority-2 reader blocks.
         * Allow twice the frame budget for sleep so data found at timeout fails the timing check. */
        burst.port=port;burst.count=count;burst.wait_us=wait_us;
        if(!ss_task_create_static_affinity_set(send_trigger,"uart-tx",sizeof(writer_stack)/sizeof(*writer_stack),
                                              NULL,1,writer_stack,&writer,SS_CORE(2))){c->status|=4;return;}
        const uint64_t start=ss_counter_ticks();
        if(!until(read_done,&r,wait_us*2u)||ss_counter_ticks()-start>wait_us*24u)c->status|=2;
    }else{
        int s;
        while((s=ss_serial_write(port,pattern,count,wait_us))==0)ss_serial_wait(ss_serial_events(),1000);
        if(s<0){c->status|=4;return;}
    }
    struct write_wait w={port,&c->tx,0};
    if(!until(write_done,&w,wait_us*2u)||w.status!=1||c->tx.status!=SS_SERIAL_TX_OK)c->status|=1;
    if(!split&&!until(read_done,&r,wait_us))c->status|=2;
    c->received=r.have;
    for(uint32_t i=0;i<r.have;++i)if(received[i]!=pattern[i])++c->mismatches;
    gather(c,port);
}

static void run_config(struct config_record *r,unsigned port,uint32_t baud)
{
    const struct ss_serial_format format={baud,SS_SERIAL_LOOPBACK,8,0,2,RX_BYTES,TRACE_EVENTS};
    int status;
    const uint64_t t0=ss_counter_ticks();
    while((status=ss_serial_open(port,&format))==0)ss_serial_wait(ss_serial_events(),2000);
    r->port=port;r->baud_request=baud;r->open_status=(uint32_t)status;
    r->open_ticks=ss_counter_ticks()-t0;
    struct ss_serial_info info;
    if(status!=1){
        report.failed=1;
        if(ss_serial_info(port,&info)==1){r->fault=info.fault;r->fault_detail=info.fault_detail;}
        return;
    }
    if(ss_serial_info(port,&info)!=1){report.failed=1;return;}
    const uint32_t fifo=info.fifo_bytes,div=info.divisor;
    r->fifo_bytes=fifo;r->baud_actual=info.baud_actual;r->divisor=div;r->plan_fcr=info.plan_fcr;
    r->plan_lcr=info.plan_lcr;r->plan_mcr=info.plan_mcr;
    if(fifo>MAX_FIFO){report.failed=1;return;}
    /* One 10-bit frame is 160 divisor counts of the 24 MHz reference; the limits scale with it and never fall below 2 ms. */
    const uint32_t frame_us=(160u*div+23u)/24u;
    const uint32_t floor_us=2000u;
    if(control(port,SS_SERIAL_SAMPLE,0,&r->idle)!=1)report.failed=1;
    /* FIFO depth and overrun: hold the transmitter and the receive interrupts, send fifo+16 bytes. The first interrupt writes
     * until the TX FIFO is full, then nothing runs until the FIFO empties. Release: the receive FIFO fills, the remaining 16
     * bytes find it full (LSR.OE), and the first fifo bytes stay intact. Re-arm the receive interrupts to read them back. */
    {
        struct case_record *c=&r->depth;
        memset(c,0,sizeof(*c));
        c->bytes=fifo+16u;
        const uint32_t bound=((fifo+16u)*frame_us)*5u/4u+floor_us;
        if(control(port,SS_SERIAL_RX_IRQ,0,NULL)!=1||control(port,SS_SERIAL_HOLD_TX,1,NULL)!=1||
           control(port,SS_SERIAL_TRACE_CLEAR,0,NULL)!=1)c->status|=4;
        int s;
        while((s=ss_serial_write(port,pattern,fifo+16u,bound+floor_us))==0)ss_serial_wait(ss_serial_events(),1000);
        if(s<0)c->status|=4;
        else{
            /* The first interrupt follows the arming within microseconds; one sleep to its event, then the level. */
            const uint32_t seen=ss_serial_events();
            if(ss_serial_info(port,&info)==1&&!info.events)ss_serial_wait(seen,floor_us);
            if(control(port,SS_SERIAL_SAMPLE,0,&r->held)!=1)c->status|=4;
            if(control(port,SS_SERIAL_HOLD_TX,0,NULL)!=1)c->status|=4;
            struct write_wait w={port,&c->tx,0};
            if(!until(write_done,&w,bound)||w.status!=1||c->tx.status!=SS_SERIAL_TX_OK)c->status|=1;
            if(control(port,SS_SERIAL_SAMPLE,0,&r->after)!=1)c->status|=4;
            if(control(port,SS_SERIAL_RX_IRQ,1,NULL)!=1)c->status|=4;
            struct read_wait rw={port,fifo,0};
            memset(received,0,sizeof(received));
            if(!until(read_done,&rw,floor_us*2u))c->status|=2;
            c->received=rw.have;
            for(uint32_t i=0;i<rw.have;++i)if(received[i]!=pattern[i])++c->mismatches;
            gather(c,port);
        }
        if(control(port,SS_SERIAL_FLUSH,0,NULL)!=1)c->status|=4;
    }
    ss_progress();
    /* Receive trigger: half the FIFO in one burst reaches the trigger level exactly. */
    run_case(&r->trigger,port,fifo/2u,(fifo/2u+4u)*frame_us*5u/4u+floor_us,fifo/2u);
    /* Character timeout: one byte short of the trigger, so only the timeout can end the burst. The wait covers the burst
     * and the 4 character times of the timeout, with the margin. */
    run_case(&r->timeout,port,fifo/2u-1u,(fifo/2u+8u)*frame_us*5u/4u+floor_us,fifo/2u-1u);
    /* TX-empty interrupt after 8 bytes and after 40: the two differ by the frames between them. */
    run_case(&r->thre8,port,8,(8u+8u)*frame_us*5u/4u+floor_us,8);
    run_case(&r->thre40,port,40,(40u+8u)*frame_us*5u/4u+floor_us,40);
    if(ss_serial_info(port,&info)==1){
        r->interrupts=info.interrupts;r->spurious=info.spurious;r->strays=info.strays;r->line_errors=info.line_errors;
        r->rx_dropped=info.rx_dropped;r->events_dropped=info.events_dropped;memcpy(r->cause,info.cause,sizeof(r->cause));
        r->fault=info.fault;r->fault_detail=info.fault_detail;
    }
    const uint64_t t1=ss_counter_ticks();
    while((status=ss_serial_close(port))==0)ss_serial_wait(ss_serial_events(),2000);
    r->close_status=(uint32_t)status;
    r->close_ticks=ss_counter_ticks()-t1;
    if(ss_serial_info(port,&info)==1&&!r->fault){r->fault=info.fault;r->fault_detail=info.fault_detail;}
    if(status!=1)report.failed=1;
}
void serial_loopback_init(void)
{
    ss_main_task(2, 8192, SS_CORE(2));
    ss_progress_window(2000000);
}
void serial_loopback_main(void)
{
    static const struct {unsigned port;uint32_t baud;} configs[CONFIGS]={{2,115200},{2,1500000},{7,115200},{7,1500000}};
    /* The CPU clock owner raises both clusters while the application starts; run once it has finished and the thermal policy
     * is not throttling, so the measurement sees a settled system. */
    while(!ss_clock_ready()||ss_throttled()){
        ss_progress();
        ss_usb_wait(1000);
    }
    for(unsigned i=0;i<sizeof(pattern);++i)pattern[i]=(uint8_t)(i*7u+3u);
    report.magic=MAGIC;report.version=VERSION;report.records_expected=CONFIGS;
    for(unsigned i=0;i<CONFIGS;++i){
        run_config(&report.record[report.records],configs[i].port,configs[i].baud);
        ++report.records;
        ss_progress();
    }
    ss_finish(&report,sizeof(report));
}
