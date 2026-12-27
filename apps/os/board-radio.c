#define SUNSTONE_AIC8800_FAULT_SITE_CAPTURE 1
#include "radio.h"
#include "usb-net.h"
#include "os-services.h"
#include "os_priority_order.h"
#include "application.h"
#include "a733_range.h"
#include "a733_storage_digest.h"
#include "sunstone_wifi.h"
#ifdef SUNSTONE_A733_OS
#include "../os/wifi-card.h"
#include "os-boot.h"
#include "../os/os-locale.h"
#endif
#include "sunstone_net_memory.h"
#include <string.h>
#include "a733_radio_profile.h"
#include "radio-bench.h"
/* Present in the OS image only (apps/os); the association stage fails cleanly without them. */
/* The CE owner's reservoir (apps/os/ce.c); absent outside the OS image. */
extern int os_ce_entropy_want(TaskHandle_t) __attribute__((weak));
extern int os_ce_entropy_ready(void) __attribute__((weak));
extern void os_ce_entropy_stats(unsigned *blocks,unsigned *irqs,unsigned *wait_wakes,unsigned *wait_deadline_wakes) __attribute__((weak));
extern int os_ce_entropy_failed(void) __attribute__((weak));
extern int os_ce_entropy_bytes(void *,uint8_t *,size_t) __attribute__((weak));
extern int os_radio_quiesce_fault(uint32_t,const void *) __attribute__((weak));
extern int ss_wifi_credential(const uint8_t **,size_t *,const uint8_t **,const uint8_t **,size_t *) __attribute__((weak));
/* The declared time server, the volume's /sunstone/time (apps/os/radio.c), in the OS image only. */
extern int os_time_server(uint8_t address[4],uint16_t *port) __attribute__((weak));
/* The OS image's start of the Wi-Fi station at the first network call (apps/os/radio.c). */
extern int os_radio_station_open(void) __attribute__((weak));
/* Construction is single-threaded: before the scheduler starts, or afterwards on the owner task itself, which has not
 * started the radio yet (the OS image builds the radio on its owner task at the radio service's first open). */
static int constructing(TaskHandle_t owner)
{return xTaskGetSchedulerState()==taskSCHEDULER_NOT_STARTED||(owner&&xTaskGetCurrentTaskHandle()==owner);}
extern uint32_t os_bluetooth_boot_baud(void) __attribute__((weak));
static uint32_t bluetooth_boot_baud(void)
{return os_bluetooth_boot_baud?os_bluetooth_boot_baud():0;}
enum { STARTING,CONNECTING,SECURING,ONLINE,SCANNING,SCANNED,SHUTTING_DOWN,DOWN };
/* The recovery machine's steps (recover_poll). */
enum {
    RECOVER_NONE,
    RECOVER_PARK,
    RECOVER_DISCONNECT,
    RECOVER_RETIRE,
    RECOVER_FINISH,
    RECOVER_BACKOFF,
    RECOVER_SCAN,
    RECOVER_CONNECT,
    RECOVER_SECURITY,
    RECOVER_RESUME
};
/* The network task runs in the owner's event-driven passes and serves the local and HTTP exchanges. */
static int task_ready(struct board_radio *r);
#ifdef SUNSTONE_A733_OS
static struct os_wifi_scan *live_survey;
static int wifi_update(struct board_radio *, const struct os_wifi_update *);
#endif
static void owner_calls(struct board_radio *,int);
#ifdef SUNSTONE_A733_OS
enum wifi_status_update { WIFI_STATE, WIFI_SAMPLE, WIFI_MEASURED, WIFI_FAILED };
static void publish_status(struct board_radio *,enum wifi_status_update);
int os_wifi_station_built(void);
#endif
/* One queue for the image, including calls posted before the selected link starts.
 * Only that link's owner touches call_pending or closes call_head. */
static struct sunstone_net_call closed_calls,*call_pending;
static struct net *usb_net; /* Published once before any USB socket. Retained through shutdown. */
/* Optional outside the OS image. Image selection never changes after boot. */
#ifndef SUNSTONE_A733_OS
extern TaskHandle_t os_usb_net_owner(void) __attribute__((weak));
extern int os_usb_net_open(void) __attribute__((weak));
#endif
static TaskHandle_t usb_net_selected(void)
{
#ifndef SUNSTONE_A733_OS
    if(!os_usb_net_owner)return NULL;
#endif
    return os_usb_net_owner();
}
static struct sunstone_net_call *_Atomic call_head;
static struct board_radio *_Atomic call_radio; /* the one radio whose owner performs the calls; NULL until it is built */
#include "sunstone_deadline.h"
static int event_work(void *);
/* Elapsed time before an owner stops repeating advancing station steps. At
 * 25 MHz four-bit SDIO this covers the largest 4,096-byte receive. */
#define BOARD_RADIO_POLL_BUDGET_US 500u
static int platform_id(void *context,uint8_t id[16])
{
    const struct board_radio_chip_id *source=context;
    if(!source||!source->secure_read_record||!id)return 0;
    /* Allwinner's platform API returns the four words in native little endian. */
    for(unsigned i=0;i<4;++i)for(unsigned j=0;j<4;++j)
        id[4*i+j]=(uint8_t)(source->words[i]>>(8*j));
    return 1;
}
static void *report_allocate(void *context,size_t bytes){(void)context;return sunstone_net_memory(bytes);}
/* The address stage's network random numbers, which the network task takes for its secret when it starts
 * (aic8800_netdev_activate). The owner fills the words from the CE reservoir (address_refill); a missing word refuses
 * the start. */
static int address_random32(void *context,uint32_t *value)
{
    struct board_radio *r=context;
    unsigned take=atomic_load_explicit(&r->net_random_take,memory_order_relaxed);
    if(take==atomic_load_explicit(&r->net_random_put,memory_order_acquire)){
        atomic_store_explicit(&r->net_random_short,1,memory_order_relaxed);return 0;}
    volatile uint32_t *slot=&r->net_random[take%16u];
    *value=*slot;*slot=0;
    atomic_store_explicit(&r->net_random_take,take+1u,memory_order_release);return 1;
}
/* Words the network task must have before it starts: its secret's four words. */
#define ADDRESS_START_WORDS 4u
/* Owner task: top the words up from the CE reservoir, one 4-byte draw each, while there is room and the reservoir holds
 * bytes. */
static void address_refill(struct board_radio *r)
{
    unsigned put=atomic_load_explicit(&r->net_random_put,memory_order_relaxed);
    while(put-atomic_load_explicit(&r->net_random_take,memory_order_acquire)<16u){
        uint8_t bytes[4];
        if(!os_ce_entropy_bytes||!os_ce_entropy_bytes(NULL,bytes,sizeof(bytes)))break;
        uint32_t word;memcpy(&word,bytes,4);((volatile uint8_t *)bytes)[0]=0;((volatile uint8_t *)bytes)[1]=0;
        ((volatile uint8_t *)bytes)[2]=0;((volatile uint8_t *)bytes)[3]=0;
        r->net_random[put%16u]=word;++put;atomic_store_explicit(&r->net_random_put,put,memory_order_release);
    }
}
static void report_release(void *context,void *memory){(void)context;sunstone_net_memory_release(memory);}
int board_radio_init(struct board_radio *r,const struct board_radio_config *input)
{
    if(!r||r->self||!input||!constructing(input->station.owner_task)||
        !a733_ranges_disjoint(r,sizeof(*r),input,sizeof(*input)))return 0;
    const struct board_radio_config *c=input;
    unsigned staged=c->report_memory.allocate!=NULL;
    if(!c->scan_only||!staged||!c->scan_timeout_us)return 0;
    if(c->associate&&(!c->scan_only||c->enumeration_only||!c->connect_timeout_us||!c->security_timeout_us||
        !c->security.command_timeout))return 0;
    /* The address stage: DHCP with the network's own bounds, one name to resolve, and a client task. */
    if(c->address&&(!c->associate||!staged||!c->address_timeout_us||!c->network.network.dhcp||
        !c->network.network.entropy_record||!c->network.network.tx_timeout||
        !c->network.network.address_timeout||!c->network.clients[0]||
        c->network.bootstrap!=c->station.owner_task||
        !c->resolve_name||!c->resolve_bytes||c->resolve_bytes>=SUNSTONE_NET_NAME_BYTES||
        !c->resolve_timeout||c->resolve_timeout>portMAX_DELAY/2))return 0;
    /* The data stage: an address-stage owner, a request in one network payload, a body to count, and a startup deadline
     * that leaves the close and the fence their bounds. */
    if(c->data&&(!c->address||!c->data_request||!c->data_request_bytes||c->data_request_bytes>SUNSTONE_NET_BYTES||
        !c->data_body_bytes||c->startup_deadline_us<=DATA_CLOSE_BOUND_US+ADDRESS_FENCE_BOUND_US))return 0;
    if(c->lan&&!c->data)return 0;
    /* The serve stage: an address-stage owner whose startup deadline leaves the fence its bound. */
    if(c->serve&&(!c->address||c->data||c->startup_deadline_us<=ADDRESS_FENCE_BOUND_US))return 0;
    if(staged&&(!c->report_memory.release||!c->scan_timeout_us))return 0;
    if(!c->shared||!c->shared->used||!c->chip_id||!c->chip_id->secure_read_record||
        !c->recovery_state||!a733_ranges_disjoint(r,sizeof(*r),c->recovery_state,sizeof(*c->recovery_state))||
        !a733_ranges_disjoint(r,sizeof(*r),c->shared,sizeof(*c->shared))||
        !a733_ranges_disjoint(r,sizeof(*r),c->chip_id,sizeof(*c->chip_id))||
        c->startup_deadline_us<c->station.bootstrap_deadline)return 0;
    r->self=r;r->config=*c;atomic_init(&r->failed,1);atomic_init(&r->network_started,0);
    atomic_init(&r->client_status,0);atomic_init(&r->verified_received,0);
    atomic_init(&r->net_random_put,0);atomic_init(&r->net_random_take,0);atomic_init(&r->net_random_short,0);
    atomic_init(&r->address_result,0);atomic_init(&r->address_resolved,0);
    struct board_radio_config *p=&r->config;
    p->station.runtime.read_platform_id=platform_id;
    p->station.runtime.context=(void *)p->chip_id;
    if(p->address){p->network.network.random32=address_random32;p->network.network.entropy_context=(void *)r;}
    p->network.network.transport=&r->station.transport;
    p->network.network.dispatcher=&r->station.dispatcher;
    if(staged&&!a733_radio_report_init(&r->report,&p->report_memory))return 0;
    /* The buffers of every CMD53: the transport's receive and command buffers and the data path's frame. SDC1 moves
     * them by descriptor DMA, as the board kernel moves all SMHC data. */
    const struct a733_radio_dma_region dma_regions[]={
        {r->station.transport.rx,sizeof(r->station.transport.rx)},{r->station.transport.tx,sizeof(r->station.transport.tx)},
        {r->station.data.request,sizeof(r->station.data.request)}};
    if(!a733_radio_platform_native_init(&r->native,&p->shared->locks,p->station.owner_task)||
        !a733_radio_platform_native_dma(&r->native,dma_regions,sizeof(dma_regions)/sizeof(dma_regions[0]))||
        !a733_radio_platform_init(&r->platform,&p->platform,&r->native.operations,&r->native,
            &p->shared->clocks,&p->shared->pins,&p->shared->rails,&p->shared->pmic)||
        ((!p->enumeration_only||p->four_bit)&&!a733_radio_platform_four_bit(&r->platform))||
        (p->first_run_guard&&!a733_radio_platform_first_run_guard(&r->platform))||
        !a733_radio_init(&r->station,&r->platform,&p->station))return 0;
    if(!a733_radio_events_init(&r->events,&r->platform,p->station.owner_task))return 0;
    /* Calls posted before now stay queued; a queue that an earlier radio closed opens again. */
    struct sunstone_net_call *closed=&closed_calls;
    if(!usb_net_selected())(void)atomic_compare_exchange_strong_explicit(&call_head,&closed,NULL,memory_order_acq_rel,memory_order_relaxed);
    atomic_store_explicit(&call_radio,r,memory_order_release);
    r->constructed=1;atomic_store_explicit(&r->failed,0,memory_order_release);return 1;
}
/* The OS supplies the supervision certificate; the non-OS board composition
 * has its own watchdog policy and may omit this hook. */
extern int os_radio_owner_blocked_until(uint64_t) __attribute__((weak));
extern int os_radio_client_blocked_until(uint64_t) __attribute__((weak));
static uint64_t event_min(uint64_t a,uint64_t b){return b&&(!a||b<a)?b:a;}
/* The supervision certificate for a wait until until: 0 granted (or no OS to grant it), 1 refused because until has
 * passed since the caller computed it, -1 refused otherwise. The owner's timers can be short (a held frame re-reads
 * the chip's buffers one bus frame time later, 123 us), so until can pass while the owner prepares its wait. That is a
 * timer that matured, not a failure: treating it as a refusal parked the owner for good (runs 3d0af815 to 49022362). */
static int certify(int (*blocked_until)(uint64_t),uint64_t until)
{
    if(!blocked_until||blocked_until(until))return 0;
    return until<=sunstone_deadline_now_us()?1:-1;
}
static int event_work(void *cookie)
{
    struct board_radio *r=cookie;
    if(!r||!r->constructed||!a733_radio_events_begin(&r->events))return -1;
    r->wake_cause=0;
    uint64_t now=sunstone_deadline_now_us(),until=A733_RADIO_NO_DEADLINE;
    struct a733_radio_platform *p=&r->platform;
    unsigned stopping=p->stop_requested||p->aborting||r->stage==SHUTTING_DOWN||
        atomic_load_explicit(&r->failed,memory_order_acquire);
    unsigned software=r->event_ready;r->event_ready=0;
    if(software&&!stopping){r->wake_cause=1;return 1;}
    if(r->event_caller_limit&&r->event_caller_limit<=now){
        if(r->event_caller_due==r->event_caller_limit)return -1;
        r->event_caller_due=r->event_caller_limit;r->wake_cause=2;return 1;
    }
    r->event_caller_due=0;until=event_min(until,r->event_caller_limit);
    if(p->stop_requested)until=event_min(until,p->stop_deadline);
    /* The station's end before its network has started (poll_once): the startup deadline. Retries wait inside it. */
    else if(!stopping&&!atomic_load_explicit(&r->network_started,memory_order_relaxed)&&
            r->stage!=ONLINE&&r->stage!=SCANNED&&r->stage!=DOWN)until=event_min(until,r->config.startup_deadline_us);
    /* The address stage's bound wakes the owner itself; no DHCP retransmission has to come first. So does the serve
     * stage's end, which leaves the fence its bound before the traffic's end (traffic_bound). */
    if(!stopping&&(r->stage==ONLINE||r->recover)&&r->config.address)
        until=event_min(until,r->operation_deadline);
    if(!stopping&&r->stage==ONLINE&&r->config.serve&&!r->address_offline&&
        atomic_load_explicit(&r->address_result,memory_order_acquire))
        until=event_min(until,r->operation_deadline-ADDRESS_FENCE_BOUND_US);
    /* The data stage's station sample (station_poll) and link-loss recovery bounds. */
    if(!stopping&&r->sample_due){if(r->sample_due<=now){r->wake_cause=3;return 1;}until=event_min(until,r->sample_due);}
    if(!stopping&&r->recover_backoff_until){if(r->recover_backoff_until<=now){r->wake_cause=6;return 1;}until=event_min(until,r->recover_backoff_until);}
    if(!stopping&&r->recover&&r->recover_step_deadline){if(r->recover_step_deadline<=now){r->wake_cause=6;return 1;}until=event_min(until,r->recover_step_deadline);}
    if(stopping&&r->stage!=DOWN&&!a733_radio_platform_clean(p))until=event_min(until,p->deadline);
    /* The publisher always knows this immutable owner handle. Registering
     * before this acquire check preserves readiness published before sleep. */
    if(!atomic_load_explicit(&r->config.shared->pmic_ready,memory_order_acquire)||
       (atomic_load_explicit(&r->failed,memory_order_acquire)&&a733_radio_platform_clean(p))||r->stage==DOWN){
        r->event_until=until;
        {const int c=certify(os_radio_owner_blocked_until,until);if(c){r->wake_cause=4;return c>0&&!stopping?1:-1;}}
        return 0;
    }
    if(!stopping){
        until=event_min(until,r->station.deadline);
        if(r->station.transport.initialized){
            if(aic8800_transport_event_work(&r->station.transport,now)){r->wake_cause=5;return 1;}
            until=event_min(until,aic8800_transport_event_deadline(&r->station.transport,now));
        }
        if(aic8800_netdev_work(&r->station.netdev,now)){r->wake_cause=11;return 1;}
        until=event_min(until,aic8800_netdev_deadline(&r->station.netdev));
        if(p->card.state==SDIO_CARD_ENUMERATING&&p->card.retry_at>now)
            until=event_min(until,p->card.retry_at);
    }
    if(until<=now){r->wake_cause=6;return stopping?-1:1;} /* A live timer may mature after the last pass. */
    if(p->host.state==SUNXI_SDIO_UNPREPARED||p->host.state==SUNXI_SDIO_QUIESCED||p->aborting||
       (stopping&&(p->host.state==SUNXI_SDIO_READY||p->host.state==SUNXI_SDIO_FAULT||
                   (p->stage>RSTAGE_READY&&p->stage!=RSTAGE_SHUTDOWN_CONTROLLER_WAIT)))){
        uint64_t cadence=50; /* Existing non-IRQ metadata/PMIC result observation. */
        if(p->stage==RSTAGE_SUPPLY_WAIT)cadence=p->wait_since+10001>now?p->wait_since+10001-now:1;
        else if(p->stage==RSTAGE_MODULE_SETTLE)cadence=p->wait_since+50001>now?p->wait_since+50001-now:1;
        else if(p->stage==RSTAGE_RESET_WAIT)cadence=p->wait_since+10>now?p->wait_since+10-now:1;
        if(now>UINT64_MAX-cadence)return -1;
        until=event_min(until,now+cadence);
        r->event_until=until;
        {const int c=certify(os_radio_owner_blocked_until,until);if(c){r->wake_cause=7;return c>0&&!stopping?1:-1;}}
        return 0;
    }
    if(p->host.state==SUNXI_SDIO_READY&&p->stage!=RSTAGE_READY&&
       !(p->card.state==SDIO_CARD_ENUMERATING&&p->card.retry_at>now)){r->wake_cause=8;return 1;}
    A733_PROFILE_BEGIN(armed);
    int ready=a733_radio_events_prepare(&r->events,&until);
    A733_PROFILE_END(A733_PROFILE_EVENTS_PREPARE,armed);
    if(ready){r->wake_cause=9;return ready;}
    r->event_until=until;
    {const int c=certify(os_radio_owner_blocked_until,until);if(c){r->wake_cause=10;return c>0&&!stopping?1:-1;}}
    return 0;
}
static int owner_wait_failed(struct board_radio *r)
{
#ifdef SUNSTONE_A733_OS
    /* The OS parks this owner after a failed wait. Retire pending calls before losing their only consumer. */
    publish_status(r,WIFI_FAILED);
    owner_calls(r,-1);
#else
    (void)r;
#endif
    return -1;
}
int board_radio_owner_wait(struct board_radio *r,uint64_t caller_limit)
{
    if(!r||!r->constructed)return -1;
#ifdef SUNSTONE_A733_OS
    /* OS quiesce bypasses the ordinary owner passes once a733_radio_stop fences the data path. */
    if(r->station.stop_requested&&r->wifi_status.phase!=OS_WIFI_STOPPED)publish_status(r,WIFI_STATE);
#endif
    r->event_caller_limit=caller_limit;
    radio_bench_tcp_sample(r);
#define NETWORK_LIVE (r->station.netdev.initialized&&!r->station.netdev.parked)
#define NETWORK_DEPTH aic8800_netdev_tx_depth(&r->station.netdev)
    if(r->stage==ONLINE&&!atomic_load_explicit(&r->failed,memory_order_acquire)&&!r->platform.aborting&&
       NETWORK_LIVE&&!r->platform.stop_requested){
        /* The wait is split at the radio's first interrupt, if it came while the owner was blocked: before it the
         * owner waited on the card (a request in flight) or on the chip (none); after it, on being scheduled. */
        const enum sunxi_sdio_state state=r->platform.host.state;
        const int request=state==SUNXI_SDIO_QUEUED||state==SUNXI_SDIO_ACTIVE;
        atomic_store_explicit(&r->events.irq_us,0,memory_order_relaxed);
        /* What the wait holds: 0 nothing queued, 1 a data frame held for buffers, 2 an SD request, 3 a frame queued. */
        const struct aic8800_sdio_transport *t=&r->station.transport;
        const unsigned reason=request?2u:t->data&&t->data->state==AIC8800_DATA_REQUEST&&t->credit_until>t->card->host->last_now?1u:
            NETWORK_DEPTH?3u:0u;
        const uint64_t blocked=sunstone_deadline_now_us();
        radio_bench_wait(r,blocked);
        radio_timeline_log(r->timeline,RADIO_TL_SLEEP,reason,NETWORK_DEPTH);
        /* As the service's wait (sunstone_net.c worker_wait) without its request queue: the client's requests arrive
         * as task notifications, which end the wait as the radio's interrupt does. */
        A733_PROFILE_BEGIN(prepared);
        const int work=event_work(r);
        A733_PROFILE_END(A733_PROFILE_EVENT_WORK,prepared);
        const int wait_result=work?SUNSTONE_DEADLINE_NOTIFIED:sunstone_deadline_wait_until(r->event_until);
        const int woke=work<0?0:work?1:wait_result!=SUNSTONE_DEADLINE_ERROR;
        const unsigned cause=work?1u:0u;
        const uint64_t running=sunstone_deadline_now_us(),irq=atomic_exchange_explicit(&r->events.irq_us,0,memory_order_relaxed);
        radio_timeline_log(r->timeline,RADIO_TL_WAKE,(irq&&irq>=blocked&&irq<=running)|(cause&7u)<<1,
            r->wake_cause);
        if(r->phase_seen-1u<4u)r->phase_wait[reason]+=running-blocked;
        r->flow.last_wait_reason=(uint8_t)reason;
        if(running-blocked>r->flow.wait_max){r->flow.wait_max=running-blocked;r->flow.wait_reason=(uint8_t)reason;}
#undef NETWORK_LIVE
#undef NETWORK_DEPTH
        if(irq&&irq>=blocked&&irq<=running){
            if(!request)aic8800_transport_card_interrupt(&r->station.transport);
            *(request?&r->waits.card:&r->waits.idle)+=irq-blocked;r->waits.sched+=running-irq;++r->waits.irq_wakes;
            radio_timeline_irq_run(r->timeline,(uint32_t)(running-irq));
        }else{r->waits.other+=running-blocked;++r->waits.other_wakes;}
        return woke?1:owner_wait_failed(r);
    }
    int work=event_work(r);
    if(work)return work<0?owner_wait_failed(r):work;
    const uint64_t blocked=sunstone_deadline_now_us();
    int result=sunstone_deadline_wait_until(r->event_until);
    if(result==SUNSTONE_DEADLINE_ERROR)return owner_wait_failed(r);
    const uint64_t running=sunstone_deadline_now_us(),irq=atomic_exchange_explicit(&r->events.irq_us,0,memory_order_relaxed);
    if(irq&&irq>=blocked&&irq<=running&&!r->platform.stop_requested&&!r->platform.aborting&&
       r->station.transport.initialized&&!r->station.transport.pending)
        aic8800_transport_card_interrupt(&r->station.transport);
    ++r->events.wakes;if(result==SUNSTONE_DEADLINE_EXPIRED)++r->events.deadline_wakes;
    return 1;
}
int board_radio_client_wait(struct board_radio *r)
{
    if(!r||!r->constructed||xTaskGetCurrentTaskHandle()!=r->config.network.clients[0])return -1;
    if(!r->client_registered){if(!sunstone_deadline_register())return -1;r->client_registered=1;}
    /* A failed radio ends its client (the failure notifies it): no operation or bound would end the wait now that the
     * radio has no lifetime, and the caller records the fault and parks. */
    if(atomic_load_explicit(&r->failed,memory_order_acquire))return -1;
    uint64_t until=A733_RADIO_NO_DEADLINE;
    if(r->config.scan_only&&r->config.address&&
       (!atomic_load_explicit(&r->address_result,memory_order_acquire)||
        (radio_bench_exchanging(r)&&!atomic_load_explicit(&r->data_done,memory_order_acquire)))&&
       !atomic_load_explicit(&r->failed,memory_order_acquire)&&atomic_load_explicit(&r->network_started,memory_order_acquire)){
        /* A reply is queued, or the resolve or the data exchange's next request is still to be submitted. */
        if(r->client_pending){if(task_ready(r))return 1;until=event_min(until,r->net_until);}
        if(!r->client_pending&&!r->client_retry&&(!r->client_ticket||radio_bench_exchanging(r))){
            /* The frame stream waits for its next slot; every other step submits at once. */
            if(!r->lan_until||sunstone_deadline_now_us()>=r->lan_until)return 1;
            until=r->lan_until;
        }
    }
    if(!r->config.scan_only)return -1; /* a full station has no client exchange (board_radio_client_poll) */
    if(sunstone_deadline_now_us()>=until)return -1;
    /* A wake time (lan_until) that passed meanwhile is work; the client's own bound passing ends it. */
    {const int c=certify(os_radio_client_blocked_until,until);
     if(c)return c>0&&(until==r->lan_until||(r->client_pending&&until==r->net_until))?1:-1;}
    if(sunstone_deadline_wait_until(until)==SUNSTONE_DEADLINE_ERROR)return -1;
    r->client_retry=0;return 1;
}
void board_radio_irq(struct board_radio *r)
{
    if(r)a733_radio_events_irq(&r->events);
}
static void assoc_update(struct board_radio *r);
static void wipe_pmk(struct board_radio *r);
static void wipe_secrets(struct board_radio *r);
/* The board's failure bound on the failure shutdown, past the platform's own 2 s deadline. */
#define FAILURE_SHUTDOWN_BOUND_US 3000000u
/* The transport trace for the record (include/aic8800_fault_site.h), at a failure or at authorization. */
static void capture_trace(struct board_radio *r,struct aic8800_transport_trace *trace)
{
    unsigned masked=0;uint64_t interrupts=0,wakes=0;
    /* A write completed in the current pass has no wait after it: its counts are zero. */
    masked=r->events.masked;
    if(r->station.transport.trace_tx_at==r->trace_tx_at){
        interrupts=r->events.interrupts-r->trace_interrupts;wakes=r->events.wakes-r->trace_wakes;}
    uint32_t raw=0,mask=0;unsigned controller=a733_radio_platform_sdio_irq_view(&r->platform,&raw,&mask);
    aic8800_transport_trace_capture(trace,&r->station.transport,
        r->station.dispatcher.initialized?&r->station.dispatcher:0,masked,interrupts,wakes,controller,raw,mask);
}
static void trail_owner(struct board_radio *);
static enum board_radio_result retain(struct board_radio *r)
{
#ifdef SUNSTONE_A733_OS
    publish_status(r,WIFI_FAILED);
#endif
    owner_calls(r,-1);
    uint64_t now=0;
    int have=a733_counter_clock_now(&r->config.shared->counter,&now);
    if(!r->failing){
        /* The failing poll's trail, once: its station result's class (3 for a fault) and what it sent and received. */
        trail_owner(r);
        r->failing=1;r->failing_since=now;
        a733_radio_report_sdio(&r->report,&r->platform.host); /* before the failure shutdown uses the controller */
        /* A failure once the runtime runs names its site, before the failure shutdown changes anything: in management
         * the confirmation the Wi-Fi worker waits for, in the security stage the security worker's. */
        if(r->config.report_memory.allocate&&(r->station.transport.runtime||r->station.transport.security)){
            struct aic8800_fault_site site;struct aic8800_transport_trace trace;
            aic8800_fault_site_capture(&site,&r->station.transport,&r->station.supplicant,(unsigned)(now/1000u)&0xffffu);
            capture_trace(r,&trace);a733_radio_report_fault_site(&r->report,&site,&trace);
        }
    }
    unsigned was_failed=atomic_exchange_explicit(&r->failed,1,memory_order_acq_rel);
    if(!was_failed&&r->config.network.clients[0])xTaskNotifyGive(r->config.network.clients[0]);
    /* The first retain starts the failure shutdown when the module is powered; a later one never cuts it short. */
    if(!r->wiped)(void)a733_radio_fail(&r->station);
    unsigned waiting=r->platform.aborting&&!r->platform.abort_done&&!r->platform.fault&&have&&
        now-r->failing_since<FAILURE_SHUTDOWN_BOUND_US;
    if(waiting){
        (void)a733_radio_platform_poll(&r->platform);
        waiting=r->platform.aborting&&!r->platform.abort_done&&!r->platform.fault;
    }
    /* The board's failure bit waits for the failure shutdown. A failure that left nothing powered (a
     * refusal before any write, or a failure shutdown that finished with every readback matched) leaves it alone, so
     * the board runs on and the record can be read; a watchdog reset would lose DRAM. */
    if(!waiting&&!a733_radio_platform_clean(&r->platform)&&
       (!os_radio_quiesce_fault||!os_radio_quiesce_fault(r->platform.fail_line<<16|(r->platform.fail_stage&0xffffu),
           __builtin_return_address(0))))atomic_fetch_or_explicit(r->config.recovery_state,4,memory_order_acq_rel);
    if(waiting)return BOARD_RADIO_PENDING;
    if(r->config.report_memory.allocate){
        a733_radio_report_platform(&r->report,&r->platform);
        a733_radio_report_firmware_progress(&r->report,&r->station.firmware,r->station.transport.config.ticks_per_ms);
        a733_radio_report_station_failure(&r->report,r->station.fail_line,r->station.fail_stage);
        assoc_update(r);
    }
    /* The failure is final: nothing polls the station again, so every credential-derived byte leaves RAM now, at EL1. */
    wipe_secrets(r);
    return BOARD_RADIO_RETAINED;
}
static uint64_t bounded_deadline(struct board_radio *r,uint64_t now,uint64_t duration)
{
    uint64_t end=r->station.deadline;
    if(end>r->config.startup_deadline_us)end=r->config.startup_deadline_us;
    if(end<=now)return now; /* the caller's step is refused; the stage's own bound ends it */
    return duration<end-now?now+duration:end;
}
enum board_radio_result board_radio_external_failure(struct board_radio *r)
{
    if(!r||r->self!=r||!r->constructed||
        xTaskGetCurrentTaskHandle()!=r->config.station.owner_task)return BOARD_RADIO_INVALID;
    if(!a733_radio_events_begin(&r->events))return retain(r);
    return retain(r);
}
/* One owner pass for the flow section: its frames sent and received, and the longest stall (frames queued, none put on
 * the bus) and receive gap. */
static void flow_pass(struct board_radio *r)
{
    if(!r->station.netdev.initialized)return;
    const struct aic8800_netdev *n=&r->station.netdev;struct board_radio_flow *f=&r->flow;
    const uint64_t now=r->platform.host.last_now,sent=aic8800_netdev_sent(n),received=n->rx_frames+n->rx_dropped;
    const unsigned depth=aic8800_netdev_tx_depth(n);
    const uint64_t tx=sent-f->sent,rx=received-f->received;f->sent=sent;f->received=received;
    if(!f->passes){f->last_tx_us=f->last_rx_us=now;}
    ++f->passes;if(tx)++f->passes_tx;if(rx)++f->passes_rx;
    f->last_tx=(uint8_t)(tx<255u?tx:255u);f->last_rx=(uint8_t)(rx<255u?rx:255u);
    if(f->last_tx>f->max_tx)f->max_tx=f->last_tx;
    if(f->last_rx>f->max_rx)f->max_rx=f->last_rx;
    if(tx||!depth)f->last_tx_us=now;
    else if(now-f->last_tx_us>f->stall_max){
        f->stall_max=now-f->last_tx_us;f->stall_credit=r->station.transport.credit_read;
        f->stall_reason=r->station.transport.flow.reason;f->stall_depth=(uint8_t)(depth<255u?depth:255u);
    }
    if(rx){if(now-f->last_rx_us>f->rx_gap_max)f->rx_gap_max=now-f->last_rx_us;f->last_rx_us=now;}
}
static void trail_owner(struct board_radio *r)
{
    flow_pass(r);
    uint64_t now=0;(void)a733_counter_clock_now(&r->config.shared->counter,&now);
    /* The bound of the stage the owner is in: the address and data stage's own, otherwise the startup's. */
    const uint64_t bound=r->stage==ONLINE&&r->config.address?r->operation_deadline:r->config.startup_deadline_us;
    unsigned depth=0,tx=0,rx=0;
    if(r->station.netdev.initialized){
        const struct aic8800_netdev *n=&r->station.netdev;
        depth=aic8800_netdev_tx_depth(n);
        /* Frames the pass put on the bus and received frames it handled (to the network task or dropped). */
        const uint64_t sent=aic8800_netdev_sent(n),received=n->rx_frames+n->rx_dropped;
        tx=sent-r->trail_sent<3u?(unsigned)(sent-r->trail_sent):3u;
        rx=received-r->trail_received<3u?(unsigned)(received-r->trail_received):3u;
        r->trail_sent=sent;r->trail_received=received;
    }
    const struct aic8800_sdio_transport *t=&r->station.transport;
    const unsigned credit=t->credit_read<31u?t->credit_read:31u,status=t->raw_rx_status<7u?t->raw_rx_status:7u;
    const unsigned held=t->initialized&&t->data&&t->data->state==AIC8800_DATA_REQUEST&&t->credit_until>r->platform.host.last_now;
    /* The controller's card-interrupt state as it stands, read without changing it. The platform's view reads only
     * once the card is ready and no controller step runs; a register access outside a step would fault the controller. */
    uint32_t mask=0,raw=0;
    const unsigned seen=a733_radio_platform_sdio_irq_view(&r->platform,&raw,&mask);
    const unsigned latched=seen&&(raw&SUNXI_SMHC_INT_SDIO),enabled=seen&&(mask&SUNXI_SMHC_INT_SDIO);
    atomic_store_explicit(&r->trail_owner,(r->trail_result&3u)<<21|credit<<16|held<<14|status<<11|latched<<10|
        enabled<<9|(r->platform.host.sdio_pending?1u:0u)<<8|(t->irq_wait?1u:0u)<<7|tx<<5|rx<<3|(depth<3u?depth:3u)<<1|
        (now>=bound),memory_order_relaxed);
}
/* The stall watch. From the first upload to the exchange's end, every WATCH_US, it samples the frames put on the bus
 * since sampling began; the sample's free-buffer count stays 0, since the network task has no buffer pool. The stalled
 * uploads stopped after 153 to 159 full segments, and both directions went silent. If no frame goes on the bus for
 * STALL_FAIL_MS, the upload has stalled: runs 3d0af815 to 49022362 stopped for good within 2.4 s and never resumed,
 * while an upload moving at all sends a frame every few milliseconds and the board answers the peer's pings. The watch
 * then fails the board with its last three samples and the pool's lowest free count, as the first failure, so that the
 * breadcrumbs keep them through the watchdog reset that loses the DRAM record.
 * In 49022362 a check in the owner never fired: the owner had stopped running its periodic work. The watch therefore
 * runs on the CPU0 supervisor, which restarts the watchdog every 20 ms while the OS runs
 * (os_cpu_return_supervise), and reads the owner's counters without writing them. */
#define WATCH_US 250000u
#define STALL_FAIL_MS 1500u
/* One pool sample in 24 bits: bits 10:0 the free network buffers (at most 1,160), 23:11 the frames put on the bus since
 * sampling began, divided by 8 (saturating at 8,191). */
static uint32_t sample_word(unsigned free,uint64_t sent)
{
    const uint64_t eighths=sent/8u;
    return (free<2047u?free:2047u)|(uint32_t)(eighths<8191u?eighths:8191u)<<11;
}
/* The stalled upload's failure: site 0x90c in the board group. The three samples, newest first, fill 72 bits: bits
 * 31:0 in the value (FAR), 63:32 in the caller (ELR), 71:64 in ESR bits 23:16; ESR bits 30:24 hold the lowest free
 * count since the stack started, divided by 16 (at most 127). tools/radio_result.py decode_stall_crumbs reads them. */
extern void board_fail_at(uint32_t site,uint32_t value,const void *caller) __attribute__((weak));
void board_radio_watch(struct board_radio *r,uint64_t now)
{
    struct board_radio_watch *w=r?&r->watch:NULL;
    if(!w||!r->constructed||w->done||!board_fail_at||!atomic_load_explicit(&r->sampling,memory_order_acquire)||
       atomic_load_explicit(&r->data_done,memory_order_acquire)||atomic_load_explicit(&r->failed,memory_order_acquire))return;
    /* The network task has no buffer pool: its samples carry the sent frames and a free count of 0. */
    const uint64_t sent=__atomic_load_n(&r->station.data.frames_sent,__ATOMIC_RELAXED);
    if(!w->due){w->due=now;w->origin=sent;w->sent=sent;w->sent_at=now;}
    if(sent!=w->sent){w->sent=sent;w->sent_at=now;}
    if(now<w->due)return;
    w->due=now+WATCH_US;
    unsigned free=0,lowest=0,events=0;
    (void)events;
    w->samples[2]=w->samples[1];w->samples[1]=w->samples[0];w->samples[0]=sample_word(free,sent-w->origin);
    if(now-w->sent_at<(uint64_t)STALL_FAIL_MS*1000u)return;
    w->done=1;
    const uint64_t low=(uint64_t)w->samples[0]|(uint64_t)w->samples[1]<<24|(uint64_t)(w->samples[2]&0xffffu)<<48;
    const uint32_t aux=(w->samples[2]>>16&0xffu)|(uint32_t)((lowest/16u)<127u?lowest/16u:127u)<<8;
    board_fail_at(1u<<12|0x90cu|aux<<16, /* SUNSTONE_CRUMB_FAIL_BOARD */
        (uint32_t)low,(const void *)(uintptr_t)(uint32_t)(low>>32));
}
uint32_t board_radio_trail(const struct board_radio *r)
{
    if(!r)return 0;
    return atomic_load_explicit(&r->trail_client,memory_order_relaxed)<<23|
        (atomic_load_explicit(&r->trail_owner,memory_order_relaxed)&0x7fffffu);
}
/* Where the owner stands, for the supervisor's record when the radio's service stops reporting (apps/os/services.c,
 * board_resident_stop_record). Read from core 0 without the owner's cooperation, so a field can be one step stale. Bits:
 * 3:0 the board stage, 9:4 the platform stage, 13:10 the SDIO host state, 16:14 the card state, 17 card network
 * loading, 18 card network loaded, 19 failed, 20 PMIC ready, 21 scan started, 22 recovering, 27:23 the last wake
 * cause, 28 transport initialized, 29 network initialized, 31:30 while recovering the wait's kind (RETRY_LINK 0,
 * RETRY_NETWORK 1, RETRY_CONNECT 2, RETRY_AUTH 3; radio.c retry_wait_us). */
uint32_t board_radio_state(const struct board_radio *r)
{
    if(!r||!r->constructed)return 0;
#define SAT(v,bits) ((uint32_t)((unsigned)(v)<(1u<<(bits))?(unsigned)(v):(1u<<(bits))-1u))
    uint32_t card=0;
#ifdef SUNSTONE_A733_OS
    card=(os_wifi_card_loading()?1u:0u)|(os_wifi_card_active()?2u:0u);
#endif
    return SAT(r->stage,4)|SAT(r->platform.stage,6)<<4|SAT(r->platform.host.state,4)<<10|SAT(r->platform.card.state,3)<<14|
        card<<17|(atomic_load_explicit(&r->failed,memory_order_relaxed)?1u:0u)<<19|
        (atomic_load_explicit(&r->config.shared->pmic_ready,memory_order_relaxed)?1u:0u)<<20|
        (r->scan_started?1u:0u)<<21|(r->recover?1u:0u)<<22|SAT(r->wake_cause,5)<<23|
        (r->station.transport.initialized?1u:0u)<<28|(r->station.netdev.initialized?1u:0u)<<29|
        (r->recover?(uint32_t)(r->retry_kind&3u)<<30:0u);
#undef SAT
}
static enum board_radio_result publish(struct board_radio *r,enum board_radio_result result)
{
    trail_owner(r);
    if(r->stage!=r->event_before_stage)r->event_ready=1;
    return result;
}
struct progress {uint64_t host,transport;unsigned platform,station;};
static struct progress progress(const struct board_radio *r)
{return (struct progress){r->platform.host.progress,r->station.transport.progress,r->platform.stage,r->station.stage};}
static int advanced(const struct board_radio *r,const struct progress *before)
{
    struct progress now=progress(r);
    return now.host!=before->host||now.transport!=before->transport||
        now.platform!=before->platform||now.station!=before->station;
}
int board_radio_shutdown(struct board_radio *r,uint64_t deadline)
{
    if(!r||r->self!=r||!r->constructed||r->stage!=SCANNED||xTaskGetCurrentTaskHandle()!=r->config.station.owner_task||
       atomic_load_explicit(&r->failed,memory_order_acquire)||
       (atomic_load_explicit(r->config.recovery_state,memory_order_acquire)&4))return 0;
    const struct aic8800_sdio_transport *t=&r->station.transport;
    /* The transport must be quiet: nothing in flight on the bus and no record unread. */
    if(t->pending||t->rx_paused||t->cursor<t->rx_bytes||r->station.fault||r->platform.host.state!=SUNXI_SDIO_READY)return 0;
    if(!a733_radio_platform_shutdown(&r->platform,&r->station.borrow,deadline))return 0;
    r->stage=SHUTTING_DOWN;return 1;
}
const struct a733_radio_report *board_radio_report(const struct board_radio *r)
{return r&&r->self==r&&r->constructed&&r->config.report_memory.allocate?&r->report:NULL;}
/* The association stage's record tail: counters and codes only, never an SSID, BSSID, key or credential byte. */
static void assoc_update(struct board_radio *r)
{
    if(!r->config.associate||r->wiped||!r->config.report_memory.allocate)return;
    struct a733_radio_assoc *a=&r->assoc;
    a->flags|=1u; /* the entropy is unqualified: bring-up only */
    if(r->station.wifi.band_5g)a->flags|=128u; /* the firmware's stack-start confirmation offers 5 GHz */
    if(r->cand_found)a->flags=(a->flags&~(3u<<9))|(uint32_t)r->cand_width<<9;
    if(os_ce_entropy_stats){
        unsigned blocks=0,irqs=0,wakes=0,deadlines=0;
        os_ce_entropy_stats(&blocks,&irqs,&wakes,&deadlines);
        if(blocks>31u)blocks=31u;
        if(irqs>31u)irqs=31u;
        if(wakes>31u)wakes=31u;
        if(deadlines>31u)deadlines=31u;
        a->flags=(a->flags&0x7ffu)|(1u<<11)|(blocks<<12)|(irqs<<17)|(wakes<<22)|(deadlines<<27);
    }
    a->link=(uint32_t)r->station.wifi.link;a->status=r->station.wifi.station_event.status;
    a->supplicant=(uint32_t)r->station.supplicant.state;a->rsn=(uint32_t)r->station.supplicant.rsn_state;
    a->eapol_rx=r->station.supplicant.eapol_rx;a->eapol_tx=r->station.supplicant.eapol_tx;
    if(r->cand_found)a->frequency_rssi=(uint32_t)r->cand_frequency|(uint32_t)(uint16_t)(int16_t)r->cand_rssi<<16;
    a733_radio_report_association(&r->report,a);
}
/* Zero with stores the compiler cannot remove, then clean the lines to DRAM: the runner reads DRAM, not the cache. */
static void scrub(void *memory,size_t bytes)
{
    volatile uint8_t *b=memory;
    for(size_t i=0;i<bytes;++i)b[i]=0;
#ifdef __aarch64__
    for(uintptr_t a=(uintptr_t)memory&~(uintptr_t)63;a<(uintptr_t)memory+bytes;a+=64)
        __asm__ volatile("dc civac, %0"::"r"(a):"memory");
    __asm__ volatile("dsb sy":::"memory");
#endif
}
#define SCRUB(x) scrub(&(x),sizeof(x))
static void wipe_owner_secrets(struct board_radio *r)
{
    if(!r->config.associate)return;
    SCRUB(r->config.target);SCRUB(r->config.security);
    SCRUB(r->cand_bssid);SCRUB(r->cand_rsn);SCRUB(r->startup_event);SCRUB(r->diagnostic);
}
/* Every place a credential-derived byte lives, once the module is down or the failure shutdown is done and the station is
 * never polled again: the SSID in the target and in the management layer's request, held records and scan results; the
 * PMK and the PTK/GTK in the supplicant (whose slots are its only heap), the key store and the transport's buffers; the
 * dispatcher's queued events and the owner's copies of them; the entropy reservoir. Kept: what the record and the later
 * failure notes read (the report, the platform, the station's failure site and firmware progress). EL1 only. */
static void wipe_secrets(struct board_radio *r)
{
    if(!r->config.associate||r->wiped)return;
    r->wiped=1;
    wipe_pmk(r);
    wipe_owner_secrets(r);
    struct a733_radio *s=&r->station;
    SCRUB(s->transport.tx);SCRUB(s->transport.rx);SCRUB(s->transport.confirmations);
    SCRUB(s->transport.setup_confirmation);SCRUB(s->transport.last_result);
    SCRUB(s->wifi);SCRUB(s->data);SCRUB(s->security);SCRUB(s->supplicant);SCRUB(s->dispatcher);
    SCRUB(r->net_random); /* drawn from the same reservoir as the handshake's nonces */
}
static void wipe_pmk(struct board_radio *r)
{
    volatile uint8_t *a=r->config.security.pmk,*b=r->station.supplicant.config.pmk;
    for(unsigned i=0;i<32;++i){a[i]=0;b[i]=0;}
}
/* A scan result that carries the credential's SSID and an RSN element offering PSK and CCMP. The element is found in the
 * beacon or probe response (information elements from offset 36), copied, and kept for the strongest such result. The
 * result arrives as a dispatcher event, whose metadata keeps no frame pointer: the frame is the event's payload
 * (include/aic8800_dispatch.h). */
#ifdef SUNSTONE_A733_OS
/* The first scan of a boot: the channels on which the last full scan saw the remembered network, when that network is
 * still configured and every one is in the profile's catalogue (the mask of their indices, with the network's index in
 * narrow_index), else 0 for the full scan. A frequency the catalogue lacks means the plan changed. */
static uint64_t last_join_channels(struct board_radio *r)
{
    _Static_assert(OS_LAST_JOIN_CHANNELS>=AIC8800_WIFI_CHANNELS,"the last-join file holds every catalogue channel");
    struct os_last_join j;
    if(!os_last_join_get(&j))return 0;
    const int network=os_wifi_card_index(j.name);
    /* A configured network of higher priority than the remembered one (added since, or out of range last time) must be
     * looked for: the shortcut covers only the remembered network. */
    if(network<0||os_wifi_card_outranked(network))return 0;
    uint16_t catalogue[AIC8800_WIFI_CHANNELS];
    const unsigned n=r->config.station.wifi.channel_count<AIC8800_WIFI_CHANNELS?r->config.station.wifi.channel_count:AIC8800_WIFI_CHANNELS;
    for(unsigned i=0;i<n;++i)catalogue[i]=r->config.station.wifi.channels[i].frequency;
    const uint64_t mask=os_last_join_mask(catalogue,n);
    if(!mask)return 0;
    r->narrow_index=network;
    return mask;
}
/* With a locale whose territory the regulatory table lists, the channels its rules let a device initiate on stop being
 * listen-only (the worker refuses a channel that requires radar detection whatever is asked), once, before the first scan
 * of the boot. The scans then probe with the wildcard SSID. Without one nothing changes. */
static void region_apply(struct board_radio *r)
{
    char code[2];
    if(r->region_applied||!os_locale_territory(code))return;
    int all=1;
    for(unsigned i=0;i<r->config.station.wifi.channel_count;++i)
        if(os_regdomain_initiating(code,r->config.station.wifi.channels[i].frequency))
            all&=a733_radio_permit_initiation(&r->station,i);
    r->region_applied=(uint8_t)all;
}
/* The address to ask the access point's server for again: the leased one of the last join, when the network now
 * installed is that network. */
static uint32_t last_join_hint(const struct board_radio *r)
{
    struct os_last_join j;
    const char *name=os_wifi_card_name(os_wifi_card_selected());
    if(!r->config.network.network.dhcp||!name||!os_last_join_get(&j)||os_wifi_card_index(j.name)!=os_wifi_card_selected())return 0;
    return j.address;
}
/* Once per association, give the storage worker the lease and channels for the next boot.
 * Only a full scan refreshes the channel set. A narrow scan keeps the remembered set. */
static void last_join_save(struct board_radio *r)
{
    /* A survey can delay a requested profile change past the current link's lease. */
    if(r->wifi_changed)return;
    const uint32_t address=net_address(r->station.netdev.net);
    const char *name=os_wifi_card_name(os_wifi_card_selected());
    if(!address||!name||!r->cand_found)return;
    r->join_checked=1;
    struct os_last_join now={.address=address},held;
    strncpy(now.name,name,sizeof now.name-1);
    if(r->seen_full&&r->seen_card==os_wifi_card_selected()){
        uint16_t catalogue[AIC8800_WIFI_CHANNELS];
        const unsigned n=r->config.station.wifi.channel_count<AIC8800_WIFI_CHANNELS?r->config.station.wifi.channel_count:AIC8800_WIFI_CHANNELS;
        for(unsigned i=0;i<n;++i)catalogue[i]=r->config.station.wifi.channels[i].frequency;
        os_last_join_set(&now,catalogue,n,r->seen_mask);
    }else if(os_last_join_get(&held)&&os_wifi_card_index(held.name)==os_wifi_card_selected()){
        now.count=held.count;memcpy(now.frequency,held.frequency,sizeof now.frequency);
    }else return;
    uint8_t file[OS_LAST_JOIN_BYTES];
    if(os_last_join_update(&now,file))(void)os_storage_save_last_join(file);
}
#endif
/* Whether the first scan over the remembered channels found enough to join without a full scan (wifi-card.h). Only a
 * station with remembered channels runs one. */
static int narrow_complete(const struct board_radio *r)
{
#ifdef SUNSTONE_A733_OS
    return os_last_join_complete(r->narrow_mask,r->seen_mask,(int)r->cand_found);
#else
    return !!r->cand_found;
#endif
}
/* The remembered channels the first scan has not seen the network on. */
static uint64_t narrow_missing(const struct board_radio *r)
{
#ifdef SUNSTONE_A733_OS
    return os_last_join_missing(r->narrow_mask,r->seen_mask);
#else
    (void)r;return 0;
#endif
}
static void last_join_hint_set(struct board_radio *r)
{
#ifdef SUNSTONE_A733_OS
    r->config.network.network.lease_hint=last_join_hint(r);
#else
    (void)r;
#endif
}
static void assoc_candidate(struct board_radio *r,const struct aic8800_dispatch_event *e)
{
    const struct aic8800_wifi_scan_result *sc=&e->metadata.scan;
    if(!sc->has_ssid)return;
    int preference=0;
#ifdef SUNSTONE_A733_OS
    int card_index=-1;
    if(os_wifi_card_active()){
        card_index=os_wifi_card_match(sc->ssid,sc->ssid_bytes,&preference);
        if(card_index<0||(r->narrow&&card_index!=r->narrow_index))return;
        r->assoc.flags|=32u;
    }else
#endif
    {
        const uint8_t *ssid,*pmk,*password;size_t ssid_bytes,password_bytes;
        if(!ss_wifi_credential||ss_wifi_credential(&ssid,&ssid_bytes,&pmk,&password,&password_bytes)!=0)return;
        r->assoc.flags|=32u;
        if(ssid_bytes!=sc->ssid_bytes||memcmp(ssid,sc->ssid,ssid_bytes))return;
    }
    ++r->assoc.candidates;r->assoc.flags|=2u;
    if(sc->band)r->assoc.flags|=256u; /* the credential's SSID heard on 5 GHz */
    const uint8_t *element=NULL;size_t n=0;int passed=0,became=0;
    if(e->bytes>36&&e->bytes<=sizeof(e->payload)){
        const uint8_t *ie=e->payload+36,*end=e->payload+e->bytes;
        while(end-ie>=2&&(size_t)(end-ie)>=2u+ie[1]){
            if(ie[0]==48){element=ie;n=2u+ie[1];break;}
            ie+=2u+ie[1];
        }
    }
    struct aic8800_supplicant_config *t=&r->config.security;
    if(element&&n<=sizeof(t->ap_rsn)){
        memset(t->ap_rsn,0,sizeof(t->ap_rsn));memcpy(t->ap_rsn,element,n);t->ap_rsn_bytes=(uint16_t)n;
        if(aic8800_supplicant_config_valid(t)){
            passed=1;r->assoc.flags|=4u;
#ifdef SUNSTONE_A733_OS
            /* The channels of the network this scan will choose: the set the next boot's first scan covers. A network of
             * higher priority than the one so far starts the set again; one of lower priority is not the choice. */
            for(unsigned i=0;i<r->config.station.wifi.channel_count;++i)
                if(r->config.station.wifi.channels[i].frequency==sc->frequency)
                    os_join_seen_note(&r->seen_card,&r->seen_mask,card_index,preference,i);
#endif
            /* The access point this chip can expect the highest rate from, by band, width and RSSI
             * (aic8800_wifi_expected_kbit); the stronger one at an equal rate. */
            unsigned width=20;
            const uint32_t kbit=aic8800_wifi_expected_kbit(sc->band,r->config.station.wifi.he,
                sc->rssi_dbm,e->payload+36,e->bytes-36u,&width);
            if(!r->cand_found||preference>0||(!preference&&(kbit>r->cand_kbit||(kbit==r->cand_kbit&&sc->rssi_dbm>r->cand_rssi)))){
#ifdef SUNSTONE_A733_OS
                if(card_index>=0&&!os_wifi_card_select(card_index)){memset(t->ap_rsn,0,sizeof(t->ap_rsn));t->ap_rsn_bytes=0;return;}
#endif
                r->cand_kbit=kbit;r->cand_width=(uint8_t)(width==80?2u:width==40?1u:0u);
                memcpy(r->cand_bssid,sc->bssid,6);memcpy(r->cand_rsn,t->ap_rsn,n);r->cand_rsn_bytes=(uint16_t)n;
                r->cand_frequency=sc->frequency;r->cand_rssi=sc->rssi_dbm;r->cand_found=1;became=1;
                r->assoc.stage=r->assoc.stage<1?1:r->assoc.stage;
            }
        }
    }
    memset(t->ap_rsn,0,sizeof(t->ap_rsn));t->ap_rsn_bytes=0;
    /* The record's RSN summary: the passing candidate, or while none passes, the strongest result with the SSID. */
    int record=passed?became:!r->cand_found&&(!r->rsn_recorded||sc->rssi_dbm>r->rsn_rssi);
    if(!record||!r->config.report_memory.allocate)return;
    struct a733_radio_rsn s;
    a733_radio_rsn_summarize(&s,element,n);
    if(element){
        s.parse_result=(int8_t)aic8800_supplicant_rsn_parse(element,n);
        enum a733_radio_rsn_check check=a733_radio_rsn_classify(&s);
        s.check=(uint8_t)(passed?A733_RADIO_RSN_PASSED:n>sizeof(t->ap_rsn)?A733_RADIO_RSN_TOO_LONG:
            check!=A733_RADIO_RSN_PASSED?check:A733_RADIO_RSN_OTHER);
    }
    a733_radio_report_rsn(&r->report,&s);r->rsn_recorded=1;r->rsn_rssi=sc->rssi_dbm;
}
/* Build the target and the supplicant configuration from the candidate and the credential, at EL1. 0 if any piece is
 * missing; the PMK is copied only into the supplicant configuration, which is zeroed once the supplicant has taken it. */
static int assoc_build(struct board_radio *r)
{
    const uint8_t *ssid,*pmk,*password;size_t ssid_bytes,password_bytes;
    if(!ss_wifi_credential||ss_wifi_credential(&ssid,&ssid_bytes,&pmk,&password,&password_bytes)!=0||!pmk||
        !ssid_bytes||ssid_bytes>sizeof(r->config.target.ssid))return 0;
    r->assoc.flags|=32u;
    unsigned index=~0u;
    for(unsigned i=0;i<r->config.station.wifi.channel_count;++i)
        if(r->config.station.wifi.channels[i].frequency==r->cand_frequency){index=i;break;}
    if(index==~0u)return 0;
    struct aic8800_wifi_target *t=&r->config.target;
    memset(t,0,sizeof(*t));
    t->connection_authority=r->config.security.beacon_record;t->beacon_evidence=r->config.security.beacon_record;
    t->channel_index=index;t->security=AIC8800_WIFI_WPA2_PSK_CCMP;
    memcpy(t->bssid,r->cand_bssid,6);memcpy(t->ssid,ssid,ssid_bytes);t->ssid_bytes=(uint8_t)ssid_bytes;
    struct aic8800_supplicant_config *c=&r->config.security;
    memcpy(c->ap_rsn,r->cand_rsn,r->cand_rsn_bytes);c->ap_rsn_bytes=r->cand_rsn_bytes;memcpy(c->pmk,pmk,32);
    if(!aic8800_supplicant_config_valid(c)){wipe_pmk(r);return 0;}
    r->assoc.flags|=8u;
    return 1;
}
/* Keep the report current: the platform's stages and card facts every pass,
 * the firmware and identity once the management layer exists. */
static void report_progress(struct board_radio *r)
{
    if(!r->config.report_memory.allocate)return;
    a733_radio_report_platform(&r->report,&r->platform);
    if(r->report.has_host_timeout&&!r->report.host_timeout.transport_deadline_us)
        r->report.host_timeout.transport_deadline_us=r->station.transport.deadline;
    if(r->station.transport.have[0]&&r->station.transport.have[1])
        a733_radio_report_identity(&r->report,r->station.transport.identity.chip_word,
            r->station.transport.identity.subrevision_word);
    a733_radio_report_firmware_progress(&r->report,&r->station.firmware,r->station.transport.config.ticks_per_ms);
    if(r->station.firmware.state==AIC8800_FW_START_CONFIRMED)a733_radio_report_firmware(&r->report);
    if(r->station.dispatcher.initialized)a733_radio_report_set_aside(&r->report,r->station.dispatcher.unclaimed_scan_results);
    a733_radio_report_scan_skips(&r->report,&r->station.wifi.skips);
    /* The timeline is finished once the exchange's phases are over or the radio stops; until then the copy after
     * the last silence may still be filling. */
    if(r->phase_seen>4u||r->stage==SHUTTING_DOWN||r->stage==DOWN)radio_timeline_finish(r->timeline);
    a733_radio_report_timeline(&r->report,r->timeline);
    /* Identity is read before the firmware loads; keep the later stage. */
    assoc_update(r);
}
enum board_radio_result board_radio_stop_result(struct board_radio *r,enum a733_radio_state result)
{
    if(!r||r->self!=r||!r->constructed||xTaskGetCurrentTaskHandle()!=r->config.station.owner_task||
       (result!=A733_STATION_DOWN&&result!=A733_STATION_FAILED&&result!=A733_STATION_INVALID))return BOARD_RADIO_INVALID;
    if(result==A733_STATION_DOWN&&(!r->station.stop_requested||r->platform.stage!=RSTAGE_DOWN||
       r->platform.fault||r->platform.pmic_request.id))return BOARD_RADIO_INVALID;
    if(!r->wiped){
        report_progress(r);
        if(r->config.report_memory.allocate)
            a733_radio_report_station_failure(&r->report,r->station.fail_line,r->station.fail_stage);
        /* A refused stop can still own an accepted SDIO transfer. Preserve
         * its protocol storage and ownership until physical drain is proved. */
        if(result==A733_STATION_DOWN)wipe_secrets(r);
        else wipe_owner_secrets(r);
    }
    if(result==A733_STATION_DOWN){
        r->stage=DOWN;
#ifdef SUNSTONE_A733_OS
        publish_status(r,WIFI_STATE);
#endif
        return BOARD_RADIO_DOWN;
    }
    atomic_store_explicit(&r->failed,1,memory_order_release);
#ifdef SUNSTONE_A733_OS
    publish_status(r,WIFI_FAILED);
#endif
    return BOARD_RADIO_RETAINED;
}
static uint32_t bytes32(const uint8_t b[4]){return (uint32_t)b[0]|(uint32_t)b[1]<<8|(uint32_t)b[2]<<16|(uint32_t)b[3]<<24;}
/* The flow section (a733_radio_flow): the transport's flow-control counts, the adapter's queues and the owner's passes,
 * on every return that reached the network. */
static void flow_record(struct board_radio *r)
{
    if(!r->station.netdev.initialized)return;
    const struct aic8800_netdev *n=&r->station.netdev;
    const struct aic8800_sdio_transport *t=&r->station.transport;const struct board_radio_flow *f=&r->flow;
    const uint64_t tpm=t->config.ticks_per_ms?t->config.ticks_per_ms:1u,now=r->platform.host.last_now;
#define us32(v) ((v)>UINT32_MAX?UINT32_MAX:(uint32_t)(v))
#define u8(v) ((uint8_t)((v)<255u?(v):255u))
    /* The network task has no adapter queue: no room posts and no room wanted. */
    const unsigned depth=aic8800_netdev_tx_depth(n);
    const uint64_t refused=n->tx_refused,posts=0;const unsigned wanted=0;
    uint64_t stall=f->stall_max,gap=f->rx_gap_max;
    if(depth&&f->passes&&now-f->last_tx_us>stall)stall=now-f->last_tx_us;
    if(f->passes&&now-f->last_rx_us>gap)gap=now-f->last_rx_us;
    const struct a733_radio_flow flow={
        .passes=f->passes,.passes_tx=f->passes_tx,.passes_rx=f->passes_rx,.reads=t->flow.reads,
        .holds_reserve=t->flow.holds_reserve,.holds_cap=t->flow.holds_cap,.expired=t->flow.expired,
        .tx_refused=us32(refused),.room_posts=us32(posts),
        .in_use=(uint32_t)t->flow.used|(uint32_t)t->flow.used_max<<8|AIC8800_FRAME_CAP<<16|(uint32_t)u8(t->power.sleeps)<<24,
        .probe_before=bytes32(t->probe.before),.probe_after=bytes32(t->probe.after),
        .hold_max_us=us32(t->flow.hold_max*1000u/tpm),
        .wait_max_us=us32(f->wait_max),.stall_max_us=us32(stall*1000u/tpm),.rx_gap_max_us=us32(gap*1000u/tpm),
        .credit_last=t->credit_read,.credit_min=t->flow.credit_min,.credit_pool=t->credit_pool,
        .probe=(uint8_t)(t->probe.flags|(t->wifi&&t->wifi->probe_answered?4u:0u)|(t->probe.wake_reads<31u?t->probe.wake_reads:31u)<<3),
        .reason=t->flow.reason,.wait_reason=f->wait_reason,.stall_reason=f->stall_reason,.stall_credit=f->stall_credit,
        .stall_depth=f->stall_depth,.depth=u8(depth),.last_wait_reason=f->last_wait_reason,
        .last_tx=f->last_tx,.last_rx=f->last_rx,.max_tx=f->max_tx,.max_rx=f->max_rx,
        .flags=(uint8_t)((wanted?1u:0u)|
            (t->power.setup_awake&0x10u?2u:0u)|
            (t->power.runtime_awake&0x10u?4u:0u)|(t->power.missed?8u:0u))};
#undef us32
#undef u8
    a733_radio_report_flow(&r->report,&flow);
    const struct aic8800_wifi *w=&r->station.wifi;
    if(w->answers){
        struct a733_radio_station s={.answers=(uint8_t)(w->answers<255u?w->answers:255u),.first=r->station_index[0],
            .stall=t->probe.answer,.second=r->station_index[1]};
        const unsigned count=w->answers<AIC8800_WIFI_ANSWERS?w->answers:AIC8800_WIFI_ANSWERS;
        for(unsigned i=0;i<count;++i){
            const unsigned k=(w->answers-count+i)%AIC8800_WIFI_ANSWERS;
            s.rate[i]=w->answer[k].rate;s.failed[i]=w->answer[k].failed;s.rssi[i]=w->answer[k].rssi;
        }
        for(unsigned i=0;i<8u;++i)s.rx_drop[i]=r->station.data.rx_drop[i];
        for(unsigned i=0;i<8u;++i)s.rx_seen[i]=r->station.data.rx_seen[i];
        const struct aic8800_dispatch *dp=&r->station.dispatcher;
        s.indications=dp->recent_count;
        s.rx_unlatched=(t->unlatched.found<0xffffu?t->unlatched.found:0xffffu)|(uint32_t)t->unlatched.blocks_max<<16|
            (uint32_t)(t->unlatched.reads>>10<255u?t->unlatched.reads>>10:255u)<<24;
        for(unsigned i=0;i<8u;++i)s.indication[i]=dp->recent_ids[i];
        /* indication[] is the dispatcher's ring as stored; the decoder orders it by indications. */
        a733_radio_report_station(&r->report,&s);
    }
    radio_bench_record(r);
}
/* The address section of the record (aic8800_address_trace.h): the network's DHCP and DNS observation, the resolve's
 * outcome and the owner's own facts. Counts, codes and times only. */
static void address_record(struct board_radio *r,uint32_t flags)
{
    if(!r->config.report_memory.allocate)return;
    struct aic8800_address_record a={0};
    /* The record's IP-task wakes and cores stay 0: the network runs on the owner. The network task drops frames only
     * when the data worker refuses them. */
    if(r->station.netdev.initialized){
        const struct aic8800_netdev *n=&r->station.netdev;a=n->address_trace.record;
        a.dns_lookups=(uint8_t)(r->net_resolves<255u?r->net_resolves:255u);
        a.tx_dropped=(uint8_t)(n->tx_refused<255u?n->tx_refused:255u);
    }
    a.flags|=flags;
    unsigned result=atomic_load_explicit(&r->address_result,memory_order_acquire);
    a.result=(uint8_t)(result<256u?result:255u);
    if(atomic_load_explicit(&r->address_resolved,memory_order_acquire))a.flags|=AIC8800_ADDRESS_RESOLVED;
    if(atomic_load_explicit(&r->net_random_short,memory_order_relaxed))a.flags|=AIC8800_ADDRESS_ENTROPY_SHORT;
    a733_radio_report_address(&r->report,&a);
    flow_record(r);
    radio_bench_address_record(r);
}
/* The end of the station's traffic once it is online: the data stage's exchange and the serve stage when the
 * application names no end (SUNSTONE_NET_CALL_DISCOVER_SSH's serve_until). It is the startup deadline, and the OS image
 * runs until it is stopped, so its profile sets that deadline to none (apps/os/radio_profile.c) and its station's
 * traffic runs until power-off, a stop or the application's END_SERVE. Station run 1797209369332460136-9bd97cba: an OS run whose startup
 * deadline was 50 s ended its exchange 48 s in, with ten minutes of the run left. */
uint64_t traffic_bound(const struct board_radio *r)
{
    return r->config.startup_deadline_us;
}
/* The address stage once the network has started. The client's resolve waits in the network task for the lease and
 * then queries the leased DNS server. When it has replied and the data stage has ended, the network parks (no
 * DHCPRELEASE is sent, so the lease expires on the server); the station then returns to the management layer and the
 * stage ends at SCANNED, after which the module shuts down in order. A reply without a lease or the stage's bound is a
 * failure, and the failure shutdown runs. */
static enum board_radio_result address_poll(struct board_radio *r,uint64_t now)
{
    address_refill(r);
    const int resolved=atomic_load_explicit(&r->address_result,memory_order_acquire)!=0;
    if (resolved && r->serve_fence_by) r->operation_deadline = r->serve_fence_by;
    if(now>=r->operation_deadline){
        address_record(r,AIC8800_ADDRESS_DEADLINE|(r->address_offline?AIC8800_ADDRESS_PUBLISHED:0u));return retain(r);}
    if(!resolved)return publish(r,BOARD_RADIO_PENDING);
    /* Leave a full fence interval for the control queue and pending SDIO transfer. */
    if(r->config.serve&&!r->serve_ended&&now<r->operation_deadline-ADDRESS_FENCE_BOUND_US&&!r->address_offline)
        return publish(r,BOARD_RADIO_PENDING);
    /* The data stage: a resolved address is followed by the client's exchange, and the fence waits for its end. */
    if(r->config.data&&atomic_load_explicit(&r->address_resolved,memory_order_acquire)){
        if(!radio_bench_data_done(r))return publish(r,BOARD_RADIO_PENDING);
    }
    if(!r->address_offline){
        /* The client has closed its sockets before data_done; the park below stops the network task's passes.
         * A measurement stage that ends without its lease fails. A serve stage does not: lwIP's DHCP client never gives
         * up (it retries at 0.125, 0.25, ... 32 s, then every 60 s; dhcp.c DHCP_REQUEST_BACKOFF_SEQUENCE), so a serve
         * stage without a lease is a network without a DHCP answer yet, and its end is fenced like any other. In run
         * bbd48ecd the station had re-associated and sent its DHCP discover when this failed it. */
        if(!net_address(r->station.netdev.net)&&!r->config.serve){address_record(r,0);return retain(r);}
        if (r->config.serve) {
            net_mdns_close(r->station.netdev.net);
            r->station.netdev.next = 0;
        }
        r->address_offline=1;
    }
    if (r->config.serve && net_control_pending(r->station.netdev.net))
        return publish(r, BOARD_RADIO_PENDING);
    if(!a733_radio_park_network(&r->station))return publish(r,BOARD_RADIO_PENDING);
    address_record(r,AIC8800_ADDRESS_PUBLISHED|AIC8800_ADDRESS_FENCED);
    r->stage=SCANNED;report_progress(r);return publish(r,BOARD_RADIO_SCANNED);
}
/* The client's operations on the network task (struct board_radio net_*). The owner acts on the four that change the
 * task's sockets; the client moves bytes and waits on the rings itself. Addresses are in host order on the task's side
 * and in network order in the requests and replies. */
enum { NET_OP_UDP=1,NET_OP_TCP,NET_OP_CLOSE,NET_OP_RESOLVE };
static uint32_t host_order(const uint8_t a[4]){return (uint32_t)a[0]<<24|(uint32_t)a[1]<<16|(uint32_t)a[2]<<8|a[3];}
static void network_order(uint32_t v,uint8_t a[4])
{a[0]=(uint8_t)(v>>24);a[1]=(uint8_t)(v>>16);a[2]=(uint8_t)(v>>8);a[3]=(uint8_t)v;}
static void owner_answer(struct board_radio *r,unsigned number,enum sunstone_net_result result)
{
    atomic_store_explicit(&r->net_done,number<<8|((unsigned)result+1u),memory_order_release);
    xTaskNotifyGive(r->config.network.clients[0]);
}
static void owner_resolved(void *context,uint32_t address)
{
    struct board_radio *r=context;
    const enum sunstone_net_result res=address?SUNSTONE_NET_OK:
        r->station.netdev.link_lost?SUNSTONE_NET_LINK_LOST:SUNSTONE_NET_IO;
    r->net_answer=address;owner_answer(r,r->net_resolving,res);
}
/* Owner: the client's operation, once the network task can take it. A resolve waits for the lease, which brings the
 * name server. Close still runs while the link recovers so clients can release failed sockets immediately; other
 * operations fail fast with SUNSTONE_NET_LINK_LOST. */
static void owner_serve(struct board_radio *r)
{
    struct aic8800_netdev *d=&r->station.netdev;
    const unsigned op=atomic_load_explicit(&r->net_op,memory_order_acquire),number=op>>8;
    if(!op||!d->initialized||d->failed)return;
    if((op&255u)==NET_OP_CLOSE){
        atomic_store_explicit(&r->net_op,0,memory_order_relaxed);
        if(r->net_socket)net_sock_close(r->net_socket);
        r->net_socket=NULL;owner_answer(r,number,SUNSTONE_NET_OK);
        if(!d->parked)d->next=0;
        return;
    }
    if(d->link_lost){
        atomic_store_explicit(&r->net_op,0,memory_order_relaxed);
        owner_answer(r,number,SUNSTONE_NET_LINK_LOST);
        return;
    }
    if(d->parked)return;
    const uint64_t now=sunstone_deadline_now_us();
    if((op&255u)==NET_OP_RESOLVE&&!net_address(d->net))return;
    atomic_store_explicit(&r->net_op,0,memory_order_relaxed);
    switch(op&255u){
    case NET_OP_RESOLVE:
        r->net_resolving=number;++r->net_resolves;
        net_resolve(d->net,r->net_name,owner_resolved,r,now);
        break;
    case NET_OP_UDP:case NET_OP_TCP:{
        /* The exchange's rings hold the bandwidth-delay product of the slowest link and a 134 ms round trip,
         * 1,676,080 bytes each way, with room for the client to write ahead: 2 MiB. With 1 MiB, uploads filled the ring with unacknowledged data while the
         * round trip under load reached 84 ms (run 273289ef). */
        static const struct net_sock_opts exchange={.tx_size=2u<<20,.rx_size=2u<<20};
        if((op&255u)==NET_OP_TCP&&r->timeline)d->trace=1; /* the timeline's TCP counts (load_follow) */
        r->net_socket=(op&255u)==NET_OP_UDP?net_udp_open(d->net,0,NULL):
            net_tcp_connect(d->net,r->net_addr,r->net_port,&exchange,now);
        owner_answer(r,number,r->net_socket?SUNSTONE_NET_OK:SUNSTONE_NET_IO);
        break;}
    default:break;
    }
    d->next=0; /* a pass sends what the operation produced */
}
/* Blocking lookups borrow the caller's stack until DONE. SSH queries hold
 * a reference that survives DONE even if the channel closes first. */
static void call_done(struct sunstone_net_call *c,int result)
{
    c->result=result;
    TaskHandle_t task=c->task;
    struct sunstone_net_query *query=c->query;
    const bool blocking=query&&!query->release_owner;
    atomic_store_explicit(&c->state,SUNSTONE_NET_CALL_DONE,memory_order_release);
    if(!blocking)xTaskNotifyGive(task);
    os_application_wake_task(task);
    if(!blocking&&query)query->release_owner(query);
}
enum { QUERY_NEW, QUERY_DNS, QUERY_ADDRESSED, QUERY_ECHO, QUERY_ANSWERED };
static void query_resolved(void *ctx,uint32_t addr)
{
    struct sunstone_net_query *q=ctx;
    q->address=addr;q->phase=QUERY_ADDRESSED;
}
static void query_echoed(void *ctx,uint32_t addr)
{
    struct sunstone_net_query *q=ctx;
    q->elapsed=sunstone_deadline_now_us()-q->sent;
    q->address=addr;q->phase=QUERY_ANSWERED;
}
/* Exactly one owner runs the callbacks, detaches them and completes the call.
 * The channel can disappear at any point while the owner holds its reference. */
static int serve_query(struct sunstone_net_call *c,struct net *net,uint64_t *next,int network)
{
    struct sunstone_net_query *q=c->query;
    uint64_t now=sunstone_deadline_now_us();
    if(atomic_load_explicit(&q->canceled,memory_order_acquire))q->status=SUNSTONE_NET_CANCELED;
    else if(now>=q->deadline)q->status=SUNSTONE_NET_TIMEOUT;
    else if(!network)q->status=SUNSTONE_NET_LINK_LOST;
    else if(!net_address(net))q->status=SUNSTONE_NET_ADDRESS_LOST;
    else {
        if(q->phase==QUERY_NEW){
            q->phase=QUERY_DNS;
            if(c->op==SUNSTONE_NET_CALL_PING&&!strcmp(q->name,"gateway"))query_resolved(q,net_gateway(net));
            else net_resolve(net,q->name,query_resolved,q,now);
            *next=0;
        }
        if(q->phase==QUERY_ADDRESSED){
            if(q->address&&c->op==SUNSTONE_NET_CALL_PING){
                q->phase=QUERY_ECHO;q->sent=now;
                net_echo(net,q->address,query_echoed,q,now);
                *next=0;
            }else q->phase=QUERY_ANSWERED;
        }
        if(q->phase!=QUERY_ANSWERED){
            if(q->deadline<*next)*next=q->deadline;
            return 0;
        }
        q->status=q->address?SUNSTONE_NET_OK:SUNSTONE_NET_IO;
    }
    if(net)net_query_cancel(net,q);
    return 1;
}
#ifdef SUNSTONE_A733_OS
/* A survey (wifi scan) takes the scanner only while no join needs it: online, or waiting between attempts. */
static int scan_idle(const struct board_radio *r)
{
    return r->station.transport.initialized&&r->station.wifi.state==AIC8800_WIFI_READY&&
        ((r->stage==ONLINE&&!r->recover)||r->recover==RECOVER_BACKOFF);
}
#endif
/* The USB owner has no radio. Both links use the same queue and socket operations. */
static void serve_calls(struct board_radio *r,struct net *net,uint64_t *next,int live)
{
    /* Terminal state closes producer admission in the same exchange that takes
     * the last list. A producer racing teardown either joins it or is refused. */
#ifdef SUNSTONE_A733_OS
    if(r&&live<0)live_survey=NULL;
#endif
    if(atomic_load_explicit(&call_head,memory_order_relaxed)==&closed_calls)return;
    struct sunstone_net_call *taken=atomic_exchange_explicit(&call_head,live<0?&closed_calls:NULL,memory_order_acq_rel),*order=NULL;
    while(taken){struct sunstone_net_call *next=taken->next;taken->next=order;order=taken;taken=next;}
    struct sunstone_net_call **tail=&call_pending;
    while(*tail)tail=&(*tail)->next;
    *tail=order;
    const struct aic8800_netdev *d=r?&r->station.netdev:NULL;
    const int ready=d?d->initialized&&!d->failed:net!=NULL;
    const int parked=d?d->parked:live<=0;
    const int network=live>0&&ready&&!parked;
    for(struct sunstone_net_call **p=&call_pending,*c;(c=*p);){
        int done=0,result=0;
        if(c->query){
            done=serve_query(c,net,next,network);
            result=done&&c->query->status==SUNSTONE_NET_OK;
        }else if(live<0||atomic_load_explicit(&c->state,memory_order_acquire)==SUNSTONE_NET_CALL_CANCEL)done=1;
#ifdef SUNSTONE_A733_OS
        else if(r&&c->op==SUNSTONE_NET_CALL_WIFI_SCAN){
            struct aic8800_wifi_scan_summary summary;
            if(live_survey==c->wifi_scan){
                if(a733_radio_take_scan(&r->station,&summary)){
                    live_survey=NULL;
                    done=result=1;
                }
            }else if(!r->config.serve||live_survey||!scan_idle(r))done=1;
            else {
                const uint64_t now=sunstone_deadline_now_us();
                uint64_t deadline=now+r->config.scan_timeout_us;
                if(deadline>r->station.deadline)deadline=r->station.deadline;
                if(r->operation_deadline&&deadline>r->operation_deadline)deadline=r->operation_deadline;
                if(a733_radio_scan(&r->station,deadline)){
                    live_survey=c->wifi_scan;
                    r->event_ready=1;
                }else done=1;
            }
        }else if(r&&c->op==SUNSTONE_NET_CALL_WIFI_STATUS){
            /* Refresh traffic counters and ask the associated station for current signal and rate.
             * handle holds 1 before sending the probe and 2 + the answer count when it was sent. */
            struct aic8800_wifi *w=&r->station.wifi;
            const uint64_t now=sunstone_deadline_now_us();
            const int online=network&&net_address(net)&&!live_survey;
            if(!c->handle||!online)publish_status(r,WIFI_SAMPLE);
            if(!c->handle)c->handle=1;
            if(!online)done=result=1;
            else if(c->handle==1){
                if(w->state==AIC8800_WIFI_READY&&!w->probing&&radio_bench_station_ask(r))c->handle=(int)(w->answers+2u);
            }else if(w->answers+2u!=(uint32_t)c->handle){
                publish_status(r,WIFI_MEASURED);
                done=result=1;
            }
            if(!done&&now>=c->deadline)done=1;
            else if(!done&&c->deadline<*next)*next=c->deadline;
        }else if(r&&c->op==SUNSTONE_NET_CALL_WIFI_UPDATE){
            /* The volume's networks are published first (apps/os/storage.c wifi_networks); the pass wakes this task. */
            done=!r->config.serve||!os_wifi_card_loading();
            if(r->config.serve&&done)result=wifi_update(r,c->wifi_update);
        }
#endif
        else if(c->op==SUNSTONE_NET_CALL_END_SERVE&&live>=0){
            /* Online, the address stage fences the network; offline, recovery ends at its idle point. */
            done=1;
            if(!r)result=1;
            else if(r->config.serve){r->serve_ended=true;result=1;r->event_ready=1;}
        }
        else if(c->op==SUNSTONE_NET_CALL_CLOSE&&ready){
            done=result=1;
            if(c->sock)net_sock_close(c->sock);
            if(!parked)*next=0;
        }else if(c->op==SUNSTONE_NET_CALL_SSH_HOSTNAME){
            done=1;
            if(ready){
                result=net_ssh_hostname(net,c->name,c->hostname);
                if(!parked)*next=0;
            }
        }else if(c->op==SUNSTONE_NET_CALL_ACCEPT&&(d?d->link_lost:parked)){
            /* Link loss emptied the accept queue. Finish before a later CLOSE can retire the listener. */
            done=1;
        }else if(c->op==SUNSTONE_NET_CALL_CONNECT&&(!network||!net_address(net)))done=1;
        /* A parked stack retains mDNS registrations. Retire them locally even
         * while unplugged. Keep SSH registration and withdrawal in order. */
        else if((network&&(c->op!=SUNSTONE_NET_CALL_UDP||net_address(net)))||
                (ready&&(c->op==SUNSTONE_NET_CALL_MDNS_UNPUBLISH||
                         c->op==SUNSTONE_NET_CALL_DISCOVER_SSH||c->op==SUNSTONE_NET_CALL_UNDISCOVER_SSH))){
            done=1;
            const struct net_sock_opts o={.tx_size=c->ring_bytes,.rx_size=c->ring_bytes,.nodelay=1};
            struct net_sock *s=NULL;
            switch(c->op){
            case SUNSTONE_NET_CALL_DISCOVER_SSH:
                if (r&&(!r->config.serve || r->address_offline)) break;
                if (r&&c->serve_until) {
                    /* Preserve the startup bound and reserve the radio's cleanup budget
                     * and its network fence inside the application's remaining time. */
                    if (c->serve_until <= sunstone_deadline_now_us() +
                            FAILURE_SHUTDOWN_BOUND_US + ADDRESS_FENCE_BOUND_US) break;
                    r->serve_fence_by = c->serve_until - FAILURE_SHUTDOWN_BOUND_US;
                }
                uint64_t run=r?r->config.lan_run:0;
#ifdef SUNSTONE_A733_OS
                if(!r)run=os_boot()->epoch;
#endif
                result = net_ssh_discovery(net, c->name, c->port, run, c->fingerprint);
                break;
            case SUNSTONE_NET_CALL_UNDISCOVER_SSH:
                net_ssh_discovery_stop(net);
                result = 1;
                break;
            case SUNSTONE_NET_CALL_MDNS_PUBLISH:
                if (r&&(!r->config.serve || r->address_offline)) break;
                c->handle = net_mdns_publish(net, c->name, c->type, c->port, c->txt, c->txt_bytes);
                result = c->handle >= 0;
                break;
            case SUNSTONE_NET_CALL_MDNS_UNPUBLISH:
                net_mdns_unpublish(net, c->handle);
                result = 1;
                break;
            case SUNSTONE_NET_CALL_LISTEN:
                c->handle=1;
                s=net_tcp_listen(net,c->port,&o,c->backlog);
                if(s)net_sock_set_app(s,c->task);
                break;
            case SUNSTONE_NET_CALL_ACCEPT:s=c->sock?net_tcp_accept(c->sock):NULL;break;
            case SUNSTONE_NET_CALL_CONNECT:
                s=net_tcp_connect(net,c->address,c->port,&o,sunstone_deadline_now_us());
                if(s)net_sock_set_app(s,c->task);
                break;
            case SUNSTONE_NET_CALL_UDP:
                s=net_udp_open(net,c->port,&o); /* port 0: the network chooses */
                if(s){net_sock_set_app(s,c->task);c->handle=net_sock_port(s);}
                break;
            default:break;
            }
            if(s){c->sock=s;c->shared=net_sock_shared(s,&c->tx,&c->rx);result=1;}
            if(!parked)*next=0; /* a pass sends what the call produced */
        }
        if(!done){p=&c->next;continue;}
        *p=c->next;call_done(c,result);
    }
}
static void owner_calls(struct board_radio *r,int live)
{
    if(usb_net_selected())return;
    struct aic8800_netdev *d=&r->station.netdev;
    serve_calls(r,d->net,&d->next,live);
}
uint64_t os_usb_net_calls(struct net *net,int live)
{
    if(!usb_net&&net)usb_net=net;
    uint64_t next=UINT64_MAX;
    serve_calls(NULL,net,&next,live);
    return next;
}
int sunstone_net_call_post(struct sunstone_net_call *c)
{
    if(!c||!c->task)return 0;
    TaskHandle_t usb=usb_net_selected();
    if(usb){
        if(c->op==SUNSTONE_NET_CALL_WIFI_SCAN||c->op==SUNSTONE_NET_CALL_WIFI_STATUS||
           c->op==SUNSTONE_NET_CALL_WIFI_UPDATE)return 0;
        if(!os_usb_net_open())return 0;
    }else if(!atomic_load_explicit(&call_radio,memory_order_acquire)&&!os_radio_station_open)return 0;
    atomic_store_explicit(&c->state,SUNSTONE_NET_CALL_POSTED,memory_order_relaxed);
    struct sunstone_net_call *head=atomic_load_explicit(&call_head,memory_order_relaxed);
    do {
        if(head==&closed_calls){atomic_store_explicit(&c->state,0,memory_order_relaxed);return 0;}
        c->next=head;
    }while(!atomic_compare_exchange_weak_explicit(&call_head,&head,c,memory_order_acq_rel,memory_order_relaxed));
    if(usb){os_owner_priority_check(OS_PRIORITY_BOARD_USB2);xTaskNotifyGive(usb);return 1;}
    /* The first network call starts the Wi-Fi station in the OS image. The owner publishes the radio before it first
     * takes the queue, so a call that still sees none is in the queue when the owner takes it, or refuses it
     * (board_radio_refuse_calls). */
    struct board_radio *r=atomic_load_explicit(&call_radio,memory_order_acquire);
    if(r){os_owner_priority_check(OS_PRIORITY_BOARD_RADIO);xTaskNotifyGive(r->events.owner);}
    else (void)os_radio_station_open();
    return 1;
}
int sunstone_net_call_lend(void)
{
    TaskHandle_t usb=usb_net_selected();
    if(usb)return os_owner_lend(usb,OS_PRIORITY_BOARD_USB2);
    struct board_radio *r=atomic_load_explicit(&call_radio,memory_order_acquire);
    return r?os_owner_lend(r->events.owner,OS_PRIORITY_BOARD_RADIO):0;
}
void sunstone_net_call_lend_end(int lent){os_owner_lend_end(lent);}
void board_radio_refuse_calls(void)
{
    if(usb_net_selected())return;
#ifdef SUNSTONE_A733_OS
    os_wifi_status_publish(&(struct os_wifi_status){.phase=OS_WIFI_STOPPED,.cause=OS_WIFI_RADIO_FAILED});
#endif
    struct sunstone_net_call *c=atomic_exchange_explicit(&call_head,&closed_calls,memory_order_acq_rel);
    while(c&&c!=&closed_calls){
        struct sunstone_net_call *next=c->next; /* the caller may reuse c once it is done */
        if(c->query)c->query->status=SUNSTONE_NET_LINK_LOST;
        call_done(c,0);
        c=next;
    }
}
uint64_t sunstone_net_query_timeout_us(void)
{
    if(usb_net_selected())return 5000000u; /* Interactive DNS and ping default without a radio profile. */
    struct board_radio *r=atomic_load_explicit(&call_radio,memory_order_acquire);
    return r?(uint64_t)r->config.resolve_timeout*1000000/configTICK_RATE_HZ:0;
}
static void wake_link_owner(void)
{
    TaskHandle_t usb=usb_net_selected();
    if(usb){xTaskNotifyGive(usb);return;}
    struct board_radio *r=atomic_load_explicit(&call_radio,memory_order_acquire);
    if(r)xTaskNotifyGive(r->events.owner);
}
void sunstone_net_query_cancel(struct sunstone_net_query *q)
{
    atomic_store_explicit(&q->canceled,true,memory_order_release);
    wake_link_owner();
}
void sunstone_net_call_cancel(struct sunstone_net_call *c)
{
    unsigned posted=SUNSTONE_NET_CALL_POSTED;
    if(atomic_compare_exchange_strong_explicit(&c->state,&posted,SUNSTONE_NET_CALL_CANCEL,
                                               memory_order_release,memory_order_relaxed))wake_link_owner();
}
void sunstone_net_call_notify(struct net_sock *s)
{
    if(usb_net_selected()){if(s)net_notify(usb_net,s);return;}
    struct board_radio *r=atomic_load_explicit(&call_radio,memory_order_acquire);
    if(r&&s)net_notify(r->station.netdev.net,s);
}
/* Client: an operation for the owner, which a task notification wakes. */
static void client_post(struct board_radio *r,unsigned op)
{
    r->net_posted=1;
    atomic_store_explicit(&r->net_op,r->net_number<<8|op,memory_order_release);
    xTaskNotifyGive(r->events.owner);
}
static void client_kernel_call(void *context)
{struct board_radio *r=context;net_notify(r->station.netdev.net,r->net_socket);}
/* As board_radio_submit: starts the operation and gives its ticket. */
int task_submit(struct board_radio *r,const struct sunstone_net_request *q,uint64_t *ticket)
{
    if(q->operation==SUNSTONE_NET_RESOLVE&&q->bytes>=sizeof(r->net_name))return 0;
    r->net_q=*q;r->net_number=(r->net_number+1u)&0xffffffu;if(!r->net_number)r->net_number=1;
    *ticket=r->net_number;r->net_posted=0;r->net_wait=0;
    r->net_until=sunstone_deadline_now_us()+(uint64_t)q->timeout*(1000000u/configTICK_RATE_HZ);
    switch(q->operation){
    case SUNSTONE_NET_OPEN_UDP:r->net_udp=1;client_post(r,NET_OP_UDP);break;
    case SUNSTONE_NET_OPEN_TCP:r->net_udp=0;break;
    case SUNSTONE_NET_CONNECT:r->net_addr=host_order(q->address);r->net_port=q->port;client_post(r,NET_OP_TCP);break;
    case SUNSTONE_NET_CLOSE:if(r->net_open){r->net_open=0;client_post(r,NET_OP_CLOSE);}break;
    case SUNSTONE_NET_RESOLVE:
        memcpy(r->net_name,q->payload,q->bytes);r->net_name[q->bytes]=0;client_post(r,NET_OP_RESOLVE);break;
    default:break;
    }
    return 1;
}
/* As board_radio_receive without a wait: 1 with the reply once the operation has ended, 0 while it waits. A wait on
 * the rings is left in net_wait for task_ready. */
static int task_receive(struct board_radio *r,struct sunstone_net_reply *y)
{
    const struct sunstone_net_request *q=&r->net_q;
    memset(y,0,sizeof(*y));y->ticket=r->net_number;y->handle=1;
    if(r->net_wait){ss_sock_wait_done(&r->net_sock);r->net_wait=0;}
    const int late=sunstone_deadline_now_us()>=r->net_until;
    if(r->net_posted){
        const unsigned done=atomic_load_explicit(&r->net_done,memory_order_acquire);
        if(done>>8!=r->net_number){if(!late)return 0;r->net_posted=0;y->result=SUNSTONE_NET_TIMEOUT;return 1;}
        r->net_posted=0;y->result=(enum sunstone_net_result)((done&255u)-1u);
        /* The client's reply holds the only copy of the resolved address; the owner keeps none. */
        if(q->operation==SUNSTONE_NET_RESOLVE){if(y->result==SUNSTONE_NET_OK)network_order(r->net_answer,y->address);r->net_answer=0;return 1;}
        if(q->operation==SUNSTONE_NET_CLOSE||y->result!=SUNSTONE_NET_OK)return 1;
        uint8_t *tx,*rx;struct ss_shared *sh=net_sock_shared(r->net_socket,&tx,&rx);
        ss_sock_attach(&r->net_sock,sh,tx,rx,client_kernel_call,r);r->net_open=1;
        if(q->operation==SUNSTONE_NET_OPEN_UDP)return 1;
    }
    if(q->operation==SUNSTONE_NET_OPEN_TCP||q->operation==SUNSTONE_NET_CLOSE){y->result=SUNSTONE_NET_OK;return 1;}
    if(!r->net_open){y->result=SUNSTONE_NET_INVALID;return 1;}
    const uint32_t status=ss_sock_status(&r->net_sock);
    unsigned wait=SS_WAIT_RX;
    if(q->operation==SUNSTONE_NET_CONNECT){
        if(status&SS_ST_CONNECTED){y->result=SUNSTONE_NET_OK;return 1;}
    }else if(q->operation==SUNSTONE_NET_SEND){
        const size_t n=r->net_udp?ss_sock_sendto(&r->net_sock,host_order(q->address),q->port,q->payload,q->bytes):
            ss_sock_send(&r->net_sock,q->payload,q->bytes);
        if(n){y->result=SUNSTONE_NET_OK;y->stack_result=(int)n;return 1;}
        wait=SS_WAIT_TX;
    }else if(r->net_udp){
        uint32_t address;uint16_t port;
        const long n=ss_sock_recvfrom(&r->net_sock,y->payload,q->bytes,&address,&port);
        if(n>=0){y->result=SUNSTONE_NET_OK;y->bytes=(uint16_t)((size_t)n<q->bytes?(size_t)n:q->bytes);
            y->port=port;network_order(address,y->address);return 1;}
    }else{
        const size_t n=ss_sock_recv(&r->net_sock,y->payload,q->bytes);
        if(n){y->result=SUNSTONE_NET_OK;y->bytes=(uint16_t)n;return 1;}
        if(status&SS_ST_EOF){y->result=SUNSTONE_NET_IO;return 1;}
    }
    if(status&SS_ST_ERROR){
        y->result=((status>>SS_ST_ERROR_SHIFT)==STCP_ERR_LINK_LOST)?SUNSTONE_NET_LINK_LOST:SUNSTONE_NET_IO;
        return 1;
    }
    if(late){y->result=SUNSTONE_NET_TIMEOUT;return 1;}
    r->net_wait=(uint8_t)wait;return 0;
}
/* The client has something to do for its pending operation: an answer, a ring ready, or its bound passed. Otherwise
 * the ring's wait flag is set, so the network task's next publication wakes the client. */
static int task_ready(struct board_radio *r)
{
    if(sunstone_deadline_now_us()>=r->net_until)return 1;
    if(r->net_posted)return atomic_load_explicit(&r->net_done,memory_order_acquire)>>8==r->net_number;
    return !r->net_wait||!ss_sock_wait_prepare(&r->net_sock,r->net_wait);
}
/* Recovery (docs/designs/radio-service-stages.md, "Retries"). One machine retries a lost link and every acquisition
 * that ended without one: no configured network in a scan, a refused connection, a failed handshake. It takes the
 * module back to idle (link down, supplicant retired), waits, scans again and joins. Only a lost device (an SDIO or
 * firmware fault: a missing confirmation or indication, a malformed message) or the station's end retains the module.
 * The wait depends on what failed (retry_wait_us):
 * - RETRY_LINK, a lost link: one IEEE 802.11 beacon interval (100 TU = 102.4 ms), doubling per failed attempt up to a
 *   shift of 6 (6.55 s), capped at the association timeout. The link was up a moment ago.
 * - RETRY_NETWORK, no configured network in the scan of a station that has had no link: wpa_supplicant 2.12's
 *   scan_interval, 5 s, without increase (wpa_supplicant.c:6650).
 * - RETRY_CONNECT, a refused connection: wpas_connection_failed's 100 ms, 500 ms and 1 s for the first three
 *   consecutive failures (wpa_supplicant.c:9166-9175); a fourth counts as an authentication failure (:9157-9160).
 * - RETRY_AUTH, a failed handshake or a link lost during it (wpa_supplicant's WRONG_KEY, events.c:5149):
 *   wpas_auth_failed's temporary disable, 10, 20, 30, 60, 90, 120 and 300 s as the count passes 1, 2, 3, 5, 10 and 50
 *   (wpa_supplicant.c:9599-9611). It keeps a wrong passphrase from being tried every few seconds.
 * A completed handshake clears both counts, as wpa_supplicant does on COMPLETED (wpa_supplicant.c:1264-1265). With no
 * configured network the station waits for one (wifi join) and does not scan, as wpa_supplicant does not scan without an
 * enabled network (scan.c:1101). Every wait is the owner's timed block (event_work), so the owner keeps reporting. */
#define RECOVER_BEACON_US 102400u
enum { RETRY_LINK, RETRY_NETWORK, RETRY_CONNECT, RETRY_AUTH };
/* A step's deadline: the station's own bound (the bring-up's until the firmware has started, then none), the address
 * stage's bound, and before the network has started the startup deadline. */
static uint64_t recover_deadline(const struct board_radio *r,uint64_t now,uint64_t duration)
{
    uint64_t end=r->station.deadline;
    if(r->config.address&&r->operation_deadline&&end>r->operation_deadline)end=r->operation_deadline;
    if(!atomic_load_explicit(&r->network_started,memory_order_relaxed)&&end>r->config.startup_deadline_us)
        end=r->config.startup_deadline_us;
    if(end<=now)return now;
    return duration<end-now?now+duration:end;
}
static uint64_t recover_connect_span(const struct board_radio *r)
{
    return r->config.connect_timeout_us?r->config.connect_timeout_us:r->config.association_timeout_us;
}
static uint64_t retry_wait_us(struct board_radio *r,unsigned kind)
{
    if(kind==RETRY_NETWORK)return UINT64_C(5000000);
    if(kind==RETRY_CONNECT){
        static const uint32_t first[]={100000u,500000u,1000000u};
        if(r->conn_failures<UINT8_MAX)++r->conn_failures;
        if(r->conn_failures<=3u)return first[r->conn_failures-1u];
        kind=RETRY_AUTH;
    }
    if(kind==RETRY_AUTH){
        if(r->auth_failures<UINT8_MAX)++r->auth_failures;
        const unsigned n=r->auth_failures;
        return UINT64_C(1000000)*(n>50u?300u:n>10u?120u:n>5u?90u:n>3u?60u:n>2u?30u:n>1u?20u:10u);
    }
    const unsigned shift=r->recover_attempts<6u?r->recover_attempts:6u;
    uint64_t wait=(uint64_t)RECOVER_BEACON_US<<shift;
    const uint64_t cap=recover_connect_span(r);
    return cap&&wait>cap?cap:wait;
}
/* The attempt failed as kind says: rescan after its wait. A missed network after a lost link keeps the link's wait. */
static void recover_failed(struct board_radio *r,unsigned kind)
{
    if(r->recover_attempts<255u)++r->recover_attempts;
    r->recover_rescan=1;
    r->retry_kind=(uint8_t)(kind==RETRY_NETWORK&&atomic_load_explicit(&r->network_started,memory_order_relaxed)?
        RETRY_LINK:kind);
}
static void retry_reset(struct board_radio *r)
{
    r->conn_failures=0;r->auth_failures=0;
#ifdef SUNSTONE_A733_OS
    struct os_wifi_retry *retry=os_wifi_card_retry();
    if(retry)*retry=(struct os_wifi_retry){0};
#endif
}
static void recover_schedule_backoff(struct board_radio *r,uint64_t now)
{
#ifdef SUNSTONE_A733_OS
    struct os_wifi_retry *retry=(r->retry_kind==RETRY_AUTH||r->retry_kind==RETRY_CONNECT)?os_wifi_card_retry():NULL;
    if(retry){
        r->conn_failures=retry->refused;r->auth_failures=retry->auth_failed;
    }
#endif
    uint64_t wait=retry_wait_us(r,r->retry_kind);
#ifdef SUNSTONE_A733_OS
    if(retry){
        *retry=(struct os_wifi_retry){now+wait,r->conn_failures,r->auth_failures};
        wait=os_wifi_card_ready(now)-now;
    }
#endif
    r->recover_backoff_until=recover_deadline(r,now,wait);
    r->recover_step_deadline=0;
    r->recover=RECOVER_BACKOFF;
    r->stage=CONNECTING;
}
/* Whether a network is configured: one installed for the supplicant, or a profile from the volume's /sunstone/wifi
 * (apps/os/wifi_card.c). */
static int station_configured(void)
{
#ifdef SUNSTONE_A733_OS
    return !os_wifi_card_idle()||os_wifi_card_profiles()>0;
#else
    return 1;
#endif
}
#ifdef SUNSTONE_A733_OS
/* Only an active link may expose an IPv4 address. The time online starts with acquisition of an address. */
static void publish_status(struct board_radio *r,enum wifi_status_update update)
{
    const struct aic8800_wifi *w=&r->station.wifi;
    const struct aic8800_netdev *d=&r->station.netdev;
    const int stopping=r->station.stop_requested||r->stage==SHUTTING_DOWN||r->stage==DOWN;
    /* a733_radio_stop also sets netdev.failed to fence traffic on a clean stop. */
    const int failed=update==WIFI_FAILED||atomic_load_explicit(&r->failed,memory_order_relaxed)||
        r->station.fault||(d->failed&&!stopping);
    const struct net *net=d->initialized&&!d->failed?d->net:NULL;
    const int associated=r->stage==ONLINE&&!stopping&&!failed&&!r->recover&&net&&!d->parked&&!d->link_lost&&!r->address_offline;
    const uint32_t address=associated?net_address(net):0;
    const int saved=os_wifi_card_profiles();
    const uint8_t saved_networks=(uint8_t)(saved>255?255:saved);
    enum os_wifi_phase phase=OS_WIFI_STOPPED;
    enum os_wifi_cause cause=OS_WIFI_NO_CAUSE;
    if(failed)cause=OS_WIFI_RADIO_FAILED;
    else if(stopping)phase=OS_WIFI_STOPPED;
    else if(r->recover){
        switch(r->recover){
        case RECOVER_SCAN:phase=OS_WIFI_SEARCHING;break;
        case RECOVER_CONNECT:case RECOVER_SECURITY:case RECOVER_RESUME:phase=OS_WIFI_JOINING;break;
        default:phase=OS_WIFI_WAITING;
        }
    }else switch(r->stage){
    case STARTING:phase=OS_WIFI_STARTING;break;
    case CONNECTING:case SECURING:phase=OS_WIFI_JOINING;break;
    case ONLINE:phase=address?OS_WIFI_ONLINE:associated?OS_WIFI_ADDRESSING:OS_WIFI_WAITING;break;
    case SCANNING:phase=OS_WIFI_SEARCHING;break;
    default:break;
    }
    const int joining=phase==OS_WIFI_JOINING||phase==OS_WIFI_ADDRESSING||phase==OS_WIFI_ONLINE;
    if(phase==OS_WIFI_WAITING||phase==OS_WIFI_SEARCHING){
        if(!saved&&os_wifi_card_idle()&&!os_wifi_card_loading()){
            phase=OS_WIFI_WAITING;cause=OS_WIFI_NO_SAVED_NETWORK;
        }else if(r->recover_attempts||r->recover||d->link_lost){
            cause=r->retry_kind==RETRY_NETWORK?OS_WIFI_OUT_OF_RANGE:r->retry_kind==RETRY_CONNECT?OS_WIFI_REFUSED:
                r->retry_kind==RETRY_AUTH?OS_WIFI_AUTH_FAILED:OS_WIFI_LINK_LOST;
        }
    }
    struct os_wifi_status *s=&r->wifi_status;
    /* disconnect_reason in the driver is the outbound command argument. Keep the last indication across joins. */
    const uint16_t reason=w->station_event.kind==AIC8800_WIFI_DISCONNECTION?w->station_event.status:s->disconnect_reason;
    const int sample=update==WIFI_SAMPLE||update==WIFI_MEASURED;
    if(!sample&&s->phase==phase&&s->cause==cause&&s->address==address&&s->saved_networks==saved_networks&&
       s->reconnects==r->recover_count&&s->refused==r->conn_failures&&s->auth_failed==r->auth_failures&&
       s->disconnect_reason==reason)return;
    const int has_candidate=r->cand_found&&joining;
    const uint8_t *ssid;size_t ssid_bytes;
    memset(s->ssid,0,sizeof s->ssid);s->ssid_bytes=0;
    if(joining&&ss_wifi_credential&&!ss_wifi_credential(&ssid,&ssid_bytes,&(const uint8_t *){0},&(const uint8_t *){0},&(size_t){0})&&
       ssid_bytes<=sizeof s->ssid){
        memcpy(s->ssid,ssid,ssid_bytes);s->ssid_bytes=(uint8_t)ssid_bytes;
    }
    s->frequency_mhz=has_candidate?r->cand_frequency:0;
    s->width_mhz=has_candidate?(uint8_t)(20u<<(r->cand_width<2?r->cand_width:2)):0;
    if(!address||!s->measured_us){
        s->measured_us=0;s->rate_measured=0;
        s->has_signal=s->has_rate=has_candidate;
        s->signal_dbm=has_candidate?r->cand_rssi:0;
        s->rate_kbit=has_candidate?r->cand_kbit:0;
    }
    if(update==WIFI_MEASURED&&address&&w->answers){
        const unsigned at=(w->answers-1u)%AIC8800_WIFI_ANSWERS;
        s->has_signal=1;s->signal_dbm=w->answer[at].rssi;s->measured_us=sunstone_deadline_now_us();
        const uint32_t kbit=aic8800_wifi_rate_kbit(w->answer[at].rate);
        s->rate_measured=kbit!=0;
        s->has_rate=s->rate_measured||has_candidate;
        s->rate_kbit=kbit?kbit:has_candidate?r->cand_kbit:0;
    }
    if(net&&!failed&&(sample||s->address!=address)){
        struct net_stats stats;
        net_stats(net,&stats);
        s->received_bytes=stats.rx_bytes;s->sent_bytes=stats.tx_bytes;
    }
    if(s->address!=address)s->online_since_us=address?sunstone_deadline_now_us():0;
    s->address=address;s->gateway=address?net_gateway(net):0;s->dns=address?net_dns_server(net):0;
    s->phase=phase;s->cause=cause;s->saved_networks=saved_networks;s->disconnect_reason=reason;
    s->reconnects=r->recover_count;s->refused=r->conn_failures;s->auth_failed=r->auth_failures;
    os_wifi_status_publish(s);
}
/* Whether the owner has built the radio, so that a status call has someone to answer it (and posting one starts nothing). */
int os_wifi_station_built(void){return atomic_load_explicit(&call_radio,memory_order_acquire)!=NULL;}
#endif
static void recover_begin(struct board_radio *r,uint64_t now)
{
    r->recover_started_us=now;r->recover_restored_us=0;
    r->recover_attempts=0;r->recover_rescan=0;r->recover_backoff_until=0;r->recover_step_deadline=0;
    r->retry_kind=RETRY_LINK;
#ifdef SUNSTONE_A733_OS
    if(os_wifi_card_active()&&os_wifi_card_idle())r->recover_rescan=1;
#endif
    r->station_asking=0;r->sample_due=0;
    r->recover=RECOVER_PARK;r->stage=CONNECTING;
}
/* Leaves recovery at the idle point once the serve stage has ended: no link, the network parked or never started. */
static enum board_radio_result recover_end(struct board_radio *r)
{
    r->recover=RECOVER_NONE;r->recover_backoff_until=0;r->recover_step_deadline=0;
    r->stage=SCANNED;report_progress(r);return publish(r,BOARD_RADIO_SCANNED);
}
#ifdef SUNSTONE_A733_OS
static int wifi_update(struct board_radio *r, const struct os_wifi_update *update)
{
    int reconnect=os_wifi_card_update(update);
    if(reconnect>0){
        /* The next scan reads the list. A join under way on the old list first runs to its end (poll_once). */
        r->wifi_changed=1;
        if(r->recover==RECOVER_BACKOFF){
            /* A new network ends the wait for the old one, and its failures are its own. */
            r->recover_backoff_until=0;r->conn_failures=0;r->auth_failures=0;
        }
        r->recover_rescan=1;
        r->event_ready=1;
    }
    return reconnect>=0;
}

static void survey_result(struct os_wifi_scan *survey,const struct aic8800_dispatch_event *e)
{
    const struct aic8800_wifi_scan_result *sc=&e->metadata.scan;
    if(!sc->ssid_bytes||e->bytes<36)return;
    struct os_wifi_scan_row row={.bytes=sc->ssid_bytes,.dbm=sc->rssi_dbm,
        .security=(e->payload[34]&0x10)?WIFI_PROTECTED:WIFI_OPEN};
    memcpy(row.ssid,sc->ssid,row.bytes);
    for(size_t i=36;i+2u<=e->bytes&&i+2u+e->payload[i+1]<=e->bytes;i+=2u+e->payload[i+1]){
        if(e->payload[i]!=48)continue;
        struct a733_radio_rsn rsn;
        a733_radio_rsn_summarize(&rsn,e->payload+i,2u+e->payload[i+1]);
        if(a733_radio_rsn_classify(&rsn)==A733_RADIO_RSN_PASSED)row.security=WIFI_WPA2_PSK;
        break;
    }
    for(unsigned i=0;i<survey->count;++i){
        struct os_wifi_scan_row *previous=&survey->rows[i];
        if(previous->bytes==row.bytes&&previous->security==row.security&&!memcmp(previous->ssid,row.ssid,row.bytes)){
            if(row.dbm>previous->dbm)previous->dbm=row.dbm;
            return;
        }
    }
    if(survey->count==OS_WIFI_SCAN_ROWS)survey->overflow=1;
    else survey->rows[survey->count++]=row;
}
#endif
static void recover_retry_if_idle(struct board_radio *r)
{
    const struct aic8800_sdio_transport *t=&r->station.transport;
    if(!r->station.fault&&t->state==AIC8800_TRANSPORT_RUNTIME&&!t->pending&&!t->data_tx&&
       r->station.data.state==AIC8800_DATA_IDLE&&r->station.wifi.state==AIC8800_WIFI_READY&&
       r->station.security.state==AIC8800_SECURITY_IDLE)
        r->event_ready=1;
}
#ifdef SUNSTONE_A733_OS
extern void os_log_milestone(const char *) __attribute__((weak));
/* Why a serving link ended, in the OS log beside "Wi-Fi link up": the reason code of the access point's deauthentication
 * or disassociation (IEEE 802.11-2020 9.4.1.7; 0 for the firmware's own loss of the beacon), or that this side gave the
 * link up. The next association overwrites the indication. Nothing identifying. */
static void log_link_loss(const struct board_radio *r)
{
    if(!os_log_milestone)return;
    const struct aic8800_wifi *w=&r->station.wifi;
    if(w->station_event.kind!=AIC8800_WIFI_DISCONNECTION){
        if(r->station.supplicant.state==AIC8800_SUPPLICANT_FAILED){os_log_milestone("Wi-Fi rekey failed");return;}
        os_log_milestone(w->pktloss_detected?"Wi-Fi link lost packet loss":"Wi-Fi link lost stalled");return;
    }
    char text[]="Wi-Fi link lost reason 00000";
    unsigned reason=w->station_event.status;
    for(char *p=text+sizeof(text)-2;reason;reason/=10u)*p--=(char)('0'+reason%10u);
    os_log_milestone(text);
}
/* The boot's radio bring-up and first association steps, once each, so that the log splits the time from power-on to
 * the lease (the boot timeline, docs/designs/card-boot.md). */
static void log_join(unsigned step,const char *text)
{
    static unsigned done;
    if(!os_log_milestone||(done&1u<<step))return;
    done|=1u<<step;os_log_milestone(text);
}
static void log_bring_up(const struct board_radio *r)
{
    if(r->platform.stage>=RSTAGE_MODULE_SETTLE&&r->platform.stage<=RSTAGE_READY)log_join(4,"radio power on");
    if(r->station.firmware.state==AIC8800_FW_START_CONFIRMED)log_join(5,"radio firmware ready");
}
#define LOG_JOIN(step,text) log_join(step,text)
#else
#define LOG_JOIN(step,text) ((void)0)
#endif
/* Takes the link down for the next attempt, from any state that holds one. */
static enum board_radio_result recover_disconnect(struct board_radio *r,uint64_t now)
{
    const uint64_t dl=recover_deadline(r,now,recover_connect_span(r));
    if(dl<=now)return retain(r);
    if(a733_radio_disconnect(&r->station,3u,dl)){
        r->recover_step_deadline=dl;r->recover=RECOVER_DISCONNECT;
    }else recover_retry_if_idle(r);
    return publish(r,BOARD_RADIO_PENDING);
}
static enum board_radio_result recover_connect(struct board_radio *r,uint64_t now)
{
    const int direct=r->recover==RECOVER_BACKOFF;
    if(direct||(!r->serve_ended&&r->cand_found&&assoc_build(r))){
        const uint64_t dl=recover_deadline(r,now,recover_connect_span(r));
        if(dl<=now)return retain(r);
        if(a733_radio_connect(&r->station,&r->config.target,dl)){
            r->stage=CONNECTING;r->recover=RECOVER_CONNECT;r->recover_step_deadline=dl;
            return publish(r,BOARD_RADIO_PENDING);
        }
        /* The direct path can retry at idle. A consumed scan needs a new request. */
        if(direct){
            recover_retry_if_idle(r);
            return publish(r,BOARD_RADIO_PENDING);
        }
    }
    recover_failed(r,RETRY_NETWORK);
    recover_schedule_backoff(r,now);
    return publish(r,BOARD_RADIO_PENDING);
}
static enum board_radio_result recover_poll(struct board_radio *r,uint64_t now,enum a733_radio_state result)
{
    if(r->config.address)address_refill(r);
    if(r->config.address&&now>=r->operation_deadline){
        address_record(r,AIC8800_ADDRESS_DEADLINE|(r->address_offline?AIC8800_ADDRESS_PUBLISHED:0u));
        return retain(r);
    }
    if(now>=r->station.deadline)return retain(r);
    switch(r->recover){
    case RECOVER_PARK:
        if(result==A733_STATION_NETWORK){
            if(!a733_radio_park_network(&r->station))return publish(r,BOARD_RADIO_PENDING);
            /* Parking returns the station to management. After the last transfer
             * drains, no further interrupt may arrive to start key retirement. */
            result=A733_STATION_MANAGEMENT;
        }
        if(r->station.wifi.link==AIC8800_WIFI_LINK_UNRESOLVED)return retain(r);
        if(r->station.wifi.link!=AIC8800_WIFI_LINK_DOWN)return recover_disconnect(r,now);
        r->station.transport.data_link_lost=0;r->station.wifi.pktloss_detected=0;
        r->recover=RECOVER_RETIRE;
        /* fall through */
    case RECOVER_RETIRE:
        if(result!=A733_STATION_MANAGEMENT)return publish(r,BOARD_RADIO_PENDING);
        if(!r->station.transport.supplicant){
            recover_schedule_backoff(r,now);
            return publish(r,BOARD_RADIO_PENDING);
        }
        if(r->station.supplicant.state==AIC8800_SUPPLICANT_FAULT)return retain(r);
        if(r->station.supplicant.state==AIC8800_SUPPLICANT_RETIRED){
            r->recover=RECOVER_FINISH;
        }else{
            if(r->station.supplicant.state!=AIC8800_SUPPLICANT_RETIRING){
                const uint64_t dl=recover_deadline(r,now,r->config.security_timeout_us);
                if(dl<=now)return retain(r);
                if(!a733_radio_retire_security(&r->station,dl))recover_retry_if_idle(r);
            }
            return publish(r,BOARD_RADIO_PENDING);
        }
        /* fall through */
    case RECOVER_FINISH:
        if(result!=A733_STATION_MANAGEMENT)return publish(r,BOARD_RADIO_PENDING);
        if(!a733_radio_finish_security(&r->station)){
            recover_retry_if_idle(r);
            return publish(r,BOARD_RADIO_PENDING);
        }
        recover_schedule_backoff(r,now);
        return publish(r,BOARD_RADIO_PENDING);
    case RECOVER_DISCONNECT:
        if(now>=r->recover_step_deadline)return retain(r);
        if(r->station.wifi.state==AIC8800_WIFI_READY&&r->station.wifi.link==AIC8800_WIFI_LINK_DOWN){
            r->station.transport.data_link_lost=0;r->station.wifi.pktloss_detected=0;
            r->recover_step_deadline=0;r->recover=RECOVER_RETIRE;
            r->event_ready=1;
        }
        return publish(r,BOARD_RADIO_PENDING);
    case RECOVER_BACKOFF:
        if(result!=A733_STATION_MANAGEMENT)return publish(r,BOARD_RADIO_PENDING);
        if(r->serve_ended)return recover_end(r);
        if(now<r->recover_backoff_until)return publish(r,BOARD_RADIO_PENDING);
        r->recover_backoff_until=0;
        /* No configured network: idle until wifi join (wifi_update) wakes the owner. */
        if(r->config.associate&&!station_configured()){r->retry_kind=RETRY_NETWORK;return publish(r,BOARD_RADIO_PENDING);}
        if(r->config.associate&&!r->recover_rescan&&!assoc_build(r))r->recover_rescan=1; /* the profile was forgotten */
        if(r->recover_rescan&&r->config.associate){
#ifdef SUNSTONE_A733_OS
            /* A profile may have been removed while the owner waited. */
            const uint64_t ready=os_wifi_card_ready(now);
            if(ready>now){
                r->recover_backoff_until=recover_deadline(r,now,ready-now);
                return publish(r,BOARD_RADIO_PENDING);
            }
#endif
            r->cand_found=0;r->cand_rsn_bytes=0;r->cand_kbit=0;
            r->seen_card=-1;r->seen_mask=0;r->seen_full=0; /* this full scan refreshes the set */
            const uint64_t span=r->config.scan_timeout_us?r->config.scan_timeout_us:r->config.association_timeout_us;
            const uint64_t dl=recover_deadline(r,now,span);
            if(dl<=now)return retain(r);
            if(a733_radio_scan(&r->station,dl)){
                r->wifi_changed=0;r->stage=SCANNING;r->recover=RECOVER_SCAN;r->recover_step_deadline=dl;
            }else recover_retry_if_idle(r);
            return publish(r,BOARD_RADIO_PENDING);
        }
        return recover_connect(r,now);
    case RECOVER_SCAN:
        if(now>=r->recover_step_deadline)return retain(r);
        if(result!=A733_STATION_MANAGEMENT)return publish(r,BOARD_RADIO_PENDING);
        {
            struct aic8800_wifi_scan_summary summary;
            if(!a733_radio_take_scan(&r->station,&summary))return publish(r,BOARD_RADIO_PENDING);
            r->seen_full=1; /* every channel was scanned: the set it saw is the one the join saves */
            return recover_connect(r,now);
        }
    case RECOVER_CONNECT:
        if(now>=r->recover_step_deadline)return retain(r);
        if(result!=A733_STATION_MANAGEMENT)return publish(r,BOARD_RADIO_PENDING);
        if(r->station.wifi.link==AIC8800_WIFI_LINK_UNRESOLVED)return retain(r);
        if(r->serve_ended&&r->station.wifi.state==AIC8800_WIFI_READY&&
           (r->station.wifi.link==AIC8800_WIFI_SECURITY_PENDING||r->station.wifi.link==AIC8800_WIFI_ASSOCIATED_OPEN)){
            if(r->config.associate)wipe_pmk(r);
            return recover_disconnect(r,now);
        }
        if(r->station.wifi.link==AIC8800_WIFI_SECURITY_PENDING){
            const uint64_t dl=recover_deadline(r,now,r->config.security_timeout_us);
            if(dl<=now)return retain(r);
            const int ok=r->station.supplicant.initialized?
                a733_radio_rearm_security(&r->station,&r->config.security,dl):
                a733_radio_start_security(&r->station,&r->config.security,dl);
            if(ok){
                r->stage=SECURING;r->recover=RECOVER_SECURITY;r->recover_step_deadline=dl;
                if(r->config.associate)wipe_pmk(r);
            }else recover_retry_if_idle(r);
            return publish(r,BOARD_RADIO_PENDING);
        }
        if(r->station.wifi.link==AIC8800_WIFI_ASSOCIATED_OPEN){
            if(a733_radio_authorize_open(&r->station,r->config.target.connection_authority)){
                retry_reset(r);
                r->recover_step_deadline=0;r->recover=RECOVER_RESUME;
                r->event_ready=1;
            }else recover_retry_if_idle(r);
            return publish(r,BOARD_RADIO_PENDING);
        }
        if(r->station.wifi.link==AIC8800_WIFI_LINK_DOWN&&r->station.wifi.state==AIC8800_WIFI_READY){
            if(r->config.associate)wipe_pmk(r);
            recover_failed(r,RETRY_CONNECT);
            recover_schedule_backoff(r,now);
        }
        return publish(r,BOARD_RADIO_PENDING);
    case RECOVER_SECURITY:
    case RECOVER_RESUME:
        if(r->station.supplicant.state==AIC8800_SUPPLICANT_FAULT)return retain(r);
        if(result!=A733_STATION_MANAGEMENT)return publish(r,BOARD_RADIO_PENDING);
        if(r->station.wifi.link==AIC8800_WIFI_LINK_UNRESOLVED)return retain(r);
        if(r->station.wifi.link==AIC8800_WIFI_LINK_DOWN||r->station.supplicant.state==AIC8800_SUPPLICANT_FAILED||
           (r->recover==RECOVER_SECURITY&&(now>=r->recover_step_deadline||r->serve_ended))){
            /* A drop or failed rekey after authorization is a link failure even before network attachment. */
            if(!r->serve_ended)recover_failed(r,r->recover==RECOVER_RESUME?RETRY_LINK:RETRY_AUTH);
            r->recover_step_deadline=0;
            if(r->station.wifi.link!=AIC8800_WIFI_LINK_DOWN){
                r->recover=RECOVER_PARK; /* Retry a busy disconnect without counting the failure again. */
                return recover_disconnect(r,now);
            }
            r->recover=RECOVER_RETIRE;
            r->event_ready=1;
            return publish(r,BOARD_RADIO_PENDING);
        }
        if(r->recover==RECOVER_SECURITY){
            if(r->station.wifi.link==AIC8800_WIFI_SECURED&&r->station.supplicant.state==AIC8800_SUPPLICANT_AUTHORIZED){
                retry_reset(r);
                r->recover_step_deadline=0;r->recover=RECOVER_RESUME;
                r->event_ready=1;
            }
            return publish(r,BOARD_RADIO_PENDING);
        }
        if(!r->station.netdev.initialized){
            /* The network has never started: the initial path's authorized branch starts it and takes the address
             * stage's bound from there. */
            r->recover=RECOVER_NONE;r->recover_attempts=0;r->recover_rescan=0;r->recover_step_deadline=0;
            r->address_started=0;r->operation_deadline=recover_deadline(r,now,r->config.security_timeout_us);
            r->stage=SECURING;
            r->event_ready=1;
            return publish(r,BOARD_RADIO_PENDING);
        }
        if(!a733_radio_resume_network(&r->station)){
            recover_retry_if_idle(r);
            return publish(r,BOARD_RADIO_PENDING);
        }
        r->recover=RECOVER_NONE;r->recover_attempts=0;r->recover_rescan=0;r->recover_step_deadline=0;
        /* The resumed interface starts DHCP afresh. Compare the next lease and scan with the remembered join. */
        r->join_checked=0;
        if(r->recover_count<UINT32_MAX)++r->recover_count;
        r->stage=ONLINE;
        if(r->config.network.clients[0])xTaskNotifyGive(r->config.network.clients[0]);
        return publish(r,BOARD_RADIO_PENDING);
    default:
        return retain(r);
    }
}
/* An acquisition of the initial path that ended without a link: recovery takes the module back to idle and retries
 * after the wait kind sets. */
static enum board_radio_result acquire_retry(struct board_radio *r,uint64_t now,enum a733_radio_state result,
    unsigned kind)
{
    recover_begin(r,now);
    recover_failed(r,kind);
    /* Before the address stage the station's end bounds recovery (recover_deadline reads it as the address bound). */
    if(!r->address_started)r->operation_deadline=r->config.startup_deadline_us;
    return recover_poll(r,now,result);
}
static enum board_radio_result poll_once(struct board_radio *r);
/* One owner pass; it also counts the pass and its time (struct a733_radio_phase). */
enum board_radio_result board_radio_poll(struct board_radio *r)
{
    const uint64_t began=sunstone_deadline_now_us();
    A733_PROFILE_BEGIN(pass);
    const enum board_radio_result result=poll_once(r);
#ifdef SUNSTONE_A733_OS
    if(result!=BOARD_RADIO_INVALID)publish_status(r,result==BOARD_RADIO_RETAINED?WIFI_FAILED:WIFI_STATE);
#endif
    A733_PROFILE_END(A733_PROFILE_OWNER_PASS,pass);
    if(r&&r->self==r){++r->profile[0];r->profile[2]+=sunstone_deadline_now_us()-began;}
#ifdef SUNSTONE_A733_OS
    if(result!=BOARD_RADIO_INVALID)log_bring_up(r);
#endif
    return result;
}
static enum board_radio_result poll_once(struct board_radio *r)
{
    if(!r||r->self!=r||!r->constructed||
        xTaskGetCurrentTaskHandle()!=r->config.station.owner_task)return BOARD_RADIO_INVALID;
    if(!a733_radio_events_begin(&r->events))return retain(r);
    r->event_ready=0;r->event_before_stage=r->stage;
    if(atomic_load_explicit(&r->failed,memory_order_acquire)||
        (atomic_load_explicit(r->config.recovery_state,memory_order_acquire)&4))return retain(r);
    A733_PROFILE_BEGIN(entropy_began);
    if(r->config.associate&&r->stage!=SHUTTING_DOWN&&r->stage!=DOWN){
        /* The association stage draws the CE owner's unqualified entropy (apps/os/ce.c), which notifies this task after
         * each refill. A CE failure ends the stage as a clean radio failure with the record. */
        if(!os_ce_entropy_want||!os_ce_entropy_ready||!os_ce_entropy_failed||!os_ce_entropy_bytes){
            r->assoc.flags|=64u;return retain(r);}
        if(!r->entropy_begun)r->entropy_begun=(unsigned)os_ce_entropy_want(xTaskGetCurrentTaskHandle());
        if(os_ce_entropy_failed()){r->assoc.flags|=64u;return retain(r);}
        A733_PROFILE_END(A733_PROFILE_ENTROPY,entropy_began);
    }
    uint64_t now;
    if(!a733_counter_clock_now(&r->config.shared->counter,&now))return retain(r);
    if(r->stage==SHUTTING_DOWN||r->stage==DOWN){
        owner_calls(r,-1);
        /* Only the platform's shutdown runs; the station and transport are not polled again. */
        enum a733_radio_platform_result down=a733_radio_platform_poll(&r->platform);
        if(down==A733_RADIO_RETAINED||down==A733_RADIO_INVALID)return retain(r);
        if(down==A733_RADIO_DOWN){
            if(!r->wiped)report_progress(r);
            r->stage=DOWN;wipe_secrets(r); /* nothing polls the station again */
            return BOARD_RADIO_DOWN;
        }
        return publish(r,BOARD_RADIO_SCANNED);
    }
    if(!atomic_load_explicit(&r->network_started,memory_order_relaxed)&&
        r->stage!=ONLINE&&r->stage!=SCANNED&&now>=r->config.startup_deadline_us)return retain(r);
    /* The address stage's bound comes before the station poll, which can return BUSY on every pass while a shared lock or
     * clock is held elsewhere; checked only after it, the bound would never end the stage. */
    if((r->stage==ONLINE||r->recover)&&r->config.address&&now>=r->operation_deadline){
        address_record(r,AIC8800_ADDRESS_DEADLINE|(r->address_offline?AIC8800_ADDRESS_PUBLISHED:0u));return retain(r);}
    /* Repeat whole station polls, each with its own platform and deadline
     * checks, while a step advances. Yield on the first call that only waits:
     * an in-flight bus operation without FIFO progress, a poll interval, an
     * idle receive status or event backpressure. */
    enum a733_radio_state result;
    for(uint64_t start=now;;){
        struct progress before=progress(r);
        const uint64_t poll_began=sunstone_deadline_now_us();
        result=a733_radio_poll(&r->station);
        ++r->profile[1];r->profile[3]+=sunstone_deadline_now_us()-poll_began;
        if((result!=A733_STATION_PENDING&&result!=A733_STATION_MANAGEMENT&&result!=A733_STATION_NETWORK)||
            !advanced(r,&before))break;
        if(!a733_counter_clock_now(&r->config.shared->counter,&now))return retain(r);
        if(now-start>=BOARD_RADIO_POLL_BUDGET_US){
            ++r->waits.budget_ends;
            r->event_ready=1;
            break;
        }
    }
    if((r->station.transport.trace_tx_flags&2u)&&r->station.transport.trace_tx_at!=r->trace_tx_at){
        r->trace_tx_at=r->station.transport.trace_tx_at;r->trace_interrupts=r->events.interrupts;r->trace_wakes=r->events.wakes;}
    r->trail_result=result==A733_STATION_BUSY?1u:
        result==A733_STATION_PENDING||result==A733_STATION_MANAGEMENT||result==A733_STATION_NETWORK?0u:3u;
    if(result==A733_STATION_FAILED||result==A733_STATION_INVALID)return retain(r);
    if(result==A733_STATION_BUSY)return publish(r,BOARD_RADIO_PENDING);
    report_progress(r);
    if(r->station.dispatcher.initialized){
        /* Drain unclaimed EAPOL even while online. A full queue pauses reception before
         * the next station event, which can be the indication that the link went down. */
        unsigned taken=0;
        while((r->stage!=ONLINE||r->station.dispatcher.event_count)&&
            a733_radio_take_event(&r->station,&r->startup_event)){
            taken=1;
#ifdef SUNSTONE_A733_OS
            if(live_survey){
                if(r->startup_event.kind==AIC8800_DISPATCH_SCAN)survey_result(live_survey,&r->startup_event);
                continue;
            }
#endif
            if(r->stage!=ONLINE&&r->startup_events!=UINT64_MAX)++r->startup_events;
            if(r->startup_event.kind==AIC8800_DISPATCH_SCAN&&r->config.report_memory.allocate){
                /* Only a survey returns a list of access points. Joining a network reports the count. */
                const struct aic8800_wifi_scan_result *scan=&r->startup_event.metadata.scan;
                if (!r->config.serve)
                    a733_radio_report_ap(&r->report,r->config.associate?NULL:scan->bssid,scan->frequency,scan->rssi_dbm);
                if(r->config.associate&&r->stage==SCANNING)assoc_candidate(r,&r->startup_event);
            }
            if(!r->config.report_memory.allocate)break; /* One event per pass, as before. */
        }
        /* A full queue pauses the transport's receive loop at the next event record. Taking an event frees the slot
         * that record waits for, so the pass publishes ready work; without it the owner sleeps to the command deadline. */
        if(taken&&r->station.transport.cursor<r->station.transport.rx_bytes)r->event_ready=1;
        if(a733_radio_take_record(&r->station,&r->diagnostic)&&
            r->diagnostic_records!=UINT64_MAX)++r->diagnostic_records;
    }
    /* A failed rekey closes the data port even if firmware still reports an association.
     * Withdraw the lease before serving socket calls. A rekey in progress can still succeed. */
    const int online=r->stage==ONLINE&&result==A733_STATION_NETWORK;
    if(online&&r->station.supplicant.state==AIC8800_SUPPLICANT_FAILED&&!r->station.netdev.link_lost){
        (void)a733_radio_link_down(&r->station);
        if(!r->station.netdev.link_lost)return retain(r);
    }
    if(r->station.netdev.initialized&&!r->station.netdev.failed)owner_serve(r);
    owner_calls(r,online&&!r->station.netdev.link_lost);
    if(r->recover)return recover_poll(r,now,result);
    if(r->stage==ONLINE&&!r->address_offline){
#ifdef SUNSTONE_RADIO_TEST_REASSOCIATE
        if(atomic_load_explicit(&r->reassoc_trigger,memory_order_acquire)==1u){
            atomic_store_explicit(&r->reassoc_trigger,2u,memory_order_release);
            (void)a733_radio_link_down(&r->station);
        }
#endif
#ifdef SUNSTONE_A733_OS
        if(r->wifi_changed&&!live_survey){
            (void)a733_radio_link_down(&r->station);
            recover_begin(r,now);r->recover_rescan=1;
            return recover_poll(r,now,result);
        }
#endif
        if(r->station.netdev.initialized&&r->station.netdev.link_lost){
#ifdef SUNSTONE_A733_OS
            /* The survey must consume its completion before recovery uses the scanner. */
            if(live_survey)return publish(r,BOARD_RADIO_PENDING);
#endif
#ifdef SUNSTONE_A733_OS
            log_link_loss(r);
#endif
            recover_begin(r,now);
            return recover_poll(r,now,result);
        }
        if(r->recover_count&&!r->recover_restored_us&&r->station.netdev.initialized&&
            net_address(r->station.netdev.net)){
            r->recover_restored_us=now;
            if(r->config.network.clients[0])xTaskNotifyGive(r->config.network.clients[0]);
        }
    }
#ifdef SUNSTONE_A733_OS
    if(r->stage==ONLINE&&!r->join_checked)last_join_save(r);
#endif
    if(r->stage==ONLINE&&r->config.address)return address_poll(r,now);
    if(r->stage==ONLINE){
        return publish(r,result==A733_STATION_NETWORK&&net_address(r->station.netdev.net)?
            BOARD_RADIO_NETWORK:BOARD_RADIO_PENDING);
    }
    if(result==A733_STATION_ENUMERATED){
        /* Enumeration-only station: the card is enumerated and borrowed; this is its end state. */
        r->stage=SCANNED;report_progress(r);return publish(r,BOARD_RADIO_SCANNED);
    }
    if(result!=A733_STATION_MANAGEMENT)return publish(r,BOARD_RADIO_PENDING);
    if(now>=r->station.deadline)return retain(r);
    if(r->stage==SCANNED)return publish(r,BOARD_RADIO_SCANNED);
    if(r->stage==STARTING&&r->config.report_memory.allocate&&!r->scan_started){
#ifdef SUNSTONE_A733_OS
        if(r->config.associate&&os_wifi_card_loading())return publish(r,BOARD_RADIO_PENDING);
#endif
        /* No configured network: no scan; recovery idles until one is joined. */
        if(r->config.associate&&!station_configured())return acquire_retry(r,now,result,RETRY_NETWORK);
        uint64_t deadline=bounded_deadline(r,now,r->config.scan_timeout_us);
        uint64_t only=0;
#ifdef SUNSTONE_A733_OS
        if(r->retry_mask)only=r->retry_mask;
        else if(!r->narrow_done&&r->config.associate)only=last_join_channels(r);
        if(r->config.associate)region_apply(r);
#endif
        if(only?a733_radio_scan_channels(&r->station,only,deadline):a733_radio_scan(&r->station,deadline)){
            const int look=r->retry_mask!=0; /* a second look at the channels that were missing keeps what was seen */
            r->narrow=only!=0;r->narrow_done=1;r->retry_mask=0;
            if(!look){r->narrow_mask=only;r->seen_mask=0;r->seen_full=0;r->seen_card=r->narrow?r->narrow_index:-1;}
            r->scan_started=1;r->wifi_changed=0;r->operation_deadline=deadline;r->stage=SCANNING;LOG_JOIN(0,"Wi-Fi scan started");
        }
    }else if(r->stage==SCANNING){
        if(now>=r->operation_deadline)return retain(r);
        struct aic8800_wifi_scan_summary summary;
        if(a733_radio_take_scan(&r->station,&summary)){
            a733_radio_report_scan_done(&r->report,summary.reported_results);
            /* The remembered network was not on every remembered channel. One miss is ambiguous between a lost beacon and
             * a node that moved: look once more at the missing channels alone (one more dwell on each, a fraction of a
             * full scan). If it is still missing, or the network is nowhere, the channel plan may have changed: scan
             * every channel as without a memory, which refreshes the set. */
            if(r->narrow&&!narrow_complete(r)){
                const uint64_t missing=narrow_missing(r);
                r->scan_started=0;r->stage=STARTING;
                if(r->cand_found&&missing&&!r->narrow_retry){r->narrow_retry=1;r->retry_mask=missing;}
                else{r->narrow=0;r->cand_found=0;r->cand_rsn_bytes=0;r->cand_kbit=0;} /* as recovery's rescan: none is chosen yet */
                return publish(r,BOARD_RADIO_PENDING);}
            r->seen_full=!r->narrow;
            r->narrow=0;LOG_JOIN(1,"Wi-Fi scan done");
            r->scan_done=1;r->stage=r->config.scan_only&&!r->config.associate?SCANNED:STARTING;
            if(r->stage==SCANNED)return publish(r,BOARD_RADIO_SCANNED);
        }
    }else if(r->stage==STARTING&&r->config.associate){
        if(r->serve_ended){r->stage=SCANNED;report_progress(r);return publish(r,BOARD_RADIO_SCANNED);}
        /* No scan result carried a configured SSID with a usable RSN element, or the profile went: scan again. */
        if(!r->cand_found)return acquire_retry(r,now,result,RETRY_NETWORK);
        if(!os_ce_entropy_ready())return publish(r,BOARD_RADIO_PENDING);
        r->assoc.stage=2;r->assoc.flags|=16u;
        if(!assoc_build(r))return acquire_retry(r,now,result,RETRY_NETWORK);
        uint64_t deadline=bounded_deadline(r,now,r->config.connect_timeout_us);
        if(a733_radio_connect(&r->station,&r->config.target,deadline)){
            r->operation_deadline=deadline;r->stage=CONNECTING;r->assoc.stage=3;LOG_JOIN(2,"Wi-Fi connecting");r->assoc.ms_connect=(uint32_t)(now/1000u)&0xffffu;
        }
    }else if(r->stage==CONNECTING){
        if(now>=r->operation_deadline)return retain(r);
        if(r->station.wifi.link==AIC8800_WIFI_SECURITY_PENDING){
            uint64_t deadline=bounded_deadline(r,now,r->config.security_timeout_us);
            if(a733_radio_start_security(&r->station,&r->config.security,deadline)){
                r->operation_deadline=deadline;r->stage=SECURING;r->assoc.stage=5;LOG_JOIN(3,"Wi-Fi handshake started");
                if(r->config.associate)wipe_pmk(r);
            }
        }else if(r->station.wifi.link==AIC8800_WIFI_LINK_DOWN){
            /* The access point refused the connection. */
            if(r->station.wifi.state!=AIC8800_WIFI_READY)return publish(r,BOARD_RADIO_PENDING);
            if(r->config.associate)wipe_pmk(r);
            return acquire_retry(r,now,result,RETRY_CONNECT);
        }else if(r->station.wifi.link!=AIC8800_WIFI_CONNECTING)return retain(r);
        if(r->station.wifi.link==AIC8800_WIFI_SECURITY_PENDING&&r->assoc.stage<4)r->assoc.stage=4;
    }else if(r->stage==SECURING){
        if(r->station.supplicant.state==AIC8800_SUPPLICANT_FAULT||(r->address_started&&now>=r->operation_deadline)){
            if(r->address_started)address_record(r,now>=r->operation_deadline?AIC8800_ADDRESS_DEADLINE:0u);
            return retain(r);
        }
        /* The handshake failed (its bound, the supplicant's failure, or the access point's disconnection, which is how
         * a wrong passphrase ends), or the link went before the network started. */
        const int authorized=r->station.wifi.link==AIC8800_WIFI_SECURED&&
            r->station.supplicant.state==AIC8800_SUPPLICANT_AUTHORIZED;
        if(!authorized&&(now>=r->operation_deadline||r->station.supplicant.state==AIC8800_SUPPLICANT_FAILED||
           (r->station.wifi.link!=AIC8800_WIFI_SECURITY_PENDING&&r->station.wifi.link!=AIC8800_WIFI_SECURED)))
            return acquire_retry(r,now,result,r->address_started?RETRY_LINK:RETRY_AUTH);
        if(authorized)retry_reset(r);
        if(r->config.associate){
            if(r->station.wifi.link==AIC8800_WIFI_SECURED&&r->station.supplicant.state==AIC8800_SUPPLICANT_AUTHORIZED){
                /* Authorized. The trace keeps the slowest confirmation. Without the address stage this is the end. */
                if(r->assoc.stage<6){
                    r->join_checked=0;
                    r->assoc.stage=6;r->assoc.ms_authorized=(uint32_t)(now/1000u)&0xffffu;
#ifdef SUNSTONE_A733_OS
                    if(os_log_milestone)os_log_milestone("Wi-Fi associated");
#endif
                    radio_bench_authorized(r);
                    if(r->config.report_memory.allocate){struct aic8800_transport_trace trace;capture_trace(r,&trace);
                        a733_radio_report_trace(&r->report,&trace);}
                    wipe_pmk(r);
                }
                if(!r->config.address){r->stage=SCANNED;report_progress(r);return publish(r,BOARD_RADIO_SCANNED);}
                /* The address stage's bound runs from here: the network's start, the lease, the resolve and the fence. The
                 * data and serve stages' bound is the traffic's end. */
                if(!r->address_started){
                    r->address_started=1;r->operation_deadline=r->config.data||r->config.serve?traffic_bound(r):
                        bounded_deadline(r,now,r->config.address_timeout_us);
                }
                /* The network attaches once the transport is idle and the owner holds the words for the network's
                 * secret; until then each pass tries again. */
                address_refill(r);
                if(radio_bench_hold(r))return publish(r,BOARD_RADIO_PENDING);
                if(atomic_load_explicit(&r->net_random_put,memory_order_relaxed)-
                   atomic_load_explicit(&r->net_random_take,memory_order_acquire)>=ADDRESS_START_WORDS&&
                   (last_join_hint_set(r),a733_radio_start_network(&r->station,&r->config.network))){
                    r->stage=ONLINE;atomic_store_explicit(&r->network_started,1,memory_order_release);
                    radio_bench_network(r);
                    xTaskNotifyGive(r->config.network.clients[0]);
                }
            }
        }else if(r->station.wifi.link==AIC8800_WIFI_SECURED&&
            r->station.supplicant.state==AIC8800_SUPPLICANT_AUTHORIZED&&
            a733_radio_start_network(&r->station,&r->config.network)){
            r->stage=ONLINE;atomic_store_explicit(&r->network_started,1,memory_order_release);
            if(r->config.network.clients[0])xTaskNotifyGive(r->config.network.clients[0]);
        }
    }
    return r->station.fault?retain(r):publish(r,BOARD_RADIO_PENDING);
}
static int evidence(const uint8_t bytes[32])
{unsigned value=0;for(unsigned i=0;i<32;++i)value|=bytes[i];return value!=0;}
/* The station's power save is the application's choice (include/sunstone_wifi.h): an image that defines ss_wifi states
 * it, and any other image gets the radio profile's mode, which the board profile sets to off. */
extern const struct ss_wifi ss_wifi __attribute__((weak));
static uint8_t wifi_power(const struct ss_wifi *stated,uint8_t profile_mode)
{
    if(!stated)return profile_mode;
    return stated->power==SS_WIFI_LOW_POWER?AIC8800_WIFI_POWER_ON:AIC8800_WIFI_POWER_OFF;
}
static struct aic8800_wifi_config wifi_config(const struct board_radio_profile *f)
{
    struct aic8800_wifi_config c=f->wifi;c.power_save=wifi_power(&ss_wifi,c.power_save);
#ifdef SUNSTONE_RADIO_TEST_HE
    c.he=1;
#endif
    return c;
}
/* The address stage's one lookup (BOARD_RADIO_STAGE_ADDRESS): an A query for this name through the leased DNS server. */
static const char address_name[]="example.com";
/* The data stage's exchange (BOARD_RADIO_STAGE_DATA): Cloudflare's public speed-test endpoint over plain HTTP, which
 * returns exactly the requested number of bytes. The client resolves the host's name in place of address_name. The
 * object is the one a host on the same router downloads for comparison, 90,000,000 bytes: 2.6 s at that host's 282
 * Mbit/s, and 21 s at the 35 Mbit/s the board reached from a local peer, inside the startup deadline. A 4 MiB body ended
 * inside the sender's slow start, so its rate followed the moment of the first loss (docs/radio-data.md). The body is
 * counted and discarded; a download slower than the deadline allows ends there, and its rate is read from the byte
 * samples (RADIO_TL_DATA_BYTES). */
static const char data_name[]="speed.cloudflare.com";
static const char data_request[]="GET /__down?bytes=90000000 HTTP/1.1\r\nHost: speed.cloudflare.com\r\nConnection: close\r\n\r\n";
#define DATA_BODY_BYTES 90000000u
/* A board image always runs the station; the OS image answers from what opened its radio (apps/os/radio.h). */
__attribute__((weak)) int board_radio_station(void){return 1;}
/* Where a firmware image may lie. A board image's launcher uploads the four images into the span that EL3 publishes
 * with the profile, 0x43010000 to 0x43100000, so nothing outside it is firmware. The OS image reads them from files into
 * its own memory and answers for that (apps/os/radio.c). */
__attribute__((weak)) int board_radio_firmware_placed(uint64_t address,uint64_t bytes)
{return address>=UINT64_C(0x43010000)&&address<UINT64_C(0x43100000)&&bytes<=UINT64_C(0x43100000)-address;}
/* A scan-only profile (version 7) needs no entropy qualification, crypto engine,
 * credential or TCP exchange, and association_timeout_us bounds its scan. Every
 * other field keeps its meaning. */
static int startup_profile_valid(const struct board_radio_profile *f,const uint8_t expected[32],
    const struct board_radio_chip_id *id)
{
    if(!f||!expected||!id||
        f->magic!=BOARD_RADIO_PROFILE_MAGIC||!board_radio_profile_scan_only(f)||f->bytes!=sizeof(*f)||
        !board_radio_profile_network_valid(f)||!f->platform_authority||
        !evidence(f->platform_evidence)||!id->secure_read_record)return 0;
    if(board_radio_stage_associates(board_radio_profile_stage_limit(f))&&
        (!f->refill_timeout_us||!f->security_timeout_us||!f->command_timeout_us))return 0;
    /* The address stage: the network's transmit and queue bounds and the resolve's bound (the lease bounds are
     * checked with the network fields). The resolve and the fence end before the startup deadline. */
    if(board_radio_stage_addresses(board_radio_profile_stage_limit(f))&&
        (!f->tx_timeout_us||!f->queue_timeout_ticks||f->queue_timeout_ticks>(uint32_t)(portMAX_DELAY/2)||
         !f->client_timeout_ticks||f->client_timeout_ticks>(uint32_t)(portMAX_DELAY/2)))return 0;
    if(f->tcp_mode||!f->association_timeout_us||f->startup_deadline_us<f->bootstrap_deadline_us)return 0;
    uint8_t actual[32];storage_digest_bytes(f,sizeof(*f),actual);
    if(memcmp(actual,expected,sizeof(actual)))return 0;
    for(unsigned i=0;i<4;++i){
        if(!f->firmware_bytes[i]||!board_radio_firmware_placed(f->firmware_address[i],f->firmware_bytes[i]))return 0;
        for(unsigned j=0;j<i;++j)
            if(f->firmware_address[i]<f->firmware_address[j]+f->firmware_bytes[j]&&
                f->firmware_address[j]<f->firmware_address[i]+f->firmware_bytes[i])return 0;
    }
    return 1;
}
int board_radio_startup(struct board_radio *r,struct a733_native_usb *shared,
    struct board_radio_ce_provider *p,const void *providers,size_t provider_bytes,
    const struct board_radio_profile *f,const uint8_t expected[32],const struct board_radio_chip_id *id,
    TaskHandle_t owner,TaskHandle_t client,atomic_uint *recovery_state)
{
    if(!r||r->self||!shared||!p||p->used||!providers||!provider_bytes||!owner||!client||
        owner==client||!recovery_state||!constructing(owner)||
        !startup_profile_valid(f,expected,id)||!a733_ranges_disjoint(r,sizeof(*r),providers,provider_bytes)||
        !a733_ranges_disjoint(r,sizeof(*r),f,sizeof(*f)))return 0;
    const unsigned stage=usb_net_selected()?BOARD_RADIO_STAGE_SCAN:board_radio_stage(f);
    p->used=1;p->shared=shared;p->profile=f;
    struct board_radio_config sc={.shared=shared,.platform=f->platform,.chip_id=id,.recovery_state=recovery_state,
        .network={.bootstrap=owner,.clients={client}},
        .startup_deadline_us=f->startup_deadline_us,
        .scan_only=1,.first_run_guard=1,.scan_timeout_us=f->association_timeout_us,
        .associate=board_radio_stage_associates(stage),
        .connect_timeout_us=f->refill_timeout_us,.security_timeout_us=f->security_timeout_us,
        .address=board_radio_stage_addresses(stage),
        .address_timeout_us=(uint64_t)f->client_timeout_ticks*(1000000u/configTICK_RATE_HZ)+ADDRESS_FENCE_BOUND_US,
        .resolve_name=address_name,.resolve_bytes=sizeof(address_name)-1u,
        .data=stage==BOARD_RADIO_STAGE_DATA,
        .data_request=data_request,.data_request_bytes=sizeof(data_request)-1u,.data_body_bytes=DATA_BODY_BYTES,
        .lan=stage==BOARD_RADIO_STAGE_DATA,
        .serve=stage==BOARD_RADIO_STAGE_SERVE,
        .resolve_timeout=(TickType_t)f->client_timeout_ticks,
        .enumeration_only=stage!=BOARD_RADIO_STAGE_SCAN&&
            !board_radio_stage_associates(stage),
        .security={.entropy=os_ce_entropy_bytes,.entropy_record=f->platform_authority,.beacon_record=f->platform_authority,
            .ticks_per_second=1000000,.command_timeout=f->command_timeout_us,.key_mgmt=AIC8800_SUPPLICANT_PSK},
        .four_bit=stage==BOARD_RADIO_STAGE_FIRMWARE, /* the firmware upload needs 4 bits at 25 MHz */
        .report_memory={report_allocate,
            report_release,NULL}};
    sc.station=(struct a733_radio_config){.owner_task=owner,.owner=f->station_owner,
        .bootstrap_deadline=f->bootstrap_deadline_us,.transport=f->transport,.bootstrap=f->bootstrap,
        .firmware={.identity=f->radio_identity,.profile=1,.table_bursts=1,
            .bluetooth_baud=bluetooth_boot_baud()},
        .runtime={.binding_timeout=f->binding_timeout_us},.wifi=wifi_config(f),
        .enumeration_only=sc.enumeration_only,
        .identity_only=stage>=BOARD_RADIO_STAGE_IDENTITY&&
            !board_radio_stage_associates(stage),
        .firmware_only=stage==BOARD_RADIO_STAGE_FIRMWARE};
#ifdef SUNSTONE_RADIO_TEST_TABLE_BURSTS
    sc.station.firmware.table_verify=1;
#endif
    if(sc.data){sc.resolve_name=data_name;sc.resolve_bytes=sizeof(data_name)-1u;}
    for(unsigned i=0;i<4;++i)sc.station.firmware.blobs[i]=(struct aic8800_firmware_blob){
        (const uint8_t *)(uintptr_t)f->firmware_address[i],(size_t)f->firmware_bytes[i]};
    if(sc.address){
        sc.network.network=(struct aic8800_network_config){.entropy_record=f->platform_authority,
            .tx_timeout=f->tx_timeout_us,.dhcp=f->network_dhcp,.address_timeout=(TickType_t)f->address_timeout_ticks};
        if(os_time_server&&!os_time_server(sc.network.network.time_server,&sc.network.network.time_port))
            sc.network.network.time_port=0;
    }
    if(!board_radio_init(r,&sc))return 0;
    r->startup_profile=f;return 1;
}
int board_radio_client_result(const struct board_radio *r,unsigned *verified)
{
    if(!r||r->self!=r||!r->constructed||!verified||!a733_ranges_disjoint(r,sizeof(*r),verified,sizeof(*verified)))return -1;
    unsigned status=atomic_load_explicit(&r->client_status,memory_order_acquire);
    *verified=atomic_load_explicit(&r->verified_received,memory_order_acquire);
    if(status==2||atomic_load_explicit(&r->failed,memory_order_acquire)||
        (atomic_load_explicit(r->config.recovery_state,memory_order_acquire)&4))return -1;
    return status==1?1:0;
}
/* The address stage's client: one RESOLVE, submitted when the network starts; it waits in the network service for the
 * lease, then for the DNS answer. The outcome goes to the owner, which ends the stage; the client never reports a
 * failure itself, so a missed lease or lookup still ends with the record. The answer's address is kept only for the data
 * stage's exchange, which follows a resolved address there and is erased when it ends. */
static int address_client(struct board_radio *r)
{
    if(xTaskGetCurrentTaskHandle()!=r->config.network.clients[0])return -1;
    if(atomic_load_explicit(&r->failed,memory_order_acquire)||
       !atomic_load_explicit(&r->network_started,memory_order_acquire))return 0;
    if(r->client_pending){
        struct sunstone_net_reply reply;
        if(!task_receive(r,&reply))return 0;
        r->client_pending=0;
        if(radio_bench_exchanging(r)){
            uint64_t now;if(!a733_counter_clock_now(&r->config.shared->counter,&now))now=0;
            radio_bench_reply(r,&reply,now);
        }else{
            unsigned resolved=reply.ticket==r->client_ticket&&reply.result==SUNSTONE_NET_OK&&
                (reply.address[0]|reply.address[1]|reply.address[2]|reply.address[3]);
            if(resolved&&r->config.data)radio_bench_start(r,reply.address);
            atomic_store_explicit(&r->address_resolved,resolved,memory_order_release);
            atomic_store_explicit(&r->address_result,reply.ticket==r->client_ticket?(unsigned)reply.result+1u:0xffu,
                memory_order_release);
            xTaskNotifyGive(r->events.owner); /* wakes the owner */
        }
        volatile uint8_t *answer=reply.address;for(unsigned i=0;i<4;++i)answer[i]=0;
    }
    if(r->client_pending)return 0;
    if(!r->client_ticket){
        struct sunstone_net_request request={.operation=SUNSTONE_NET_RESOLVE,.timeout=r->config.resolve_timeout,
            .bytes=(uint16_t)r->config.resolve_bytes};
        memcpy(request.payload,r->config.resolve_name,r->config.resolve_bytes);
        uint64_t ticket;int submitted=task_submit(r,&request,&ticket);
        r->client_retry=!submitted;
        if(submitted){r->client_ticket=ticket;r->client_pending=1;}
    }else if(radio_bench_exchanging(r)&&!atomic_load_explicit(&r->data_done,memory_order_relaxed))
        radio_bench_submit(r);
    return 0;
}
int board_radio_client_poll(struct board_radio *r)
{
    /* A scan-only station has no network and no client exchange: the client task idles, except for the address stage's
     * one resolve. Reporting failure here would revoke the owner's recovery state before its first poll. */
    if(r&&r->self==r&&r->constructed&&r->config.scan_only){
        if(!r->config.address)return 0;
        const int result=address_client(r);
        atomic_store_explicit(&r->trail_client,radio_bench_trail(r),memory_order_relaxed);
        return result;
    }
    /* A full station has no client exchange: its TCP profiles ran on the old network service, which is gone. */
    return -1;
}
