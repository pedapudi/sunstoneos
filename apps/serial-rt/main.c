/* Serial service qualification through the public class (include/sunstone_serial.h), in the controller's internal loop (no pin
 * lease, no pin mux, the TX pad stays idle). Three parts, each timed against the 24 MHz system counter:
 *  1. rate sweep: one transfer of pseudo-random bytes at each baud rate the 24 MHz reference makes within 5000 ppm, checked
 *     byte for byte, with the payload rate against the line rate (10 bits a byte at 8N1);
 *  2. soak: 1 MiB on UART2 and 256 KiB on S_UART0 at 1.5 Mbaud (the most the 24 MHz reference gives; faster rates need a
 *     faster APB_UART parent clock), byte-exact, whose receive-trigger interrupts each give one wake latency sample;
 *  3. bursts of FIFO-half less one bytes that only the character-timeout interrupt can end, one wake latency sample each.
 * Wake latency is the time from the system counter in the controller interrupt handler (the trace's ticks) to the system
 * counter read in this task as ss_serial_wait returns, for the first interrupt event this task had not yet seen; it spans the
 * handler's wake, the scheduler and the return from the wait. The interrupt entry itself (GIC to handler) is not in it.
 * Parts 2 and 3 run idle and under load: a read-modify-write task (priority 1, one per core, 128 KiB each) on every
 * core but this task's core 2 (load 1), or on every core including core 2, where each wake preempts a running task (load 2).
 * It runs on core 2 (pinned here), with the default 4 KiB stack and 1 s progress window, and
 * declares its result size (ss_result_bytes).
 * apps/serial-rt/host.py decodes the record. */
#include "sunstone_app.h"
#include "sunstone_task_capacity.h"
#include "sunstone_serial.h"
#include "FreeRTOS.h"
#include "task.h"
#include <stdatomic.h>
#include <string.h>

void serial_rt_init(void);
void serial_rt_main(void);

#define MAGIC UINT64_C(0x31545254524553)   /* "SERRT1" little-endian, checked by host.py */
#define VERSION 1u
#define RING_BYTES 65536u
#define CHUNK 262144u
#define SAMPLES 16384u
#define HIST 48u
#define SWEEP_MAX 12u
#define DUMP_EVENTS 48u
#define SOAKS 4u
#define BURSTS 5u
#define APP_CORE 2u
#define LOAD_WORDS (16u*1024u)

struct stats {
    uint32_t samples, coalesced, overflow, reserved;
    uint32_t p50, p90, p99, p999, max, min;   /* ticks */
    uint32_t hist[HIST];                      /* 1 us buckets, the last one is everything above */
};
struct transfer {   /* one port, one baud rate, one pass of data */
    uint32_t port, baud_request, baud_actual, open_status, close_status, fault, fault_detail, status;
    uint32_t bytes, received, mismatches, rx_dropped, line_errors, events, events_dropped, interrupts;
    uint32_t cause[16];
    uint64_t armed_ticks, first_ticks, last_write_empty_ticks, last_rx_ticks;
};
struct burst_run {
    uint32_t port, baud_request, bursts, bytes_each, open_status, close_status, status, mismatches, interrupts, c2, c4, c12, other;
    uint32_t fault, fault_detail, load, reserved;
    struct stats wake;   /* the first interrupt of each burst to the application's wake */
    struct stats done;   /* the character-timeout interrupt to the application having read every byte of the burst */
};
struct soak_run {struct transfer t; struct stats rx_wake, tx_wake; uint32_t load, reserved;};
struct report {
    uint64_t magic; uint32_t version, sweeps, soaks, bursts, failed, reserved;
    struct transfer sweep[SWEEP_MAX];
    struct soak_run soak[SOAKS];
    struct burst_run burst[BURSTS];
    uint64_t load_sweeps[8];   /* passes each load task completed over the run: nonzero shows the load ran on that core */
    struct ss_serial_event dump[DUMP_EVENTS];   /* the first interrupt events of the UART2 1.5 Mbaud sweep transfer */
};
static struct report report;
/* The report is larger than the fixed 48-byte result record. */
const uint32_t ss_result_bytes = sizeof(struct report);

/* CPU load: one task per core at priority 1 (below this task's 2), each read-modify-writing its own 128 KiB. A
 * task runs while the load level covers its core, and sleeps on its notification otherwise. */
static uint64_t load_mem[8][LOAD_WORDS];
static atomic_uint load_level;
static volatile uint64_t load_pass[8];
static StaticTask_t load_tcb[8];
SS_LINKED_TASKS(workers, load_tcb);
static StackType_t load_stack[8][256];
static TaskHandle_t load_task[8];
static void load_worker(void *argument)
{
    const unsigned c=(unsigned)(uintptr_t)argument,need=c==APP_CORE?2u:1u;
    for(;;){
        while(atomic_load_explicit(&load_level,memory_order_acquire)<need)(void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
        while(atomic_load_explicit(&load_level,memory_order_acquire)>=need)
        {
            for(unsigned i=0;i<LOAD_WORDS;++i)load_mem[c][i]+=i^c;
            ++load_pass[c];
        }
    }
}
void serial_rt_init(void)
{
    for(unsigned c=0;c<8;++c)
        load_task[c]=ss_task_create_static_affinity_set(load_worker,"serial-load",sizeof(load_stack[c])/sizeof(load_stack[c][0]),
            (void *)(uintptr_t)c,1,load_stack[c],&load_tcb[c],1ul<<c);
}
static void load_set(unsigned level)
{
    atomic_store_explicit(&load_level,level,memory_order_release);
    for(unsigned c=0;c<8;++c)if(load_task[c])xTaskNotifyGive(load_task[c]);
}
static uint8_t tx_buf[CHUNK];
static uint32_t samples_rx[SAMPLES], samples_tx[SAMPLES], samples_done[SAMPLES];
static uint32_t done_n;
static uint32_t rx_n, tx_n, rx_over, tx_over, coalesced;
static uint32_t tx_state, rx_state;   /* the generator: the same sequence in both directions */

static inline uint8_t step(uint32_t *s){*s=*s*1664525u+1013904223u;return (uint8_t)(*s>>24);}
static void fill(uint32_t n){for(uint32_t i=0;i<n;++i)tx_buf[i]=step(&tx_state);}

static uint32_t at_rank(const uint32_t *v,uint32_t n,uint32_t num,uint32_t den)
{
    if(!n)return 0;
    uint64_t k=((uint64_t)n*num+den-1)/den;   /* the sample at this rank, from 1 */
    return v[k?k-1:0];
}
static void sort_u32(uint32_t *v,uint32_t n)
{
    for(uint32_t gap=n/2;gap;gap/=2)
        for(uint32_t i=gap;i<n;++i){const uint32_t x=v[i];uint32_t j=i;while(j>=gap&&v[j-gap]>x){v[j]=v[j-gap];j-=gap;}v[j]=x;}
}
static void summarize(struct stats *s,uint32_t *v,uint32_t n,uint32_t over)
{
    memset(s,0,sizeof(*s));
    s->samples=n;s->overflow=over;s->coalesced=coalesced;
    if(!n)return;
    sort_u32(v,n);
    s->min=v[0];s->max=v[n-1];
    s->p50=at_rank(v,n,50,100);s->p90=at_rank(v,n,90,100);s->p99=at_rank(v,n,99,100);s->p999=at_rank(v,n,999,1000);
    for(uint32_t i=0;i<n;++i){uint32_t b=v[i]/24u;if(b>=HIST)b=HIST-1u;++s->hist[b];}
}
static void samples_reset(void){rx_n=tx_n=rx_over=tx_over=coalesced=done_n=0;}

static uint64_t last_progress;
static void progress(void){const uint64_t t=ss_counter_ticks();if(t-last_progress>24u*250000u){last_progress=t;ss_progress();}}

/* One transfer of nbytes in chunks of up to CHUNK, then every byte compared. The interrupt events since the last wake are
 * consumed at each return from the wait: the first unseen one gives a wake sample, the rest count as coalesced. */
struct run {unsigned port; uint32_t next_event; uint32_t sent, got; uint32_t mismatches; int timed_out, call_failed; uint64_t last_rx_ticks;};
static void consume_rx(struct run *r,uint32_t limit)
{
    uint8_t buf[512];
    int n;
    while(r->got<limit&&(n=ss_serial_read(r->port,buf,limit-r->got<sizeof(buf)?limit-r->got:sizeof(buf)))>0){
        for(int i=0;i<n;++i)if(buf[i]!=step(&rx_state))++r->mismatches;
        r->got+=(uint32_t)n;
    }
}
static void consume_events(struct run *r,uint64_t w,int sample)
{
    struct ss_serial_event e;
    int first=1;
    while(ss_serial_event(r->port,r->next_event,&e)==1&&e.ticks<=w){
        ++r->next_event;
        if(e.cause==4||e.cause==12)r->last_rx_ticks=e.ticks;
        if(sample&&first){
            const uint32_t lat=(uint32_t)(w-e.ticks);
            if(e.cause==4||e.cause==12){if(rx_n<SAMPLES)samples_rx[rx_n++]=lat;else ++rx_over;}
            else if(e.cause==2){if(tx_n<SAMPLES)samples_tx[tx_n++]=lat;else ++tx_over;}
        }else ++coalesced;
        first=0;
    }
}
/* Send total bytes (fresh pseudo-random data), reading and judging as they arrive. wait_us bounds every sleep and the whole. */
static void transfer(struct run *r,uint32_t total,uint32_t limit_us,struct ss_serial_tx_result *last_tx,uint64_t *armed)
{
    const uint64_t end=ss_counter_ticks()+(uint64_t)limit_us*24u;
    uint32_t chunk_left=0,chunk_len=0;
    int writing=0;
    uint32_t sent_total=0;
    while(r->got<total){
        const uint32_t seen=ss_serial_events();
        if(!writing&&sent_total<total){
            chunk_len=total-sent_total<CHUNK?total-sent_total:CHUNK;
            fill(chunk_len);
            const int s=ss_serial_write(r->port,tx_buf,chunk_len,limit_us);
            if(s<0){r->call_failed=1;return;}
            if(s==1){writing=1;chunk_left=chunk_len;sent_total+=chunk_len;if(!*armed)*armed=ss_counter_ticks();}
        }
        if(writing){
            struct ss_serial_tx_result tx;
            const int s=ss_serial_write_result(r->port,&tx);
            if(s<0){r->call_failed=1;return;}
            if(s==1){writing=0;(void)chunk_left;*last_tx=tx;if(tx.status!=SS_SERIAL_TX_OK)r->timed_out=1;}
        }
        consume_rx(r,total);
        if(r->got>=total)break;
        const uint64_t now=ss_counter_ticks();
        if(now>=end){r->timed_out=1;return;}
        uint64_t remaining=(end-now)/24u;
        if(remaining>20000u)remaining=20000u;
        ss_serial_wait(seen,remaining?(uint32_t)remaining:1u);
        const uint64_t w=ss_counter_ticks();
        consume_events(r,w,1);
        progress();
    }
}
/* Read what the trace kept: the last interrupt that moved a received byte. */
static uint64_t last_rx_event(unsigned port,uint32_t events)
{
    struct ss_serial_event e;
    for(uint32_t i=events;i>0;--i)if(ss_serial_event(port,i-1u,&e)==1&&e.rx_moved)return e.ticks;
    return 0;
}
static int open_port(unsigned port,uint32_t baud,uint32_t trace,struct transfer *t)
{
    const struct ss_serial_format f={baud,SS_SERIAL_LOOPBACK,8,0,2,RING_BYTES,trace};
    int s;
    while((s=ss_serial_open(port,&f))==0)ss_serial_wait(ss_serial_events(),2000);
    t->port=port;t->baud_request=baud;t->open_status=(uint32_t)s;
    if(s!=1){struct ss_serial_info info;if(ss_serial_info(port,&info)==1){t->fault=info.fault;t->fault_detail=info.fault_detail;}}
    return s==1;
}
static void close_port(unsigned port,uint32_t *status)
{
    int s;
    while((s=ss_serial_close(port))==0)ss_serial_wait(ss_serial_events(),2000);
    *status=(uint32_t)s;
    if(s!=1)report.failed=1;
}
static void collect(struct transfer *t,struct run *r,unsigned port,uint32_t bytes,const struct ss_serial_tx_result *tx,uint64_t armed)
{
    struct ss_serial_info info;
    t->bytes=bytes;t->received=r->got;t->mismatches=r->mismatches;
    t->status=(r->timed_out?1u:0u)|(r->call_failed?2u:0u);
    if(r->got<bytes)t->status|=4u;
    if(ss_serial_info(port,&info)==1){
        t->baud_actual=info.baud_actual;t->rx_dropped=info.rx_dropped;t->line_errors=info.line_errors;t->events=info.events;
        t->events_dropped=info.events_dropped;t->interrupts=info.interrupts;t->fault=info.fault;t->fault_detail=info.fault_detail;
        memcpy(t->cause,info.cause,sizeof(t->cause));
        t->last_rx_ticks=last_rx_event(port,info.events);
    }else t->status|=2u;
    t->armed_ticks=armed;t->first_ticks=tx->first_ticks;t->last_write_empty_ticks=tx->empty_ticks;
    if(t->status||t->mismatches||t->line_errors||t->rx_dropped||t->fault)report.failed=1;
}

static void sweep(struct transfer *t,unsigned port,uint32_t baud,uint32_t bytes,int dump)
{
    struct run r={port,0,0,0,0,0,0,0};
    struct ss_serial_tx_result tx={0};
    uint64_t armed=0;
    tx_state=rx_state=0x1234abcdu^baud;
    /* the whole transfer at the line rate, plus 50 percent and 20 ms */
    const uint32_t limit=(uint32_t)((uint64_t)bytes*10u*1000000u/baud)*3u/2u+20000u;
    if(!open_port(port,baud,8192,t)){report.failed=1;return;}
    samples_reset();
    transfer(&r,bytes,limit,&tx,&armed);
    collect(t,&r,port,bytes,&tx,armed);
    if(dump)for(uint32_t i=0;i<DUMP_EVENTS;++i)if(ss_serial_event(port,i,&report.dump[i])!=1)break;
    close_port(port,&t->close_status);
}
static void soak(struct soak_run *s,unsigned port,uint32_t baud,uint32_t bytes,unsigned load)
{
    struct run r={port,0,0,0,0,0,0,0};
    struct ss_serial_tx_result tx={0};
    uint64_t armed=0;
    tx_state=rx_state=0x9e3779b9u;
    const uint32_t limit=(uint32_t)((uint64_t)bytes*10u*1000000u/baud)*3u/2u+50000u;
    if(!open_port(port,baud,32768,&s->t)){report.failed=1;return;}
    s->load=load;
    samples_reset();
    load_set(load);
    transfer(&r,bytes,limit,&tx,&armed);
    load_set(0);
    collect(&s->t,&r,port,bytes,&tx,armed);
    summarize(&s->rx_wake,samples_rx,rx_n,rx_over);
    summarize(&s->tx_wake,samples_tx,tx_n,tx_over);
    close_port(port,&s->t.close_status);
}
/* Bursts of fifo/2-1 bytes: no trigger-level interrupt, only the character timeout ends each one. */
static void bursts(struct burst_run *b,unsigned port,uint32_t baud,uint32_t count,uint32_t each,unsigned load)
{
    struct transfer t={0};
    struct run r={port,0,0,0,0,0,0,0};
    b->port=port;b->baud_request=baud;b->bursts=count;b->bytes_each=each;b->load=load;
    tx_state=rx_state=0x5eed5eedu;
    if(!open_port(port,baud,32768,&t)){b->open_status=t.open_status;b->fault=t.fault;b->fault_detail=t.fault_detail;report.failed=1;return;}
    b->open_status=1;
    samples_reset();
    load_set(load);
    const uint32_t burst_us=each*10u*1000000u/baud;
    for(uint32_t k=0;k<count;++k){
        struct ss_serial_tx_result tx;
        r.got=0;r.last_rx_ticks=0;
        const uint32_t base_bytes=each,limit=burst_us*3u+20000u;
        fill(base_bytes);
        int s;
        while((s=ss_serial_write(port,tx_buf,base_bytes,limit))==0)ss_serial_wait(ss_serial_events(),1000);
        if(s<0){b->status|=2;break;}
        const uint64_t end=ss_counter_ticks()+(uint64_t)limit*24u;
        int wrote=0;
        uint64_t done_at=0;
        while(r.got<base_bytes||!wrote){
            const uint32_t seen=ss_serial_events();
            if(!wrote){const int w=ss_serial_write_result(port,&tx);if(w<0){b->status|=2;break;}if(w==1){wrote=1;if(tx.status!=SS_SERIAL_TX_OK)b->status|=1;}}
            consume_rx(&r,base_bytes);
            if(r.got>=base_bytes&&!done_at){done_at=ss_counter_ticks();if(r.last_rx_ticks&&done_n<SAMPLES)samples_done[done_n++]=(uint32_t)(done_at-r.last_rx_ticks);}
            if(r.got>=base_bytes&&wrote)break;
            if(ss_counter_ticks()>=end){b->status|=4;break;}
            ss_serial_wait(seen,limit);
            consume_events(&r,ss_counter_ticks(),1);
        }
        if(b->status&7u)break;
        /* Let the character-timeout interrupt (after the last byte) arrive and be taken before the next burst. */
        const uint64_t quiet_until=ss_counter_ticks()+(uint64_t)(burst_us/each*8u+50u)*24u;
        while(ss_counter_ticks()<quiet_until){
            const uint32_t seen=ss_serial_events();
            consume_events(&r,ss_counter_ticks(),0);
            const uint64_t now=ss_counter_ticks();
            if(now>=quiet_until)break;
            ss_serial_wait(seen,(uint32_t)((quiet_until-now)/24u+1u));
            consume_events(&r,ss_counter_ticks(),1);
        }
        if(!(k&63u)){
            progress();
            /* The trace holds 32768 events; four to six a burst leaves room for the 3000 bursts of a run. */
        }
        if(r.next_event>30000u)break;
    }
    b->mismatches=r.mismatches;
    struct ss_serial_info info;
    if(ss_serial_info(port,&info)==1){
        b->interrupts=info.interrupts;b->c2=info.cause[2];b->c4=info.cause[4];b->c12=info.cause[12];
        b->other=info.interrupts-b->c2-b->c4-b->c12;
        if(info.fault||info.rx_dropped||info.line_errors)report.failed=1;
    }else b->status|=2;
    summarize(&b->wake,samples_rx,rx_n,rx_over);
    summarize(&b->done,samples_done,done_n,0);
    load_set(0);
    if(b->status||b->mismatches)report.failed=1;
    close_port(port,&b->close_status);
}

void serial_rt_main(void)
{
    static const struct {unsigned port;uint32_t baud;uint32_t bytes;} sweeps[]={
        {2,9600,256},{2,19200,512},{2,38400,1024},{2,57600,1536},{2,115200,3072},{2,500000,12800},{2,750000,19200},
        {2,1500000,38400},{7,115200,3072},{7,1500000,38400},{2,1500000,64},{2,1500000,256}};
    static const struct {unsigned port;uint32_t bytes;unsigned load;} soaks[SOAKS]={{2,4u*CHUNK,0},{7,CHUNK,0},{2,CHUNK,1},{2,CHUNK,2}};
    static const struct {unsigned port;uint32_t baud;uint32_t count;uint32_t each;unsigned load;} burst_list[BURSTS]={
        {2,1500000,1000,127,0},{2,1500000,1000,127,1},{2,1500000,1000,127,2},{2,115200,100,127,0},{7,1500000,500,31,0}};
    /* The wake latency is judged on a core other than the service core (core 0), as for every real-time guarantee. */
    vTaskCoreAffinitySet(xTaskGetCurrentTaskHandle(),1u<<APP_CORE);
    while(!ss_clock_ready()||ss_throttled()){
        if(ss_stop_requested())ss_fail(0x1c21);
        ss_progress();
        ss_usb_wait(1000);
    }
    report.magic=MAGIC;report.version=VERSION;last_progress=ss_counter_ticks();
    for(unsigned i=0;i<sizeof(sweeps)/sizeof(sweeps[0]);++i){sweep(&report.sweep[i],sweeps[i].port,sweeps[i].baud,sweeps[i].bytes,i==7);++report.sweeps;progress();}
    for(unsigned i=0;i<SOAKS;++i){soak(&report.soak[i],soaks[i].port,1500000,soaks[i].bytes,soaks[i].load);++report.soaks;ss_progress();}
    for(unsigned i=0;i<BURSTS;++i){bursts(&report.burst[i],burst_list[i].port,burst_list[i].baud,burst_list[i].count,burst_list[i].each,burst_list[i].load);++report.bursts;ss_progress();}
    for(unsigned c=0;c<8;++c)report.load_sweeps[c]=load_pass[c];
    ss_finish(&report,sizeof(report));
}
