#define SUNSTONE_AIC8800_FAULT_SITE_CAPTURE 1
#include <sunstone_stack_callbacks.h>
#include "radio.h"
#include "a733_ce_native.h"
#include "a733_range.h"
#include "a733_storage_digest.h"
#include "sunstone_wifi_credential.h"
#include "sunstone_wifi.h"
#if defined(SUNSTONE_A733_OS_SD_WRITE) && defined(SUNSTONE_A733_OS_RADIO_SCAN)
#include "../os/wifi-card.h"
#endif
#include "sunstone_net_memory.h"
#include <string.h>
#include "a733_radio_profile.h"
/* Present in the OS image only (apps/os); the association stage fails cleanly without them. */
extern void os_ce_entropy_begin(void) __attribute__((weak));
extern void os_ce_entropy_step(void) __attribute__((weak));
extern int os_ce_entropy_ready(void) __attribute__((weak));
extern int os_ce_entropy_prepare(uint64_t *until) __attribute__((weak));
extern int os_ce_entropy_waiting(void) __attribute__((weak));
extern void os_ce_entropy_note_wake(int deadline_expired) __attribute__((weak));
extern void os_ce_entropy_stats(unsigned *blocks,unsigned *irqs,unsigned *wait_wakes,unsigned *wait_deadline_wakes) __attribute__((weak));
extern int os_ce_entropy_failed(void) __attribute__((weak));
extern int os_ce_entropy_bytes(void *,uint8_t *,size_t) __attribute__((weak));
extern void os_ce_entropy_wipe(void) __attribute__((weak));
extern int os_radio_quiesce_fault(uint32_t,const void *) __attribute__((weak));
extern int ss_wifi_credential(const uint8_t **,size_t *,const uint8_t **,const uint8_t **,size_t *) __attribute__((weak));
/* The session's declared time server (apps/os/session.c), in the OS image only. */
extern int os_time_server(uint8_t address[4],uint16_t *port) __attribute__((weak));
extern uint32_t os_bluetooth_boot_baud(void) __attribute__((weak));
extern uint32_t os_headset_boot_baud(void) __attribute__((weak));
static uint32_t bluetooth_boot_baud(void)
{
    if(os_headset_boot_baud){const uint32_t baud=os_headset_boot_baud();if(baud)return baud;}
    return os_bluetooth_boot_baud?os_bluetooth_boot_baud():0;
}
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
#ifdef SUNSTONE_A733_RADIO_IRQ
/* The network task runs in the owner's event-driven passes and serves the local and HTTP exchanges. Without the
 * radio's interrupt there is no network: a full station refuses its client (board_radio_client_poll). */
static int task_ready(struct board_radio *r);
#ifdef SUNSTONE_A733_RADIO_IRQ
#if defined(SUNSTONE_A733_OS_SD_WRITE) && defined(SUNSTONE_A733_OS_RADIO_SCAN) && defined(SUNSTONE_A733_RADIO_IRQ)
static struct os_wifi_scan *live_survey;
static int wifi_update(struct board_radio *, const struct os_wifi_update *);
#endif
static void owner_calls(struct board_radio *,int);
static struct sunstone_net_call closed_calls;
static struct board_radio *call_radio; /* the one radio whose owner performs the services' calls (owner_calls) */
#endif
#endif
#ifdef SUNSTONE_A733_RADIO_IRQ
#include "sunstone_deadline.h"
#include "core_load.h"
#ifdef SUNSTONE_RADIO_CEILING
#include "aic8800_ceiling.h"
/* The driver-level measurement (aic8800_ceiling.h), which replaces the local exchange's phases in this build. */
static struct aic8800_ceiling ceiling;
static uint32_t ceiling_answers; /* the station statistics answers already kept */
#endif
#ifdef SUNSTONE_RADIO_PROFILE
struct a733_radio_profile a733_radio_profile;
/* The profile of the upload phase, carried in the record's host timeout section in place of a timeout that did not
 * occur: the bytes "SSPROFL1" at offset 40, where the timeout keeps its lease time, and each region as 5 bytes, its
 * ticks divided by 16 in the low 22 bits and its count in the high 18 (both saturating), from offset 0 and then 48. */
static void profile_report(struct a733_radio_report *report)
{
    if(report->has_host_timeout)return;
    uint8_t *b=(uint8_t *)&report->host_timeout;
    _Static_assert(sizeof(report->host_timeout)==80u,"profile layout");
    for(unsigned i=0;i<80u;++i)b[i]=0;
    for(unsigned i=0;i<8u;++i)b[40u+i]=(uint8_t)"SSPROFL1"[i];
    for(unsigned i=0;i<A733_PROFILE_REGIONS&&i<14u;++i){
        const uint64_t ticks=a733_radio_profile.ticks[i]/16u,count=a733_radio_profile.count[i];
        const uint64_t v=(ticks<(1u<<22)?ticks:(1u<<22)-1u)|(count<(1u<<18)?count:(1u<<18)-1u)<<22;
        uint8_t *at=b+(i<8u?i*5u:48u+(i-8u)*5u);
        for(unsigned j=0;j<5u;++j)at[j]=(uint8_t)(v>>(8u*j));
    }
    report->has_host_timeout=1;
}
#endif
static int event_work(void *);
#endif
/* Elapsed time before an owner stops repeating advancing session steps. At
 * 25 MHz four-bit SDIO this covers the largest 4,096-byte receive. */
#define BOARD_RADIO_POLL_BUDGET_US 500u
/* The address stage's fence after the exchange: the network task parks once its last transfer has left
 * (aic8800_netdev_park). */
#define ADDRESS_FENCE_BOUND_US 1000000u
/* The data stage's close: the owner closes the socket in its next pass. The client's exchange ends this bound and the
 * fence's before the startup deadline, so that the owner's fence still runs inside it. */
#define DATA_CLOSE_BOUND_US 1000000u
#define DATA_PORT 80u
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
    if(!r||r->self||!input||xTaskGetSchedulerState()!=taskSCHEDULER_NOT_STARTED||
        !a733_ranges_disjoint(r,sizeof(*r),input,sizeof(*input)))return 0;
    const struct board_radio_config *c=input;
    unsigned staged=c->report_memory.allocate!=NULL;
    if(c->scan_only&&(!staged||!c->scan_timeout_us))return 0;
    if(c->associate&&(!c->scan_only||c->enumeration_only||!c->connect_timeout_us||!c->security_timeout_us||
        !c->security.command_timeout))return 0;
    /* The address stage: DHCP with the network's own bounds, one name to resolve, and a client task. */
    if(c->address&&(!c->associate||!staged||!c->address_timeout_us||!c->network.network.dhcp||
        !c->network.network.entropy_record||!c->network.network.tx_timeout||
        !c->network.network.address_timeout||!c->network.clients[0]||
        c->network.bootstrap!=c->session.owner_task||
        !c->resolve_name||!c->resolve_bytes||c->resolve_bytes>=SUNSTONE_NET_NAME_BYTES||
        !c->resolve_timeout||c->resolve_timeout>portMAX_DELAY/2))return 0;
#ifndef SUNSTONE_A733_RADIO_IRQ
    if(c->address)return 0; /* the network task runs only in the event-driven owner */
#endif
    /* The data stage: an address-stage owner, a request in one network payload, a body to count, and a startup deadline
     * that leaves the close and the fence their bounds. */
    if(c->data&&(!c->address||!c->data_request||!c->data_request_bytes||c->data_request_bytes>SUNSTONE_NET_BYTES||
        !c->data_body_bytes||c->startup_deadline_us<=DATA_CLOSE_BOUND_US+ADDRESS_FENCE_BOUND_US))return 0;
    if(c->lan&&!c->data)return 0;
    /* The serve stage: an address-stage owner whose startup deadline leaves the fence its bound. */
    if(c->serve&&(!c->address||c->data||c->startup_deadline_us<=ADDRESS_FENCE_BOUND_US))return 0;
    if(staged&&(!c->report_memory.release||!c->scan_timeout_us))return 0;
    if(!c->shared||!c->shared->used||!c->admit||!c->chip_id||!c->chip_id->secure_read_record||
        !c->recovery_state||!a733_ranges_disjoint(r,sizeof(*r),c->recovery_state,sizeof(*c->recovery_state))||
        !a733_ranges_disjoint(r,sizeof(*r),c->shared,sizeof(*c->shared))||
        !a733_ranges_disjoint(r,sizeof(*r),c->chip_id,sizeof(*c->chip_id))||
        (!c->scan_only&&(
        c->session.owner_task!=c->entropy.owner||c->network.bootstrap!=c->session.owner_task||
        c->entropy.clock!=&c->shared->counter||!c->entropy.source||!c->entropy.source->engine||
        c->entropy.source->engine->binding.registry!=&c->shared->clocks||
        c->target.security!=AIC8800_WIFI_WPA2_PSK_CCMP||
        !c->target.beacon_evidence||c->target.beacon_evidence!=c->security.beacon_record||
        c->security.entropy_record!=c->entropy.qualification_record||
        c->network.network.entropy_record!=c->entropy.qualification_record||
        !c->association_timeout_us||!c->security_timeout_us))||
        c->startup_deadline_us<c->session.bootstrap_deadline||
        c->startup_deadline_us>c->platform.lifetime_deadline_us)return 0;
    r->self=r;r->config=*c;atomic_init(&r->failed,1);atomic_init(&r->network_started,0);
    atomic_init(&r->completed_transfers,0);
    atomic_init(&r->watchdog_deadline,0);atomic_init(&r->snapshot_busy,0);
    atomic_init(&r->client_status,0);atomic_init(&r->verified_received,0);
    atomic_init(&r->net_random_put,0);atomic_init(&r->net_random_take,0);atomic_init(&r->net_random_short,0);
    atomic_init(&r->address_result,0);atomic_init(&r->address_resolved,0);
    struct board_radio_config *p=&r->config;
    p->session.runtime.read_platform_id=SS_STACK_BIND(aic8800_runtime_config.read_platform_id, platform_id);
    p->session.runtime.context=(void *)p->chip_id;
    /* The association stage brings its own (unqualified) entropy callback in the configuration. */
    if(!p->associate){p->security.entropy=SS_STACK_BIND(aic8800_supplicant_config.entropy, a733_radio_entropy_bytes);p->security.entropy_context=&r->entropy;}
    p->network.network.random32=p->address?SS_STACK_BIND(aic8800_network_config.random32, address_random32):
        SS_STACK_BIND(aic8800_network_config.random32, a733_radio_entropy_random32);
    p->network.network.entropy_context=p->address?(void *)r:(void *)&r->entropy;
    p->network.network.transport=&r->session.transport;
    p->network.network.dispatcher=&r->session.dispatcher;
    if(staged&&!a733_radio_report_init(&r->report,&p->report_memory))return 0;
    /* The buffers of every CMD53: the transport's receive and command buffers and the data path's frame. SDC1 moves
     * them by descriptor DMA, as the board kernel moves all SMHC data. */
    const struct a733_radio_dma_region dma_regions[]={
        {r->session.transport.rx,sizeof(r->session.transport.rx)},{r->session.transport.tx,sizeof(r->session.transport.tx)},
        {r->session.data.request,sizeof(r->session.data.request)}};
    if((!p->scan_only&&!a733_radio_entropy_init(&r->entropy,&p->entropy))||
        !a733_radio_platform_native_init(&r->native,&p->shared->locks,p->session.owner_task,
            p->admit,p->admission_context)||
        !a733_radio_platform_native_dma(&r->native,dma_regions,sizeof(dma_regions)/sizeof(dma_regions[0]))||
        !a733_radio_platform_init(&r->platform,&p->platform,&r->native.operations,&r->native,
            &p->shared->clocks,&p->shared->pins,&p->shared->rails,&p->shared->pmic)||
        ((!p->enumeration_only||p->four_bit)&&!a733_radio_platform_four_bit(&r->platform))||
        (p->first_run_guard&&!a733_radio_platform_first_run_guard(&r->platform))||
        !a733_radio_session_init(&r->session,&r->platform,&p->session))return 0;
#ifdef SUNSTONE_A733_RADIO_IRQ
    if(!a733_radio_events_init(&r->events,&r->platform,p->session.owner_task))return 0;
    atomic_init(&r->call_head,NULL);call_radio=r;
#endif
    r->constructed=1;atomic_store_explicit(&r->failed,0,memory_order_release);return 1;
}
#ifdef SUNSTONE_A733_RADIO_IRQ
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
    uint64_t now=sunstone_deadline_now_us(),until=r->platform.config.lifetime_deadline_us;
    struct a733_radio_platform *p=&r->platform;
    if(now>=until)return -1;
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
    /* The station's end before its network has started (poll_once): the lifetime in a resident session, the stage's end
     * inside the session otherwise. Retries wait inside it. */
    else if(!stopping&&!atomic_load_explicit(&r->network_started,memory_order_relaxed)&&
            r->stage!=ONLINE&&r->stage!=SCANNED&&r->stage!=DOWN)until=event_min(until,r->config.startup_deadline_us);
    /* The address stage's bound wakes the owner itself; no DHCP retransmission has to come first. So does the serve
     * stage's end, which leaves the fence its bound before the startup deadline. */
    if(!stopping&&(r->stage==ONLINE||r->recover)&&r->config.address)
        until=event_min(until,r->operation_deadline);
    if(!stopping&&r->stage==ONLINE&&r->config.serve&&!r->address_offline&&
        atomic_load_explicit(&r->address_result,memory_order_acquire))
        until=event_min(until,r->operation_deadline-ADDRESS_FENCE_BOUND_US);
    /* The data stage's station sample (station_poll) and link-loss recovery bounds. */
    if(!stopping&&r->sample_due){if(r->sample_due<=now){r->wake_cause=3;return 1;}until=event_min(until,r->sample_due);}
    if(!stopping&&r->recover_backoff_until){if(r->recover_backoff_until<=now){r->wake_cause=6;return 1;}until=event_min(until,r->recover_backoff_until);}
    if(!stopping&&r->recover&&r->recover_step_deadline){if(r->recover_step_deadline<=now){r->wake_cause=6;return 1;}until=event_min(until,r->recover_step_deadline);}
    /* An in-flight CE TRNG task is driven by its completion interrupt (INTID 200); prepare returns
     * 1 when software work or a completed block is ready now, 0 with until bounded by the 2 s CE
     * deadline while waiting on hardware, or -1 on a GIC/engine fault. */
    if(!stopping&&r->config.associate&&r->stage!=SHUTTING_DOWN&&r->stage!=DOWN&&
       os_ce_entropy_prepare){
        const int ce_ready=os_ce_entropy_prepare(&until);
        if(ce_ready){r->wake_cause=12;return ce_ready;}
    }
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
        until=event_min(until,r->session.deadline);
        if(r->session.deadline>r->session.config.renew_margin_us&&
           r->session.deadline-r->session.config.renew_margin_us>now)
            until=event_min(until,r->session.deadline-r->session.config.renew_margin_us);
        if(r->session.transport.initialized){
            if(aic8800_transport_event_work(&r->session.transport,now)){r->wake_cause=5;return 1;}
            until=event_min(until,aic8800_transport_event_deadline(&r->session.transport,now));
        }
        if(aic8800_netdev_work(&r->session.netdev,now)){r->wake_cause=11;return 1;}
        until=event_min(until,aic8800_netdev_deadline(&r->session.netdev));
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
#endif
#ifdef SUNSTONE_A733_RADIO_IRQ
/* The local exchange's phases (struct a733_radio_phases), timed by the owner from the client's lan_phase. */
static void phase_counts(const struct board_radio *r,uint64_t c[12])
{
    const struct aic8800_sdio_transport *t=&r->session.transport;
    const struct aic8800_netdev *n=&r->session.netdev;
    c[0]=aic8800_netdev_sent(n);c[1]=n->rx_frames;c[2]=n->tx_refused;
    c[3]=t->flow.holds_reserve;c[4]=t->flow.holds_cap;
    for(unsigned i=0;i<4u;++i)c[5+i]=r->profile[i];
    c[9]=r->session.live_us;c[10]=r->session.net_us;c[11]=r->session.data.transfers;
}
/* Writes the phase being timed as it stands at now. */
static void phase_close(struct board_radio *r,uint64_t now)
{
    if(r->phase_seen-1u>=4u)return;
#define u32(v) ((v)>UINT32_MAX?UINT32_MAX:(uint32_t)(v))
    uint64_t c[12];phase_counts(r,c);
    struct a733_radio_phase *p=&r->phases.phase[r->phase_seen-1u];
    p->us_window=u32(now-r->phase_at);
    for(unsigned i=0;i<4u;++i)p->us_wait[i]=u32(r->phase_wait[i]);
    p->sent=u32(c[0]-r->phase_base[0]);p->received=u32(c[1]-r->phase_base[1]);p->refused=u32(c[2]-r->phase_base[2]);
    p->holds_reserve=u32(c[3]-r->phase_base[3]);p->holds_cap=u32(c[4]-r->phase_base[4]);
    p->passes=u32(c[5]-r->phase_base[5]);p->session_polls=u32(c[6]-r->phase_base[6]);
    p->us_poll=u32(c[7]-r->phase_base[7]);p->us_session=u32(c[8]-r->phase_base[8]);
    p->us_live=u32(c[9]-r->phase_base[9]);p->us_net=u32(c[10]-r->phase_base[10]);
    p->transfers=u32(c[11]-r->phase_base[11]);
#undef u32
}
/* Core 0's load over the phase that ends, into the timeline's list (include/core_load.h), when the image keeps it: the
 * weak references are null in an image without apps/os/core_load.c. */
extern void core_load_take(struct core_load_cursor *, struct core_load_report *) __attribute__((weak));
/* The timeline's storage, null in an image without apps/os/radio_scan.c, which alone publishes the record. */
extern struct radio_timeline *board_radio_timeline(void) __attribute__((weak));
static void load_follow(struct board_radio *r,unsigned ended)
{
    if(!core_load_take||!r->timeline||!r->timeline->started)return;
    static struct core_load_report load;
    static struct core_load_cursor cursor;
    core_load_take(&cursor,&load);
    struct radio_timeline *t=r->timeline;
    radio_timeline_list(t,RADIO_TL_LOAD_SPAN,ended,0,load.span_us);
    for(unsigned i=0;i<load.tasks;++i){
        const unsigned index=load.task[i].index;
        if(load.task[i].first)for(unsigned h=0;h<2u;++h){
            const char *n=load.task[i].name+6u*h;uint32_t word;memcpy(&word,n,4);
            radio_timeline_list(t,RADIO_TL_LOAD_NAME,index|h<<7,(unsigned)(uint8_t)n[4]|(unsigned)(uint8_t)n[5]<<8,word);
        }
        radio_timeline_list(t,RADIO_TL_LOAD_TASK,index,ended,load.task[i].us);
    }
    for(unsigned i=0;i<load.irqs;++i){
        const unsigned id=load.irq[i].id<65535u?load.irq[i].id:65535u;
        radio_timeline_list(t,RADIO_TL_LOAD_IRQ,ended,id,load.irq[i].us);
        radio_timeline_list(t,RADIO_TL_LOAD_IRQS,ended,id,load.irq[i].count);
    }
    const struct aic8800_netdev *d=&r->session.netdev;const struct reorder *o=&d->reorder;
    const struct aic8800_tcp_trace *tcp=&d->tcp;
    /* The exchange connection's pacing waits since it opened (struct stcp_info), 0 with no connection. */
    uint64_t pacing_waits=0;
    {struct stcp_conn *c=r->net_socket?net_sock_tcp(r->net_socket):NULL;if(c){struct stcp_info i;stcp_info(c,&i);pacing_waits=i.pacing_waits;}}
    /* The reordering counts, in this order (tools/radio_result.py reads them by index). */
    const uint64_t reorder_counts[]={o->held_frames,o->late_frames,o->duplicates,o->delivered_duplicates,o->skipped_gaps,
        o->expired_holds,o->flushes,o->filled_gaps,o->fill_wait_us,o->fill_wait_max_us,o->dropped_no_memory,d->rx_frames,
        d->rx_subframes,o->overflows};
    for(unsigned k=0;k<sizeof(reorder_counts)/sizeof(reorder_counts[0]);++k)
        radio_timeline_list(t,RADIO_TL_REORDER_COUNT,k,ended,reorder_counts[k]>UINT32_MAX?UINT32_MAX:(uint32_t)reorder_counts[k]);
    for(unsigned k=0;k<AIC8800_TCP_COUNTS;++k)radio_timeline_list(t,RADIO_TL_TCP_COUNT,k,ended,tcp->count[k]);
#ifdef SUNSTONE_RADIO_PROFILE
    /* The profile so far, each region's microseconds (a its index) and count (a its index plus 128). */
    for(unsigned k=0;k<A733_PROFILE_REGIONS;++k){
        const uint64_t us=a733_radio_profile.ticks[k]/24u;
        radio_timeline_list(t,RADIO_TL_PROFILE,k,ended,us>UINT32_MAX?UINT32_MAX:(uint32_t)us);
        radio_timeline_list(t,RADIO_TL_PROFILE,k|128u,ended,a733_radio_profile.count[k]);
    }
    /* Firmware advances on the session's microsecond clock. */
    const struct aic8800_firmware *f=&r->session.firmware;
    const uint64_t write_us=f->table_elapsed-f->verify_elapsed;
    radio_timeline_list(t,RADIO_TL_PROFILE,A733_PROFILE_TABLE_WRITE_US,ended,
        write_us>UINT32_MAX?UINT32_MAX:(uint32_t)write_us);
    radio_timeline_list(t,RADIO_TL_PROFILE,A733_PROFILE_TABLE_READBACK_US,ended,
        f->verify_elapsed>UINT32_MAX?UINT32_MAX:(uint32_t)f->verify_elapsed);
    radio_timeline_list(t,RADIO_TL_PROFILE,A733_PROFILE_TABLE_VERIFIED_WORDS,ended,f->table_verified);
#endif
    radio_timeline_list(t,RADIO_TL_TCP_COUNT,AIC8800_TCP_COUNTS,ended,pacing_waits>UINT32_MAX?UINT32_MAX:(uint32_t)pacing_waits);
    struct radio_timeline_passes *p=&t->passes[ended<5u?ended:0u];
    for(unsigned k=0;k<RADIO_PASS_KINDS;++k){
        radio_timeline_list(t,RADIO_TL_LOAD_PASS,ended,k,(uint32_t)p->us[k]);
        radio_timeline_list(t,RADIO_TL_LOAD_PASSES,ended,k,p->n[k]);
    }
    *p=(struct radio_timeline_passes){0};
}
#if defined(SUNSTONE_A733_RADIO_IRQ)&&defined(SUNSTONE_NET_TCP_TRACE)
/* A diagnostic build's record of the exchange connection's TCP at the end of each of the four phases, in the host
 * timeout section in place of a timeout that did not occur: the bytes "SSTCPTR1" at offset 40, and for the two upload
 * phases 16 bytes at offset 0 and 16, little-endian and saturating: cwnd and ssthresh in segments, smoothed and minimum round
 * trip in units of 100 us, retransmitted segments (16 bits), timeouts and loss probes (8 bits each), fast recoveries
 * and recoveries undone (16 bits), all counted since the connection opened. */
static void tcp_trace(struct board_radio *r,unsigned phase)
{
    struct stcp_conn *c=r->net_socket?net_sock_tcp(r->net_socket):NULL;
    if(!c||phase-1u>=4u)return;
    struct stcp_info i;stcp_info(c,&i);
    uint8_t *b=(uint8_t *)&r->report.host_timeout;
    if(!r->report.has_host_timeout){for(unsigned k=0;k<80u;++k)b[k]=0;for(unsigned k=0;k<8u;++k)b[40u+k]=(uint8_t)"SSTCPTR1"[k];}
    r->report.has_host_timeout=1;
    /* Receive reordering at the phase's end: gaps given up after the hold, since the connection opened, and the
     * longest a filled gap waited in the phase, in 100 us, as 16-bit values at offset 32, 36, 58 or 74; at 62, the
     * agreements ended by an unmarked frame. */
    struct reorder *ro=&r->session.netdev.reorder;
    static const uint8_t reorder_at[4]={32,36,58,74};
    const uint64_t ro_v[3]={ro->expired_holds,ro->fill_wait_max_us/100u,ro->flushes};
    for(unsigned k=0;k<3u;++k){
        uint8_t *o=k<2u?b+reorder_at[phase-1u]+2u*k:b+62u;const uint64_t x=ro_v[k]<0xffffu?ro_v[k]:0xffffu;
        o[0]=(uint8_t)x;o[1]=(uint8_t)(x>>8);
    }
    ro->fill_wait_max_us=0;
    if(phase>2u)return;
    uint8_t *at=b+(phase-1u)*16u;
    const uint64_t mss=i.mss?i.mss:1448u;
    const uint64_t v[9]={i.cwnd/mss,i.ssthresh/mss,i.srtt_us/100u,i.min_rtt_us/100u,i.retransmits,i.rto_events,
        i.tlp_probes,i.fast_recoveries,i.undone};
    static const uint8_t width[9]={2,2,2,2,2,1,1,2,2};
    for(unsigned k=0;k<9u;++k){
        const uint64_t top=width[k]==2u?0xffffu:0xffu,x=v[k]<top?v[k]:top;
        *at++=(uint8_t)x;if(width[k]==2u)*at++=(uint8_t)(x>>8);
    }
    /* The samples of the phase (tcp_sample): their count, and the mean and largest bytes in flight and bytes written by
     * the client but not yet sent, in KiB, as 16-bit values at offset 48 + 16 (phase - 1). */
    struct tcp_samples *m=&r->tcp_samples[phase-1u];
    const uint64_t w[5]={m->n,m->n?m->flight/m->n/1024u:0u,m->flight_max/1024u,m->n?m->unsent/m->n/1024u:0u,
        m->unsent_max/1024u};
    at=b+48u+(phase-1u)*16u;
    for(unsigned k=0;k<5u;++k){const uint64_t x=w[k]<0xffffu?w[k]:0xffffu;*at++=(uint8_t)x;*at++=(uint8_t)(x>>8);}
}
/* Each owner wait in an upload phase samples the exchange connection: bytes in flight, and bytes in the TX ring not yet
 * sent. */
static void tcp_sample(struct board_radio *r)
{
    const unsigned phase=r->phase_seen;
    struct stcp_conn *c=r->net_socket?net_sock_tcp(r->net_socket):NULL;
    if(!c||phase-1u>=2u)return;
    struct stcp_info i;stcp_info(c,&i);
    const uint64_t used=stcp_tx_used(c),unsent=used>i.in_flight?used-i.in_flight:0u;
    struct tcp_samples *m=&r->tcp_samples[phase-1u];
    ++m->n;m->flight+=i.in_flight;m->unsent+=unsent;
    if(i.in_flight>m->flight_max)m->flight_max=i.in_flight;
    if(unsent>m->unsent_max)m->unsent_max=unsent;
}
#endif
#if defined(SUNSTONE_A733_RADIO_IRQ)&&!defined(SUNSTONE_RADIO_CEILING)
/* The download phase every 100 ms, into the timeline's list (RADIO_TL_SAMPLE), so a change in the rate can be set
 * beside the air, the acknowledgements and the round trip. Measures 0 to 15 are the TCP tracker's interval
 * (aic8800_tcp_trace.h enum aic8800_tcp_sample), then over the interval: 16 unicast data MPDUs, 17 their A-MPDUs,
 * 18 those resent (Retry bit), 19 the sum of their PHY rates in Mbit/s, 20 the sum of their RSSI in dBm (as int32),
 * 21 frames delivered to the stack, 22 MPDUs reordering held, 23 frames on the bus, 24 transfer confirmations,
 * 29 flow-control readings that held a frame at the frame cap, 30 at the reserve, 31 CMD53 reads, 32 their blocks,
 * 33 the owner's wait from the radio's interrupt to running (us), 34 the owner's wakes by the interrupt, 35 its waits
 * on the card (us), 36 its waits with nothing queued (us); from the transport's interval (aic8800_sdio_transport.h
 * sample): 37 flow-control readings, 38 their minimum, 39 their median, 40 their sum, 41 receive status reads,
 * 42 those that found records, 43 the blocks found, 44 the most found at once; 45 the most host frames in the chip
 * (on the bus, not confirmed) and 46 at the sample; 47 transfers written; transfer confirmations by status
 * (aic8800_data.h): 48 acknowledged, 49 not acknowledged after the chip's retries, 50 not sent, 51 sent as a singleton,
 * 52 their A-MPDU sizes summed; the firmware's statistics for the access point's station, asked every 100 ms
 * (station_poll): 53 the answers so far, and the last one's 54 transmit rate (hal_desc.h union rwnx_rate_ctrl_info)
 * and 55 failed transmissions; at the first sample (ms 0), the channel-access words by hardware queue (aic8800_wifi.h):
 * 56 to 59 as the access point advertised them (60 1 if it did) and 61 to 64 as the firmware reported them, and 65
 * the firmware's feature bits (MM_VERSION_CFM features, lmac_msg.h enum mm_features); and at
 * the sample: 25 the last MPDU's format and bandwidth byte,
 * 26 its MCS byte, 27 the body bytes received, 28 the interval in microseconds. */
static void sample_follow(struct board_radio *r,uint64_t now)
{
    if(!r->timeline||r->phase_seen!=3u){r->sample_at=0;return;}
    struct aic8800_netdev *n=&r->session.netdev;const struct aic8800_data *d=r->session.transport.data;
    if(!n->initialized||!d)return;
    struct aic8800_sdio_transport *tr=&r->session.transport;
    const uint64_t v[23]={d->rx_mpdus,d->rx_ampdus,d->rx_retries,d->rx_rate_sum,(uint64_t)d->rx_rssi_sum,n->rx_frames,
        n->reorder.held_frames,aic8800_netdev_sent(n),d->confirmations,tr->flow.holds_cap,tr->flow.holds_reserve,
        r->platform.host.counts.reads,r->platform.host.counts.read_blocks,r->waits.sched,r->waits.irq_wakes,
        r->waits.card,r->waits.idle,d->transfers,d->confirm_acked,d->confirm_unacked,d->confirm_unsent,
        d->confirm_singles,d->confirm_ampdu_sum};
    if(!r->sample_at||now-r->sample_at>=100000u){
        if(r->sample_at){
            struct radio_timeline *t=r->timeline;const unsigned ms=(unsigned)((now-r->sample_origin)/1000u);
            for(unsigned k=0;k<AIC8800_TCPS_COUNT;++k)radio_timeline_list(t,RADIO_TL_SAMPLE,k,ms,n->tcp.sample[k]);
            for(unsigned k=0;k<9u;++k)radio_timeline_list(t,RADIO_TL_SAMPLE,16u+k,ms,(uint32_t)(v[k]-r->sample_last[k]));
            for(unsigned k=9;k<17u;++k)radio_timeline_list(t,RADIO_TL_SAMPLE,20u+k,ms,(uint32_t)(v[k]-r->sample_last[k]));
            for(unsigned k=17;k<23u;++k)radio_timeline_list(t,RADIO_TL_SAMPLE,30u+k,ms,(uint32_t)(v[k]-r->sample_last[k]));
            const struct aic8800_wifi *w=&r->session.wifi;
            radio_timeline_list(t,RADIO_TL_SAMPLE,53,ms,w->answers);
            if(w->answers){const unsigned at=(w->answers-1u)%AIC8800_WIFI_ANSWERS;
                radio_timeline_list(t,RADIO_TL_SAMPLE,54,ms,w->answer[at].rate);
                radio_timeline_list(t,RADIO_TL_SAMPLE,55,ms,w->answer[at].failed);}
            const struct aic8800_transport_sample *c=&tr->sample;
            unsigned median=0;
            for(uint32_t seen=0;median<128u;++median)if((seen+=c->credit_hist[median])*2u>c->credit_reads)break;
            const uint32_t transport[8]={c->credit_reads,c->credit_min,median,c->credit_sum,c->status_reads,c->status_found,
                c->status_blocks,c->status_blocks_max};
            for(unsigned k=0;k<8u;++k)radio_timeline_list(t,RADIO_TL_SAMPLE,37u+k,ms,transport[k]);
            const struct aic8800_data *dd=d;
            radio_timeline_list(t,RADIO_TL_SAMPLE,45,ms,n->in_chip_max);
            radio_timeline_list(t,RADIO_TL_SAMPLE,46,ms,(uint32_t)(dd->frames_sent-n->sent_base+dd->frames_expired-
                n->expired_base-n->confirmed_frames));
            radio_timeline_list(t,RADIO_TL_SAMPLE,25,ms,d->rx_vector);
            radio_timeline_list(t,RADIO_TL_SAMPLE,26,ms,d->rx_mcs);
            radio_timeline_list(t,RADIO_TL_SAMPLE,27,ms,(uint32_t)r->data.body_bytes);
            radio_timeline_list(t,RADIO_TL_SAMPLE,28,ms,(uint32_t)(now-r->sample_at));
        }else{
            r->sample_origin=now;const struct aic8800_wifi *w=&r->session.wifi;
            for(unsigned k=0;k<4u;++k){radio_timeline_list(r->timeline,RADIO_TL_SAMPLE,56u+k,0,w->ap_edca[k]);
                radio_timeline_list(r->timeline,RADIO_TL_SAMPLE,61u+k,0,w->reported_edca[k]);}
            radio_timeline_list(r->timeline,RADIO_TL_SAMPLE,60,0,w->ap_edca_found);
            radio_timeline_list(r->timeline,RADIO_TL_SAMPLE,65,0,w->version[5]);
        }
        r->sample_at=now;
        for(unsigned k=0;k<23u;++k)r->sample_last[k]=v[k];
        for(unsigned k=0;k<AIC8800_TCPS_COUNT;++k)n->tcp.sample[k]=0;
        memset(&tr->sample,0,sizeof(tr->sample));n->in_chip_max=0;
    }
}
#endif
#ifdef SUNSTONE_RADIO_CEILING
/* The driver-level measurement's receive phase every 100 ms, into the timeline's list (RADIO_TL_SAMPLE), with the
 * download's measure numbers where they mean the same: over the interval, 16 unicast data MPDUs, 17 their A-MPDUs,
 * 18 those resent (Retry bit), 20 the sum of their RSSI in dBm (as int32), 31 CMD53 reads and 32 their blocks, 66 the
 * peer's datagrams counted (aic8800_ceiling.h head.rx), 67 frames the board put on the bus; at the sample, 25 the last
 * MPDU's format and bandwidth byte, 26 its MCS byte and 28 the interval in microseconds. */
static void ceiling_sample(struct board_radio *r,uint64_t now)
{
    const struct aic8800_data *d=r->session.transport.data;
    if(!r->timeline||!d||atomic_load_explicit(&ceiling.mode,memory_order_acquire)!=CEILING_RX){r->sample_at=0;return;}
    const uint64_t v[10]={d->rx_mpdus,d->rx_ampdus,d->rx_retries,(uint64_t)d->rx_rssi_sum,r->platform.host.counts.reads,
        r->platform.host.counts.read_blocks,ceiling.head.rx,d->frames_sent,d->confirmations,d->confirm_acked};
    static const uint8_t measure[10]={16,17,18,20,31,32,66,67,24,48};
    if(r->sample_at&&now-r->sample_at<100000u)return;
    if(r->sample_at){
        const unsigned ms=(unsigned)((now-r->sample_origin)/1000u);
        for(unsigned k=0;k<10u;++k)radio_timeline_list(r->timeline,RADIO_TL_SAMPLE,measure[k],ms,(uint32_t)(v[k]-r->sample_last[k]));
        radio_timeline_list(r->timeline,RADIO_TL_SAMPLE,25,ms,d->rx_vector);
        radio_timeline_list(r->timeline,RADIO_TL_SAMPLE,26,ms,d->rx_mcs);
        radio_timeline_list(r->timeline,RADIO_TL_SAMPLE,28,ms,(uint32_t)(now-r->sample_at));
    }else r->sample_origin=now;
    r->sample_at=now;
    for(unsigned k=0;k<10u;++k)r->sample_last[k]=v[k];
}
#endif
static void phase_follow(struct board_radio *r,uint64_t now)
{
    const unsigned phase=atomic_load_explicit(&r->lan_phase,memory_order_acquire);
    if(phase==r->phase_seen)return;
    load_follow(r,r->phase_seen-1u<4u?r->phase_seen:0u);
    radio_timeline_log(r->timeline,RADIO_TL_PHASE,phase,0);
    phase_close(r,now);
#if defined(SUNSTONE_A733_RADIO_IRQ)&&defined(SUNSTONE_NET_TCP_TRACE)
    tcp_trace(r,r->phase_seen); /* the phase that ends */
#endif
    r->phase_seen=phase;
#ifdef SUNSTONE_RADIO_PROFILE
    a733_radio_profile.on=phase==2u||phase==3u; /* an upload or the download */
#endif
    if(phase-1u>=4u)return;
    r->has_phases=1;r->phase_at=now;phase_counts(r,r->phase_base);
    for(unsigned i=0;i<4u;++i)r->phase_wait[i]=0;
}
#endif
int board_radio_owner_wait(struct board_radio *r,uint64_t caller_limit)
{
#ifdef SUNSTONE_A733_RADIO_IRQ
    if(!r||!r->constructed)return -1;
    r->event_caller_limit=caller_limit;
#if defined(SUNSTONE_A733_RADIO_IRQ)&&defined(SUNSTONE_NET_TCP_TRACE)
    tcp_sample(r);
#endif
#define NETWORK_LIVE (r->session.netdev.initialized&&!r->session.netdev.parked)
#define NETWORK_DEPTH aic8800_netdev_tx_depth(&r->session.netdev)
    if(r->stage==ONLINE&&!atomic_load_explicit(&r->failed,memory_order_acquire)&&!r->platform.aborting&&
       NETWORK_LIVE&&!r->platform.stop_requested){
        /* The wait is split at the radio's first interrupt, if it came while the owner was blocked: before it the
         * owner waited on the card (a request in flight) or on the chip (none); after it, on being scheduled. */
        const enum sunxi_sdio_state state=r->platform.host.state;
        const int request=state==SUNXI_SDIO_QUEUED||state==SUNXI_SDIO_ACTIVE;
        atomic_store_explicit(&r->events.irq_us,0,memory_order_relaxed);
        /* What the wait holds: 0 nothing queued, 1 a data frame held for buffers, 2 an SD request, 3 a frame queued. */
        const struct aic8800_sdio_transport *t=&r->session.transport;
        const unsigned reason=request?2u:t->data&&t->data->state==AIC8800_DATA_REQUEST&&t->credit_until>t->card->host->last_now?1u:
            NETWORK_DEPTH?3u:0u;
        const uint64_t blocked=sunstone_deadline_now_us();
        if(!r->timeline&&board_radio_timeline&&(r->timeline=board_radio_timeline())){
            radio_timeline_start(r->timeline,SS_STACK_BIND(radio_timeline.now_us, sunstone_deadline_now_us));
            load_follow(r,0); /* the load from here is the first phase's */
            r->session.transport.timeline=r->timeline;
        }
#ifdef SUNSTONE_RADIO_CEILING
        if(!r->session.netdev.ceiling){
            r->session.netdev.ceiling=&ceiling;
            if(r->session.transport.data)r->session.transport.data->ceiling=&ceiling;
        }
#endif
        phase_follow(r,blocked);
#if defined(SUNSTONE_A733_RADIO_IRQ)&&!defined(SUNSTONE_RADIO_CEILING)
        sample_follow(r,blocked);
#endif
#ifdef SUNSTONE_RADIO_CEILING
        ceiling_sample(r,blocked);
#endif
        radio_timeline_log(r->timeline,RADIO_TL_SLEEP,reason,NETWORK_DEPTH);
        /* As the service's wait (sunstone_net.c worker_wait) without its request queue: the client's requests arrive
         * as task notifications, which end the wait as the radio's interrupt does. */
        A733_PROFILE_BEGIN(prepared);
        const int work=event_work(r);
        A733_PROFILE_END(A733_PROFILE_EVENT_WORK,prepared);
        const int ce_wait=!work&&os_ce_entropy_waiting&&os_ce_entropy_waiting();
        const int wait_result=work?SUNSTONE_DEADLINE_NOTIFIED:sunstone_deadline_wait_until(r->event_until);
        if(ce_wait&&wait_result!=SUNSTONE_DEADLINE_ERROR&&os_ce_entropy_note_wake)
            os_ce_entropy_note_wake(wait_result==SUNSTONE_DEADLINE_EXPIRED);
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
            if(!request)aic8800_transport_card_interrupt(&r->session.transport);
            *(request?&r->waits.card:&r->waits.idle)+=irq-blocked;r->waits.sched+=running-irq;++r->waits.irq_wakes;
        }else{r->waits.other+=running-blocked;++r->waits.other_wakes;}
        return woke?1:-1;
    }
    int work=event_work(r);
    if(work)return work;
    const uint64_t blocked=sunstone_deadline_now_us();
    const int ce_wait=os_ce_entropy_waiting&&os_ce_entropy_waiting();
    int result=sunstone_deadline_wait_until(r->event_until);
    if(result==SUNSTONE_DEADLINE_ERROR)return -1;
    if(ce_wait&&os_ce_entropy_note_wake)os_ce_entropy_note_wake(result==SUNSTONE_DEADLINE_EXPIRED);
    const uint64_t running=sunstone_deadline_now_us(),irq=atomic_exchange_explicit(&r->events.irq_us,0,memory_order_relaxed);
    if(irq&&irq>=blocked&&irq<=running&&!r->platform.stop_requested&&!r->platform.aborting&&
       r->session.transport.initialized&&!r->session.transport.pending)
        aic8800_transport_card_interrupt(&r->session.transport);
    ++r->events.wakes;if(result==SUNSTONE_DEADLINE_EXPIRED)++r->events.deadline_wakes;
    return 1;
#else
    (void)r;(void)caller_limit;return 0;
#endif
}
int board_radio_client_wait(struct board_radio *r)
{
#ifdef SUNSTONE_A733_RADIO_IRQ
    if(!r||!r->constructed||xTaskGetCurrentTaskHandle()!=r->config.network.clients[0])return -1;
    if(!r->client_registered){if(!sunstone_deadline_register())return -1;r->client_registered=1;}
    uint64_t until=r->platform.config.lifetime_deadline_us;
    if(r->config.scan_only&&r->config.address&&
       (!atomic_load_explicit(&r->address_result,memory_order_acquire)||
        ((r->lan_step||r->data_step)&&!atomic_load_explicit(&r->data_done,memory_order_acquire)))&&
       !atomic_load_explicit(&r->failed,memory_order_acquire)&&atomic_load_explicit(&r->network_started,memory_order_acquire)){
        /* A reply is queued, or the resolve or the data exchange's next request is still to be submitted. */
        if(r->client_pending){if(task_ready(r))return 1;until=event_min(until,r->net_until);}
        if(!r->client_pending&&!r->client_retry&&(!r->client_ticket||r->lan_step||r->data_step)){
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
#else
    (void)r;return 0;
#endif
}
void board_radio_irq(struct board_radio *r)
{
#ifdef SUNSTONE_A733_RADIO_IRQ
    if(r)a733_radio_events_irq(&r->events);
#else
    (void)r;
#endif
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
#ifdef SUNSTONE_A733_RADIO_IRQ
    /* A write completed in the current pass has no wait after it: its counts are zero. */
    masked=r->events.masked;
    if(r->session.transport.trace_tx_at==r->trace_tx_at){
        interrupts=r->events.interrupts-r->trace_interrupts;wakes=r->events.wakes-r->trace_wakes;}
#endif
    uint32_t raw=0,mask=0;unsigned controller=a733_radio_platform_sdio_irq_view(&r->platform,&raw,&mask);
    aic8800_transport_trace_capture(trace,&r->session.transport,
        r->session.dispatcher.initialized?&r->session.dispatcher:0,masked,interrupts,wakes,controller,raw,mask);
}
static void trail_owner(struct board_radio *);
static enum board_radio_result retain(struct board_radio *r)
{
#ifdef SUNSTONE_A733_RADIO_IRQ
    owner_calls(r,-1);
#endif
    uint64_t now=0;
    int have=a733_counter_clock_now(&r->config.shared->counter,&now);
    if(!r->failing){
        /* The failing poll's trail, once: its session result's class (3 for a fault) and what it sent and received. */
        trail_owner(r);
        r->failing=1;r->failing_since=now;
        a733_radio_report_sdio(&r->report,&r->platform.host); /* before the failure shutdown uses the controller */
        /* A failure once the runtime runs names its site, before the failure shutdown changes anything: in management
         * the confirmation the Wi-Fi worker waits for, in the security stage the security worker's. */
        if(r->config.report_memory.allocate&&(r->session.transport.runtime||r->session.transport.security)){
            struct aic8800_fault_site site;struct aic8800_transport_trace trace;
            aic8800_fault_site_capture(&site,&r->session.transport,&r->session.supplicant,(unsigned)(now/1000u)&0xffffu);
            capture_trace(r,&trace);a733_radio_report_fault_site(&r->report,&site,&trace);
        }
    }
    unsigned was_failed=atomic_exchange_explicit(&r->failed,1,memory_order_acq_rel);
#ifdef SUNSTONE_A733_RADIO_IRQ
    if(!was_failed&&r->config.network.clients[0])xTaskNotifyGive(r->config.network.clients[0]);
#else
    (void)was_failed;
#endif
    /* The first retain starts the failure shutdown when the module is powered; a later one never cuts it short. */
    if(!r->wiped)(void)a733_radio_session_retain(&r->session);
    unsigned waiting=r->platform.aborting&&!r->platform.abort_done&&!r->platform.fault&&have&&
        now-r->failing_since<FAILURE_SHUTDOWN_BOUND_US;
    if(waiting){
        (void)a733_radio_platform_poll(&r->platform);
        waiting=r->platform.aborting&&!r->platform.abort_done&&!r->platform.fault;
    }
    /* The board's failure bit waits for the failure shutdown. A failure that left nothing powered (a
     * refusal before any write, or a failure shutdown that finished with every readback matched) leaves it alone, so
     * the session ends normally and the record can be read; a watchdog reset would lose DRAM. */
    if(!waiting&&!a733_radio_platform_clean(&r->platform)&&
       (!os_radio_quiesce_fault||!os_radio_quiesce_fault(r->platform.fail_line<<16|(r->platform.fail_stage&0xffffu),
           __builtin_return_address(0))))atomic_fetch_or_explicit(r->config.recovery_state,4,memory_order_acq_rel);
    if(!r->config.scan_only)(void)a733_radio_entropy_retain(&r->entropy);
    if(waiting)return BOARD_RADIO_PENDING;
    if(r->config.report_memory.allocate){
        a733_radio_report_platform(&r->report,&r->platform);
        a733_radio_report_firmware_progress(&r->report,&r->session.firmware,r->session.transport.config.ticks_per_ms);
        a733_radio_report_session_failure(&r->report,r->session.fail_line,r->session.fail_stage);
        assoc_update(r);
    }
    /* The failure is final: nothing polls the session again, so every credential-derived byte leaves RAM now, at EL1. */
    wipe_secrets(r);
    return BOARD_RADIO_RETAINED;
}
static uint64_t bounded_deadline(struct board_radio *r,uint64_t now,uint64_t duration)
{
    uint64_t end=r->session.deadline;
    if(end>r->config.startup_deadline_us)end=r->config.startup_deadline_us;
    if(end<=now)return now; /* the caller's step is refused; the stage's own bound ends it */
    return duration<end-now?now+duration:end;
}
enum board_radio_result board_radio_external_failure(struct board_radio *r)
{
    if(!r||r->self!=r||!r->constructed||
        xTaskGetCurrentTaskHandle()!=r->config.session.owner_task)return BOARD_RADIO_INVALID;
#ifdef SUNSTONE_A733_RADIO_IRQ
    if(!a733_radio_events_begin(&r->events))return retain(r);
#endif
    return retain(r);
}
/* One owner pass for the flow section: its frames sent and received, and the longest stall (frames queued, none put on
 * the bus) and receive gap. */
static void flow_pass(struct board_radio *r)
{
#ifdef SUNSTONE_A733_RADIO_IRQ
    if(!r->session.netdev.initialized)return;
    const struct aic8800_netdev *n=&r->session.netdev;struct board_radio_flow *f=&r->flow;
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
        f->stall_max=now-f->last_tx_us;f->stall_credit=r->session.transport.credit_read;
        f->stall_reason=r->session.transport.flow.reason;f->stall_depth=(uint8_t)(depth<255u?depth:255u);
    }
    if(rx){if(now-f->last_rx_us>f->rx_gap_max)f->rx_gap_max=now-f->last_rx_us;f->last_rx_us=now;}
#else
    (void)r;
#endif
}
static void trail_owner(struct board_radio *r)
{
    flow_pass(r);
    uint64_t now=0;(void)a733_counter_clock_now(&r->config.shared->counter,&now);
    /* The bound of the stage the owner is in: the address and data stage's own, otherwise the startup's. */
    const uint64_t bound=r->stage==ONLINE&&r->config.address?r->operation_deadline:r->config.startup_deadline_us;
    unsigned depth=0,tx=0,rx=0;
#ifdef SUNSTONE_A733_RADIO_IRQ
    if(r->session.netdev.initialized){
        const struct aic8800_netdev *n=&r->session.netdev;
        depth=aic8800_netdev_tx_depth(n);
        /* Frames the pass put on the bus and received frames it handled (to the network task or dropped). */
        const uint64_t sent=aic8800_netdev_sent(n),received=n->rx_frames+n->rx_dropped;
        tx=sent-r->trail_sent<3u?(unsigned)(sent-r->trail_sent):3u;
        rx=received-r->trail_received<3u?(unsigned)(received-r->trail_received):3u;
        r->trail_sent=sent;r->trail_received=received;
    }
#endif
    const struct aic8800_sdio_transport *t=&r->session.transport;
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
 * runs on the CPU0 supervisor, which restarts the watchdog every 20 ms while the session is live
 * (os_cpu_return_supervise), and reads the owner's counters without writing them. */
#define WATCH_US 250000u
#define STALL_FAIL_MS 1500u
#ifdef SUNSTONE_A733_RADIO_IRQ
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
#endif
void board_radio_watch(struct board_radio *r,uint64_t now)
{
#ifdef SUNSTONE_A733_RADIO_IRQ
    struct board_radio_watch *w=r?&r->watch:NULL;
    if(!w||!r->constructed||w->done||!board_fail_at||!atomic_load_explicit(&r->sampling,memory_order_acquire)||
       atomic_load_explicit(&r->data_done,memory_order_acquire)||atomic_load_explicit(&r->failed,memory_order_acquire))return;
    /* The network task has no buffer pool: its samples carry the sent frames and a free count of 0. */
    const uint64_t sent=__atomic_load_n(&r->session.data.frames_sent,__ATOMIC_RELAXED);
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
#else
    (void)r;(void)now;
#endif
}
uint32_t board_radio_trail(const struct board_radio *r)
{
    if(!r)return 0;
    return atomic_load_explicit(&r->trail_client,memory_order_relaxed)<<23|
        (atomic_load_explicit(&r->trail_owner,memory_order_relaxed)&0x7fffffu);
}
/* Where the owner stands, for the supervisor's record when the radio's service stops reporting (apps/os/services.c,
 * board_resident_stop_fail). Read from core 0 without the owner's cooperation, so a field can be one step stale. Bits:
 * 3:0 the board stage, 9:4 the platform stage, 13:10 the SDIO host state, 16:14 the card state, 17 card network
 * loading, 18 card network loaded, 19 failed, 20 PMIC ready, 21 scan started, 22 recovering, 27:23 the last wake
 * cause, 28 transport initialized, 29 network initialized, 31:30 while recovering the wait's kind (RETRY_LINK 0,
 * RETRY_NETWORK 1, RETRY_CONNECT 2, RETRY_AUTH 3; radio.c retry_wait_us). */
uint32_t board_radio_state(const struct board_radio *r)
{
    if(!r||!r->constructed)return 0;
#define SAT(v,bits) ((uint32_t)((unsigned)(v)<(1u<<(bits))?(unsigned)(v):(1u<<(bits))-1u))
    uint32_t card=0;
#if defined(SUNSTONE_A733_OS_SD_WRITE) && defined(SUNSTONE_A733_OS_RADIO_SCAN)
    card=(os_wifi_card_loading()?1u:0u)|(os_wifi_card_active()?2u:0u);
#endif
    return SAT(r->stage,4)|SAT(r->platform.stage,6)<<4|SAT(r->platform.host.state,4)<<10|SAT(r->platform.card.state,3)<<14|
        card<<17|(atomic_load_explicit(&r->failed,memory_order_relaxed)?1u:0u)<<19|
        (atomic_load_explicit(&r->config.shared->pmic_ready,memory_order_relaxed)?1u:0u)<<20|
        (r->scan_started?1u:0u)<<21|(r->recover?1u:0u)<<22|SAT(r->wake_cause,5)<<23|
        (r->session.transport.initialized?1u:0u)<<28|(r->session.netdev.initialized?1u:0u)<<29|
        (r->recover?(uint32_t)(r->retry_kind&3u)<<30:0u);
#undef SAT
}
static enum board_radio_result publish(struct board_radio *r,enum board_radio_result result)
{
    trail_owner(r);
#ifdef SUNSTONE_A733_RADIO_IRQ
    if(r->stage!=r->event_before_stage)r->event_ready=1;
#endif
    uint64_t watch=r->stage==ONLINE?r->platform.config.lifetime_deadline_us:r->config.startup_deadline_us;
    if(r->stage==ONLINE&&r->startup_profile&&r->startup_profile->client_deadline_us<watch)
        watch=r->startup_profile->client_deadline_us;
    if(r->stage!=STARTING&&r->stage!=ONLINE&&r->operation_deadline<watch)watch=r->operation_deadline;
    if(r->session.deadline<watch)watch=r->session.deadline;
    unsigned unlocked=0;
    if(atomic_compare_exchange_strong_explicit(&r->snapshot_busy,&unlocked,1,memory_order_acquire,memory_order_relaxed)){
        atomic_store_explicit(&r->completed_transfers,r->session.transport.completed_transfers,memory_order_relaxed);
        atomic_store_explicit(&r->watchdog_deadline,watch,memory_order_relaxed);
        atomic_store_explicit(&r->snapshot_busy,0,memory_order_release);
    }
    return result;
}
struct progress {uint64_t host,transport;unsigned platform,session;};
static struct progress progress(const struct board_radio *r)
{return (struct progress){r->platform.host.progress,r->session.transport.progress,r->platform.stage,r->session.stage};}
static int advanced(const struct board_radio *r,const struct progress *before)
{
    struct progress now=progress(r);
    return now.host!=before->host||now.transport!=before->transport||
        now.platform!=before->platform||now.session!=before->session;
}
int board_radio_shutdown(struct board_radio *r,uint64_t deadline)
{
    if(!r||r->self!=r||!r->constructed||r->stage!=SCANNED||xTaskGetCurrentTaskHandle()!=r->config.session.owner_task||
       atomic_load_explicit(&r->failed,memory_order_acquire)||
       (atomic_load_explicit(r->config.recovery_state,memory_order_acquire)&4))return 0;
    const struct aic8800_sdio_transport *t=&r->session.transport;
    /* The transport must be quiet: nothing in flight on the bus and no record unread. */
    if(t->pending||t->rx_paused||t->cursor<t->rx_bytes||r->session.fault||r->platform.host.state!=SUNXI_SDIO_READY)return 0;
    if(!a733_radio_platform_shutdown(&r->platform,&r->session.borrow,deadline))return 0;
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
    if(r->session.wifi.band_5g)a->flags|=128u; /* the firmware's stack-start confirmation offers 5 GHz */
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
    a->link=(uint32_t)r->session.wifi.link;a->status=r->session.wifi.station_event.status;
    a->supplicant=(uint32_t)r->session.supplicant.state;a->rsn=(uint32_t)r->session.supplicant.rsn_state;
    a->eapol_rx=r->session.supplicant.eapol_rx;a->eapol_tx=r->session.supplicant.eapol_tx;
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
/* Every place a credential-derived byte lives, once the module is down or the failure shutdown is done and the session is
 * never polled again: the SSID in the target and in the management layer's request, held records and scan results; the
 * PMK and the PTK/GTK in the supplicant (whose slots are its only heap), the key store and the transport's buffers; the
 * dispatcher's queued events and the owner's copies of them; the entropy reservoir. Kept: what the record and the later
 * failure notes read (the report, the platform, the session's failure site and firmware progress). EL1 only. */
static void wipe_secrets(struct board_radio *r)
{
    if(!r->config.associate||r->wiped)return;
    r->wiped=1;
    wipe_pmk(r);
    wipe_owner_secrets(r);
    struct a733_radio_session *s=&r->session;
    SCRUB(s->transport.tx);SCRUB(s->transport.rx);SCRUB(s->transport.confirmations);
    SCRUB(s->transport.setup_confirmation);SCRUB(s->transport.last_result);
    SCRUB(s->wifi);SCRUB(s->data);SCRUB(s->security);SCRUB(s->supplicant);SCRUB(s->dispatcher);
    SCRUB(r->net_random); /* drawn from the same reservoir as the handshake's nonces */
    if(os_ce_entropy_wipe)os_ce_entropy_wipe();
}
static void wipe_pmk(struct board_radio *r)
{
    volatile uint8_t *a=r->config.security.pmk,*b=r->session.supplicant.config.pmk;
    for(unsigned i=0;i<32;++i){a[i]=0;b[i]=0;}
}
/* A scan result that carries the credential's SSID and an RSN element offering PSK and CCMP. The element is found in the
 * beacon or probe response (information elements from offset 36), copied, and kept for the strongest such result. The
 * result arrives as a dispatcher event, whose metadata keeps no frame pointer: the frame is the event's payload
 * (include/aic8800_dispatch.h). */
static void assoc_candidate(struct board_radio *r,const struct aic8800_dispatch_event *e)
{
    const struct aic8800_wifi_scan_result *sc=&e->metadata.scan;
    if(!sc->has_ssid)return;
    int preference=0;
#if defined(SUNSTONE_A733_OS_SD_WRITE) && defined(SUNSTONE_A733_OS_RADIO_SCAN)
    int card_index=-1;
    if(os_wifi_card_active()){
        card_index=os_wifi_card_match(sc->ssid,sc->ssid_bytes,&preference);
        if(card_index<0)return;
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
            /* The access point this chip can expect the highest rate from, by band, width and RSSI
             * (aic8800_wifi_expected_kbit); the stronger one at an equal rate. */
            unsigned width=20;
            const uint32_t kbit=aic8800_wifi_expected_kbit(sc->band,r->config.session.wifi.he,
                sc->rssi_dbm,e->payload+36,e->bytes-36u,&width);
            if(!r->cand_found||preference>0||(!preference&&(kbit>r->cand_kbit||(kbit==r->cand_kbit&&sc->rssi_dbm>r->cand_rssi)))){
#if defined(SUNSTONE_A733_OS_SD_WRITE) && defined(SUNSTONE_A733_OS_RADIO_SCAN)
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
    for(unsigned i=0;i<r->config.session.wifi.channel_count;++i)
        if(r->config.session.wifi.channels[i].frequency==r->cand_frequency){index=i;break;}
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
    if(r->report.has_host_timeout&&!r->report.host_timeout.lease_us)r->report.host_timeout.lease_us=r->session.transport.deadline;
    if(r->session.transport.have[0]&&r->session.transport.have[1])
        a733_radio_report_identity(&r->report,r->session.transport.identity.chip_word,
            r->session.transport.identity.subrevision_word);
    a733_radio_report_firmware_progress(&r->report,&r->session.firmware,r->session.transport.config.ticks_per_ms);
    if(r->session.firmware.state==AIC8800_FW_START_CONFIRMED)a733_radio_report_firmware(&r->report);
    if(r->session.dispatcher.initialized)a733_radio_report_set_aside(&r->report,r->session.dispatcher.unclaimed_scan_results);
    a733_radio_report_scan_skips(&r->report,&r->session.wifi.skips);
    /* The timeline is finished once the exchange's phases are over or the radio stops; until then the copy after
     * the last silence may still be filling. */
    if(r->phase_seen>4u||r->stage==SHUTTING_DOWN||r->stage==DOWN)radio_timeline_finish(r->timeline);
    a733_radio_report_timeline(&r->report,r->timeline);
    /* Identity is read before the firmware loads; keep the later stage. */
    assoc_update(r);
}
enum board_radio_result board_radio_stop_result(struct board_radio *r,enum a733_radio_session_result result)
{
    if(!r||r->self!=r||!r->constructed||xTaskGetCurrentTaskHandle()!=r->config.session.owner_task||
       (result!=A733_SESSION_DOWN&&result!=A733_SESSION_RETAINED&&result!=A733_SESSION_INVALID))return BOARD_RADIO_INVALID;
    if(result==A733_SESSION_DOWN&&(!r->session.stop_requested||r->platform.stage!=RSTAGE_DOWN||
       r->platform.fault||r->platform.pmic_request.id))return BOARD_RADIO_INVALID;
    if(!r->wiped){
        report_progress(r);
        if(r->config.report_memory.allocate)
            a733_radio_report_session_failure(&r->report,r->session.fail_line,r->session.fail_stage);
        /* A refused stop can still own an accepted SDIO transfer. Preserve
         * its protocol storage and ownership until physical drain is proved. */
        if(result==A733_SESSION_DOWN)wipe_secrets(r);
        else wipe_owner_secrets(r);
    }
    if(result==A733_SESSION_DOWN){r->stage=DOWN;return BOARD_RADIO_DOWN;}
    atomic_store_explicit(&r->failed,1,memory_order_release);return BOARD_RADIO_RETAINED;
}
static uint32_t bytes32(const uint8_t b[4]){return (uint32_t)b[0]|(uint32_t)b[1]<<8|(uint32_t)b[2]<<16|(uint32_t)b[3]<<24;}
/* The flow section (a733_radio_flow): the transport's flow-control counts, the adapter's queues and the owner's passes,
 * on every return that reached the network. */
static void flow_record(struct board_radio *r)
{
#ifdef SUNSTONE_A733_RADIO_IRQ
    if(!r->session.netdev.initialized)return;
    const struct aic8800_netdev *n=&r->session.netdev;
#endif
    const struct aic8800_sdio_transport *t=&r->session.transport;const struct board_radio_flow *f=&r->flow;
    const uint64_t tpm=t->config.ticks_per_ms?t->config.ticks_per_ms:1u,now=r->platform.host.last_now;
#define us32(v) ((v)>UINT32_MAX?UINT32_MAX:(uint32_t)(v))
#define u8(v) ((uint8_t)((v)<255u?(v):255u))
#ifdef SUNSTONE_A733_RADIO_IRQ
    /* The network task has no adapter queue: no room posts and no room wanted. */
    const unsigned depth=aic8800_netdev_tx_depth(n);
    const uint64_t refused=n->tx_refused,posts=0;const unsigned wanted=0;
#else
    const unsigned depth=0,wanted=0;const uint64_t refused=0,posts=0; /* no network without the radio's interrupt */
#endif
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
    const struct aic8800_wifi *w=&r->session.wifi;
    if(w->answers){
        struct a733_radio_station s={.answers=(uint8_t)(w->answers<255u?w->answers:255u),.first=r->station_index[0],
            .stall=t->probe.answer,.second=r->station_index[1]};
        const unsigned count=w->answers<AIC8800_WIFI_ANSWERS?w->answers:AIC8800_WIFI_ANSWERS;
        for(unsigned i=0;i<count;++i){
            const unsigned k=(w->answers-count+i)%AIC8800_WIFI_ANSWERS;
            s.rate[i]=w->answer[k].rate;s.failed[i]=w->answer[k].failed;s.rssi[i]=w->answer[k].rssi;
        }
        for(unsigned i=0;i<8u;++i)s.rx_drop[i]=r->session.data.rx_drop[i];
        for(unsigned i=0;i<8u;++i)s.rx_seen[i]=r->session.data.rx_seen[i];
        const struct aic8800_dispatch *dp=&r->session.dispatcher;
        s.indications=dp->recent_count;
        s.rx_unlatched=(t->unlatched.found<0xffffu?t->unlatched.found:0xffffu)|(uint32_t)t->unlatched.blocks_max<<16|
            (uint32_t)(t->unlatched.reads>>10<255u?t->unlatched.reads>>10:255u)<<24;
        for(unsigned i=0;i<8u;++i)s.indication[i]=dp->recent_ids[i];
        /* indication[] is the dispatcher's ring as stored; the decoder orders it by indications. */
        a733_radio_report_station(&r->report,&s);
    }
#ifdef SUNSTONE_A733_RADIO_IRQ
    if(r->has_phases){
        const uint64_t now_us=sunstone_deadline_now_us();
        phase_follow(r,now_us);phase_close(r,now_us);
        a733_radio_report_phases(&r->report,&r->phases);
#ifdef SUNSTONE_RADIO_PROFILE
        profile_report(&r->report);
#endif
    }
#endif
}
/* The address section of the record (aic8800_address_trace.h): the network's DHCP and DNS observation, the resolve's
 * outcome and the owner's own facts. Counts, codes and times only. */
static void address_record(struct board_radio *r,uint32_t flags)
{
    if(!r->config.report_memory.allocate)return;
    struct aic8800_address_record a={0};
#ifdef SUNSTONE_A733_RADIO_IRQ
    /* The record's IP-task wakes and cores stay 0: the network runs on the owner. The network task drops frames only
     * when the data worker refuses them. */
    if(r->session.netdev.initialized){
        const struct aic8800_netdev *n=&r->session.netdev;a=n->address_trace.record;
        a.dns_lookups=(uint8_t)(r->net_resolves<255u?r->net_resolves:255u);
        a.tx_dropped=(uint8_t)(n->tx_refused<255u?n->tx_refused:255u);
    }
#endif
    a.flags|=flags;
    unsigned result=atomic_load_explicit(&r->address_result,memory_order_acquire);
    a.result=(uint8_t)(result<256u?result:255u);
    if(atomic_load_explicit(&r->address_resolved,memory_order_acquire))a.flags|=AIC8800_ADDRESS_RESOLVED;
    if(atomic_load_explicit(&r->net_random_short,memory_order_relaxed))a.flags|=AIC8800_ADDRESS_ENTROPY_SHORT;
    a733_radio_report_address(&r->report,&a);
    flow_record(r);
    /* The data section once the client has ended its exchange; the client stops before the stage's bound. */
    if(r->config.data&&atomic_load_explicit(&r->data_done,memory_order_acquire)){
#ifdef SUNSTONE_A733_RADIO_IRQ
        const uint64_t dropped=r->session.netdev.rx_dropped;
#else
        const uint64_t dropped=0;
#endif
        r->data.rx_rate=r->session.data.rx_rate;r->data.flags|=A733_RADIO_DATA_RATE_MBIT;r->data.rx_dropped=(uint8_t)(dropped<255u?dropped:255u);
        a733_radio_report_data(&r->report,&r->data);
        if(r->timing_state==2)a733_radio_report_timing(&r->report,&r->timing);
    }
}
/* The data stage's time split opens when the owner first sees the client open its window (the HTTP exchange's start, or
 * the local exchange's download) and closes when it sees the window closed or the exchange ended. Only the event build
 * waits through board_radio_owner_wait, so only it measures. */
static void timing_window(struct board_radio *r,int done)
{
#ifdef SUNSTONE_A733_RADIO_IRQ
#define saturate(v) ((v)>UINT32_MAX?UINT32_MAX:(uint32_t)(v))
    const uint64_t now=sunstone_deadline_now_us();
    if(!r->timing_state){r->timing_at=now;r->waits_at=r->waits;r->counts_at=r->platform.host.counts;r->timing_state=1;}
    if(!done||r->timing_state!=1)return;
    const struct sunxi_sdio_counts *c=&r->platform.host.counts,*c0=&r->counts_at;
    const struct board_radio_waits *w=&r->waits,*w0=&r->waits_at;
    r->timing=(struct a733_radio_timing){
        .us_window=saturate(now-r->timing_at),.us_copy=saturate(c->copy-c0->copy),.words=saturate(c->words-c0->words),
        .polls=saturate(c->polls-c0->polls),.cap_ends=saturate(c->cap_ends-c0->cap_ends),
        .empty_ends=saturate(c->empty_ends-c0->empty_ends),.reads=saturate(c->reads-c0->reads),
        .read_blocks=saturate(c->read_blocks-c0->read_blocks),.us_card=saturate(w->card-w0->card),
        .us_idle=saturate(w->idle-w0->idle),.us_sched=saturate(w->sched-w0->sched),.us_other=saturate(w->other-w0->other),
        .irq_wakes=saturate(w->irq_wakes-w0->irq_wakes),.other_wakes=saturate(w->other_wakes-w0->other_wakes),
        .budget_ends=saturate(w->budget_ends-w0->budget_ends)};
    r->timing_state=2;
#undef saturate
#else
    (void)r;(void)done;
#endif
}
/* The local exchange's two uploads (config.lan): the first runs with the transport's reference flow control, the second
 * with its current one. After each, the client asks (station_wanted) and the owner sends MM_GET_STA_INFO_REQ through the
 * Wi-Fi worker; the answer goes to the client (station_done) and, after the first, the transport changes to its current
 * flow control with its stall probe ready to run again. A request refused while the worker is busy is tried at the next pass.
 *
 * From the first upload to the exchange's end the owner asks for the station's statistics every STATION_US, kept in the
 * Wi-Fi worker's answers. */
#define LAN_UPLOADS BOARD_RADIO_LAN_UPLOADS /* the local exchange's uploads: reference flow control, then current */
#define STATION_US 1000000u
/* Ask the firmware for the station's statistics through the Wi-Fi worker; 1 if sent. */
static int station_ask(struct board_radio *r)
{
    struct aic8800_sdio_transport *t=&r->session.transport;struct aic8800_wifi *w=&r->session.wifi;
    /* The transport's clock, which the worker's deadlines use. */
    const uint64_t now=t->card?t->card->host->last_now:0u;uint64_t until=0;
    if(t->wifi!=w||!now||!a733_deadline_after(now,w->confirm_ticks,&until))return 0;
    if(until>t->deadline)until=t->deadline;
    return aic8800_wifi_probe(w,t,now,until);
}
static void station_poll(struct board_radio *r)
{
    struct aic8800_sdio_transport *t=&r->session.transport;struct aic8800_wifi *w=&r->session.wifi;
    if(!r->flow_set){r->flow_set=1;t->flow_reference=r->config.lan?1u:0u;}
    const int idle=w->state==AIC8800_WIFI_READY&&!w->probing;
    if(r->station_asking&&idle)r->station_asking=0;
    const unsigned wanted=atomic_load_explicit(&r->station_wanted,memory_order_acquire);
    if(wanted&&wanted<=LAN_UPLOADS&&atomic_load_explicit(&r->station_done,memory_order_relaxed)<wanted){
        const unsigned i=wanted-1u,k=r->station_index[i];
        if(k&&!r->station_asking){
            if(w->answers>=k&&w->answers-k<AIC8800_WIFI_ANSWERS){
                const unsigned at=(k-1u)%AIC8800_WIFI_ANSWERS;r->station_rate[i]=w->answer[at].rate;r->station_failed[i]=w->answer[at].failed;}
            if(wanted==1u){t->flow_reference=0;t->probe.stage=0;t->flow.hold_since=0;}
            atomic_store_explicit(&r->station_done,wanted,memory_order_release);
        }else if(!k&&!r->station_asking){
            const uint32_t next=w->answers+1u;
            if(station_ask(r)){r->station_asking=1;r->station_index[i]=(uint8_t)(next<255u?next:255u);}
            /* Busy with another command: the next pass asks again. Otherwise (no station link, say)
             * there is nothing to ask, and the exchange goes on with an empty report. */
            else if(!(w->initialized&&w->owner==t&&w->state!=AIC8800_WIFI_READY)){
                if(wanted==1u){t->flow_reference=0;t->probe.stage=0;t->flow.hold_since=0;}
                atomic_store_explicit(&r->station_done,wanted,memory_order_release);
            }
        }
    }
#if defined(SUNSTONE_A733_RADIO_IRQ)&&!defined(SUNSTONE_RADIO_CEILING)
    /* The download's 100 ms samples (sample_follow) list the station's statistics: ask for them as often. */
    if(r->timeline&&r->phase_seen==3u&&!r->station_asking&&!atomic_load_explicit(&r->data_done,memory_order_acquire)){
        const uint64_t us=sunstone_deadline_now_us();
        if(us-r->station_sampled>=100000u&&station_ask(r)){r->station_asking=2;r->station_sampled=us;}
    }
#endif
#ifdef SUNSTONE_RADIO_CEILING
    /* The measurement keeps every answer with its time, and samples from the resolve to the exchange's end. */
    for(;ceiling_answers<w->answers;++ceiling_answers)
        if(w->answers-ceiling_answers<=AIC8800_WIFI_ANSWERS){
            const unsigned at=ceiling_answers%AIC8800_WIFI_ANSWERS;
            aic8800_ceiling_station(&ceiling,w->answer[at].rate,w->answer[at].failed);
        }
#define SAMPLING 1
#define SAMPLE_US CEILING_STATION_US
#else
#define SAMPLING atomic_load_explicit(&r->sampling,memory_order_acquire)
#define SAMPLE_US STATION_US
#endif
#ifdef SUNSTONE_A733_RADIO_IRQ
    if(!SAMPLING||atomic_load_explicit(&r->data_done,memory_order_acquire)){
        r->sample_due=0;return;}
    const uint64_t us=sunstone_deadline_now_us();
    if(!r->sample_due)r->sample_due=us;
    if(us>=r->sample_due){
        if(!r->station_asking&&station_ask(r))r->station_asking=2;
        r->sample_due=us+SAMPLE_US;
    }
#endif
#undef SAMPLING
#undef SAMPLE_US
}
/* The serve stage's bound when the application names none (SUNSTONE_NET_CALL_DISCOVER_SSH's serve_until). A session
 * that ends keeps the startup deadline, so a returning run's application still finishes inside its own time. A
 * resident session never ends (its deadline lies beyond every counter value): its station serves for the radio's
 * lifetime, which is the same, until power-off or the application's END_SERVE. */
#ifdef SUNSTONE_A733_OS
#include "a733_board_application.h"
unsigned board_session_lifetime(void);  /* apps/os/sealed.c */
#endif
static uint64_t serve_bound(const struct board_radio *r)
{
#ifdef SUNSTONE_A733_OS
    if(board_session_lifetime()==A733_LIFETIME_RESIDENT)return r->platform.config.lifetime_deadline_us;
#endif
    return r->config.startup_deadline_us;
}
/* The address stage once the network has started. The client's resolve waits in the network task for the lease and
 * then queries the leased DNS server. When it has replied and the data stage has ended, the network parks (no
 * DHCPRELEASE is sent, so the lease expires on the server); the session then returns to the management layer and the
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
        station_poll(r);
        const int done=atomic_load_explicit(&r->data_done,memory_order_acquire);
        const unsigned window=atomic_load_explicit(&r->data_window,memory_order_acquire);
        if(window||done)timing_window(r,window>=2||done);
        if(!done)return publish(r,BOARD_RADIO_PENDING);
    }
    if(!r->address_offline){
#ifdef SUNSTONE_A733_RADIO_IRQ
        /* The client has closed its sockets before data_done; the park below stops the network task's passes.
         * A measurement stage that ends without its lease fails. A serve stage does not: lwIP's DHCP client never gives
         * up (it retries at 1, 2, 4, ... 32 s, then every 60 s; dhcp.c DHCP_REQUEST_BACKOFF_SEQUENCE), so a serve
         * stage without a lease is a network without a DHCP answer yet, and its end is fenced like any other. In run
         * bbd48ecd the station had re-associated and sent its DHCP discover when this failed it. */
        if(!net_address(r->session.netdev.net)&&!r->config.serve){address_record(r,0);return retain(r);}
        if (r->config.serve) {
            net_ssh_discovery_stop(r->session.netdev.net);
            r->session.netdev.next = 0;
        }
#endif
        r->address_offline=1;
    }
#ifdef SUNSTONE_A733_RADIO_IRQ
    if (r->config.serve && net_control_pending(r->session.netdev.net))
        return publish(r, BOARD_RADIO_PENDING);
#endif
    if(!a733_radio_session_park_network(&r->session))return publish(r,BOARD_RADIO_PENDING);
    address_record(r,AIC8800_ADDRESS_PUBLISHED|AIC8800_ADDRESS_FENCED);
    r->stage=SCANNED;report_progress(r);return publish(r,BOARD_RADIO_SCANNED);
}
#ifdef SUNSTONE_A733_RADIO_IRQ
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
        r->session.netdev.link_lost?SUNSTONE_NET_LINK_LOST:SUNSTONE_NET_IO;
    r->net_answer=address;owner_answer(r,r->net_resolving,res);
}
/* Owner: the client's operation, once the network task can take it. A resolve waits for the lease, which brings the
 * name server. Close still runs while the link recovers so clients can release failed sockets immediately; other
 * operations fail fast with SUNSTONE_NET_LINK_LOST. */
static void owner_serve(struct board_radio *r)
{
    struct aic8800_netdev *d=&r->session.netdev;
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
        net_resolve(d->net,r->net_name,SS_STACK_BIND(net_resolve.done, owner_resolved),r,now);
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
/* Owner: the OS services' calls (sunstone_net.h struct sunstone_net_call). Entropy is served whenever the reservoir
 * holds bytes; the socket calls once the network task runs (live). A call that cannot be performed yet stays pending in
 * posting order, and its service waits for the notification. */
static void call_done(struct sunstone_net_call *c,int result)
{
    extern void os_ssh_query_release(struct sunstone_net_query *) __attribute__((weak));
    SS_STACK_EMPTY_IF_DEAD(sunstone_net_query.release_owner, os_ssh_query_release);
    c->result=result;
    TaskHandle_t task=c->task;
    struct sunstone_net_query *query=c->query;
    atomic_store_explicit(&c->state,SUNSTONE_NET_CALL_DONE,memory_order_release); /* the caller may reuse c from here */
    xTaskNotifyGive(task);
    if(query)SS_STACK_LOAD(sunstone_net_query.release_owner, query->release_owner)(query);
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
static int serve_query(struct sunstone_net_call *c,struct aic8800_netdev *d,int network)
{
    struct sunstone_net_query *q=c->query;
    uint64_t now=sunstone_deadline_now_us();
    if(atomic_load_explicit(&q->canceled,memory_order_acquire))q->status=SUNSTONE_NET_CANCELED;
    else if(now>=q->deadline)q->status=SUNSTONE_NET_TIMEOUT;
    else if(!network)q->status=SUNSTONE_NET_LINK_LOST;
    else if(!net_address(d->net))q->status=SUNSTONE_NET_ADDRESS_LOST;
    else {
        if(q->phase==QUERY_NEW){
            q->phase=QUERY_DNS;
            if(c->op==SUNSTONE_NET_CALL_PING&&!strcmp(q->name,"gateway"))query_resolved(q,net_gateway(d->net));
            else net_resolve(d->net,q->name,SS_STACK_BIND(net_resolve.done, query_resolved),q,now);
            d->next=0;
        }
        if(q->phase==QUERY_ADDRESSED){
            if(q->address&&c->op==SUNSTONE_NET_CALL_PING){
                q->phase=QUERY_ECHO;q->sent=now;
                net_echo(d->net,q->address,SS_STACK_BIND(net_echo.done, query_echoed),q,now);
                d->next=0;
            }else q->phase=QUERY_ANSWERED;
        }
        if(q->phase!=QUERY_ANSWERED){
            if(q->deadline<d->next)d->next=q->deadline;
            return 0;
        }
        q->status=q->address?SUNSTONE_NET_OK:SUNSTONE_NET_IO;
    }
    if(d->net)net_query_cancel(d->net,q);
    return 1;
}
#if defined(SUNSTONE_A733_OS_SD_WRITE) && defined(SUNSTONE_A733_OS_RADIO_SCAN)
/* A survey (wifi scan) takes the scanner only while no join needs it: online, or waiting between attempts. */
static int scan_idle(const struct board_radio *r)
{
    return r->session.transport.initialized&&r->session.wifi.state==AIC8800_WIFI_READY&&
        ((r->stage==ONLINE&&!r->recover)||r->recover==RECOVER_BACKOFF);
}
#endif
static void owner_calls(struct board_radio *r,int live)
{
    /* Terminal state closes producer admission in the same exchange that takes
     * the last list. A producer racing teardown either joins it or is refused. */
#if defined(SUNSTONE_A733_OS_SD_WRITE) && defined(SUNSTONE_A733_OS_RADIO_SCAN)
    if(live<0)live_survey=NULL;
#endif
    if(atomic_load_explicit(&r->call_head,memory_order_relaxed)==&closed_calls)return;
    struct sunstone_net_call *taken=atomic_exchange_explicit(&r->call_head,live<0?&closed_calls:NULL,memory_order_acq_rel),*order=NULL;
    while(taken){struct sunstone_net_call *next=taken->next;taken->next=order;order=taken;taken=next;}
    struct sunstone_net_call **tail=&r->call_pending;
    while(*tail)tail=&(*tail)->next;
    *tail=order;
    struct aic8800_netdev *d=&r->session.netdev;
    const int network=live>0&&d->initialized&&!d->failed&&!d->parked;
    for(struct sunstone_net_call **p=&r->call_pending,*c;(c=*p);){
        int done=0,result=0;
        if(c->query){
            done=serve_query(c,d,network);
            result=done&&c->query->status==SUNSTONE_NET_OK;
        }else if(live<0)done=1;
#if defined(SUNSTONE_A733_OS_SD_WRITE) && defined(SUNSTONE_A733_OS_RADIO_SCAN)
        else if(c->op==SUNSTONE_NET_CALL_WIFI_SCAN){
            struct aic8800_wifi_scan_summary summary;
            if(live_survey==c->wifi_scan){
                if(a733_radio_session_take_scan(&r->session,&summary)){
                    live_survey=NULL;
                    done=result=1;
                }
            }else if(!r->config.serve||live_survey||!scan_idle(r))done=1;
            else {
                const uint64_t now=sunstone_deadline_now_us();
                uint64_t deadline=now+r->config.scan_timeout_us;
                if(deadline>r->session.deadline)deadline=r->session.deadline;
                if(r->operation_deadline&&deadline>r->operation_deadline)deadline=r->operation_deadline;
                if(a733_radio_session_scan(&r->session,deadline)){
                    live_survey=c->wifi_scan;
                    r->event_ready=1;
                }else done=1;
            }
        }else if(c->op==SUNSTONE_NET_CALL_WIFI_UPDATE){
            done=1;
            if(r->config.serve&&live>=0&&r->session.transport.initialized)
                result=wifi_update(r,c->wifi_update);
        }
#endif
        else if(c->op==SUNSTONE_NET_CALL_END_SERVE&&live>=0){
            /* Online, the address stage fences the network; offline, recovery ends at its idle point. */
            done=1;
            if(r->config.serve){r->serve_ended=true;result=1;r->event_ready=1;}
        }
        else if(c->op==SUNSTONE_NET_CALL_ENTROPY){
            while(c->entropy_done<c->entropy_bytes&&os_ce_entropy_bytes){
                size_t n=c->entropy_bytes-c->entropy_done;if(n>4u)n=4u;
                if(!os_ce_entropy_bytes(NULL,c->entropy+c->entropy_done,n))break;
                c->entropy_done+=n;
            }
            if(c->entropy_done==c->entropy_bytes){
                const struct aic8800_data *t=r->session.transport.data;
                c->rx_frames=t?t->rx_mpdus:0;c->rx_rssi_sum=t?t->rx_rssi_sum:0;
                done=result=1;
            }else if(!os_ce_entropy_bytes)done=1;
        }else if(c->op==SUNSTONE_NET_CALL_CLOSE&&d->initialized&&!d->failed){
            done=result=1;
            if(c->sock)net_sock_close(c->sock);
            if(!d->parked)d->next=0;
        }else if(c->op==SUNSTONE_NET_CALL_SSH_HOSTNAME){
            done=1;
            if(d->initialized&&!d->failed){
                result=net_ssh_hostname(d->net,c->name,c->hostname);
                if(!d->parked)d->next=0;
            }
        }else if(network&&(c->op!=SUNSTONE_NET_CALL_UDP||net_address(d->net))){
            done=1;
            const struct net_sock_opts o={.tx_size=c->ring_bytes,.rx_size=c->ring_bytes,.nodelay=1};
            struct net_sock *s=NULL;
            switch(c->op){
            case SUNSTONE_NET_CALL_DISCOVER_SSH:
                if (!r->config.serve || r->address_offline) break;
                if (c->serve_until) {
                    /* Preserve the startup bound and reserve the radio's cleanup budget
                     * and its network fence inside the application's remaining time. */
                    if (c->serve_until > r->platform.config.lifetime_deadline_us ||
                        c->serve_until <= sunstone_deadline_now_us() +
                            FAILURE_SHUTDOWN_BOUND_US + ADDRESS_FENCE_BOUND_US) break;
                    r->serve_fence_by = c->serve_until - FAILURE_SHUTDOWN_BOUND_US;
                }
                result = net_ssh_discovery(d->net, c->name, c->port, r->config.lan_run, c->fingerprint);
                break;
            case SUNSTONE_NET_CALL_UNDISCOVER_SSH:
                net_ssh_discovery_stop(d->net);
                result = 1;
                break;
            case SUNSTONE_NET_CALL_LISTEN:
                s=net_tcp_listen(d->net,c->port,&o,c->backlog);
                if(s)net_sock_set_app(s,c->task);
                break;
            case SUNSTONE_NET_CALL_ACCEPT:s=c->sock?net_tcp_accept(c->sock):NULL;break;
            case SUNSTONE_NET_CALL_CLOSE:if(c->sock)net_sock_close(c->sock);result=1;break;
            case SUNSTONE_NET_CALL_UDP:
                s=net_udp_open(d->net,0,&o);
                if(s)net_sock_set_app(s,c->task);
                break;
            default:break;
            }
            if(s){c->sock=s;c->shared=net_sock_shared(s,&c->tx,&c->rx);result=1;}
            d->next=0; /* a pass sends what the call produced */
        }
        if(!done){p=&c->next;continue;}
        *p=c->next;call_done(c,result);
    }
}
int sunstone_net_call_post(struct sunstone_net_call *c)
{
    struct board_radio *r=call_radio;
    if(!r||!c||!c->task)return 0;
    atomic_store_explicit(&c->state,SUNSTONE_NET_CALL_POSTED,memory_order_relaxed);
    struct sunstone_net_call *head=atomic_load_explicit(&r->call_head,memory_order_relaxed);
    do {
        if(head==&closed_calls){atomic_store_explicit(&c->state,0,memory_order_relaxed);return 0;}
        c->next=head;
    }while(!atomic_compare_exchange_weak_explicit(&r->call_head,&head,c,memory_order_release,memory_order_relaxed));
    xTaskNotifyGive(r->events.owner);
    return 1;
}
uint64_t sunstone_net_query_timeout_us(void)
{
    struct board_radio *r=call_radio;
    return r?(uint64_t)r->config.resolve_timeout*1000000/configTICK_RATE_HZ:0;
}
void sunstone_net_query_cancel(struct sunstone_net_query *q)
{
    atomic_store_explicit(&q->canceled,true,memory_order_release);
    if(call_radio)xTaskNotifyGive(call_radio->events.owner);
}
void sunstone_net_call_notify(struct net_sock *s)
{
    struct board_radio *r=call_radio;
    if(r&&s)net_notify(r->session.netdev.net,s);
}
/* Client: an operation for the owner, which a task notification wakes. */
static void client_post(struct board_radio *r,unsigned op)
{
    r->net_posted=1;
    atomic_store_explicit(&r->net_op,r->net_number<<8|op,memory_order_release);
    xTaskNotifyGive(r->events.owner);
}
static void client_kernel_call(void *context)
{struct board_radio *r=context;net_notify(r->session.netdev.net,r->net_socket);}
/* As board_radio_submit: starts the operation and gives its ticket. */
static int task_submit(struct board_radio *r,const struct sunstone_net_request *q,uint64_t *ticket)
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
        ss_sock_attach(&r->net_sock,sh,tx,rx,SS_STACK_BIND(ss_sock.kernel_call, client_kernel_call),r);r->net_open=1;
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
#endif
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
/* A step's deadline: inside the session, the address stage's bound, and before the network has started the station's
 * end (the lifetime in a resident session, the stage's end otherwise). */
static uint64_t recover_deadline(const struct board_radio *r,uint64_t now,uint64_t duration)
{
    uint64_t end=r->session.deadline;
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
static void recover_schedule_backoff(struct board_radio *r,uint64_t now)
{
    r->recover_backoff_until=recover_deadline(r,now,retry_wait_us(r,r->retry_kind));
    r->recover_step_deadline=0;
    r->recover=RECOVER_BACKOFF;
    r->stage=CONNECTING;
}
/* Whether a network is configured: the session's credential, or a profile on the card (apps/os/wifi_card.c). */
static int station_configured(void)
{
#if defined(SUNSTONE_A733_OS_SD_WRITE) && defined(SUNSTONE_A733_OS_RADIO_SCAN)
    return !os_wifi_credential_empty()||os_wifi_card_profiles()>0;
#else
    return 1;
#endif
}
static void recover_begin(struct board_radio *r,uint64_t now)
{
    r->recover_started_us=now;r->recover_restored_us=0;
    r->recover_attempts=0;r->recover_rescan=0;r->recover_backoff_until=0;r->recover_step_deadline=0;
    r->retry_kind=RETRY_LINK;
#if defined(SUNSTONE_A733_OS_SD_WRITE) && defined(SUNSTONE_A733_OS_RADIO_SCAN)
    if(os_wifi_card_active()&&os_wifi_credential_empty())r->recover_rescan=1;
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
#if defined(SUNSTONE_A733_OS_SD_WRITE) && defined(SUNSTONE_A733_OS_RADIO_SCAN) && defined(SUNSTONE_A733_RADIO_IRQ)
static int wifi_update(struct board_radio *r, const struct os_wifi_update *update)
{
    int reconnect=os_wifi_card_update(update);
    if(reconnect>0){
        if(!r->recover){
            (void)a733_radio_session_link_down(&r->session);
            recover_begin(r,sunstone_deadline_now_us());
        }else if(r->recover==RECOVER_BACKOFF){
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
#ifdef SUNSTONE_A733_RADIO_IRQ
    const struct aic8800_sdio_transport *t=&r->session.transport;
    if(!r->session.fault&&t->state==AIC8800_TRANSPORT_RUNTIME&&!t->pending&&!t->data_tx&&
       r->session.data.state==AIC8800_DATA_IDLE&&r->session.wifi.state==AIC8800_WIFI_READY&&
       r->session.security.state==AIC8800_SECURITY_IDLE)
        r->event_ready=1;
#else
    (void)r;
#endif
}
/* Takes the link down for the next attempt, from any state that holds one. */
static enum board_radio_result recover_disconnect(struct board_radio *r,uint64_t now)
{
    const uint64_t dl=recover_deadline(r,now,recover_connect_span(r));
    if(dl<=now)return retain(r);
    if(a733_radio_session_disconnect(&r->session,3u,dl)){
        r->recover_step_deadline=dl;r->recover=RECOVER_DISCONNECT;
    }else recover_retry_if_idle(r);
    return publish(r,BOARD_RADIO_PENDING);
}
static enum board_radio_result recover_poll(struct board_radio *r,uint64_t now,enum a733_radio_session_result result)
{
    if(r->config.address)address_refill(r);
    if(r->config.address&&now>=r->operation_deadline){
        address_record(r,AIC8800_ADDRESS_DEADLINE|(r->address_offline?AIC8800_ADDRESS_PUBLISHED:0u));
        return retain(r);
    }
    if(now>=r->session.deadline)return retain(r);
    switch(r->recover){
    case RECOVER_PARK:
        if(result==A733_SESSION_NETWORK&&!a733_radio_session_park_network(&r->session))
            return publish(r,BOARD_RADIO_PENDING);
        if(r->session.wifi.link==AIC8800_WIFI_LINK_UNRESOLVED)return retain(r);
        if(r->session.wifi.link!=AIC8800_WIFI_LINK_DOWN)return recover_disconnect(r,now);
        r->session.transport.data_link_lost=0;r->session.wifi.pktloss_detected=0;
        r->recover=RECOVER_RETIRE;
        /* fall through */
    case RECOVER_RETIRE:
        if(result!=A733_SESSION_MANAGEMENT)return publish(r,BOARD_RADIO_PENDING);
        if(!r->session.transport.supplicant){
            recover_schedule_backoff(r,now);
            return publish(r,BOARD_RADIO_PENDING);
        }
        if(r->session.supplicant.state==AIC8800_SUPPLICANT_FAULT)return retain(r);
        if(r->session.supplicant.state==AIC8800_SUPPLICANT_RETIRED){
            r->recover=RECOVER_FINISH;
        }else{
            if(r->session.supplicant.state!=AIC8800_SUPPLICANT_RETIRING){
                const uint64_t dl=recover_deadline(r,now,r->config.security_timeout_us);
                if(dl<=now)return retain(r);
                if(!a733_radio_session_retire_security(&r->session,dl))recover_retry_if_idle(r);
            }
            return publish(r,BOARD_RADIO_PENDING);
        }
        /* fall through */
    case RECOVER_FINISH:
        if(result!=A733_SESSION_MANAGEMENT)return publish(r,BOARD_RADIO_PENDING);
        if(!a733_radio_session_finish_security(&r->session)){
            recover_retry_if_idle(r);
            return publish(r,BOARD_RADIO_PENDING);
        }
        recover_schedule_backoff(r,now);
        return publish(r,BOARD_RADIO_PENDING);
    case RECOVER_DISCONNECT:
        if(now>=r->recover_step_deadline)return retain(r);
        if(r->session.wifi.state==AIC8800_WIFI_READY&&r->session.wifi.link==AIC8800_WIFI_LINK_DOWN){
            r->session.transport.data_link_lost=0;r->session.wifi.pktloss_detected=0;
            r->recover_step_deadline=0;r->recover=RECOVER_RETIRE;
#ifdef SUNSTONE_A733_RADIO_IRQ
            r->event_ready=1;
#endif
        }
        return publish(r,BOARD_RADIO_PENDING);
    case RECOVER_BACKOFF:
        if(result!=A733_SESSION_MANAGEMENT)return publish(r,BOARD_RADIO_PENDING);
        if(r->serve_ended)return recover_end(r);
        if(now<r->recover_backoff_until)return publish(r,BOARD_RADIO_PENDING);
        r->recover_backoff_until=0;
        /* No configured network: idle until wifi join (wifi_update) wakes the owner. */
        if(r->config.associate&&!station_configured()){r->retry_kind=RETRY_NETWORK;return publish(r,BOARD_RADIO_PENDING);}
        if(r->config.associate&&!r->recover_rescan&&!assoc_build(r))r->recover_rescan=1; /* the profile was forgotten */
        if(r->recover_rescan&&r->config.associate){
            r->cand_found=0;r->cand_rsn_bytes=0;r->cand_kbit=0;
            const uint64_t span=r->config.scan_timeout_us?r->config.scan_timeout_us:r->config.association_timeout_us;
            const uint64_t dl=recover_deadline(r,now,span);
            if(dl<=now)return retain(r);
            if(a733_radio_session_scan(&r->session,dl)){
                r->stage=SCANNING;r->recover=RECOVER_SCAN;r->recover_step_deadline=dl;
            }else recover_retry_if_idle(r);
            return publish(r,BOARD_RADIO_PENDING);
        }
        {
            const uint64_t dl=recover_deadline(r,now,recover_connect_span(r));
            if(dl<=now)return retain(r);
            if(a733_radio_session_connect(&r->session,&r->config.target,dl)){
                r->stage=CONNECTING;r->recover=RECOVER_CONNECT;r->recover_step_deadline=dl;
            }else recover_retry_if_idle(r);
        }
        return publish(r,BOARD_RADIO_PENDING);
    case RECOVER_SCAN:
        if(now>=r->recover_step_deadline)return retain(r);
        if(result!=A733_SESSION_MANAGEMENT)return publish(r,BOARD_RADIO_PENDING);
        {
            struct aic8800_wifi_scan_summary summary;
            if(!a733_radio_session_take_scan(&r->session,&summary))return publish(r,BOARD_RADIO_PENDING);
            if(!r->serve_ended&&r->cand_found&&assoc_build(r)){
                const uint64_t dl=recover_deadline(r,now,recover_connect_span(r));
                if(dl<=now)return retain(r);
                if(a733_radio_session_connect(&r->session,&r->config.target,dl)){
                    r->stage=CONNECTING;r->recover=RECOVER_CONNECT;r->recover_step_deadline=dl;
                    return publish(r,BOARD_RADIO_PENDING);
                }
            }
            recover_failed(r,RETRY_NETWORK);
            recover_schedule_backoff(r,now);
        }
        return publish(r,BOARD_RADIO_PENDING);
    case RECOVER_CONNECT:
        if(now>=r->recover_step_deadline)return retain(r);
        if(result!=A733_SESSION_MANAGEMENT)return publish(r,BOARD_RADIO_PENDING);
        if(r->session.wifi.link==AIC8800_WIFI_LINK_UNRESOLVED)return retain(r);
        if(r->serve_ended&&r->session.wifi.state==AIC8800_WIFI_READY&&
           (r->session.wifi.link==AIC8800_WIFI_SECURITY_PENDING||r->session.wifi.link==AIC8800_WIFI_ASSOCIATED_OPEN)){
            if(r->config.associate)wipe_pmk(r);
            return recover_disconnect(r,now);
        }
        if(r->session.wifi.link==AIC8800_WIFI_SECURITY_PENDING){
            const uint64_t dl=recover_deadline(r,now,r->config.security_timeout_us);
            if(dl<=now)return retain(r);
            const int ok=r->session.supplicant.initialized?
                a733_radio_session_rearm_security(&r->session,&r->config.security,dl):
                a733_radio_session_start_security(&r->session,&r->config.security,dl);
            if(ok){
                r->stage=SECURING;r->recover=RECOVER_SECURITY;r->recover_step_deadline=dl;
                if(r->config.associate)wipe_pmk(r);
            }else recover_retry_if_idle(r);
            return publish(r,BOARD_RADIO_PENDING);
        }
        if(r->session.wifi.link==AIC8800_WIFI_ASSOCIATED_OPEN){
            if(a733_radio_session_authorize_open(&r->session,r->config.target.connection_authority)){
                r->conn_failures=0;r->auth_failures=0;
                r->recover_step_deadline=0;r->recover=RECOVER_RESUME;
#ifdef SUNSTONE_A733_RADIO_IRQ
                r->event_ready=1;
#endif
            }else recover_retry_if_idle(r);
            return publish(r,BOARD_RADIO_PENDING);
        }
        if(r->session.wifi.link==AIC8800_WIFI_LINK_DOWN&&r->session.wifi.state==AIC8800_WIFI_READY){
            if(r->config.associate)wipe_pmk(r);
            recover_failed(r,RETRY_CONNECT);
            recover_schedule_backoff(r,now);
        }
        return publish(r,BOARD_RADIO_PENDING);
    case RECOVER_SECURITY:
        if(r->session.supplicant.state==AIC8800_SUPPLICANT_FAULT)return retain(r);
        if(result!=A733_SESSION_MANAGEMENT)return publish(r,BOARD_RADIO_PENDING);
        if(r->session.wifi.link==AIC8800_WIFI_LINK_UNRESOLVED)return retain(r);
        if(r->session.wifi.link==AIC8800_WIFI_LINK_DOWN){
            recover_failed(r,RETRY_AUTH);
            r->recover_step_deadline=0;
            r->recover=RECOVER_RETIRE;
#ifdef SUNSTONE_A733_RADIO_IRQ
            r->event_ready=1;
#endif
            return publish(r,BOARD_RADIO_PENDING);
        }
        if(now>=r->recover_step_deadline||r->serve_ended||r->session.supplicant.state==AIC8800_SUPPLICANT_FAILED){
            if(!r->serve_ended)recover_failed(r,RETRY_AUTH);
            return recover_disconnect(r,now);
        }
        if(r->session.wifi.link==AIC8800_WIFI_SECURED&&r->session.supplicant.state==AIC8800_SUPPLICANT_AUTHORIZED){
            r->conn_failures=0;r->auth_failures=0;
            r->recover_step_deadline=0;r->recover=RECOVER_RESUME;
#ifdef SUNSTONE_A733_RADIO_IRQ
            r->event_ready=1;
#endif
        }
        return publish(r,BOARD_RADIO_PENDING);
    case RECOVER_RESUME:
        if(result!=A733_SESSION_MANAGEMENT)return publish(r,BOARD_RADIO_PENDING);
        if(!r->session.netdev.initialized){
            /* The network has never started: the initial path's authorized branch starts it and takes the address
             * stage's bound from there. */
            r->recover=RECOVER_NONE;r->recover_attempts=0;r->recover_rescan=0;r->recover_step_deadline=0;
            r->address_started=0;r->operation_deadline=recover_deadline(r,now,r->config.security_timeout_us);
            r->stage=SECURING;
#ifdef SUNSTONE_A733_RADIO_IRQ
            r->event_ready=1;
#endif
            return publish(r,BOARD_RADIO_PENDING);
        }
        if(!a733_radio_session_resume_network(&r->session)){
            recover_retry_if_idle(r);
            return publish(r,BOARD_RADIO_PENDING);
        }
        r->recover=RECOVER_NONE;r->recover_attempts=0;r->recover_rescan=0;r->recover_step_deadline=0;
        if(r->recover_count<UINT32_MAX)++r->recover_count;
        r->stage=ONLINE;
#ifdef SUNSTONE_A733_RADIO_IRQ
        if(r->config.network.clients[0])xTaskNotifyGive(r->config.network.clients[0]);
#endif
        return publish(r,BOARD_RADIO_PENDING);
    default:
        return retain(r);
    }
}
/* An acquisition of the initial path that ended without a link: recovery takes the module back to idle and retries
 * after the wait kind sets. */
static enum board_radio_result acquire_retry(struct board_radio *r,uint64_t now,enum a733_radio_session_result result,
    unsigned kind)
{
    recover_begin(r,now);
    recover_failed(r,kind);
    /* Before the address stage the station's end bounds recovery (recover_deadline reads it as the address bound). */
    if(!r->address_started)r->operation_deadline=r->config.startup_deadline_us;
    return recover_poll(r,now,result);
}
static enum board_radio_result poll_once(struct board_radio *r);
/* One owner pass; the event build also counts the pass and its time (struct a733_radio_phase). */
enum board_radio_result board_radio_poll(struct board_radio *r)
{
#ifdef SUNSTONE_A733_RADIO_IRQ
    const uint64_t began=sunstone_deadline_now_us();
    A733_PROFILE_BEGIN(pass);
    const enum board_radio_result result=poll_once(r);
    A733_PROFILE_END(A733_PROFILE_OWNER_PASS,pass);
    if(r&&r->self==r){++r->profile[0];r->profile[2]+=sunstone_deadline_now_us()-began;}
    return result;
#else
    return poll_once(r);
#endif
}
static enum board_radio_result poll_once(struct board_radio *r)
{
    if(!r||r->self!=r||!r->constructed||
        xTaskGetCurrentTaskHandle()!=r->config.session.owner_task)return BOARD_RADIO_INVALID;
#ifdef SUNSTONE_A733_RADIO_IRQ
    if(!a733_radio_events_begin(&r->events))return retain(r);
    r->event_ready=0;r->event_before_stage=r->stage;
#endif
    if(atomic_load_explicit(&r->failed,memory_order_acquire)||
        (atomic_load_explicit(r->config.recovery_state,memory_order_acquire)&4))return retain(r);
    enum a733_radio_entropy_result entropy=A733_RADIO_ENTROPY_PENDING;
    A733_PROFILE_BEGIN(entropy_began);
    if(!r->config.scan_only){
        entropy=a733_radio_entropy_poll(&r->entropy);
        if(entropy==A733_RADIO_ENTROPY_RETAINED||entropy==A733_RADIO_ENTROPY_INVALID||
            atomic_load_explicit(&r->entropy.fault,memory_order_acquire)||
            atomic_load_explicit(&r->config.entropy.source->engine->fault,memory_order_acquire))return retain(r);
    }
    if(r->config.associate&&r->stage!=SHUTTING_DOWN&&r->stage!=DOWN){
        /* The unqualified CE entropy of the association stage runs in this task beside the radio. A failure ends the stage
         * as a clean radio failure with the record. */
        if(!os_ce_entropy_begin||!os_ce_entropy_step||!os_ce_entropy_ready||!os_ce_entropy_failed||!os_ce_entropy_bytes){
            r->assoc.flags|=64u;return retain(r);}
        if(!r->entropy_begun){os_ce_entropy_begin();r->entropy_begun=1;}
        os_ce_entropy_step();
        if(os_ce_entropy_failed()){r->assoc.flags|=64u;return retain(r);}
        A733_PROFILE_END(A733_PROFILE_ENTROPY,entropy_began);
    }
    uint64_t now;
    if(!a733_counter_clock_now(&r->config.shared->counter,&now))return retain(r);
    if(r->stage==SHUTTING_DOWN||r->stage==DOWN){
#ifdef SUNSTONE_A733_RADIO_IRQ
        owner_calls(r,-1);
#endif
        /* Only the platform's shutdown runs; the session and transport are not polled again. */
        enum a733_radio_platform_result down=a733_radio_platform_poll(&r->platform);
        if(down==A733_RADIO_RETAINED||down==A733_RADIO_INVALID)return retain(r);
        if(down==A733_RADIO_DOWN){
            if(!r->wiped)report_progress(r);
            r->stage=DOWN;wipe_secrets(r); /* nothing polls the session again */
            return BOARD_RADIO_DOWN;
        }
        return publish(r,BOARD_RADIO_SCANNED);
    }
    if(!atomic_load_explicit(&r->network_started,memory_order_relaxed)&&
        r->stage!=ONLINE&&r->stage!=SCANNED&&now>=r->config.startup_deadline_us)return retain(r);
    /* The address stage's bound comes before the session poll, which can return BUSY on every pass while a shared lock or
     * clock is held elsewhere; checked only after it, the bound would never end the stage. */
    if((r->stage==ONLINE||r->recover)&&r->config.address&&now>=r->operation_deadline){
        address_record(r,AIC8800_ADDRESS_DEADLINE|(r->address_offline?AIC8800_ADDRESS_PUBLISHED:0u));return retain(r);}
    /* Repeat whole session polls, each with its own platform and deadline
     * checks, while a step advances. Yield on the first call that only waits:
     * an in-flight bus operation without FIFO progress, a poll interval, an
     * idle receive status or event backpressure. */
    enum a733_radio_session_result result;
    for(uint64_t start=now;;){
        struct progress before=progress(r);
#ifdef SUNSTONE_A733_RADIO_IRQ
        const uint64_t session_began=sunstone_deadline_now_us();
        result=a733_radio_session_poll(&r->session);
        ++r->profile[1];r->profile[3]+=sunstone_deadline_now_us()-session_began;
#else
        result=a733_radio_session_poll(&r->session);
#endif
        if((result!=A733_SESSION_PENDING&&result!=A733_SESSION_MANAGEMENT&&result!=A733_SESSION_NETWORK)||
            !advanced(r,&before))break;
        if(!a733_counter_clock_now(&r->config.shared->counter,&now))return retain(r);
        if(now-start>=BOARD_RADIO_POLL_BUDGET_US){
            ++r->waits.budget_ends;
#ifdef SUNSTONE_A733_RADIO_IRQ
            r->event_ready=1;
#endif
            break;
        }
    }
#ifdef SUNSTONE_A733_RADIO_IRQ
    if((r->session.transport.trace_tx_flags&2u)&&r->session.transport.trace_tx_at!=r->trace_tx_at){
        r->trace_tx_at=r->session.transport.trace_tx_at;r->trace_interrupts=r->events.interrupts;r->trace_wakes=r->events.wakes;}
#endif
    r->trail_result=result==A733_SESSION_BUSY?1u:
        result==A733_SESSION_PENDING||result==A733_SESSION_MANAGEMENT||result==A733_SESSION_NETWORK?0u:3u;
    if(result==A733_SESSION_RETAINED||result==A733_SESSION_INVALID)return retain(r);
    if(result==A733_SESSION_BUSY)return publish(r,BOARD_RADIO_PENDING);
    report_progress(r);
    if(r->session.dispatcher.initialized){
        /* A staged owner records every scan result as it arrives: the queue holds one result at a time and applies
         * backpressure, so none is lost. */
        unsigned taken=0;
        int collect=r->stage!=ONLINE;
#if defined(SUNSTONE_A733_OS_SD_WRITE) && defined(SUNSTONE_A733_OS_RADIO_SCAN) && defined(SUNSTONE_A733_RADIO_IRQ)
        collect|=live_survey!=NULL;
#endif
        while(collect&&
            a733_radio_session_take_event(&r->session,&r->startup_event)){
            taken=1;
#if defined(SUNSTONE_A733_OS_SD_WRITE) && defined(SUNSTONE_A733_OS_RADIO_SCAN) && defined(SUNSTONE_A733_RADIO_IRQ)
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
#ifdef SUNSTONE_A733_RADIO_IRQ
        /* A full queue pauses the transport's receive loop at the next event record. Taking an event frees the slot
         * that record waits for, so the pass publishes ready work; without it the owner sleeps to the command deadline. */
        if(taken&&r->session.transport.cursor<r->session.transport.rx_bytes)r->event_ready=1;
#else
        (void)taken;
#endif
        if(a733_radio_session_take_record(&r->session,&r->diagnostic)&&
            r->diagnostic_records!=UINT64_MAX)++r->diagnostic_records;
    }
#ifdef SUNSTONE_A733_RADIO_IRQ
    if(r->session.netdev.initialized&&!r->session.netdev.failed)owner_serve(r);
    owner_calls(r,r->stage==ONLINE&&result==A733_SESSION_NETWORK&&!r->session.netdev.link_lost);
#endif
    if(r->recover)return recover_poll(r,now,result);
    if(r->stage==ONLINE&&!r->address_offline){
#ifdef SUNSTONE_RADIO_TEST_REASSOCIATE
        if(atomic_load_explicit(&r->reassoc_trigger,memory_order_acquire)==1u){
            atomic_store_explicit(&r->reassoc_trigger,2u,memory_order_release);
            (void)a733_radio_session_link_down(&r->session);
        }
#endif
        if(r->session.netdev.initialized&&r->session.netdev.link_lost){
#if defined(SUNSTONE_A733_OS_SD_WRITE) && defined(SUNSTONE_A733_OS_RADIO_SCAN) && defined(SUNSTONE_A733_RADIO_IRQ)
            /* The survey must consume its completion before recovery uses the scanner. */
            if(live_survey)return publish(r,BOARD_RADIO_PENDING);
#endif
            recover_begin(r,now);
            return recover_poll(r,now,result);
        }
#ifdef SUNSTONE_A733_RADIO_IRQ
        if(r->recover_count&&!r->recover_restored_us&&r->session.netdev.initialized&&
            net_address(r->session.netdev.net)){
            r->recover_restored_us=now;
            if(r->config.network.clients[0])xTaskNotifyGive(r->config.network.clients[0]);
        }
#endif
    }
    if(r->stage==ONLINE&&r->config.address)return address_poll(r,now);
    if(r->stage==ONLINE){
#ifdef SUNSTONE_A733_RADIO_IRQ
        return publish(r,result==A733_SESSION_NETWORK&&net_address(r->session.netdev.net)?
            BOARD_RADIO_NETWORK:BOARD_RADIO_PENDING);
#endif
    }
    if(result==A733_SESSION_ENUMERATED){
        /* Enumeration-only session: the card is enumerated and borrowed; this is its end state. */
        r->stage=SCANNED;report_progress(r);return publish(r,BOARD_RADIO_SCANNED);
    }
    if(result!=A733_SESSION_MANAGEMENT)return publish(r,BOARD_RADIO_PENDING);
    if(now>=r->session.deadline)return retain(r);
    if(r->stage==SCANNED)return publish(r,BOARD_RADIO_SCANNED);
    if(r->stage==STARTING&&r->config.report_memory.allocate&&!r->scan_started){
#if defined(SUNSTONE_A733_OS_SD_WRITE) && defined(SUNSTONE_A733_OS_RADIO_SCAN)
        if(r->config.associate&&os_wifi_card_loading())return publish(r,BOARD_RADIO_PENDING);
#endif
        /* No configured network: no scan; recovery idles until one is joined. */
        if(r->config.associate&&!station_configured())return acquire_retry(r,now,result,RETRY_NETWORK);
        uint64_t deadline=bounded_deadline(r,now,r->config.scan_timeout_us);
        if(a733_radio_session_scan(&r->session,deadline)){
            r->scan_started=1;r->operation_deadline=deadline;r->stage=SCANNING;
        }
    }else if(r->stage==SCANNING){
        if(now>=r->operation_deadline)return retain(r);
        struct aic8800_wifi_scan_summary summary;
        if(a733_radio_session_take_scan(&r->session,&summary)){
            a733_radio_report_scan_done(&r->report,summary.reported_results);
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
        if(a733_radio_session_connect(&r->session,&r->config.target,deadline)){
            r->operation_deadline=deadline;r->stage=CONNECTING;r->assoc.stage=3;r->assoc.ms_connect=(uint32_t)(now/1000u)&0xffffu;
        }
    }else if(r->stage==STARTING){
        if(entropy!=A733_RADIO_ENTROPY_READY)return publish(r,BOARD_RADIO_PENDING);
        uint64_t deadline=bounded_deadline(r,now,r->config.association_timeout_us);
        if(a733_radio_session_connect(&r->session,&r->config.target,deadline)){
            r->operation_deadline=deadline;r->stage=CONNECTING;
        }
    }else if(r->stage==CONNECTING){
        if(now>=r->operation_deadline)return retain(r);
        if(r->session.wifi.link==AIC8800_WIFI_SECURITY_PENDING){
            uint64_t deadline=bounded_deadline(r,now,r->config.security_timeout_us);
            if(a733_radio_session_start_security(&r->session,&r->config.security,deadline)){
                r->operation_deadline=deadline;r->stage=SECURING;r->assoc.stage=5;
                if(r->config.associate)wipe_pmk(r);
            }
        }else if(r->session.wifi.link==AIC8800_WIFI_LINK_DOWN){
            /* The access point refused the connection. */
            if(r->session.wifi.state!=AIC8800_WIFI_READY)return publish(r,BOARD_RADIO_PENDING);
            if(r->config.associate)wipe_pmk(r);
            return acquire_retry(r,now,result,RETRY_CONNECT);
        }else if(r->session.wifi.link!=AIC8800_WIFI_CONNECTING)return retain(r);
        if(r->session.wifi.link==AIC8800_WIFI_SECURITY_PENDING&&r->assoc.stage<4)r->assoc.stage=4;
    }else if(r->stage==SECURING){
        if(r->session.supplicant.state==AIC8800_SUPPLICANT_FAULT||(r->address_started&&now>=r->operation_deadline)){
            if(r->address_started)address_record(r,now>=r->operation_deadline?AIC8800_ADDRESS_DEADLINE:0u);
            return retain(r);
        }
        /* The handshake failed (its bound, the supplicant's failure, or the access point's disconnection, which is how
         * a wrong passphrase ends), or the link went before the network started. */
        const int authorized=r->session.wifi.link==AIC8800_WIFI_SECURED&&
            r->session.supplicant.state==AIC8800_SUPPLICANT_AUTHORIZED;
        if(!authorized&&(now>=r->operation_deadline||r->session.supplicant.state==AIC8800_SUPPLICANT_FAILED||
           (r->session.wifi.link!=AIC8800_WIFI_SECURITY_PENDING&&r->session.wifi.link!=AIC8800_WIFI_SECURED)))
            return acquire_retry(r,now,result,r->address_started?RETRY_LINK:RETRY_AUTH);
        if(authorized){r->conn_failures=0;r->auth_failures=0;}
        if(r->config.associate){
            if(r->session.wifi.link==AIC8800_WIFI_SECURED&&r->session.supplicant.state==AIC8800_SUPPLICANT_AUTHORIZED){
                /* Authorized. The trace keeps the slowest confirmation. Without the address stage this is the end. */
                if(r->assoc.stage<6){
                    r->assoc.stage=6;r->assoc.ms_authorized=(uint32_t)(now/1000u)&0xffffu;
#ifdef SUNSTONE_RADIO_CEILING
                    /* The measurement's origin is the handshake's end; the credit indications are kept from here. */
                    aic8800_ceiling_start(&ceiling,sunstone_deadline_now_us);
                    if(r->session.transport.data)r->session.transport.data->ceiling=&ceiling;
#endif
                    if(r->config.report_memory.allocate){struct aic8800_transport_trace trace;capture_trace(r,&trace);
                        a733_radio_report_trace(&r->report,&trace);}
                    wipe_pmk(r);
                }
                if(!r->config.address){r->stage=SCANNED;report_progress(r);return publish(r,BOARD_RADIO_SCANNED);}
                /* The address stage's bound runs from here: the network's start, the lease, the resolve and the fence. The
                 * data stage's bound is the startup deadline; the runtime lease renews inside it. */
                if(!r->address_started){
                    r->address_started=1;r->operation_deadline=r->config.data?r->config.startup_deadline_us:
                        r->config.serve?serve_bound(r):bounded_deadline(r,now,r->config.address_timeout_us);
                }
                /* The network attaches once the transport is idle and the owner holds the words for the network's
                 * secret; until then each pass tries again. */
                address_refill(r);
#if defined(SUNSTONE_RADIO_CEILING)&&CEILING_HOLD_US
                /* The network's start waits CEILING_HOLD_US after the handshake (aic8800_ceiling.h). */
                if(aic8800_ceiling_us(&ceiling)<CEILING_HOLD_US){
                    r->sample_due=ceiling.origin_us+CEILING_HOLD_US; /* the owner's wake at the hold's end */
                    return publish(r,BOARD_RADIO_PENDING);
                }
                r->sample_due=0;
#endif
                if(atomic_load_explicit(&r->net_random_put,memory_order_relaxed)-
                   atomic_load_explicit(&r->net_random_take,memory_order_acquire)>=ADDRESS_START_WORDS&&
                   a733_radio_session_start_network(&r->session,&r->config.network)){
                    r->stage=ONLINE;atomic_store_explicit(&r->network_started,1,memory_order_release);
#ifdef SUNSTONE_RADIO_CEILING
                    ceiling.head.network_us=aic8800_ceiling_us(&ceiling);
#endif
#ifdef SUNSTONE_A733_RADIO_IRQ
                    xTaskNotifyGive(r->config.network.clients[0]);
#endif
                }
            }
        }else if(r->session.wifi.link==AIC8800_WIFI_SECURED&&
            r->session.supplicant.state==AIC8800_SUPPLICANT_AUTHORIZED&&
            a733_radio_session_start_network(&r->session,&r->config.network)){
            r->stage=ONLINE;atomic_store_explicit(&r->network_started,1,memory_order_release);
#ifdef SUNSTONE_A733_RADIO_IRQ
            if(r->config.network.clients[0])xTaskNotifyGive(r->config.network.clients[0]);
#endif
        }
    }
    return r->session.fault?retain(r):publish(r,BOARD_RADIO_PENDING);
}
uint64_t board_radio_completed_transfers(const struct board_radio *r)
{
    if(!r||r->self!=r||!r->constructed||atomic_load_explicit(&r->failed,memory_order_acquire)||
        (atomic_load_explicit(r->config.recovery_state,memory_order_acquire)&4))return 0;
    uint64_t count=atomic_load_explicit(&r->completed_transfers,memory_order_acquire);
    return atomic_load_explicit(&r->failed,memory_order_acquire)||
        (atomic_load_explicit(r->config.recovery_state,memory_order_acquire)&4)?0:count;
}
int board_radio_watchdog(struct board_radio *r,uint64_t *progress,uint64_t *deadline)
{
    if(!r||r->self!=r||!r->constructed||!progress||!deadline||
        !a733_ranges_disjoint(r,sizeof(*r),progress,sizeof(*progress))||!a733_ranges_disjoint(r,sizeof(*r),deadline,sizeof(*deadline)))return -1;
    if(!a733_ranges_disjoint(progress,sizeof(*progress),deadline,sizeof(*deadline)))return -1;
    if(atomic_load_explicit(&r->failed,memory_order_acquire)||
        (atomic_load_explicit(r->config.recovery_state,memory_order_acquire)&4))return -1;
    unsigned unlocked=0;
    if(!atomic_compare_exchange_strong_explicit(&r->snapshot_busy,&unlocked,1,memory_order_acquire,memory_order_relaxed))return 0;
    uint64_t p=atomic_load_explicit(&r->completed_transfers,memory_order_relaxed);
    uint64_t d=atomic_load_explicit(&r->watchdog_deadline,memory_order_relaxed);
    atomic_store_explicit(&r->snapshot_busy,0,memory_order_release);
    if(atomic_load_explicit(&r->failed,memory_order_acquire)||
        (atomic_load_explicit(r->config.recovery_state,memory_order_acquire)&4))return -1;
    if(!p||!d)return 0;*progress=p;*deadline=d;return 1;
}
static int evidence(const uint8_t bytes[32])
{unsigned value=0;for(unsigned i=0;i<32;++i)value|=bytes[i];return value!=0;}
static int ce_now(void *cookie,uint64_t *now)
{struct board_radio_ce_provider *p=cookie;return a733_counter_clock_now(&p->shared->counter,now);}
static int ce_enter(void *cookie,uint64_t deadline)
{struct board_radio_ce_provider *p=cookie;return a733_platform_lock_enter(&p->shared->locks,A733_PLATFORM_REGISTER_LOCK,deadline);}
static void ce_leave(void *cookie)
{struct board_radio_ce_provider *p=cookie;a733_platform_lock_leave(&p->shared->locks,A733_PLATFORM_REGISTER_LOCK);}
static void ce_retain(void *cookie)
{struct board_radio_ce_provider *p=cookie;(void)a733_platform_lock_retain(&p->shared->locks,A733_PLATFORM_REGISTER_LOCK);}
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
static int ce_authorize(void *cookie,const struct a733_ce_config *c,const struct a733_clock_token *t,
    const struct a733_ce_memory *memory)
{
    struct board_radio_ce_provider *p=cookie;
    const struct board_radio_profile *f=p->profile;
    if(!p->used||!f->ce_authority||!f->secure_ce_authority||!evidence(f->ce_evidence)||
        !p->source||p->source->engine!=&p->source->owned_session||
        memory!=p->source->engine->controller.memory||t->id!=p->token.id||
        t->owner!=p->token.owner||t->shared!=p->token.shared||t->exclusive!=p->token.exclusive||
        c->owner!=f->ce.owner||c->handoff!=f->ce.handoff||c->profile!=A733_CE_TRNG_ONLY||
        c->health_profile!=f->ce.health_profile||c->configure_health)return 0;
    for(unsigned i=0;i<4;++i)if(c->health[i]!=f->ce.health[i])return 0;
    for(unsigned i=0;i<3;++i)if(c->fabric[i]!=f->ce.fabric[i]||c->fabric_hz[i]!=f->ce.fabric_hz[i])return 0;
    return 1;
}
static int entropy_qualified(void *cookie,const struct a733_ce_session *engine,uint64_t record)
{
    struct board_radio_ce_provider *p=cookie;const struct board_radio_profile *f=p->profile;
    return p->used&&p->source&&engine==p->source->engine&&engine==&p->source->owned_session&&
        record==f->entropy_record&&record&&f->characterization_record&&f->startup_test_record&&
        f->health_enable_epoch&&evidence(f->entropy_evidence)&&engine->binding.token.id==p->token.id&&
        engine->binding.config.health_profile==f->ce.health_profile&&!f->ce.configure_health;
}
static int radio_authorize(void *cookie,const struct a733_radio_platform_config *c,const struct a733_clock_token *token)
{
    struct board_radio_ce_provider *p=cookie;const struct board_radio_profile *f=p->profile;
    return p->used&&f->platform_authority&&evidence(f->platform_evidence)&&
        token->owner==f->platform.owner&&memcmp(c,&f->platform,sizeof(*c))==0;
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
/* A scan-only profile (version 7) needs no entropy qualification, crypto engine,
 * credential or TCP exchange, and association_timeout_us bounds its scan. Every
 * other field keeps its meaning. */
static int startup_profile_valid(const struct board_radio_profile *f,const uint8_t expected[32],
    const struct board_radio_chip_id *id)
{
    unsigned scan=board_radio_profile_scan_only(f);
    if(!f||!expected||!id||
        f->magic!=BOARD_RADIO_PROFILE_MAGIC||(f->version!=BOARD_RADIO_PROFILE_VERSION&&f->version!=BOARD_RADIO_PROFILE_LISTENER_VERSION&&f->version!=BOARD_RADIO_PROFILE_SCAN_VERSION)||f->bytes!=sizeof(*f)||!board_radio_profile_network_valid(f)||
        !f->platform_authority||
        !evidence(f->platform_evidence)||
        !id->secure_read_record)return 0;
    /* A scan-only profile is not bound to one board: the firmware's binding check reads the chip
     * identity from the secure reader, and the profile's own copy is unused. */
    if(!scan&&memcmp(f->chip_id,id->words,sizeof(f->chip_id)))return 0;
    if(scan){
        if(board_radio_stage_associates(board_radio_profile_stage_limit(f))&&
            (!f->refill_timeout_us||!f->security_timeout_us||!f->command_timeout_us))return 0;
        /* The address stage: the network's transmit and queue bounds and the resolve's bound (the lease bounds are
         * checked with the network fields). The resolve and the fence end before the startup deadline. */
        if(board_radio_stage_addresses(board_radio_profile_stage_limit(f))&&
            (!f->tx_timeout_us||!f->queue_timeout_ticks||f->queue_timeout_ticks>(uint32_t)(portMAX_DELAY/2)||
             !f->client_timeout_ticks||f->client_timeout_ticks>(uint32_t)(portMAX_DELAY/2)))return 0;
        if(f->tcp_mode||!f->association_timeout_us||f->startup_deadline_us<f->bootstrap_deadline_us||
            f->startup_deadline_us>f->platform.lifetime_deadline_us)return 0;
    }else if(!f->ce_authority||!f->secure_ce_authority||
        !evidence(f->ce_evidence)||!evidence(f->entropy_evidence)||
        !f->entropy_record||!f->characterization_record||!f->startup_test_record||!f->health_enable_epoch||
        f->ce.configure_health||f->ce.profile!=A733_CE_TRNG_ONLY||
        !f->peer_port||!f->request_bytes||f->request_bytes>sizeof(f->request)||
        !f->response_bytes||f->response_bytes>sizeof(f->response)||!f->client_timeout_ticks||
        f->client_timeout_ticks>(uint32_t)(portMAX_DELAY/2)||
        f->client_deadline_us<=f->startup_deadline_us||f->client_deadline_us>f->platform.lifetime_deadline_us)return 0;
    uint8_t actual[32];storage_digest_bytes(f,sizeof(*f),actual);
    if(memcmp(actual,expected,sizeof(actual)))return 0;
    for(unsigned i=0;i<4;++i){
        if(f->firmware_address[i]<UINT64_C(0x43010000)||f->firmware_address[i]>=UINT64_C(0x43100000)||
            !f->firmware_bytes[i]||f->firmware_bytes[i]>UINT64_C(0x43100000)-f->firmware_address[i])return 0;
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
        owner==client||!recovery_state||xTaskGetSchedulerState()!=taskSCHEDULER_NOT_STARTED||
        !startup_profile_valid(f,expected,id)||!a733_ranges_disjoint(r,sizeof(*r),providers,provider_bytes)||
        !a733_ranges_disjoint(r,sizeof(*r),f,sizeof(*f)))return 0;
    if(board_radio_profile_scan_only(f)){
        /* Scan-only: no crypto engine or entropy source is built, and the first-run guard is asked for
         * until the supply route is confirmed on the board. */
        p->used=1;p->shared=shared;p->profile=f;
        struct board_radio_config sc={.shared=shared,.platform=f->platform,.chip_id=id,.recovery_state=recovery_state,
            .network={.bootstrap=owner,.clients={client}},
            .admit=SS_STACK_BIND(a733_radio_platform_native.admit, radio_authorize),.admission_context=p,.startup_deadline_us=f->startup_deadline_us,
            .scan_only=1,.first_run_guard=1,.scan_timeout_us=f->association_timeout_us,
            .associate=board_radio_stage_associates(board_radio_profile_stage_limit(f)),
            .connect_timeout_us=f->refill_timeout_us,.security_timeout_us=f->security_timeout_us,
            .address=board_radio_stage_addresses(board_radio_profile_stage_limit(f)),
            .address_timeout_us=(uint64_t)f->client_timeout_ticks*(1000000u/configTICK_RATE_HZ)+ADDRESS_FENCE_BOUND_US,
            .resolve_name=address_name,.resolve_bytes=sizeof(address_name)-1u,
            .data=board_radio_profile_stage_limit(f)==BOARD_RADIO_STAGE_DATA,
            .data_request=data_request,.data_request_bytes=sizeof(data_request)-1u,.data_body_bytes=DATA_BODY_BYTES,
            .lan=board_radio_profile_stage_limit(f)==BOARD_RADIO_STAGE_DATA,
            .serve=board_radio_profile_stage_limit(f)==BOARD_RADIO_STAGE_SERVE,
            .resolve_timeout=(TickType_t)f->client_timeout_ticks,
            .enumeration_only=board_radio_profile_stage_limit(f)!=BOARD_RADIO_STAGE_SCAN&&
                !board_radio_stage_associates(board_radio_profile_stage_limit(f)),
            .security={.entropy=SS_STACK_BIND(aic8800_supplicant_config.entropy, os_ce_entropy_bytes),.entropy_record=f->platform_authority,.beacon_record=f->platform_authority,
                .ticks_per_second=1000000,.command_timeout=f->command_timeout_us,.key_mgmt=AIC8800_SUPPLICANT_PSK},
            .four_bit=board_radio_profile_stage_limit(f)==BOARD_RADIO_STAGE_FIRMWARE, /* the firmware upload needs 4 bits at 25 MHz */
            .report_memory={SS_STACK_BIND(a733_radio_allocator.allocate, report_allocate),
                SS_STACK_BIND(a733_radio_allocator.release, report_release),NULL}};
        sc.session=(struct a733_radio_session_config){.owner_task=owner,.owner=f->session_owner,
            .bootstrap_deadline=f->bootstrap_deadline_us,.runtime_lease_us=f->runtime_lease_us,
            .renew_margin_us=f->renew_margin_us,.proof_us=BOARD_RADIO_POLL_BUDGET_US,.transport=f->transport,.bootstrap=f->bootstrap,
            .firmware={.identity=f->radio_identity,.profile=1,.table_bursts=1,
                .bluetooth_baud=bluetooth_boot_baud()},
            .runtime={.binding_timeout=f->binding_timeout_us},.wifi=wifi_config(f),
            .enumeration_only=sc.enumeration_only,
            .identity_only=board_radio_profile_stage_limit(f)>=BOARD_RADIO_STAGE_IDENTITY&&
                !board_radio_stage_associates(board_radio_profile_stage_limit(f)),
            .firmware_only=board_radio_profile_stage_limit(f)==BOARD_RADIO_STAGE_FIRMWARE};
#ifdef SUNSTONE_RADIO_TEST_TABLE_BURSTS
        sc.session.firmware.table_verify=1;
#endif
        if(sc.data){sc.resolve_name=data_name;sc.resolve_bytes=sizeof(data_name)-1u;}
        for(unsigned i=0;i<4;++i)sc.session.firmware.blobs[i]=(struct aic8800_firmware_blob){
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
    p->used=1;p->shared=shared;p->profile=f;p->source=&r->ce_source;
    p->pool_mutex=xSemaphoreCreateMutexStatic(&p->mutex_storage);
    if(!p->pool_mutex)return 0;
    a733_clock_mask_t stable=A733_CLOCK_PERI0|A733_CLOCK_REF|A733_CLOCK_OSC|A733_CLOCK_FABRIC|A733_CLOCK_RC16M;
    if(a733_clock_acquire(&shared->clocks,f->ce.owner,stable,A733_CLOCK_CE,f->ce.deadline_us,&p->token)!=A733_CLOCK_OK)return 0;
    struct a733_ce_ops ops={.now_us=SS_STACK_BIND(a733_ce_ops.now_us, ce_now),.authorize=SS_STACK_BIND(a733_ce_ops.authorize, ce_authorize),.enter=SS_STACK_BIND(a733_ce_ops.enter, ce_enter),.leave=SS_STACK_BIND(a733_ce_ops.leave, ce_leave),.retain=SS_STACK_BIND(a733_ce_ops.retain, ce_retain),
        .read=a733_ce_native_read,.write=a733_ce_native_write,.sync=a733_ce_native_sync};
    if(xSemaphoreTake(p->pool_mutex,0)!=pdTRUE)return 0;
    int bound=a733_ce_entropy_native_init(&r->ce_source,&f->ce,&ops,p,&shared->clocks,&p->token);
    BaseType_t released=xSemaphoreGive(p->pool_mutex);
    if(!bound||released!=pdTRUE)return 0;
    struct board_radio_config c={.shared=shared,.platform=f->platform,.chip_id=id,.recovery_state=recovery_state,
        .admit=SS_STACK_BIND(a733_radio_platform_native.admit, radio_authorize),.admission_context=p,
        .entropy={.source=&r->ce_source,.owner=owner,.pool_mutex=p->pool_mutex,.clock=&shared->counter,
            .qualification_record=f->entropy_record,.request_timeout_us=f->refill_timeout_us,
            .provider_state=providers,.provider_bytes=provider_bytes,.qualified=entropy_qualified,
            .qualification_context=p,.qualification_bytes=sizeof(*p)},
        .target=f->target,.startup_deadline_us=f->startup_deadline_us,
        .association_timeout_us=f->association_timeout_us,.security_timeout_us=f->security_timeout_us};
    c.session=(struct a733_radio_session_config){.owner_task=owner,.owner=f->session_owner,
        .bootstrap_deadline=f->bootstrap_deadline_us,.runtime_lease_us=f->runtime_lease_us,
        .renew_margin_us=f->renew_margin_us,.proof_us=BOARD_RADIO_POLL_BUDGET_US,.transport=f->transport,.bootstrap=f->bootstrap,
        .firmware={.identity=f->radio_identity,.profile=1,.bluetooth_baud=bluetooth_boot_baud()},
        .runtime={.binding_timeout=f->binding_timeout_us},.wifi=wifi_config(f)};
    for(unsigned i=0;i<4;++i)c.session.firmware.blobs[i]=(struct aic8800_firmware_blob){
        (const uint8_t *)(uintptr_t)f->firmware_address[i],(size_t)f->firmware_bytes[i]};
    c.security=(struct aic8800_supplicant_config){.entropy_record=f->entropy_record,
        .beacon_record=f->target.beacon_evidence,.ticks_per_second=1000000,.command_timeout=f->command_timeout_us,
        .ap_rsn_bytes=f->ap_rsn_bytes};
    memcpy(c.security.pmk,f->pmk,sizeof(f->pmk));memcpy(c.security.ap_rsn,f->ap_rsn,sizeof(f->ap_rsn));
    c.network=(struct sunstone_net_config){.bootstrap=owner,.clients={client},.network={
        .entropy_record=f->entropy_record,.tx_timeout=f->tx_timeout_us,
        .dhcp=f->network_dhcp,.address_timeout=(TickType_t)f->address_timeout_ticks}};
    memcpy(c.network.network.address,f->address,4);memcpy(c.network.network.netmask,f->netmask,4);
    memcpy(c.network.network.gateway,f->gateway,4);
    if(!board_radio_init(r,&c))return 0;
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
#ifdef SUNSTONE_A733_RADIO_IRQ
/* The client's exchanges, which need the network task. */
static uint32_t elapsed_us(uint64_t from,uint64_t to){return to<=from?0u:to-from>UINT32_MAX?UINT32_MAX:(uint32_t)(to-from);}
/* The data stage's exchange has ended: the peer's address is erased and the owner is woken. */
static void data_finish(struct board_radio *r)
{
    volatile uint8_t *peer=r->data_peer,*local=r->lan_peer;for(unsigned i=0;i<4;++i)peer[i]=local[i]=0;
    {volatile uint8_t *asked=r->net_q.address;for(unsigned i=0;i<4;++i)asked[i]=0;*(volatile uint32_t *)&r->net_addr=0;}
    r->data.step=6;atomic_store_explicit(&r->data_window,2,memory_order_release);
    atomic_store_explicit(&r->lan_phase,5,memory_order_release); /* the phases end */
    atomic_store_explicit(&r->data_done,1,memory_order_release);
    xTaskNotifyGive(r->events.owner); /* wakes the owner */
}
/* Response bytes: the header through its blank line, whose first line must be "HTTP/1.x 200", then the body, counted. */
static void data_received(struct board_radio *r,const uint8_t *p,unsigned n,uint64_t now)
{
    struct a733_radio_data *d=&r->data;
    if(!d->receives++){d->us_first=elapsed_us(r->data_at,now);r->data_first=now;r->data_sample_ms=0;}
    unsigned i=0;
    for(;i<n&&r->data_match<4;++i){
        if(d->header_bytes<sizeof(r->data_head))r->data_head[d->header_bytes]=p[i];
        ++d->header_bytes;
        r->data_match=p[i]=="\r\n\r\n"[r->data_match]?r->data_match+1u:p[i]=='\r'?1u:0u;
        if(r->data_match<4)continue;
        const uint8_t *h=r->data_head;
        if(d->header_bytes<sizeof(r->data_head)||memcmp(h,"HTTP/1.",7)||h[8]!=' '||h[9]<'0'||h[9]>'9'||h[10]<'0'||
           h[10]>'9'||h[11]<'0'||h[11]>'9'){d->flags|=A733_RADIO_DATA_MALFORMED;break;}
        d->status=(uint16_t)((h[9]-'0')*100+(h[10]-'0')*10+(h[11]-'0'));
        if(d->status!=200){d->flags|=A733_RADIO_DATA_STATUS;break;}
    }
    if(d->flags&(A733_RADIO_DATA_MALFORMED|A733_RADIO_DATA_STATUS)){r->data_step=5;return;}
    if(n-i>r->config.data_body_bytes-d->body_bytes){d->flags|=A733_RADIO_DATA_EXCESS;r->data_step=5;return;}
    d->body_bytes+=n-i;
#ifdef SUNSTONE_RADIO_TEST_REASSOCIATE
    /* Once 64 KiB has arrived on the first transfer, trigger a self-caused firmware disconnect
     * so the board exercises link teardown, key removal, reassociation, fresh DHCP/DNS and a second transfer. */
    if(!r->reassoc_done&&r->data_match==4&&d->body_bytes>=65536u&&
        !atomic_load_explicit(&r->reassoc_trigger,memory_order_relaxed)){
        atomic_store_explicit(&r->reassoc_trigger,1u,memory_order_release);
        xTaskNotifyGive(r->events.owner);
    }
#endif
    /* The body received by each 100 ms from the first byte, for the rate after the sender's start. */
    const uint32_t ms=elapsed_us(r->data_first,now)/1000u;
    if(r->timeline&&ms>=r->data_sample_ms){
        radio_timeline_list(r->timeline,RADIO_TL_DATA_BYTES,0,ms,d->body_bytes);r->data_sample_ms=ms-ms%100u+100u;}
    if(r->data_match==4&&d->body_bytes==r->config.data_body_bytes){d->us_body=elapsed_us(r->data_first,now);r->data_step=5;
        if(r->timeline)radio_timeline_list(r->timeline,RADIO_TL_DATA_BYTES,1,ms,d->body_bytes);}
}
/* One reply of the exchange. A failed reply ends it, through the close when a socket is open. */
static void data_reply(struct board_radio *r,const struct sunstone_net_reply *reply,uint64_t now)
{
    struct a733_radio_data *d=&r->data;
#ifdef SUNSTONE_RADIO_TEST_REASSOCIATE
    if(!r->reassoc_done&&atomic_load_explicit(&r->reassoc_trigger,memory_order_acquire)==2u&&
        reply->ticket==r->client_ticket&&reply->result==SUNSTONE_NET_LINK_LOST){
        r->reassoc_done=1;r->data_step=r->data_handle?5u:7u;return;
    }
    if(r->data_step==7){
        if(reply->ticket!=r->client_ticket||reply->result!=SUNSTONE_NET_OK){
            if(reply->result==SUNSTONE_NET_LINK_LOST)return; /* still recovering */
            if(!d->result){d->result=reply->ticket!=r->client_ticket?0xffu:(uint8_t)(reply->result+1u);d->stack_result=reply->stack_result;}
            r->data_step=6u;return;
        }
        memcpy(r->data_peer,reply->address,4);
        r->data_at=r->recover_started_us;r->data_step=1u;return;
    }
#endif
    if(reply->ticket!=r->client_ticket||reply->result!=SUNSTONE_NET_OK){
        if(!d->result){d->result=reply->ticket!=r->client_ticket?0xffu:(uint8_t)(reply->result+1u);d->stack_result=reply->stack_result;}
        if(r->data_step==5)r->data_handle=0; /* a failed close ends the exchange */
        r->data_step=r->data_handle?5u:6u;return;
    }
    switch(r->data_step){
    case 1:r->data_handle=reply->handle;r->data_step=2;break;
    case 2:d->us_connect=elapsed_us(r->data_at,now);r->data_step=3;break;
    case 3:{unsigned left=r->config.data_request_bytes-r->data_sent;
        r->data_sent+=reply->stack_result>0&&(unsigned)reply->stack_result<left?(unsigned)reply->stack_result:left;
        /* The response is the download phase (3), timed and loaded by the owner as the local exchange's is. */
        if(r->data_sent==r->config.data_request_bytes){r->data_step=4;atomic_store_explicit(&r->lan_phase,3,memory_order_release);}
        break;}
    case 4:data_received(r,reply->payload,reply->bytes<=SUNSTONE_NET_BYTES?reply->bytes:SUNSTONE_NET_BYTES,now);break;
    default:
        r->data_handle=0;
#ifdef SUNSTONE_RADIO_TEST_REASSOCIATE
        if(r->reassoc_done==1){
            r->reassoc_done=2;r->data_sent=0;r->data_match=0;d->header_bytes=0;d->body_bytes=0;d->receives=0;
            r->data_sample_ms=0;
            atomic_store_explicit(&r->lan_phase,0,memory_order_release);
            r->data_step=7u;break;
        }
#endif
        r->data_step=6;
        if(!d->result&&!(d->flags&(uint16_t)~(A733_RADIO_DATA_ASKED|A733_RADIO_DATA_HEARD))&&r->data_match==4&&
           d->body_bytes==r->config.data_body_bytes)d->flags|=A733_RADIO_DATA_COMPLETE;
        break;
    }
}
/* The next request of the exchange, each bounded by the client's end: the startup deadline less the close's and the
 * fence's bounds. A bound passed before a request closes the socket or ends the exchange. */
static void data_submit(struct board_radio *r)
{
    uint64_t end=r->config.startup_deadline_us-DATA_CLOSE_BOUND_US-ADDRESS_FENCE_BOUND_US,now;
    if(!a733_counter_clock_now(&r->config.shared->counter,&now))now=end;
    if(r->data_step<5&&now>=end){r->data.flags|=A733_RADIO_DATA_DEADLINE;r->data_step=r->data_handle?5u:6u;}
#ifdef SUNSTONE_RADIO_TEST_REASSOCIATE
    if(r->data_step==7){
        if(now>=end){r->data.flags|=A733_RADIO_DATA_DEADLINE;r->data_step=6u;}
        else if(r->recover||!r->recover_count||!r->recover_restored_us){r->lan_until=now+50000u;return;}
        else{
            r->lan_until=0;
            const uint64_t tick_us=1000000u/configTICK_RATE_HZ;
            struct sunstone_net_request q={.operation=SUNSTONE_NET_RESOLVE,
                .timeout=(TickType_t)((end-now)/tick_us?(end-now)/tick_us:1u),
                .bytes=(uint16_t)r->config.resolve_bytes};
            memcpy(q.payload,r->config.resolve_name,r->config.resolve_bytes);
            uint64_t ticket;int submitted=task_submit(r,&q,&ticket);
            r->client_retry=!submitted;
            if(submitted){r->client_ticket=ticket;r->client_pending=1;}
            return;
        }
    }
#endif
    if(r->data_step>=6){data_finish(r);return;}
    const uint64_t tick_us=1000000u/configTICK_RATE_HZ;
    struct sunstone_net_request q={.handle=r->data_handle,.port=DATA_PORT,
        .timeout=(TickType_t)(r->data_step==5?DATA_CLOSE_BOUND_US/tick_us:(end-now)/tick_us?(end-now)/tick_us:1u)};
    switch(r->data_step){
    case 1:q.operation=SUNSTONE_NET_OPEN_TCP;q.port=0;break;
    case 2:q.operation=SUNSTONE_NET_CONNECT;memcpy(q.address,r->data_peer,4);break;
    case 3:q.operation=SUNSTONE_NET_SEND;q.bytes=(uint16_t)(r->config.data_request_bytes-r->data_sent);
        memcpy(q.payload,r->config.data_request+r->data_sent,q.bytes);break;
    case 4:q.operation=SUNSTONE_NET_RECEIVE;q.bytes=SUNSTONE_NET_BYTES;break;
    default:q.operation=SUNSTONE_NET_CLOSE;break;
    }
    uint64_t ticket;int submitted=task_submit(r,&q,&ticket);
    volatile uint8_t *copy=q.address;for(unsigned i=0;i<4;++i)copy[i]=0;
    r->client_retry=!submitted;
    if(!submitted)return;
    r->client_ticket=ticket;r->client_pending=1;r->data.step=(uint8_t)r->data_step;
#ifdef SUNSTONE_RADIO_TEST_REASSOCIATE
    if(!r->reassoc_done&&(r->data_step==2||(r->data_step==3&&!r->data_sent)))r->data_at=now;
#else
    if(r->data_step==2||(r->data_step==3&&!r->data_sent))r->data_at=now;
#endif
}
/* The data stage's measurement peer on the local network (tools/lan_peer.py keeps the same constants). The client asks
 * with a UDP broadcast to LAN_PORT and takes the source of the first exact answer as the peer; the address is erased when
 * the exchange ends and never recorded. With no answer after LAN_ATTEMPTS asks it runs the HTTP exchange instead. With an
 * answer it connects to the peer's LAN_PORT over TCP and runs four phases, which the peer times on its own clock:
 * 1. Idle: the client waits for the peer's go message while the peer measures the idle round trip. The message is
 *    LAN_GO_BYTES: 'G' and the upload's duration in milliseconds, little-endian.
 * 2. Upload: zero bytes, as fast as the stack takes them, for the duration the go message names, then one nonzero
 *    byte. A fixed 4 MiB lasted 0.15 to 1 s, too short for a congestion-controlled sender that lost a segment early to
 *    recover, so its rate depended on whether the first flight met a loss. The peer then sends another go message for
 *    the next upload (BOARD_RADIO_LAN_UPLOADS).
 * 3. Download: the peer sends zero bytes for as long as it chooses, then one nonzero byte; the client answers 'D' after
 *    that byte. A fixed 4 MiB lasted 0.2 to 1.4 s, inside the sender's slow start, so its rate depended on when the
 *    first loss fell (12 to 155 Mbit/s with one transport); a duration set by the peer reaches its steady state. The
 *    record's data section and time split cover this phase, so they compare with the HTTP exchange's.
 * 4. Frames: LAN_FRAMES slots at LAN_FRAME_RATE a second from the stream's origin, a camera's frames. Whenever the stack
 *    has taken the previous frame, the client sends the newest frame whose slot has come; a frame whose slot passed while
 *    another was sending is skipped, as a robot drops a stale image. Each frame is LAN_FRAME_BYTES long and begins with a
 *    16-byte header: "SSFR", its slot, the microseconds from the origin to its first send, and the frames skipped so far.
 * The client then closes the socket, and the peer reads the stream's end. */
#define LAN_PORT 41730u
/* Each ask waits this long for the answer. A peer in power save hears a broadcast only after its access point's next
 * DTIM beacon, 102.4 ms times the DTIM period (commonly 1 to 3), and answers at once. */
#define LAN_ANSWER_US 500000u
#define LAN_ATTEMPTS 4u
/* 'G' and the uploads' duration in milliseconds, 16 bits little-endian; the ceiling build's peer sends 'G' alone. */
#ifdef SUNSTONE_RADIO_CEILING
#define LAN_GO_BYTES 1u
#else
#define LAN_GO_BYTES 3u
#endif
/* 100 kB frames at 30 per second are 24 Mbit/s, a compressed camera stream; 150 slots are 5 s. */
#define LAN_FRAME_BYTES 100000u
#define LAN_FRAMES 150u
#define LAN_FRAME_RATE 30u
/* The ask and the answer each carry the run (config.lan_run, little-endian) after the text, so a board pairs only with
 * the peer started for its own run: two boards run at once, and a peer waits through other runs before its own. */
static const char lan_ask[]="sunstone-lan-peer?",lan_answer[]="sunstone-lan-peer!";
#define LAN_NAMED_BYTES (sizeof(lan_ask)-1u+8u)
/* A build may name the peer (SUNSTONE_LAN_PEER in cmake/sunstone-os-core.cmake) for an access point that drops
 * broadcasts between stations; every second ask then goes to that address. */
#ifdef SUNSTONE_LAN_PEER
static const uint8_t lan_named[4]={SUNSTONE_LAN_PEER};
#endif
enum {LAN_OPEN_UDP=1,LAN_ASK,LAN_ANSWER,LAN_CLOSE_UDP,LAN_OPEN,LAN_CONNECT,LAN_GO,LAN_UP,LAN_DOWN,LAN_ACK,LAN_STREAM,LAN_CLOSE,
    LAN_DONE,LAN_STATION,LAN_REPORT,LAN_UP_END};
#ifdef SUNSTONE_RADIO_CEILING
enum {LAN_CEILING_C=LAN_UP_END+1,LAN_CEILING_TX,LAN_CEILING_X,LAN_CEILING_E,LAN_CEILING_REPORT,LAN_CEILING_K};
/* The ceiling build (aic8800_ceiling.h) runs after the peer's 'G': the client sends 'C' and the owner runs the TX
 * measurement; the client then starts the RX measurement and sends 'X', after which the peer sends UDP until it sends 'E'.
 * The client then sends the report (aic8800_ceiling_report) and closes once the peer answers 'K', since a close discards
 * what the socket has not yet sent. */
#endif
/* After each upload: wait for the owner's station statistics (LAN_STATION), then send them to the peer as LAN_REPORT_BYTES:
 * "SSTA", the rate_info and the failed transmissions, little-endian (tools/lan_peer.py). */
#define LAN_REPORT_BYTES 12u
/* Discovery has ended without a peer: the HTTP exchange runs with the resolved address. */
static void lan_fallback(struct board_radio *r)
{
    r->lan_step=0;r->data_step=1;atomic_store_explicit(&r->data_window,1,memory_order_release);
}
static unsigned lan_taken(const struct sunstone_net_reply *reply,unsigned left)
{return reply->stack_result>0&&(unsigned)reply->stack_result<left?(unsigned)reply->stack_result:left;}
/* One reply of the local exchange. During discovery a failure falls back to the HTTP exchange; after it, a failure ends
 * the exchange through the close when a socket is open. */
static void lan_reply(struct board_radio *r,const struct sunstone_net_reply *reply,uint64_t now)
{
    struct a733_radio_data *d=&r->data;const unsigned step=r->lan_step;
    const int ok=reply->ticket==r->client_ticket&&reply->result==SUNSTONE_NET_OK;
    if(step<=LAN_CLOSE_UDP){
        const int found=r->lan_peer[0]|r->lan_peer[1]|r->lan_peer[2]|r->lan_peer[3];
        if(step==LAN_CLOSE_UDP){r->lan_handle=0;if(ok&&found){d->flags|=A733_RADIO_DATA_LOCAL;r->lan_step=LAN_OPEN;}
            else lan_fallback(r);return;}
        if(ok&&step==LAN_OPEN_UDP){r->lan_handle=reply->handle;r->lan_step=LAN_ASK;return;}
        if(ok&&step==LAN_ASK){++r->lan_attempts;d->flags|=A733_RADIO_DATA_ASKED;r->lan_step=LAN_ANSWER;return;}
        if(ok&&step==LAN_ANSWER)d->flags|=A733_RADIO_DATA_HEARD;
        if(ok&&step==LAN_ANSWER&&reply->bytes==LAN_NAMED_BYTES&&!memcmp(reply->payload,lan_answer,sizeof(lan_answer)-1u)&&
           !memcmp(reply->payload+sizeof(lan_answer)-1u,&r->config.lan_run,sizeof(r->config.lan_run))&&
           (reply->address[0]|reply->address[1]|reply->address[2]|reply->address[3])){
            memcpy(r->lan_peer,reply->address,4);r->lan_step=LAN_CLOSE_UDP;return;}
        /* No answer in time, or a datagram that is not the answer: ask again while asks remain. */
        if(step==LAN_ANSWER&&reply->ticket==r->client_ticket&&
           (reply->result==SUNSTONE_NET_TIMEOUT||reply->result==SUNSTONE_NET_OK)&&r->lan_attempts<LAN_ATTEMPTS){
            r->lan_step=LAN_ASK;return;}
        if(r->lan_handle)r->lan_step=LAN_CLOSE_UDP;else lan_fallback(r);
        return;
    }
    if(!ok){
        if(!d->result){d->result=reply->ticket!=r->client_ticket?0xffu:(uint8_t)(reply->result+1u);d->stack_result=reply->stack_result;}
        if(step==LAN_CLOSE)r->lan_handle=0; /* a failed close ends the exchange */
        r->lan_step=r->lan_handle?LAN_CLOSE:LAN_DONE;return;
    }
    switch(step){
    case LAN_OPEN:r->lan_handle=reply->handle;r->lan_step=LAN_CONNECT;break;
    case LAN_CONNECT:d->us_connect=elapsed_us(r->lan_at,now);r->lan_bytes=0;r->lan_step=LAN_GO;break;
    case LAN_GO:{
        /* The go message may arrive in parts. */
        const unsigned n=reply->bytes<LAN_GO_BYTES-r->lan_bytes?reply->bytes:LAN_GO_BYTES-r->lan_bytes;
        memcpy(r->lan_go+r->lan_bytes,reply->payload,n);r->lan_bytes+=n;
        if(r->lan_bytes<LAN_GO_BYTES)break;
        r->lan_bytes=0;
        if(r->lan_go[0]!='G'){d->flags|=A733_RADIO_DATA_MALFORMED;r->lan_step=LAN_CLOSE;break;}
#ifdef SUNSTONE_RADIO_CEILING
        r->lan_step=LAN_CEILING_C;break;}
    case LAN_CEILING_C:
        atomic_store_explicit(&r->lan_phase,1,memory_order_release);
        atomic_store_explicit(&ceiling.mode,CEILING_TX,memory_order_release);xTaskNotifyGive(r->events.owner);
        r->lan_step=LAN_CEILING_TX;break;
    case LAN_CEILING_X:r->lan_step=LAN_CEILING_E;break;
    case LAN_CEILING_E:
        if(reply->bytes!=1u||reply->payload[0]!='E'){d->flags|=A733_RADIO_DATA_MALFORMED;}
        atomic_store_explicit(&ceiling.mode,CEILING_STOP,memory_order_release);xTaskNotifyGive(r->events.owner);
        r->lan_bytes=0;r->lan_step=LAN_CEILING_REPORT;break;
    case LAN_CEILING_REPORT:
        r->lan_bytes+=lan_taken(reply,ceiling.head.bytes-r->lan_bytes);
        if(r->lan_bytes==ceiling.head.bytes)r->lan_step=LAN_CEILING_K;
        break;
    case LAN_CEILING_K:
        if(reply->bytes!=1u||reply->payload[0]!='K')d->flags|=A733_RADIO_DATA_MALFORMED;
        r->lan_step=LAN_CLOSE;break;
#else
        const unsigned ms=(unsigned)r->lan_go[1]|(unsigned)r->lan_go[2]<<8;
        if(!ms){d->flags|=A733_RADIO_DATA_MALFORMED;r->lan_step=LAN_CLOSE;break;}
        r->lan_up_until=now+(uint64_t)ms*1000u;
        r->lan_bytes=0;r->lan_step=LAN_UP;atomic_store_explicit(&r->sampling,1,memory_order_release);
        atomic_store_explicit(&r->lan_phase,r->lan_round<2u?r->lan_round+1u:2u,memory_order_release);break;}
#endif
    case LAN_UP:
        r->lan_bytes+=lan_taken(reply,UINT32_MAX-r->lan_bytes);
        if(now>=r->lan_up_until)r->lan_step=LAN_UP_END;
        break;
    case LAN_UP_END:
        if(reply->stack_result<1)break; /* the end byte again */
        r->lan_bytes=0;++r->lan_round;r->lan_step=LAN_STATION;
        atomic_store_explicit(&r->station_wanted,r->lan_round,memory_order_release);xTaskNotifyGive(r->events.owner);
        break;
    case LAN_REPORT:
        if(r->lan_round<LAN_UPLOADS){r->lan_step=LAN_GO;break;}
        r->data_at=now;r->lan_step=LAN_DOWN;atomic_store_explicit(&r->data_window,1,memory_order_release);break;
    case LAN_DOWN:{
        const unsigned n=reply->bytes<=SUNSTONE_NET_BYTES?reply->bytes:SUNSTONE_NET_BYTES;
        if(n>UINT32_MAX-r->lan_bytes){d->flags|=A733_RADIO_DATA_EXCESS;r->lan_step=LAN_CLOSE;break;}
        if(n&&!d->receives++){d->us_first=elapsed_us(r->data_at,now);r->data_first=now;
            atomic_store_explicit(&r->lan_phase,3,memory_order_release);}
        r->lan_bytes+=n;d->body_bytes=r->lan_bytes;
        if(n&&reply->payload[n-1u]){
            d->us_body=elapsed_us(r->data_first,now);r->lan_step=LAN_ACK;
            atomic_store_explicit(&r->data_window,2,memory_order_release);}
        break;}
    case LAN_ACK:atomic_store_explicit(&r->lan_phase,4,memory_order_release);r->lan_origin=now;
        if(r->timeline&&r->timeline->started)r->timeline->stream_origin_us=(uint32_t)(now-r->timeline->origin_us);r->lan_frame=0;r->lan_frame_bytes=LAN_FRAME_BYTES;r->lan_skipped=0;r->lan_step=LAN_STREAM;break;
    case LAN_STREAM:r->lan_frame_bytes+=lan_taken(reply,LAN_FRAME_BYTES-r->lan_frame_bytes);break;
    default: /* the close */
        atomic_store_explicit(&r->lan_phase,5,memory_order_release);
        r->lan_handle=0;r->lan_step=LAN_DONE;
        if(!d->result&&!(d->flags&(uint16_t)~(A733_RADIO_DATA_LOCAL|A733_RADIO_DATA_ASKED|A733_RADIO_DATA_HEARD)))
            d->flags|=A733_RADIO_DATA_COMPLETE;
        break;
    }
}
/* The frame stream's next frame, when the stack has taken the last one: the newest frame whose slot has come, after
 * counting those skipped, or a wait for the next slot. Returns 0 while waiting. */
static int lan_frame(struct board_radio *r,uint64_t now)
{
    if(r->lan_frame_bytes<LAN_FRAME_BYTES)return 1;
    const uint64_t slot=(now-r->lan_origin)*LAN_FRAME_RATE/1000000u;
    if(slot>=LAN_FRAMES){r->lan_skipped+=LAN_FRAMES-r->lan_frame;r->lan_frame=LAN_FRAMES;r->lan_until=0;r->lan_step=LAN_CLOSE;return 1;}
    if(slot<r->lan_frame){r->lan_until=r->lan_origin+((uint64_t)r->lan_frame*1000000u+LAN_FRAME_RATE-1u)/LAN_FRAME_RATE;return 0;}
    r->lan_skipped+=(unsigned)slot-r->lan_frame;r->lan_frame=(unsigned)slot+1u;r->lan_frame_bytes=0;r->lan_until=0;
    const uint32_t head[4]={0x52465353u,(uint32_t)slot,elapsed_us(r->lan_origin,now),r->lan_skipped}; /* "SSFR" */
    memcpy(r->lan_head,head,sizeof(r->lan_head));
    return 1;
}
/* The next request of the local exchange, bounded as the HTTP exchange's are. */
static void lan_submit(struct board_radio *r)
{
    uint64_t end=r->config.startup_deadline_us-DATA_CLOSE_BOUND_US-ADDRESS_FENCE_BOUND_US,now;
    if(!a733_counter_clock_now(&r->config.shared->counter,&now))now=end;
    if(now>=end&&r->lan_step!=LAN_CLOSE_UDP&&(r->lan_step<LAN_CLOSE||r->lan_step>LAN_DONE)){
        if(r->lan_step<LAN_CLOSE_UDP){if(r->lan_handle)r->lan_step=LAN_CLOSE_UDP;else{lan_fallback(r);data_submit(r);return;}}
        else{r->data.flags|=A733_RADIO_DATA_DEADLINE;r->lan_until=0;r->lan_step=r->lan_handle?LAN_CLOSE:LAN_DONE;}
    }
    if(r->lan_step==LAN_STREAM&&!lan_frame(r,now))return;
    if(r->lan_step==LAN_DONE){data_finish(r);return;}
#ifdef SUNSTONE_RADIO_CEILING
    /* The owner ends the TX measurement and acknowledges the RX one's stop; look again each millisecond. */
    if(r->lan_step==LAN_CEILING_TX){
        if(!aic8800_ceiling_active(&ceiling,CEILING_TX_DONE)){r->lan_until=now+1000u;return;}
        r->lan_until=0;ceiling.head.rx_start_us=aic8800_ceiling_us(&ceiling);
        atomic_store_explicit(&r->lan_phase,3,memory_order_release);
        atomic_store_explicit(&ceiling.mode,CEILING_RX,memory_order_release);xTaskNotifyGive(r->events.owner);
        r->lan_step=LAN_CEILING_X;
    }
    if(r->lan_step==LAN_CEILING_REPORT&&!r->lan_bytes){
        if(!aic8800_ceiling_active(&ceiling,CEILING_STOPPED)){r->lan_until=now+1000u;return;}
        r->lan_until=0;atomic_store_explicit(&r->lan_phase,4,memory_order_release);
        if(!ceiling.head.bytes)(void)aic8800_ceiling_report_bytes(&ceiling);
    }
#endif
    if(r->lan_step==LAN_STATION){
        /* The owner answers within the Wi-Fi worker's confirmation bound; look again each millisecond. */
        if(atomic_load_explicit(&r->station_done,memory_order_acquire)<r->lan_round){r->lan_until=now+1000u;return;}
        r->lan_until=0;r->lan_step=LAN_REPORT;
    }
    const uint64_t tick_us=1000000u/configTICK_RATE_HZ,left=(end-now)/tick_us?(end-now)/tick_us:1u;
    const unsigned closing=r->lan_step==LAN_CLOSE_UDP||r->lan_step==LAN_CLOSE;
    struct sunstone_net_request q={.handle=r->lan_handle,.port=LAN_PORT,
        .timeout=(TickType_t)(closing?DATA_CLOSE_BOUND_US/tick_us:left)};
    uint8_t step=3; /* the record's step: 1 open, 2 connect, 3 send, 4 receive, 5 close */
    switch(r->lan_step){
    case LAN_OPEN_UDP:q.operation=SUNSTONE_NET_OPEN_UDP;q.port=0;step=1;break;
    case LAN_ASK:q.operation=SUNSTONE_NET_SEND;memset(q.address,0xff,4);q.bytes=LAN_NAMED_BYTES;
#ifdef SUNSTONE_LAN_PEER
        if(r->lan_attempts&1u)memcpy(q.address,lan_named,4);
#endif
        memcpy(q.payload,lan_ask,sizeof(lan_ask)-1u);
        memcpy(q.payload+sizeof(lan_ask)-1u,&r->config.lan_run,sizeof(r->config.lan_run));break;
    case LAN_ANSWER:q.operation=SUNSTONE_NET_RECEIVE;q.bytes=SUNSTONE_NET_BYTES;step=4;
        if(left>LAN_ANSWER_US/tick_us)q.timeout=(TickType_t)(LAN_ANSWER_US/tick_us);
        break;
    case LAN_OPEN:q.operation=SUNSTONE_NET_OPEN_TCP;q.port=0;step=1;break;
    case LAN_CONNECT:q.operation=SUNSTONE_NET_CONNECT;memcpy(q.address,r->lan_peer,4);step=2;break;
    case LAN_GO:q.operation=SUNSTONE_NET_RECEIVE;q.bytes=(uint16_t)(LAN_GO_BYTES-r->lan_bytes);step=4;break;
    case LAN_UP:q.operation=SUNSTONE_NET_SEND;q.bytes=SUNSTONE_NET_BYTES;break; /* zero bytes */
    case LAN_UP_END:q.operation=SUNSTONE_NET_SEND;q.bytes=1;q.payload[0]='E';break;
    case LAN_DOWN:q.operation=SUNSTONE_NET_RECEIVE;q.bytes=SUNSTONE_NET_BYTES;step=4;break;
    case LAN_ACK:q.operation=SUNSTONE_NET_SEND;q.bytes=1;q.payload[0]='D';break;
#ifdef SUNSTONE_RADIO_CEILING
    case LAN_CEILING_C:q.operation=SUNSTONE_NET_SEND;q.bytes=1;q.payload[0]='C';break;
    case LAN_CEILING_X:q.operation=SUNSTONE_NET_SEND;q.bytes=1;q.payload[0]='X';break;
    case LAN_CEILING_E:case LAN_CEILING_K:q.operation=SUNSTONE_NET_RECEIVE;q.bytes=1;step=4;break;
    case LAN_CEILING_REPORT:{
        const uint32_t left_bytes=ceiling.head.bytes-r->lan_bytes;
        q.operation=SUNSTONE_NET_SEND;q.bytes=(uint16_t)(left_bytes<SUNSTONE_NET_BYTES?left_bytes:SUNSTONE_NET_BYTES);
        q.bytes=(uint16_t)aic8800_ceiling_report(&ceiling,r->lan_bytes,q.payload,q.bytes);break;}
#endif
    case LAN_REPORT:{
        const unsigned i=r->lan_round-1u<LAN_UPLOADS?r->lan_round-1u:LAN_UPLOADS-1u;
        const uint32_t words[3]={0x41545353u,r->station_rate[i],r->station_failed[i]}; /* "SSTA" */
        q.operation=SUNSTONE_NET_SEND;q.bytes=LAN_REPORT_BYTES;memcpy(q.payload,words,LAN_REPORT_BYTES);break;}
    case LAN_STREAM:{
        const unsigned at=r->lan_frame_bytes,left_bytes=LAN_FRAME_BYTES-at;
        q.operation=SUNSTONE_NET_SEND;q.bytes=(uint16_t)(left_bytes<SUNSTONE_NET_BYTES?left_bytes:SUNSTONE_NET_BYTES);
        /* The header's bytes not yet taken lead the payload; the frame's other bytes are zero. */
        if(at<sizeof(r->lan_head))memcpy(q.payload,r->lan_head+at,sizeof(r->lan_head)-at<q.bytes?sizeof(r->lan_head)-at:q.bytes);
        break;}
    default:q.operation=SUNSTONE_NET_CLOSE;step=5;break;
    }
    uint64_t ticket;int submitted=task_submit(r,&q,&ticket);
    volatile uint8_t *copy=q.address;for(unsigned i=0;i<4;++i)copy[i]=0;
    r->client_retry=!submitted;
    if(!submitted)return;
    r->client_ticket=ticket;r->client_pending=1;r->data.step=step;
    if(r->lan_step==LAN_CONNECT)r->lan_at=now;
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
        if(r->lan_step||r->data_step){
            uint64_t now;if(!a733_counter_clock_now(&r->config.shared->counter,&now))now=0;
            if(r->lan_step)lan_reply(r,&reply,now);else data_reply(r,&reply,now);
        }else{
            unsigned resolved=reply.ticket==r->client_ticket&&reply.result==SUNSTONE_NET_OK&&
                (reply.address[0]|reply.address[1]|reply.address[2]|reply.address[3]);
            if(resolved&&r->config.data){
                memcpy(r->data_peer,reply.address,4);
                if(r->config.lan)r->lan_step=LAN_OPEN_UDP;else lan_fallback(r);
            }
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
    }else if((r->lan_step||r->data_step)&&!atomic_load_explicit(&r->data_done,memory_order_relaxed)){
        if(r->lan_step)lan_submit(r);else data_submit(r);
    }
    return 0;
}
#endif
int board_radio_client_poll(struct board_radio *r)
{
    /* A scan-only session has no network and no client exchange: the client task idles, except for the address stage's
     * one resolve. Reporting failure here would revoke the owner's recovery state before its first poll. */
    if(r&&r->self==r&&r->constructed&&r->config.scan_only){
        if(!r->config.address)return 0;
#ifdef SUNSTONE_A733_RADIO_IRQ
        const int result=address_client(r);
        const unsigned taken=r->lan_step==LAN_STREAM?r->lan_frame_bytes:r->lan_bytes;
        atomic_store_explicit(&r->trail_client,(r->lan_step<15u?r->lan_step:15u)<<5|(taken/131072u<31u?taken/131072u:31u),memory_order_relaxed);
        return result;
#else
        return -1; /* board_radio_init refuses the address stage without the network task */
#endif
    }
    /* A full station has no client exchange: its TCP profiles ran on the old network service, which is gone. */
    return -1;
}
