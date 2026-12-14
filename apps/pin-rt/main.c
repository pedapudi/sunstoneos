/* Header GPIO and PWM qualification through the public classes (include/sunstone_gpio.h, include/sunstone_pwm.h), with nothing
 * attached to the header. Four parts, each timed against the 24 MHz system counter:
 *  1. PWM: a waveform on header pin 33 (PD3, PWM0 channel 3) at several periods and duties, measured through the pad's own input
 *     paths: the GPIO data register read back to back for a window (ss_gpio_watch) and the channel's capture input;
 *  2. GPIO output: the level written and the level read back on header pin 36 (PD2);
 *  3. GPIO input: header pin 32 (PD1) with the pull-up and with the pull-down, which, with nothing driving the pad, sets the pad's
 *     level;
 *  4. GPIO edge: the same pin as an edge interrupt input, with the pull switched between up and down. The pad's own output cannot
 *     drive it (function 14, the interrupt, is an input function), so the pull is the only source the pin has. Each edge is
 *     stamped with the system counter in the handler; the time from the application's pull write to that stamp, and from the
 *     stamp to the application's wake, are reported, idle and with a CPU load task on every core.
 * It runs on core 2 (pinned here) with the default stack and progress window.
 * apps/pin-rt/host.py decodes the record. */
#include "sunstone_app.h"
#include "sunstone_task_capacity.h"
#include "sunstone_gpio.h"
#include "sunstone_pwm.h"
#include "FreeRTOS.h"
#include "task.h"
#include <stdatomic.h>
#include <string.h>

void pin_rt_init(void);
void pin_rt_main(void);

#define MAGIC UINT64_C(0x31545249505F5F31)   /* "1__PIRT1" little-endian, checked by host.py */
#define VERSION 1u
#define PWM_PIN 33u
#define OUT_PIN 36u
#define IN_PIN 32u
#define APP_CORE 2u
#define LOAD_WORDS (16u*1024u)
#define EDGES 512u
#define KEPT 16u
#define PWM_CASES 8u
#define SAMPLES 4096u
#define HIST 40u
#define TOGGLES 1000u

struct stats {
    uint32_t samples, overflow, p50, p90, p99, p999, max, min;   /* ticks */
    uint32_t hist[HIST];                                         /* 1 us buckets, the last is everything above */
};
struct pwm_case {
    uint32_t period_ns, duty_ns, flags, open_status, close_status, info_status, capture_status, watch_status;
    uint32_t pad_before, pad_after, taken, rising, falling, reserved;
    struct ss_pwm_info info;
    struct ss_pwm_capture capture;
    uint32_t period_min, period_mean, period_max, high_min, high_mean, high_max;   /* ticks of the system counter, from the pad watch */
    struct ss_gpio_edge edges[KEPT];
};
struct gpio_case {
    uint32_t open_out, write_levels[4], read_levels[4], out_status, close_out;
    uint32_t open_in, pull_up_level, pull_down_level, in_status, close_in;
    uint32_t watch_taken, watch_status, reserved;
    struct ss_gpio_edge settle[8];     /* the pad after the pull is switched down: the first edges the watch saw */
};
struct edge_run {
    uint32_t load, open_status, close_status, toggles, events, wrong_level, lost, status;
    struct stats trigger;   /* the application's pull write to the handler's stamp: the owner's work, the pad's rise and the interrupt entry */
    struct stats wake;      /* the handler's stamp to the application's return from ss_pin_wait */
};
struct diag {
    struct ss_gpio_info out_after, in_up, in_down, edge_open, edge_early, edge_end, pwm_open;
    uint32_t toggle_levels[8][3];   /* the pad right after the pull write, 100 us later, and after the wait for the event */
};
/* One edge of the idle run: the handler stamp to the application's wake, how long the application had slept in its last wait
 * before the stamp, the time since the previous edge's stamp, and whether a FreeRTOS tick count changed between the pull call and
 * the wake (a 1 ms tick fell inside that window). All ticks of the 24 MHz system counter. */
struct sample {uint32_t wake, slept, gap, tick_changed;};
struct idle_curve {uint32_t sleep_us; struct stats lateness;};   /* the lateness of a timed wait that nothing ends early */
#define CURVE_POINTS 9u
struct report {
    uint64_t magic; uint32_t version, pwm_cases, edge_runs, failed;
    struct pwm_case pwm[PWM_CASES];
    struct gpio_case gpio;
    struct edge_run edge[2];
    struct diag diag;
    uint64_t load_passes[8];
    struct idle_curve curve[CURVE_POINTS];
    struct sample idle_samples[TOGGLES];
};
static struct report report;
/* The report is larger than the fixed 48-byte result record. */
const uint32_t ss_result_bytes = sizeof(struct report);
static uint32_t samples_a[SAMPLES], samples_b[SAMPLES];

static atomic_uint load_level;
static volatile uint64_t load_pass[8];
static uint64_t load_mem[8][LOAD_WORDS];
static StaticTask_t load_tcb[8];
SS_LINKED_TASKS(workers, load_tcb);
static StackType_t load_stack[8][256];
static TaskHandle_t load_task[8];
static void load_worker(void *argument)
{
    const unsigned c=(unsigned)(uintptr_t)argument,need=c==APP_CORE?2u:1u;
    for(;;){
        while(atomic_load_explicit(&load_level,memory_order_acquire)<need)(void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
        while(atomic_load_explicit(&load_level,memory_order_acquire)>=need){
            for(unsigned i=0;i<LOAD_WORDS;++i)load_mem[c][i]+=i^c;
            ++load_pass[c];
        }
    }
}
void pin_rt_init(void)
{
    for(unsigned c=0;c<8;++c)
        load_task[c]=ss_task_create_static_affinity_set(load_worker,"pin-load",sizeof(load_stack[c])/sizeof(load_stack[c][0]),
            (void *)(uintptr_t)c,1,load_stack[c],&load_tcb[c],1ul<<c);
}
static void load_set(unsigned level)
{
    atomic_store_explicit(&load_level,level,memory_order_release);
    for(unsigned c=0;c<8;++c)if(load_task[c])xTaskNotifyGive(load_task[c]);
}

static void sort_u32(uint32_t *v,uint32_t n)
{
    for(uint32_t gap=n/2;gap;gap/=2)
        for(uint32_t i=gap;i<n;++i){const uint32_t x=v[i];uint32_t j=i;while(j>=gap&&v[j-gap]>x){v[j]=v[j-gap];j-=gap;}v[j]=x;}
}
static uint32_t at(const uint32_t *v,uint32_t n,uint32_t num,uint32_t den)
{if(!n)return 0;uint64_t k=((uint64_t)n*num+den-1)/den;return v[k?k-1:0];}
static void summarize(struct stats *s,uint32_t *v,uint32_t n,uint32_t over)
{
    memset(s,0,sizeof(*s));
    s->samples=n;s->overflow=over;
    if(!n)return;
    sort_u32(v,n);
    s->min=v[0];s->max=v[n-1];
    s->p50=at(v,n,50,100);s->p90=at(v,n,90,100);s->p99=at(v,n,99,100);s->p999=at(v,n,999,1000);
    for(uint32_t i=0;i<n;++i){uint32_t b=v[i]/24u;if(b>=HIST)b=HIST-1u;++s->hist[b];}
}

/* The calls repeat after a wait until they return 1 or -1. */
#define CALL(expr) ({int r_;while((r_=(expr))==0)ss_pin_wait(ss_pin_events(),2000);r_;})

static struct ss_gpio_edge watch_edges[EDGES];
static void analyze(struct pwm_case *c)
{
    uint64_t period_sum=0,high_sum=0;
    uint32_t period_n=0,high_n=0;
    uint64_t last_rise=0,rise_at=0;
    int have_rise=0;
    c->period_min=c->high_min=UINT32_MAX;
    c->rising=c->falling=0;
    for(uint32_t i=1;i<c->taken;++i){
        const struct ss_gpio_edge *e=&watch_edges[i];
        if(e->level){
            ++c->rising;
            if(have_rise){
                const uint32_t p=(uint32_t)(e->ticks-last_rise);
                period_sum+=p;++period_n;
                if(p<c->period_min)c->period_min=p;
                if(p>c->period_max)c->period_max=p;
            }
            last_rise=rise_at=e->ticks;have_rise=1;
        }else{
            ++c->falling;
            if(have_rise){
                const uint32_t h=(uint32_t)(e->ticks-rise_at);
                high_sum+=h;++high_n;
                if(h<c->high_min)c->high_min=h;
                if(h>c->high_max)c->high_max=h;
            }
        }
    }
    c->period_mean=period_n?(uint32_t)(period_sum/period_n):0;
    c->high_mean=high_n?(uint32_t)(high_sum/high_n):0;
    if(!period_n)c->period_min=0;
    if(!high_n)c->high_min=0;
    memcpy(c->edges,watch_edges,sizeof(c->edges));
}
static void pwm_case(struct pwm_case *c,uint32_t period_ns,uint32_t duty_ns,uint32_t window_us)
{
    memset(c,0,sizeof(*c));
    c->period_ns=period_ns;c->duty_ns=duty_ns;c->flags=SS_PWM_ACTIVE_HIGH|SS_PWM_CAPTURE;
    unsigned level=2;
    /* The pad before the open: the PWM class is closed, so only a pin the GPIO class holds can be read: open it as an input first. */
    const struct ss_gpio_config in={SS_GPIO_INPUT,SS_GPIO_PULL_NONE,1,0,0,0};
    if(CALL(ss_gpio_open(PWM_PIN,&in))==1&&CALL(ss_gpio_read(PWM_PIN,&level))==1)c->pad_before=level;else c->pad_before=0xff;
    (void)CALL(ss_gpio_close(PWM_PIN));
    const struct ss_pwm_config cfg={period_ns,duty_ns,c->flags};
    c->open_status=(uint32_t)CALL(ss_pwm_open(PWM_PIN,&cfg));
    if(c->open_status!=1){report.failed=1;return;}
    c->info_status=(uint32_t)CALL(ss_pwm_info(PWM_PIN,&c->info));
    if(period_ns==100000&&duty_ns==50000)(void)CALL(ss_gpio_info(PWM_PIN,&report.diag.pwm_open));
    /* Let the output settle for a few periods (not less than 2 ms), then watch the pad. */
    uint64_t until=ss_counter_ticks()+(uint64_t)(period_ns/1000u*4u+2000u)*24u;
    while(ss_counter_ticks()<until)ss_pin_wait(ss_pin_events(),500);
    uint32_t taken=0;
    c->watch_status=(uint32_t)CALL(ss_gpio_watch(PWM_PIN,watch_edges,EDGES,window_us,&taken));
    c->taken=taken;
    struct ss_pwm_capture cap;
    c->capture_status=(uint32_t)CALL(ss_pwm_capture(PWM_PIN,&cap,(period_ns/1000u*2u+100u)*24u));
    c->capture=cap;
    if(c->watch_status==1)analyze(c);
    c->close_status=(uint32_t)CALL(ss_pwm_close(PWM_PIN));
    if(c->close_status!=1)report.failed=1;
    /* after the close the pad must be idle: read it through the GPIO class again */
    level=2;
    if(CALL(ss_gpio_open(PWM_PIN,&in))==1&&CALL(ss_gpio_read(PWM_PIN,&level))==1)c->pad_after=level;else c->pad_after=0xff;
    (void)CALL(ss_gpio_close(PWM_PIN));
}
static void gpio_case(struct gpio_case *g)
{
    const struct ss_gpio_config out={SS_GPIO_OUTPUT,SS_GPIO_PULL_NONE,1,0,0,0};
    g->open_out=(uint32_t)CALL(ss_gpio_open(OUT_PIN,&out));
    if(g->open_out==1){
        static const unsigned seq[4]={1,0,1,0};
        for(unsigned i=0;i<4;++i){
            unsigned level=2;
            if(CALL(ss_gpio_write(OUT_PIN,seq[i]))!=1)g->out_status|=1u<<i;
            g->write_levels[i]=seq[i];
            if(CALL(ss_gpio_read(OUT_PIN,&level))!=1)g->out_status|=0x10u<<i;
            g->read_levels[i]=level;
        }
        (void)CALL(ss_gpio_info(OUT_PIN,&report.diag.out_after));
        g->close_out=(uint32_t)CALL(ss_gpio_close(OUT_PIN));
    }
    struct ss_gpio_config in={SS_GPIO_INPUT,SS_GPIO_PULL_UP,1,0,0,0};
    g->open_in=(uint32_t)CALL(ss_gpio_open(IN_PIN,&in));
    if(g->open_in==1){
        unsigned level=2;
        /* a few microseconds for the pad to follow the pull */
        uint64_t t=ss_counter_ticks()+24u*1000u;while(ss_counter_ticks()<t)ss_pin_wait(ss_pin_events(),200);
        if(CALL(ss_gpio_read(IN_PIN,&level))==1)g->pull_up_level=level;else g->in_status|=1;
        (void)CALL(ss_gpio_info(IN_PIN,&report.diag.in_up));
        if(CALL(ss_gpio_pull(IN_PIN,SS_GPIO_PULL_DOWN))!=1)g->in_status|=2;
        uint32_t taken=0;
        g->watch_status=(uint32_t)CALL(ss_gpio_watch(IN_PIN,watch_edges,8,200,&taken));
        g->watch_taken=taken;
        memcpy(g->settle,watch_edges,sizeof(g->settle));
        t=ss_counter_ticks()+24u*1000u;while(ss_counter_ticks()<t)ss_pin_wait(ss_pin_events(),200);
        level=2;
        if(CALL(ss_gpio_read(IN_PIN,&level))==1)g->pull_down_level=level;else g->in_status|=4;
        (void)CALL(ss_gpio_info(IN_PIN,&report.diag.in_down));
        g->close_in=(uint32_t)CALL(ss_gpio_close(IN_PIN));
    }
}
static void edge_run(struct edge_run *r,unsigned load)
{
    memset(r,0,sizeof(*r));
    r->load=load;
    struct ss_gpio_config cfg={SS_GPIO_EDGE,SS_GPIO_PULL_DOWN,1,0,SS_GPIO_BOTH,2*TOGGLES+16u};
    r->open_status=(uint32_t)CALL(ss_gpio_open(IN_PIN,&cfg));
    if(r->open_status!=1){report.failed=1;return;}
    if(!load)(void)CALL(ss_gpio_info(IN_PIN,&report.diag.edge_open));
    load_set(load);
    uint32_t na=0,nb=0,over=0,next=0;
    uint32_t pull=SS_GPIO_PULL_DOWN;
    uint64_t last_ack=0,prev_stamp=0;
    /* let the pad settle low and drop any edge the open's own pull set raised */
    { uint64_t t=ss_counter_ticks()+24u*2000u;while(ss_counter_ticks()<t)ss_pin_wait(ss_pin_events(),500); }
    { struct ss_gpio_event e;while(ss_gpio_event(IN_PIN,next,&e)==1)++next; }
    for(uint32_t k=0;k<TOGGLES;++k){
        pull=pull==SS_GPIO_PULL_DOWN?SS_GPIO_PULL_UP:SS_GPIO_PULL_DOWN;
        const uint32_t want=pull==SS_GPIO_PULL_UP?1u:0u;
        const uint32_t seen=ss_pin_events();
        const uint64_t t_cmd=ss_counter_ticks();
        const uint32_t tick_cmd=(uint32_t)xTaskGetTickCount();
        int s;
        while((s=ss_gpio_pull(IN_PIN,pull))==0)ss_pin_wait(ss_pin_events(),2000);
        if(s!=1){r->status|=1;break;}
        (void)seen;
        /* wait for the edge of this toggle: an event after the previous ones, or 5 ms */
        const uint64_t end=ss_counter_ticks()+24u*5000u;
        struct ss_gpio_event e;
        int got=0;
        uint64_t t_wait=ss_counter_ticks();
        for(;;){
            const uint32_t sq=ss_pin_events();
            if(ss_gpio_event(IN_PIN,next,&e)==1){got=1;break;}
            if(ss_counter_ticks()>=end)break;
            t_wait=ss_counter_ticks();
            ss_pin_wait(sq,1000);
        }
        const uint64_t w=ss_counter_ticks();
        const uint32_t tick_now=(uint32_t)xTaskGetTickCount();
        if(!got){
            r->status|=2;
            ss_progress();
            if(!load&&k==19)(void)CALL(ss_gpio_info(IN_PIN,&report.diag.edge_early));
            if(next==0&&k>=19){r->status|=4;break;}
            continue;
        }
        ++next;
        if(e.level!=want)++r->wrong_level;
        if(e.ticks>=t_cmd&&na<SAMPLES)samples_a[na++]=(uint32_t)(e.ticks-t_cmd);else ++over;
        if(w>=e.ticks&&nb<SAMPLES)samples_b[nb++]=(uint32_t)(w-e.ticks);else ++over;
        if(!load&&k<TOGGLES){
            report.idle_samples[k]=(struct sample){(uint32_t)(w-e.ticks),e.ticks>t_wait?(uint32_t)(e.ticks-t_wait):0u,
                prev_stamp&&e.ticks>prev_stamp?(uint32_t)(e.ticks-prev_stamp):0u,tick_now!=tick_cmd};
        }
        prev_stamp=e.ticks;
        last_ack=w;
        /* the pad's level right after a pull write and 100 us later, for the first toggles: read after the sample is taken, so that
         * these calls cannot delay the wake that the sample measures */
        if(!load&&k<8){
            unsigned l0=2,l1=2;
            (void)CALL(ss_gpio_read(IN_PIN,&l0));
            const uint64_t t=ss_counter_ticks()+24u*100u;while(ss_counter_ticks()<t)ss_pin_wait(ss_pin_events(),50);
            (void)CALL(ss_gpio_read(IN_PIN,&l1));
            report.diag.toggle_levels[k][0]=l0;report.diag.toggle_levels[k][1]=l1;
        }
        /* space the toggles: the pad and the application settle for 300 us */
        const uint64_t gap=ss_counter_ticks()+24u*300u;
        while(ss_counter_ticks()<gap)ss_pin_wait(ss_pin_events(),100);
        if(!(k&15u))ss_progress();
    }
    (void)last_ack;
    if(!load)(void)CALL(ss_gpio_info(IN_PIN,&report.diag.edge_end));
    load_set(0);
    uint32_t lost=0;
    (void)ss_gpio_lost(IN_PIN,&lost);
    r->toggles=TOGGLES;r->events=next;r->lost=lost;
    summarize(&r->trigger,samples_a,na,over);
    summarize(&r->wake,samples_b,nb,0);
    r->close_status=(uint32_t)CALL(ss_gpio_close(IN_PIN));
    if(r->status||r->close_status!=1||r->wrong_level||lost)report.failed=1;
}

/* How late a timed wait ends after an idle of each length, with no event to end it: the exit latency of whatever state the core
 * took, against how long it slept. */
static void idle_curve(struct idle_curve *c)
{
    static const uint32_t points[CURVE_POINTS]={20,50,100,200,400,1000,3000,10000,30000};
    for(unsigned i=0;i<CURVE_POINTS;++i){
        uint32_t n=0;
        c[i].sleep_us=points[i];
        const unsigned count=points[i]>=10000?30:points[i]>=3000?60:100;
        for(unsigned k=0;k<count;++k){
            const uint64_t t0=ss_counter_ticks();
            const uint64_t due=t0+(uint64_t)points[i]*24u;
            ss_pin_wait(ss_pin_events(),points[i]);
            const uint64_t t1=ss_counter_ticks();
            if(n<SAMPLES)samples_a[n++]=t1>due?(uint32_t)(t1-due):0u;
            if(!(k&7u))ss_progress();
        }
        summarize(&c[i].lateness,samples_a,n,0);
    }
}
void pin_rt_main(void)
{
    static const struct {uint32_t period_ns,duty_ns,window_us;} cases[PWM_CASES]={
        {1000000,500000,6000},{100000,50000,2000},{100000,25000,2000},{100000,90000,2000},
        {25000,15000,1000},{10000,5000,600},{25000,2500,1000},{2000000,1000000,12000}};
    vTaskCoreAffinitySet(xTaskGetCurrentTaskHandle(),1u<<APP_CORE);
    while(!ss_clock_ready()||ss_throttled()){
        if(ss_stop_requested())ss_fail(0x1c21);
        ss_progress();
        ss_usb_wait(1000);
    }
    report.magic=MAGIC;report.version=VERSION;
    for(unsigned i=0;i<PWM_CASES;++i){pwm_case(&report.pwm[i],cases[i].period_ns,cases[i].duty_ns,cases[i].window_us);++report.pwm_cases;ss_progress();}
    gpio_case(&report.gpio);ss_progress();
    edge_run(&report.edge[0],0);++report.edge_runs;ss_progress();
    edge_run(&report.edge[1],2);++report.edge_runs;ss_progress();
    idle_curve(report.curve);
    for(unsigned c=0;c<8;++c)report.load_passes[c]=load_pass[c];
    ss_finish(&report,sizeof(report));
}
