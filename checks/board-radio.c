/* Application orchestration only. Lower protocol proofs are reused; their
 * observations below are explicit checkpoints, not RF or entropy evidence.
 *
 * The radio service has one build, the OS image's, where the address stage's resolve, the HTTP exchange and the local
 * exchange run on the network task. The network task is faked at its boundary (network/net.h and
 * include/aic8800_netdev.h) over the real socket rings of network/sockring.c. */
#include "../apps/os/board-radio.c"
#include "../apps/os/radio-bench.c"
#include "../drivers/net/a733_radio_result.c"
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
static struct board_radio app;
static struct a733_native_usb shared;
static const struct board_radio_chip_id id={7,{0x11223344,0x55667788,0x99aabbcc,0xddeeff00}};
static TaskHandle_t task=(TaskHandle_t)(uintptr_t)1;
/* The address stage's client task, which the owner's answers wake. */
static const TaskHandle_t client_task=(TaskHandle_t)(uintptr_t)4;
static BaseType_t scheduler=taskSCHEDULER_NOT_STARTED;
static uint64_t time_us=100;
#ifdef EVENT_MISC_RADIO_COMPOSITION
static unsigned event_clock_cost,event_station_step;
#endif
static unsigned abort_model,abort_steps_left;
static unsigned station_calls,retained,connects,connect_busy,security_calls,network_calls;
static atomic_uint recovery_state;
static unsigned fast_requests,fast_refused;
static enum a733_radio_state station_result=A733_STATION_MANAGEMENT;
static void network_task_pass(struct a733_radio *s);
/* ASan retains the unused native startup callback table. These boundaries
 * must never execute in the profile/coordinator check; native image owns them. */
int a733_platform_lock_enter(struct a733_platform_locks *p,enum a733_platform_lock l,uint64_t d)
{(void)p;(void)l;(void)d;assert(0);return 0;}
void a733_platform_lock_leave(struct a733_platform_locks *p,enum a733_platform_lock l)
{(void)p;(void)l;assert(0);}
int a733_platform_lock_retain(struct a733_platform_locks *p,enum a733_platform_lock l)
{(void)p;(void)l;assert(0);return 0;}
TaskHandle_t xTaskGetCurrentTaskHandle(void){return task;}
BaseType_t xTaskGetSchedulerState(void){return scheduler;}
UBaseType_t uxTaskBasePriorityGet(const TaskHandle_t t){(void)t;return 4u;}
#ifdef EVENT_MISC_RADIO_COMPOSITION
void host_assert_failed(const char *file,unsigned line){fprintf(stderr,"FAIL assert %s:%u\n",file,line);abort();}
#endif
int a733_counter_clock_now(void *p,uint64_t *n){assert(p==&shared.counter);*n=time_us;
#ifdef EVENT_MISC_RADIO_COMPOSITION
 time_us+=event_clock_cost;
#endif
 return 1;}
int a733_radio_platform_native_init(struct a733_radio_platform_native *n,struct a733_platform_locks *l,void *owner)
{assert(n==&app.native&&l==&shared.locks&&owner==task);return 1;}
/* Descriptor DMA covers exactly the CMD53 buffers: the transport's receive and command buffers and the data frame. */
int a733_radio_platform_native_dma(struct a733_radio_platform_native *n,const struct a733_radio_dma_region *r,unsigned count)
{
    assert(n==&app.native&&count==3&&r[0].base==app.station.transport.rx&&r[0].bytes==sizeof(app.station.transport.rx)&&
        r[1].base==app.station.transport.tx&&r[1].bytes==sizeof(app.station.transport.tx)&&
        r[2].base==app.station.data.request&&r[2].bytes==sizeof(app.station.data.request));
    return 1;
}
int a733_radio_platform_init(struct a733_radio_platform *p,const struct a733_radio_platform_config *c,
    const struct a733_radio_platform_ops *o,void *cookie,struct a733_clock_leases *cl,
    struct a733_pins *pi,struct a733_rail_leases *ra,struct a733_pmic *pm)
{assert(p==&app.platform&&c==&app.config.platform&&o==&app.native.operations&&cookie==&app.native&&
 cl==&shared.clocks&&pi==&shared.pins&&ra==&shared.rails&&pm==&shared.pmic);p->config=*c;return 1;}
int a733_radio_platform_four_bit(struct a733_radio_platform *p)
{assert(p==&app.platform&&!p->four_bit);++fast_requests;if(fast_refused)return 0;p->four_bit=1;return 1;}
int a733_radio_init(struct a733_radio *s,struct a733_radio_platform *p,
    const struct a733_radio_config *c)
{
    assert(s==&app.station&&p==&app.platform&&c->owner_task==task&&(p->four_bit||c->enumeration_only));
    uint8_t output[16];assert(c->runtime.read_platform_id(c->runtime.context,output));
    assert(output[0]==0x44&&output[3]==0x11&&output[15]==0xdd);
    s->deadline=9000;return 1;
}
enum a733_radio_state a733_radio_poll(struct a733_radio *s)
{assert(s==&app.station&&app.config.scan_only);++station_calls;
#ifdef EVENT_MISC_RADIO_COMPOSITION
 if(event_station_step){++s->stage;return A733_STATION_PENDING;}
#endif
 if(station_result==A733_STATION_NETWORK)network_task_pass(s); /* the station's NETWORK stage runs aic8800_netdev_poll */
 return station_result;}
enum a733_radio_state a733_radio_fail(struct a733_radio *s)
{assert(s==&app.station);++retained;s->fault=1;
 if(app.platform.refused)app.platform.fault=1;
 if(abort_model&&!app.platform.aborting&&!app.platform.abort_done){app.platform.aborting=1;app.platform.deadline=time_us+2000000;}
 return A733_STATION_FAILED;}
/* The association stage's collaborators: the stored credential, the CE reservoir and the supplicant's checks. */
static struct aic8800_wifi_target assoc_target;
static struct aic8800_supplicant_config assoc_security;
static unsigned entropy_begins,entropy_is_ready,entropy_is_failed;
static const uint8_t cred_ssid[14]={'w','i','p','e','-','p','r','o','b','e','-','n','e','t'},
    cred_pmk[32]={0x31,0x38,0x3f,0x46,0x4d,0x54,0x5b,0x62,0x69,0x70,0x77,0x7e,0x85,0x8c,0x93,0x9a,
    0xa1,0xa8,0xaf,0xb6,0xbd,0xc4,0xcb,0xd2,0xd9,0xe0,0xe7,0xee,0xf5,0xfc,0x03,0x0a};
static unsigned cred_present=1;
/* The CE owner's registration (apps/os/ce.c): counted, and the owner's task is always there. */
int os_ce_entropy_want(TaskHandle_t waiter){assert(waiter);++entropy_begins;return 1;}
int os_ce_entropy_ready(void){return entropy_is_ready;}
int os_ce_entropy_failed(void){return entropy_is_failed;}
/* The reservoir holds ce_bytes bytes; each draw takes from it, all or nothing, as apps/os/ce.c does. */
static size_t ce_bytes;static unsigned ce_draws;
int os_ce_entropy_bytes(void *c,uint8_t *o,size_t n)
{(void)c;if(n>ce_bytes)return 0;for(size_t i=0;i<n;++i)o[i]=(uint8_t)(0xa0+ce_draws*n+i);ce_bytes-=n;++ce_draws;return 1;}
int ss_wifi_credential(const uint8_t **ssid,size_t *n,const uint8_t **pmk,const uint8_t **pw,size_t *pn)
{
    *ssid=NULL;*n=0;*pmk=NULL;*pw=NULL;*pn=0;
    if(!cred_present)return -2;
    *ssid=cred_ssid;*n=sizeof(cred_ssid);*pmk=cred_pmk;return 0;
}
/* The RSN element the modeled beacons carry: version 1, group CCMP, pairwise CCMP, key management PSK, no capability
 * bits. Cases replace it, and test_parse_result stands in for wpa_parse_wpa_ie_rsn's result. */
static const uint8_t rsn_psk_ccmp[22]={48,20,1,0,0x00,0x0f,0xac,4,1,0,0x00,0x0f,0xac,4,1,0,0x00,0x0f,0xac,2,0,0};
static const uint8_t *test_rsn=rsn_psk_ccmp,*test_vendor;
static size_t test_rsn_bytes=sizeof(rsn_psk_ccmp),test_vendor_bytes;
static int test_parse_result;
int aic8800_supplicant_rsn_parse(const uint8_t *element,size_t bytes)
{assert(element&&bytes>=2);return test_parse_result;}
/* Valid: a nonzero entropy callback and records, an element the parser accepts, and one that meets every RSN
 * condition of the PSK test. checks/radio-rsn-summary.c checks that the classifier agrees with the real test. */
int aic8800_supplicant_config_valid(const struct aic8800_supplicant_config *c)
{
    struct a733_radio_rsn s;a733_radio_rsn_summarize(&s,c->ap_rsn,c->ap_rsn_bytes);
    return c->entropy&&c->entropy_record&&c->beacon_record&&!test_parse_result&&a733_radio_rsn_classify(&s)==A733_RADIO_RSN_PASSED;
}
void aic8800_security_zero(void *p,size_t n){memset(p,0,n);}
int a733_radio_connect(struct a733_radio *s,const struct aic8800_wifi_target *t,uint64_t deadline)
{if(connect_busy){connect_busy=0;return 0;}
 if(app.config.associate){(void)deadline;assoc_target=*t;++connects;s->wifi.link=AIC8800_WIFI_CONNECTING;
 /* What the management layer and transport keep: the stored target, the connect command and the queued records. */
 s->wifi.target=*t;memcpy(s->wifi.request+20,t->ssid,t->ssid_bytes);memcpy(s->transport.tx+7,t->ssid,t->ssid_bytes);
 memcpy((uint8_t *)&s->dispatcher+16,t->ssid,t->ssid_bytes);memcpy(s->wifi.station_payload+3,t->ssid,t->ssid_bytes);return 1;}
 assert(s==&app.station&&t==&app.config.target&&deadline==1100);++connects;s->wifi.link=AIC8800_WIFI_CONNECTING;return 1;}
int a733_radio_start_security(struct a733_radio *s,const struct aic8800_supplicant_config *c,uint64_t d)
{assert(app.config.associate);(void)d;assoc_security=*c;++security_calls;s->wifi.link=AIC8800_WIFI_CONNECTING;
 /* The supplicant keeps the configuration and derives keys into its slots; the transport queues key records. */
 s->supplicant.config=*c;memcpy(s->supplicant.small[0]+40,c->pmk,32);memcpy(s->supplicant.large[0]+100,c->pmk,32);
 memcpy(s->transport.rx+9,c->pmk,32);memcpy(s->security.keys,c->pmk,32);
 s->transport.security=&s->security;s->transport.supplicant=&s->supplicant;return 1;}
/* The network's start and the address stage's fence. The station starts the network once it admits it (network_admit),
 * and the start takes the four words of the network task's secret from the configuration's random32, as
 * aic8800_netdev_activate does. Without the radio's interrupt the station refuses the start. The fence parks the
 * network: the first request stops the network task's passes, and the park completes when park_ok allows. */
static unsigned park_calls,park_ok=1;
static unsigned network_admit=1;
static uint32_t start_words[ADDRESS_START_WORDS];
struct net {unsigned unused;}; /* opaque to radio.c */
static struct net fake_net;
static unsigned disconnect_calls,disconnect_busy,retire_sec_calls,finish_sec_calls,rearm_sec_calls,resume_net_calls,authorize_open_calls;
int a733_radio_disconnect(struct a733_radio *s,uint16_t reason,uint64_t deadline)
{assert(s==&app.station&&reason&&deadline);if(disconnect_busy)return 0;++disconnect_calls;s->wifi.link=AIC8800_WIFI_DISCONNECTING;return 1;}
int a733_radio_authorize_open(struct a733_radio *s,uint64_t record)
{assert(s==&app.station&&record);++authorize_open_calls;return 1;}
int a733_radio_retire_security(struct a733_radio *s,uint64_t deadline)
{assert(s==&app.station&&deadline);++retire_sec_calls;s->supplicant.state=AIC8800_SUPPLICANT_RETIRING;return 1;}
int a733_radio_finish_security(struct a733_radio *s)
{assert(s==&app.station&&s->supplicant.state==AIC8800_SUPPLICANT_RETIRED);++finish_sec_calls;
 s->transport.supplicant=NULL;s->transport.security=NULL;return 1;}
int a733_radio_rearm_security(struct a733_radio *s,const struct aic8800_supplicant_config *c,uint64_t d)
{assert(s==&app.station&&c&&d);++rearm_sec_calls;assoc_security=*c;s->supplicant.config=*c;
 s->supplicant.state=AIC8800_SUPPLICANT_HANDSHAKE;s->transport.security=&s->security;s->transport.supplicant=&s->supplicant;return 1;}
int a733_radio_link_down(struct a733_radio *s)
{assert(s==&app.station);s->netdev.link_lost=1;s->netdev.parked=1;net_link_down(s->netdev.net,time_us);return 1;}
int a733_radio_resume_network(struct a733_radio *s)
{assert(s==&app.station);++resume_net_calls;s->netdev.link_lost=0;s->netdev.parked=0;return 1;}
int a733_radio_park_network(struct a733_radio *s)
{assert(s==&app.station);++park_calls;s->netdev.parked=1;return park_ok;}
int a733_radio_start_network(struct a733_radio *s,const struct sunstone_net_config *c)
{
    assert(s==&app.station&&c==&app.config.network&&c->network.transport==&s->transport&&
        c->network.dispatcher==&s->dispatcher&&c->bootstrap==task);
    /* The address stage's network: DHCP, and random words from the owner's pre-drawn ring. */
    assert(app.config.address&&c->network.dhcp==1&&c->network.entropy_context==&app&&c->network.random32&&
        c->clients[0]==client_task);
    if(!network_admit)return 0;
    for(unsigned i=0;i<ADDRESS_START_WORDS;++i)
        if(c->network.random32(c->network.entropy_context,&start_words[i])!=1)return 0;
    ++network_calls;s->netdev.initialized=1;s->netdev.net=&fake_net;return 1;
}
/* Staged-service model: scan results delivered as events, then a finished scan. */
static unsigned staged,guard_calls,scan_calls,take_scan_calls,scan_events_left,scan_finished,scan_admit=1,allocations;
int a733_radio_platform_first_run_guard(struct a733_radio_platform *p)
{assert(p==&app.platform);++guard_calls;return 1;}
int a733_radio_scan(struct a733_radio *s,uint64_t deadline)
{assert(s==&app.station&&(app.recover?deadline>time_us:deadline==1100));++scan_calls;return scan_admit;}
int a733_radio_take_scan(struct a733_radio *s,struct aic8800_wifi_scan_summary *out)
{
    assert(s==&app.station);++take_scan_calls;
    if(!scan_finished)return 0;
    *out=(struct aic8800_wifi_scan_summary){.received=3,.reported_results=3,.accepted=1};return 1;
}
/* Scan events come from the real producers. Each sighting is a SCANU_RESULT_IND (0x1004) record as the firmware
 * delivers it (struct scanu_result_ind of the vendor's lmac_msg.h: length, frame control, centre frequency, band,
 * station index, interface, RSSI, then the beacon), placed in the transport's receive buffer. The real SDIO codec
 * decodes it, the real Wi-Fi scan parser takes it, and the real dispatcher turns it into the event the application
 * takes, so the event's metadata and payload are exactly what aic8800_dispatch.c builds. Only the transport around
 * them is modelled: it holds one received aggregate and follows the runtime branch of the transport's parse(). */
static struct sdio_card scan_card;
static struct sunxi_sdio scan_host;
static uint64_t scan_now=1000;
static const struct aic8800_dispatch_event *last_event;
void aic8800_transport_poll(struct aic8800_sdio_transport *t)
{
    while(t->cursor<t->rx_bytes&&!t->rx_paused){
        struct aic8800_sdio_response r;
        enum aic8800_codec_result c=aic8800_sdio_decode_identity_response(t->rx+t->cursor,t->rx_bytes-t->cursor,AIC8800_IDENTITY_CHIP,&r);
        unsigned ev=AIC8800_WIFI_NO_EVENT;
        if(c==AIC8800_CODEC_UNRELATED)c=aic8800_wifi_response(t->wifi,t,&r,++scan_now,&ev);
        if(t->wifi->state==AIC8800_WIFI_FAULT||c!=AIC8800_CODEC_OK){t->state=AIC8800_TRANSPORT_FAULT;return;}
        if(ev==AIC8800_WIFI_EVENT_SCAN&&t->dispatcher)
            assert(t->dispatch_event(t->dispatcher,AIC8800_DISPATCH_SCAN,0,&t->wifi->result,t->wifi->result.frame,t->wifi->result.frame_bytes)==1);
        t->cursor+=r.consumed;
    }
}
/* The station's receive side after interface setup: the transport in its runtime state, the Wi-Fi worker waiting on
 * a scan it started with the real request path, and the dispatcher attached. */
static void scan_receive_start(struct a733_radio *s)
{
    memset(&s->transport,0,sizeof(s->transport));memset(&s->wifi,0,sizeof(s->wifi));memset(&s->dispatcher,0,sizeof(s->dispatcher));
    scan_card.host=&scan_host;scan_host.state=SUNXI_SDIO_READY;
    struct aic8800_sdio_transport *t=&s->transport;
    t->initialized=1;t->state=AIC8800_TRANSPORT_RUNTIME;t->card=&scan_card;t->wifi=&s->wifi;
    struct aic8800_wifi_config c={.rf_profile_record=1,.channel_policy_record=1,.profile=1,.channel_count=2,
        .channels={{.frequency=2437,.band=0,.flags=1},{.frequency=5180,.band=1,.flags=1}}};
    assert(aic8800_wifi_init(&s->wifi,&c)&&aic8800_wifi_claim(&s->wifi,t,scan_now,UINT64_MAX/2,1000));
    s->wifi.state=AIC8800_WIFI_READY;s->wifi.vif=0;s->wifi.max_vifs=1; /* interface added */
    assert(aic8800_wifi_scan(&s->wifi,t,++scan_now,UINT64_MAX/2));
    aic8800_wifi_step(&s->wifi,t,++scan_now);assert(s->wifi.state==AIC8800_WIFI_REQUEST);
    assert(aic8800_wifi_sent(&s->wifi,t)&&s->wifi.state==AIC8800_WIFI_WAITING&&s->wifi.expected_cfm==0x1009);
    assert(aic8800_dispatch_init(&s->dispatcher,t));
}
/* One SCANU_RESULT_IND aggregate: a 16-byte control header, the 12-byte indication head and a beacon with 36 bytes
 * of header and fixed fields, an SSID element, any vendor element, then any RSN element. */
static size_t scan_record(uint8_t *p,uint16_t frequency,uint8_t band,int8_t rssi,const uint8_t bssid[6],
    const uint8_t *ssid,size_t ssid_bytes)
{
    uint8_t frame[160]={0x80,0};memset(frame+4,0xff,6);memcpy(frame+10,bssid,6);memcpy(frame+16,bssid,6);
    frame[32]=100;frame[34]=0x11; /* beacon interval 100 TU, ESS and privacy */
    size_t at=36;frame[at]=0;frame[at+1]=(uint8_t)ssid_bytes;memcpy(frame+at+2,ssid,ssid_bytes);at+=2+ssid_bytes;
    if(test_vendor){memcpy(frame+at,test_vendor,test_vendor_bytes);at+=test_vendor_bytes;}
    if(test_rsn){memcpy(frame+at,test_rsn,test_rsn_bytes);at+=test_rsn_bytes;}
    assert(at<=sizeof(frame));
    size_t parameters=12+at,length=12+parameters,total=4+((length+3)&~(size_t)3);
    memset(p,0,total+4); /* a zero length word ends the aggregate */
    p[0]=(uint8_t)length;p[1]=(uint8_t)(length>>8);p[2]=0x91;p[4]=0x04;p[5]=0x10;
    p[10]=(uint8_t)parameters;p[11]=(uint8_t)(parameters>>8);
    uint8_t *q=p+16;q[0]=(uint8_t)at;q[1]=(uint8_t)(at>>8);q[2]=0x80;q[4]=(uint8_t)frequency;q[5]=(uint8_t)(frequency>>8);
    q[6]=band;q[7]=0xff;q[8]=0;q[9]=(uint8_t)rssi;memcpy(q+12,frame,at);
    return total;
}
int a733_radio_take_event(struct a733_radio *s,struct aic8800_dispatch_event *e)
{
    assert(s==&app.station&&e==&app.startup_event);
    if(s->dispatcher.event_count)return aic8800_dispatch_take_event(&s->dispatcher,e);
    if(!staged)return 1;
    if(!scan_events_left)return 0;
    if(s->dispatcher.transport!=&s->transport)scan_receive_start(s);
    unsigned n=scan_events_left--; /* 3, 2, 1: the third sighting repeats the first access point. */
    static const uint8_t other_2[3]={'a','-','2'},other_5[3]={'b','-','5'};
    const uint8_t *ssid=n==2?other_5:other_2;size_t ssid_bytes=3;
    if(app.config.associate&&n!=2){ssid=cred_ssid;ssid_bytes=sizeof(cred_ssid);}
    struct aic8800_sdio_transport *t=&s->transport;
    t->rx_bytes=scan_record(t->rx,n==2?5180:2437,n==2?1:0,(int8_t)(-40-(int)n),
        (const uint8_t *)(n==2?"\x02\x00\x00\x00\x00\x02":"\x02\x00\x00\x00\x00\x01"),ssid,ssid_bytes);
    t->cursor=0;
    aic8800_dispatch_poll(&s->dispatcher);
    assert(t->state==AIC8800_TRANSPORT_RUNTIME&&!s->dispatcher.faulted&&s->dispatcher.event_count==1&&!t->rx_paused);
    assert(aic8800_dispatch_take_event(&s->dispatcher,e));
    /* As aic8800_dispatch.c builds it: no frame pointer, the frame in the payload. */
    assert(e->kind==AIC8800_DISPATCH_SCAN&&!e->metadata.scan.frame&&e->bytes==e->metadata.scan.frame_bytes&&
        e->metadata.scan.has_ssid&&e->metadata.scan.ssid_bytes==ssid_bytes&&!memcmp(e->metadata.scan.ssid,ssid,ssid_bytes));
    last_event=e;
    return 1;
}
/* A bump arena: the freestanding image headers used by sibling checks provide no malloc. */
static _Alignas(16) uint8_t report_arena[8192];
static size_t report_used;
static void *arena_allocate(void *context,size_t bytes)
{
    assert(context==&allocations);++allocations;
    bytes=(bytes+15u)&~15u;if(bytes>sizeof(report_arena)-report_used)return NULL;
    void *p=report_arena+report_used;report_used+=bytes;return p;
}
static void arena_release(void *context,void *memory){assert(context==&allocations);(void)memory;}
/* The controller view at a fault: the SDIO interrupt latched and unmasked, unless a trail case sets its own. */
static unsigned irq_views;
static uint32_t view_rint=1u<<16,view_imask=1u<<16;
int a733_radio_platform_sdio_irq_view(struct a733_radio_platform *p,uint32_t *raw,uint32_t *mask)
{assert(p==&app.platform);++irq_views;*raw=view_rint;*mask=view_imask;return 1;}
/* Shutdown model: the platform steps PENDING twice, then DOWN. */
static unsigned shutdown_calls,shutdown_ok=1,platform_steps;
int a733_radio_platform_shutdown(struct a733_radio_platform *p,const struct a733_radio_borrow *t,uint64_t d)
{assert(p==&app.platform&&t==&app.station.borrow&&d);++shutdown_calls;return shutdown_ok;}
enum a733_radio_platform_result a733_radio_platform_poll(struct a733_radio_platform *p)
{assert(p==&app.platform);
 if(p->aborting){
     if(abort_steps_left&&--abort_steps_left==0){p->aborting=0;p->abort_done=1;p->abort_flags|=16u;p->fault=1;return A733_RADIO_RETAINED;}
     return A733_RADIO_PENDING;
 }
 return ++platform_steps<3?A733_RADIO_PENDING:A733_RADIO_DOWN;}
/* The scan-only startup never reaches the crypto engine or its mutex: these must not run. */
QueueHandle_t xQueueCreateMutexStatic(const uint8_t t,StaticQueue_t *q){(void)t;(void)q;assert(0);return NULL;}
BaseType_t xQueueSemaphoreTake(QueueHandle_t q,TickType_t t){(void)q;(void)t;assert(0);return 0;}
BaseType_t xQueueGenericSend(QueueHandle_t q,const void *i,TickType_t t,const BaseType_t p){(void)q;(void)i;(void)t;(void)p;assert(0);return 0;}
enum a733_clock_result a733_clock_acquire(struct a733_clock_leases *l,uint64_t o,a733_clock_mask_t s,a733_clock_mask_t e,uint64_t d,struct a733_clock_token *t)
{(void)l;(void)o;(void)s;(void)e;(void)d;(void)t;assert(0);return A733_CLOCK_FAULT;}
/* The profile-level startup takes its scan list from the FreeRTOS heap. */
void *sunstone_net_memory(size_t bytes){return arena_allocate(&allocations,bytes);}
void sunstone_net_memory_release(void *memory){arena_release(&allocations,memory);}
int a733_radio_take_record(struct a733_radio *s,struct aic8800_dispatch_record *d)
{assert(s==&app.station&&d==&app.diagnostic);return 1;}
/* The data stage's HTTP server: a response in chunks (the status line split, the blank line split across two reads,
 * then full payloads) and its variant. */
enum {DATA_COMPLETE,DATA_STATUS,DATA_EXCESS,DATA_TIMEOUT,DATA_DEADLINE,DATA_CASES};
static unsigned data_variant,data_request_seen,data_offset,data_chunk,data_closes;
static uint8_t data_response[4096];
static unsigned data_response_bytes,data_header_bytes;
/* The local measurement peer: it answers the second ask (none in LAN_NONE; every ask, but naming another run, in
 * LAN_OTHER_RUN, as a peer started for another board or a later run), sends each go message ('X' for 'G' in LAN_BAD_GO),
 * sends the download as fast as the RX ring takes it, then reads the ack and each frame's header. In LAN_SKIP the clock
 * jumps 100 ms while the fourth frame is read. In LAN_STALL the peer stops reading for LAN_STALL_US before the fourth
 * frame, so that the frames fill the TX ring and the client's sends are taken in part. */
enum {LAN_COMPLETE,LAN_NONE,LAN_SKIP,LAN_BAD_GO,LAN_OTHER_RUN,LAN_STALL,LAN_CASES};
#define LAN_STALL_US 1000000u
/* The run the client names (config.lan_run, the boot's epoch on the board), little-endian, and another run's. */
static const uint64_t lan_run=UINT64_C(0x1d2c3b4a59687706),lan_other_run=UINT64_C(0x1d2c3b4a59687707);
static const uint8_t lan_address[4]={0xc0,0xa8,0x2a,0x63};
/* The peer's side (tools/lan_peer.py): a go message ('G' and the upload's duration in ms) before each of the
 * BOARD_RADIO_LAN_UPLOADS uploads, the first in two parts; zero bytes until the duration passes, then one nonzero byte;
 * the board's station report after each. The duration outlasts the time the link takes to fill the TX ring. */
#define LAN_UP_MS 60u
static unsigned lan_variant,lan_asks,lan_closes,lan_go,lan_go_part,lan_ends,lan_down,lan_acks,lan_frames,lan_frame_at,
    lan_skipped,lan_jumped,lan_reports,lan_report_at;
static uint64_t lan_go_at,lan_up,lan_end_at,lan_stall_until;
static int lan_last_slot;
static uint8_t lan_head[16],lan_report[LAN_REPORT_BYTES];
/* The radio's interrupt and the owner's waits. The event layer is not under test here (checks/event-misc-sdio.py runs
 * it): every pass is admitted, no source has work, and the deadline clock is the check's. A wait advances the clock to
 * its end (blocks counts them); checks/event-misc-radio-composition.c drives the owner's waits through these. */
static unsigned blocks;
int a733_radio_events_init(struct a733_radio_events *e,struct a733_radio_platform *p,TaskHandle_t owner)
{assert(owner==task);e->platform=p;e->owner=owner;return 1;}
int a733_radio_events_begin(struct a733_radio_events *e){(void)e;return 1;}
void a733_radio_events_irq(struct a733_radio_events *e){(void)e;assert(0);}
int a733_radio_events_prepare(struct a733_radio_events *e,uint64_t *until){(void)e;(void)until;return 0;}
int aic8800_transport_event_work(const struct aic8800_sdio_transport *t,uint64_t now){(void)t;(void)now;return 0;}
uint64_t aic8800_transport_event_deadline(const struct aic8800_sdio_transport *t,uint64_t now){(void)t;(void)now;return 7000;}
void aic8800_transport_card_interrupt(struct aic8800_sdio_transport *t){(void)t;assert(0);}
uint64_t sunstone_deadline_now_us(void){return time_us;}
int sunstone_deadline_register(void){return 1;}
int sunstone_deadline_wait_until(uint64_t until){assert(until>time_us);time_us=until;++blocks;return 1;}
/* Task notifications: the client's operations and outcomes wake the owner; the owner's answers wake the client. */
static unsigned owner_wakes,client_wakes;
/* A completed call also wakes its caller's OS wait (apps/os/application.c): an application task waits for it there, on
 * index 2, and not on the notification it keeps for itself. */
static unsigned os_task_wakes;
void os_application_wake_task(TaskHandle_t t){(void)t;++os_task_wakes;}
BaseType_t xTaskGenericNotify(TaskHandle_t t,UBaseType_t i,uint32_t v,eNotifyAction a,uint32_t *old)
{
    assert(!i&&!v&&a==eIncrement&&!old);
    if(t==app.config.station.owner_task)++owner_wakes;else{assert(t==client_task);++client_wakes;}
    return pdPASS;
}
/* The network task, faked at its boundary. Its sockets are the real shared rings of network/sockring.c, so the client's
 * ss_sock_* calls run as on the board, and a pass, which the station's poll runs as aic8800_netdev_poll, plays the far
 * end of the one socket the client holds: the measurement peer's discovery, the peer's TCP stream or the HTTP server.
 * The link takes at most LINK_BYTES of the client's TCP stream a pass, so a long upload fills the 2 MiB TX ring as it
 * does on the board; the far end writes as fast as the RX ring takes. net_moves counts what the network did. */
#define LINK_BYTES 1000u
enum {PEER_DISCOVERY=1,PEER_LOCAL,PEER_HTTP};
struct net_sock {struct ss_shared sh;struct ss_kernel k;uint8_t *tx,*rx;unsigned peer,connected;uint64_t scanned;};
static struct net_sock *net_open;
static unsigned net_has_address=1,net_resolves,net_moves,net_notifies,net_full_passes,stream_full_passes,tx_waits;
static uint64_t net_sent; /* frames put on the bus since the start (aic8800_netdev_sent) */
static unsigned trail_depth; /* frames packed and not yet on the bus (aic8800_netdev_tx_depth) */
/* The resolver: -1 no answer yet, 0 no address, 1 the answer, a fixed address that neither the record nor the board
 * object may keep. */
static int resolver=-1;
static const uint8_t answer[4]={0x5d,0xb8,0xd7,0x0e};
static void (*resolve_done)(void *,uint32_t);static void *resolve_context;
static struct {
    void (*done)(void *,uint32_t);
    void *context;
    uint32_t address;
} echo_wait;
static uint32_t ipv4(const uint8_t a[4]){return (uint32_t)a[0]<<24|(uint32_t)a[1]<<16|(uint32_t)a[2]<<8|a[3];}
int aic8800_netdev_work(const struct aic8800_netdev *n,uint64_t now)
{assert(n==&app.station.netdev);return n->initialized&&!n->failed&&!n->parked&&n->next<=now;}
uint64_t aic8800_netdev_deadline(const struct aic8800_netdev *n)
{assert(n==&app.station.netdev);return n->initialized&&!n->failed&&!n->parked?n->next:UINT64_MAX;}
unsigned aic8800_netdev_tx_depth(const struct aic8800_netdev *n){assert(n==&app.station.netdev);return trail_depth;}
uint64_t aic8800_netdev_sent(const struct aic8800_netdev *n){assert(n==&app.station.netdev);return n->initialized?net_sent:0u;}
static bool discovery_active, goodbye_pending;
bool net_ssh_discovery(struct net *n,const char *name,uint16_t port,uint64_t run,const uint8_t fingerprint[32])
{
    assert(n==&fake_net&&!strcmp(name,"bench")&&port==22&&run==app.config.lan_run&&fingerprint[0]==1);
    discovery_active=true;
    return true;
}
bool net_ssh_hostname(struct net *n,const char *requested,char name[NET_SSH_NAME_MAX+1])
{
    assert(n==&fake_net&&discovery_active&&!strcmp(requested,"renamed"));
    strcpy(name,requested);
    return true;
}
void net_ssh_discovery_stop(struct net *n)
{
    assert(n==&fake_net);
    if (discovery_active) goodbye_pending=true;
    discovery_active=false;
}
/* Every published record goes at the fence; an application's service is published and withdrawn through the calls. */
void net_mdns_close(struct net *n)
{
    assert(n==&fake_net);
    if (discovery_active) goodbye_pending=true;
    discovery_active=false;
}
static unsigned mdns_published;
static int mdns_handle=-1;
int net_mdns_publish(struct net *n,const char *name,const char *type,uint16_t port,const uint8_t *txt,size_t txt_bytes)
{
    assert(n==&fake_net&&!strcmp(name,"bench")&&!strcmp(type,"_demo._tcp")&&port==8080&&txt_bytes==5&&!memcmp(txt,"\004a=bc",5));
    ++mdns_published;
    return mdns_handle=2;
}
void net_mdns_unpublish(struct net *n,int handle){assert(n==&fake_net&&handle==mdns_handle);mdns_handle=-1;}
bool net_control_pending(const struct net *n){assert(n==&fake_net);return goodbye_pending;}
uint32_t net_address(const struct net *n){assert(n==&fake_net);return net_has_address?0x0a000002u:0u;}
void net_resolve(struct net *n,const char *name,void (*done)(void *,uint32_t),void *ctx,uint64_t now)
{
    assert(n==&fake_net&&!resolve_done&&now==time_us&&strlen(name)==app.config.resolve_bytes&&
        !memcmp(name,app.config.resolve_name,app.config.resolve_bytes));
    ++net_resolves;resolve_done=done;resolve_context=ctx;
}
uint32_t net_gateway(const struct net *n)
{assert(n==&fake_net);return net_has_address?UINT32_C(0xc0000201):0;}

void net_echo(struct net *n,uint32_t address,void (*done)(void *,uint32_t),void *ctx,uint64_t now)
{
    assert(n==&fake_net&&now==time_us&&address&&done&&!echo_wait.done);
    echo_wait.address=address;echo_wait.context=ctx;echo_wait.done=done;
}
void net_query_cancel(struct net *n,void *ctx)
{
    assert(n==&fake_net);
    if(resolve_done&&resolve_context==ctx){resolve_done=NULL;resolve_context=NULL;}
    if(echo_wait.done&&echo_wait.context==ctx){echo_wait.done=NULL;echo_wait.context=NULL;}
}
static struct net_sock *sock_open(unsigned peer,uint32_t tx_size,uint32_t rx_size)
{
    assert(!net_open);
    struct net_sock *s=calloc(1,sizeof(*s));assert(s&&(s->tx=calloc(tx_size,1))&&(s->rx=calloc(rx_size,1)));
    ss_kernel_init(&s->k,&s->sh,s->tx,tx_size,s->rx,rx_size);s->peer=peer;++net_moves;
    return net_open=s;
}
/* The network's own discovery socket asks for port 0 and no options. An application's socket (the UDP call) carries the
 * port and ring sizes it chose, takes none of the exchange's socket, and fails when the port is the one taken. */
static struct net_sock udp_call_socket;
static unsigned udp_closed;
static uint16_t udp_call_port,udp_call_taken;
struct net_sock *net_udp_open(struct net *n,uint16_t port,const struct net_sock_opts *o)
{
    assert(n==&fake_net);
    if(o){udp_call_port=port;return port&&port==udp_call_taken?NULL:&udp_call_socket;}
    assert(!port);
    return sock_open(PEER_DISCOVERY,1u<<20,1u<<20);
}
struct net_sock *net_tcp_connect(struct net *n,uint32_t addr,uint16_t port,const struct net_sock_opts *o,uint64_t now)
{
    /* The exchange's rings: 2 MiB each way (radio.c owner_serve). */
    assert(n==&fake_net&&o&&o->tx_size==2u<<20&&o->rx_size==2u<<20&&now==time_us);
    const unsigned peer=addr==ipv4(lan_address)&&port==LAN_PORT?PEER_LOCAL:addr==ipv4(answer)&&port==DATA_PORT?PEER_HTTP:0u;
    assert(peer);return sock_open(peer,o->tx_size,o->rx_size);
}
/* The owner handles an accept after link loss without consulting TCP. */
struct net_sock *net_tcp_listen(struct net *n,uint16_t port,const struct net_sock_opts *o,unsigned backlog)
{(void)n;(void)port;(void)o;(void)backlog;assert(0);return NULL;}
struct net_sock *net_tcp_accept(struct net_sock *listener){(void)listener;assert(0);return NULL;}
uint16_t net_sock_port(const struct net_sock *s){assert(s==&udp_call_socket);return udp_call_port?udp_call_port:54321;}
void net_sock_set_app(struct net_sock *s,void *app){(void)app;assert(s==&udp_call_socket);}
struct ss_shared *net_sock_shared(struct net_sock *s,uint8_t **tx,uint8_t **rx)
{assert(s&&(s==net_open||s==&udp_call_socket));if(s==&udp_call_socket){*tx=*rx=NULL;return &s->sh;}*tx=s->tx;*rx=s->rx;return &s->sh;}
void net_notify(struct net *n,struct net_sock *s){assert(n==&fake_net&&s&&s==net_open);++net_notifies;}
/* The fake's streams have no TCP connection behind them; the timeline's TCP counts, which would read one, are off. */
struct stcp_conn *net_sock_tcp(struct net_sock *s){assert(s&&s==net_open);return NULL;}
void stcp_info(const struct stcp_conn *c,struct stcp_info *out){(void)c;(void)out;assert(0);}
static size_t rx_room(const struct net_sock *s){return s->k.rx_size-(size_t)(s->k.rx_prod-s->k.rx_seen);}
static void rx_put(struct net_sock *s,const void *p,size_t n)
{assert(n<=rx_room(s));ss_ring_write(s->rx,s->k.rx_size,s->k.rx_prod,p,n);s->k.rx_prod+=n;++net_moves;}
/* The client's next bytes on the stream, at most n of them. */
static size_t tx_take(struct net_sock *s,uint8_t *p,size_t n)
{
    const size_t ready=(size_t)(s->k.tx_seen-s->k.tx_cons);if(n>ready)n=ready;
    ss_ring_read(s->tx,s->k.tx_size,s->k.tx_cons,p,n);s->k.tx_cons+=n;if(n)++net_moves;
    return n;
}
static void discovery_step(struct net_sock *s)
{
    while(s->k.tx_seen-s->k.tx_cons>=SS_RECORD_HEADER){
        uint8_t h[SS_RECORD_HEADER],p[64];
        ss_ring_read(s->tx,s->k.tx_size,s->k.tx_cons,h,sizeof(h));
        const size_t len=(size_t)(h[0]|h[1]<<8);
        assert(len<=sizeof(p)&&s->k.tx_seen-s->k.tx_cons>=SS_RECORD_HEADER+len);
        ss_ring_read(s->tx,s->k.tx_size,s->k.tx_cons+SS_RECORD_HEADER,p,len);s->k.tx_cons+=SS_RECORD_HEADER+len;++net_moves;
        const uint32_t to=(uint32_t)h[4]|(uint32_t)h[5]<<8|(uint32_t)h[6]<<16|(uint32_t)h[7]<<24;
        /* The ask: a broadcast to the peer's port naming the run. */
        assert((unsigned)(h[2]|h[3]<<8)==LAN_PORT&&to==0xffffffffu&&len==LAN_NAMED_BYTES&&
            !memcmp(p,"sunstone-lan-peer?",18)&&!memcmp(p+18,&lan_run,8));
        ++lan_asks;
        if(lan_variant==LAN_NONE||(lan_asks<2&&lan_variant!=LAN_OTHER_RUN))continue;
        const uint32_t from=ipv4(lan_address);
        uint8_t a[SS_RECORD_HEADER+LAN_NAMED_BYTES]={LAN_NAMED_BYTES,0,LAN_PORT&255u,LAN_PORT>>8,
            (uint8_t)from,(uint8_t)(from>>8),(uint8_t)(from>>16),(uint8_t)(from>>24)};
        memcpy(a+8,"sunstone-lan-peer!",18);memcpy(a+26,lan_variant==LAN_OTHER_RUN?&lan_other_run:&lan_run,8);
        rx_put(s,a,sizeof(a));
    }
}
/* The HTTP server: the request must arrive whole and in order; then the response, each chunk once the client has read
 * the last: 5 bytes, the header less its last 2, then full payloads. DATA_TIMEOUT's server stops after two chunks. */
static void http_take(struct net_sock *s)
{
    uint8_t b[SUNSTONE_NET_BYTES];size_t n;
    while((n=tx_take(s,b,sizeof(b))))for(size_t i=0;i<n;++i){
        assert(data_request_seen<app.config.data_request_bytes&&b[i]==(uint8_t)app.config.data_request[data_request_seen]);
        ++data_request_seen;
    }
}
static void http_step(struct net_sock *s)
{
    http_take(s);
    if(data_request_seen<app.config.data_request_bytes||data_offset==data_response_bytes||s->k.rx_prod!=s->k.rx_seen||
       (data_variant==DATA_TIMEOUT&&data_chunk==2))return;
    unsigned want=data_chunk==0?5u:data_chunk==1?data_header_bytes-7u:SUNSTONE_NET_BYTES;
    if(want>data_response_bytes-data_offset)want=data_response_bytes-data_offset;
    rx_put(s,data_response+data_offset,want);data_offset+=want;++data_chunk;
}
/* The peer's TCP stream, by what it expects next. */
enum {LOCAL_GO,LOCAL_UP,LOCAL_REPORT,LOCAL_DOWN,LOCAL_ACK,LOCAL_FRAMES};
static unsigned local_state;
static void local_byte(uint8_t b)
{
    switch(local_state){
    case LOCAL_UP:
        if(!b){++lan_up;break;}
        /* The end byte reached the stack once the duration had passed, and not much later. */
        assert(b=='E'&&lan_end_at>=lan_go_at+LAN_UP_MS*1000u&&lan_end_at<lan_go_at+LAN_UP_MS*1000u+1000u);
        ++lan_ends;lan_end_at=0;lan_report_at=0;local_state=LOCAL_REPORT;break;
    case LOCAL_REPORT:
        lan_report[lan_report_at++]=b;
        if(lan_report_at<LAN_REPORT_BYTES)break;
        /* No Wi-Fi worker answers in this model: the report is empty. */
        assert(!memcmp(lan_report,"SSTA",4));for(unsigned i=4;i<LAN_REPORT_BYTES;++i)assert(!lan_report[i]);
        ++lan_reports;local_state=lan_go<BOARD_RADIO_LAN_UPLOADS?LOCAL_GO:LOCAL_DOWN;break;
    case LOCAL_ACK:assert(b=='D'&&lan_reports==BOARD_RADIO_LAN_UPLOADS&&lan_down==4194304u);lan_acks=1;local_state=LOCAL_FRAMES;break;
    case LOCAL_FRAMES:
        if(lan_frame_at<16)lan_head[lan_frame_at]=b;else assert(!b);
        if(++lan_frame_at<LAN_FRAME_BYTES)break;
        {
            uint32_t head[4];memcpy(head,lan_head,16);
            assert(head[0]==0x52465353u&&(int)head[1]>lan_last_slot&&head[3]>=lan_skipped&&
                head[3]-lan_skipped==head[1]-(uint32_t)(lan_last_slot+1));
            lan_last_slot=(int)head[1];lan_skipped=head[3];lan_frame_at=0;++lan_frames;
        }
        break;
    default:assert(!"the peer expects no bytes while it sends");
    }
}
static void local_take(struct net_sock *s,size_t most)
{
    uint8_t b[LINK_BYTES];size_t n;
    while(most&&(n=tx_take(s,b,most<sizeof(b)?most:sizeof(b)))){
        if(lan_variant==LAN_SKIP&&local_state==LOCAL_FRAMES&&lan_frames==3&&!lan_jumped){time_us+=100000;lan_jumped=1;}
        for(size_t i=0;i<n;++i)local_byte(b[i]);
        most-=n;
    }
}
static void local_step(struct net_sock *s)
{
    /* When each upload's end byte reached the stack: the first nonzero byte after the go message, found as the bytes
     * enter the TX ring; the peer reads it later, behind the link's backlog. */
    for(;s->scanned<s->k.tx_seen;++s->scanned){
        uint8_t b;ss_ring_read(s->tx,s->k.tx_size,s->scanned,&b,1);
        if(b&&local_state==LOCAL_UP&&!lan_end_at)lan_end_at=time_us;
    }
    if(s->k.tx_seen-s->k.tx_cons==s->k.tx_size){++net_full_passes;if(local_state==LOCAL_FRAMES)++stream_full_passes;}
    if(lan_variant==LAN_STALL&&local_state==LOCAL_FRAMES&&lan_frames==3&&!lan_stall_until)lan_stall_until=time_us+LAN_STALL_US;
    if(time_us>=lan_stall_until)local_take(s,LINK_BYTES);
    if(local_state==LOCAL_GO&&s->k.rx_prod==s->k.rx_seen){
        const uint8_t go[LAN_GO_BYTES]={lan_variant==LAN_BAD_GO?'X':'G',(uint8_t)LAN_UP_MS,(uint8_t)(LAN_UP_MS>>8)};
        const unsigned n=!lan_go&&!lan_go_part?1u:LAN_GO_BYTES-lan_go_part; /* the first message in two parts */
        rx_put(s,go+lan_go_part,n);lan_go_part+=n;
        if(lan_go_part==LAN_GO_BYTES){lan_go_part=0;++lan_go;lan_go_at=time_us;local_state=LOCAL_UP;}
    }
    /* The download: zero bytes, the last one nonzero. */
    static const uint8_t zeros[65536];
    while(local_state==LOCAL_DOWN&&rx_room(s)){
        size_t n=4194304u-lan_down;if(n>rx_room(s))n=rx_room(s);if(n>sizeof(zeros))n=sizeof(zeros);
        rx_put(s,zeros,n);lan_down+=(unsigned)n;
        if(lan_down==4194304u){ss_ring_write(s->rx,s->k.rx_size,s->k.rx_prod-1u,"E",1);local_state=LOCAL_ACK;}
    }
}
/* One pass of the network task. */
static void network_task_pass(struct a733_radio *station)
{
    const struct aic8800_netdev *d=&station->netdev;
    if(!d->initialized||d->parked)return;
    if(echo_wait.done){
        void (*done)(void *,uint32_t)=echo_wait.done;echo_wait.done=NULL;
        done(echo_wait.context,echo_wait.address);
    }
    if(resolve_done&&resolver>=0){
        void (*done)(void *,uint32_t)=resolve_done;resolve_done=NULL;++net_moves;done(resolve_context,resolver?ipv4(answer):0u);}
    struct net_sock *s=net_open;
    if(!s)return;
    ss_kernel_awake(&s->k);
    const uint64_t tx=s->k.tx_seen,rx=s->k.rx_seen;
    assert(ss_kernel_read(&s->k));
    if(s->k.tx_seen!=tx||s->k.rx_seen!=rx)++net_moves;
    /* A stream's handshake completes in the pass after its connect. */
    if(s->peer==PEER_DISCOVERY)discovery_step(s);
    else if(!s->connected){s->connected=1;s->k.status|=SS_ST_CONNECTED;++net_moves;}
    else if(s->peer==PEER_HTTP)http_step(s);else local_step(s);
    (void)ss_kernel_publish(&s->k);
    /* Sleeping: the client's next publication calls net_notify. */
    (void)ss_kernel_sleep(&s->k);
}
void net_sock_close(struct net_sock *s)
{
    if(s==&udp_call_socket){++udp_closed;return;}
    assert(s&&s==net_open);
    /* A stream socket sends what its TX ring holds, then its FIN: the far end reads the rest and the stream's end. */
    assert(ss_kernel_read(&s->k));
    if(s->peer==PEER_LOCAL)local_take(s,SIZE_MAX);
    else if(s->peer==PEER_HTTP)http_take(s);
    assert(s->k.tx_seen==s->k.tx_cons);
    if(s->peer==PEER_HTTP)++data_closes;else ++lan_closes;
    free(s->tx);free(s->rx);free(s);net_open=NULL;++net_moves;
}
/* The client task's pass. */
static unsigned released_queries;
static void query_release(struct sunstone_net_query *q)
{assert(q);++released_queries;}

/* The first call of a boot comes before the radio is built: it opens the station and waits in the queue. */
static unsigned station_opens;
int os_radio_station_open(void){++station_opens;return 0;}
static struct sunstone_net_call first_call={.op=SUNSTONE_NET_CALL_CLOSE,.task=client_task};
static void call_before_radio(void)
{
    assert(sunstone_net_call_post(&first_call)&&station_opens==1&&!owner_wakes&&!client_wakes);
    assert(atomic_load(&first_call.state)==SUNSTONE_NET_CALL_POSTED);
}
/* A radio that cannot be built ends the waiting calls, and the queue takes no more. */
static void refused_calls(void)
{
    const unsigned releases=released_queries,wakes=client_wakes,os_wakes=os_task_wakes;
    struct sunstone_net_query ping={.name="gateway",.deadline=time_us+1,.release_owner=query_release};
    struct sunstone_net_call listen={.op=SUNSTONE_NET_CALL_LISTEN,.task=client_task,.port=22};
    struct sunstone_net_call echo={.op=SUNSTONE_NET_CALL_PING,.task=client_task,.query=&ping};
    assert(sunstone_net_call_post(&listen)&&sunstone_net_call_post(&echo));
    board_radio_refuse_calls();
    assert(atomic_load(&listen.state)==SUNSTONE_NET_CALL_DONE&&!listen.result);
    assert(atomic_load(&echo.state)==SUNSTONE_NET_CALL_DONE&&!echo.result&&ping.status==SUNSTONE_NET_LINK_LOST);
    assert(client_wakes==wakes+2&&os_task_wakes==os_wakes+2&&released_queries==releases+1);
    board_radio_refuse_calls();
    assert(!sunstone_net_call_post(&listen)&&client_wakes==wakes+2&&station_opens==1);
}

/* An application's UDP socket is opened on the port its call names, and a port that is taken fails the call. */
static void udp_calls(void)
{
    struct sunstone_net_call open={.op=SUNSTONE_NET_CALL_UDP,.task=client_task,.port=5000,.ring_bytes=4096};
    assert(sunstone_net_call_post(&open));
    owner_calls(&app,1);
    assert(atomic_load(&open.state)==SUNSTONE_NET_CALL_DONE&&open.result==1&&open.sock==&udp_call_socket&&udp_call_port==5000);
    assert(open.handle==5000);
    struct sunstone_net_call automatic={.op=SUNSTONE_NET_CALL_UDP,.task=client_task,.ring_bytes=4096};
    assert(sunstone_net_call_post(&automatic));
    owner_calls(&app,1);
    assert(atomic_load(&automatic.state)==SUNSTONE_NET_CALL_DONE&&automatic.result==1&&!automatic.port&&automatic.handle==54321);
    udp_call_taken=5001;
    struct sunstone_net_call taken={.op=SUNSTONE_NET_CALL_UDP,.task=client_task,.port=5001,.ring_bytes=4096};
    assert(sunstone_net_call_post(&taken));
    owner_calls(&app,1);
    assert(atomic_load(&taken.state)==SUNSTONE_NET_CALL_DONE&&!taken.result&&!taken.sock&&udp_call_port==5001);
    udp_call_taken=0;
}
/* Exercise the service queue beside the address-stage client. A network pass
 * delivers the modeled peer's echo; canceling DNS must leave that echo live. */
static void service_queries(void)
{
    const unsigned releases=released_queries,wakes=client_wakes;
    const uint64_t start=time_us;
    struct sunstone_net_query ping={.name="gateway",.deadline=start+2,.release_owner=query_release};
    struct sunstone_net_query dns={.name=app.config.resolve_name,.deadline=start+2,.release_owner=query_release};
    struct sunstone_net_call echo={.op=SUNSTONE_NET_CALL_PING,.task=client_task,.query=&ping};
    struct sunstone_net_call lookup={.op=SUNSTONE_NET_CALL_LOOKUP,.task=client_task,.query=&dns};
    assert(sunstone_net_call_post(&echo)&&sunstone_net_call_post(&lookup));
    owner_calls(&app,1);
    assert(atomic_load(&echo.state)==SUNSTONE_NET_CALL_POSTED&&echo_wait.context==&ping);
    assert(atomic_load(&lookup.state)==SUNSTONE_NET_CALL_POSTED&&resolve_context==&dns);
    sunstone_net_query_cancel(&dns);
    owner_calls(&app,1);
    assert(atomic_load(&lookup.state)==SUNSTONE_NET_CALL_DONE&&!lookup.result&&dns.status==SUNSTONE_NET_CANCELED);
    assert(!resolve_done&&echo_wait.done);
    ++time_us;network_task_pass(&app.station);owner_calls(&app,1);
    assert(atomic_load(&echo.state)==SUNSTONE_NET_CALL_DONE&&echo.result&&ping.status==SUNSTONE_NET_OK);
    assert(ping.address==net_gateway(&fake_net)&&ping.elapsed==time_us-start);

    struct sunstone_net_query late={.name="gateway",.deadline=time_us+1,.release_owner=query_release};
    struct sunstone_net_call timeout={.op=SUNSTONE_NET_CALL_PING,.task=client_task,.query=&late};
    assert(sunstone_net_call_post(&timeout));
    owner_calls(&app,1);
    assert(echo_wait.done&&echo_wait.context==&late);
    ++time_us;owner_calls(&app,1);network_task_pass(&app.station);
    assert(atomic_load(&timeout.state)==SUNSTONE_NET_CALL_DONE&&!timeout.result&&late.status==SUNSTONE_NET_TIMEOUT);
    assert(!echo_wait.done&&client_wakes==wakes+3&&released_queries==releases+3);
    udp_calls();
}
static int client_poll(void)
{const TaskHandle_t owner=task;task=client_task;const int r=board_radio_client_poll(&app);task=owner;return r;}
/* Both tasks until the client's exchange ends: each round advances the clock 10 us and runs the client's pass, then the
 * owner's poll with the network task's pass. A round in which neither changed anything waits, as board_radio_client_wait
 * and the owner do, for the earliest timer: the pending operation's bound (net_until), the frame stream's next slot
 * (lan_until) or a stalled peer's return. Each answer the discovery waits for is bounded by LAN_ANSWER_US from its
 * request. tx_waits counts the rounds that ended with the client waiting for room in the TX ring. */
static void exchange(unsigned limit)
{
    const unsigned parks=park_calls;uint64_t asked=0;
    for(unsigned rounds=0;!atomic_load(&app.data_done);){
        assert(++rounds<limit);time_us+=10;
        if(data_variant==DATA_DEADLINE&&app.data_step==4&&app.data.receives==1)time_us=3000000; /* the client's bound */
        const uint64_t before[5]={app.net_number,app.lan_step,app.data_step,app.client_pending,net_moves};
        assert(client_poll()==0);
        if(app.lan_step==LAN_ANSWER&&before[1]!=LAN_ANSWER)asked=time_us;
        if(app.net_wait==SS_WAIT_TX)++tx_waits;
        if(!atomic_load(&app.data_done))assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&park_calls==parks);
        const uint64_t after[5]={app.net_number,app.lan_step,app.data_step,app.client_pending,net_moves};
        if(memcmp(before,after,sizeof(before))||atomic_load(&app.data_done))continue;
        uint64_t until=app.client_pending?app.net_until:app.lan_until;
        assert(until>time_us&&(app.lan_step!=LAN_ANSWER||until==asked+LAN_ANSWER_US));
        if(lan_stall_until>time_us&&lan_stall_until<until)until=lan_stall_until;
        time_us=until;
    }
}
/* The USB task owns a single network for the image. Model ECM at its
 * carrier boundary and the IP task at net.h, as for the Wi-Fi exchange. */
#include "../apps/os/usb-net.c"
static TaskHandle_t wired;
static int carrier,starts,creates,downs,ups,leases;
TaskHandle_t os_usb_net_owner(void){return wired;}
int os_usb_net_open(void){++starts;return 1;}
uint64_t os_usb_net_attachment(void){return 1;}
int usb_ecm_start(struct sunstone_usb_transport *usb,uint64_t id){return usb&&id==1;}
int usb_ecm_poll(struct net_dev **dev,const uint8_t **frame,size_t *bytes)
{
    static struct net_dev nic={.mac={2,1,2,3,4,5}};
    *dev=&nic;*frame=NULL;*bytes=0;
    return carrier;
}
bool usb_ecm_stop(void){return true;}
struct net *net_create(const struct net_env *env,struct net_dev *dev,const struct net_params *p)
{
    assert(env->ctx==wired&&dev->mac[0]==2&&!p);++creates;return &fake_net;
}
void *net_sock_app(const struct net_sock *s){(void)s;return client_task;}
void net_dhcp_start(struct net *n,uint64_t now){assert(n==&fake_net&&now==time_us);++leases;}
void net_link_up(struct net *n,uint64_t now){assert(n==&fake_net&&now==time_us);++ups;}
void net_link_down(struct net *n,uint64_t now){assert(n==&fake_net&&now==time_us);net_has_address=0;++downs;}
void net_rx(struct net *n,const uint8_t *f,size_t len,uint64_t now){(void)n;(void)f;(void)len;(void)now;assert(0);}
void net_rx_end(struct net *n,uint64_t now){(void)n;(void)now;assert(0);}
uint64_t net_pass(struct net *n,uint64_t now){assert(n==&fake_net&&now==time_us);return now+100;}

static void wired_calls(void)
{
    struct sunstone_usb_transport usb={0};
    struct sunstone_net_call open={.op=SUNSTONE_NET_CALL_UDP,.task=client_task,.port=5000,.ring_bytes=4096};
    wired=app.config.station.owner_task=task;
    ce_bytes=16;
    assert(!sunstone_net_call_post(&(struct sunstone_net_call){.op=SUNSTONE_NET_CALL_WIFI_UPDATE,.task=client_task}));
    assert(sunstone_net_call_post(&open)&&starts==1&&!station_opens);
    board_radio_refuse_calls(); /* A missing Bluetooth radio must not close the wired queue. */
    assert(os_usb_net_poll(&usb)==UINT64_MAX&&!creates);
    struct sunstone_net_call cancel={.op=SUNSTONE_NET_CALL_LISTEN,.task=client_task};
    assert(sunstone_net_call_post(&cancel)&&os_usb_net_poll(&usb)==UINT64_MAX);
    sunstone_net_call_cancel(&cancel);
    assert(os_usb_net_poll(&usb)==UINT64_MAX&&atomic_load(&cancel.state)==SUNSTONE_NET_CALL_DONE&&!cancel.result);
    carrier=1;net_has_address=0;
    assert(os_usb_net_poll(&usb)==time_us+100&&creates==1&&leases==1);
    assert(atomic_load(&open.state)==SUNSTONE_NET_CALL_POSTED);
    net_has_address=1;
    os_usb_net_poll(&usb);
    assert(atomic_load(&open.state)==SUNSTONE_NET_CALL_DONE&&open.result&&open.handle==5000);
    uint32_t lease;
    assert(os_usb_net_address(&lease)&&lease==0x0a000002u);
    struct sunstone_net_call service={.op=SUNSTONE_NET_CALL_MDNS_PUBLISH,.task=client_task,.name="bench",
        .type="_demo._tcp",.port=8080,.txt=(const uint8_t *)"\004a=bc",.txt_bytes=5};
    assert(sunstone_net_call_post(&service));
    os_usb_net_poll(&usb);
    assert(service.result&&mdns_handle==2);
    /* Detach during a blocking DNS request. Only the OS wait should wake. */
    app.config.resolve_name="example.com";app.config.resolve_bytes=11;
    struct sunstone_net_query dns={.name=app.config.resolve_name,.deadline=time_us+100};
    struct sunstone_net_call lookup={.op=SUNSTONE_NET_CALL_LOOKUP,.task=client_task,.query=&dns};
    const unsigned wakes=client_wakes,os_wakes=os_task_wakes;
    assert(sunstone_net_call_post(&lookup));
    os_usb_net_poll(&usb);
    assert(resolve_done&&resolve_context==&dns);
    carrier=-1;os_usb_net_poll(&usb);
    assert(downs==1&&!net_has_address&&os_usb_net_address(&lease)&&!lease);
    carrier=0;
    service.op=SUNSTONE_NET_CALL_MDNS_UNPUBLISH;
    struct sunstone_net_call close={.op=SUNSTONE_NET_CALL_CLOSE,.task=client_task,.sock=open.sock};
    assert(sunstone_net_call_post(&service)&&sunstone_net_call_post(&close));
    assert(os_usb_net_poll(&usb)==UINT64_MAX&&close.result&&udp_closed==1&&mdns_handle==-1);
    assert(atomic_load(&service.state)==SUNSTONE_NET_CALL_DONE&&service.result);
    assert(atomic_load(&lookup.state)==SUNSTONE_NET_CALL_DONE&&!lookup.result&&dns.status==SUNSTONE_NET_LINK_LOST);
    assert(!resolve_done&&client_wakes==wakes+2&&os_task_wakes==os_wakes+3);
    mdns_published=0;
    carrier=1;os_usb_net_poll(&usb);
    assert(ups==1&&leases==2&&creates==1&&!station_opens);
    os_usb_net_stop();
    assert(os_usb_net_address(&lease)==-1&&!lease);
    puts("PASS board radio: USB Ethernet selects one IP owner, waits for DHCP, closes offline and restarts DHCP after detach");
    /* Begin the independent Wi-Fi image. */
    wired=NULL;atomic_store(&call_head,NULL);
    app.config.station.owner_task=NULL;
    owner_wakes=client_wakes=os_task_wakes=entropy_begins=ce_draws=0;
}
int main(void)
{
    wired_calls();
    /* The application's statement chooses the station's power save; without one the profile's mode stands. */
    assert(wifi_power(NULL,AIC8800_WIFI_POWER_OFF)==AIC8800_WIFI_POWER_OFF&&wifi_power(NULL,AIC8800_WIFI_POWER_ON)==AIC8800_WIFI_POWER_ON);
    assert(wifi_power(&(struct ss_wifi){SS_WIFI_LOW_POWER},AIC8800_WIFI_POWER_OFF)==AIC8800_WIFI_POWER_ON);
    assert(wifi_power(&(struct ss_wifi){SS_WIFI_LOW_LATENCY},AIC8800_WIFI_POWER_ON)==AIC8800_WIFI_POWER_OFF);
    struct board_radio_profile admitted={.magic=BOARD_RADIO_PROFILE_MAGIC,.version=3,.bytes=sizeof(admitted),
        .platform_authority=1,.ce_authority=2,.secure_ce_authority=3,.entropy_record=4,
        .characterization_record=5,.startup_test_record=6,.health_enable_epoch=7,
        .platform_evidence={1},.ce_evidence={2},.entropy_evidence={3},
        .startup_deadline_us=8000,.client_deadline_us=9500,.peer_port=80,.request_bytes=4,.response_bytes=4,
        .client_timeout_ticks=3,.firmware_address={0x43010000,0x43020000,0x43030000,0x43040000},
        .firmware_bytes={1708,28468,23272,341260}};
    memcpy(admitted.chip_id,id.words,sizeof(admitted.chip_id));
    uint8_t digest[32];storage_digest_bytes(&admitted,sizeof(admitted),digest);
    /* The full-station profile (versions 3 to 6, a client or listener TCP exchange) is refused at admission: its exchanges
     * ran on a socket service that no longer exists. A profile of that version is refused even when it is complete and
     * its digest is right, and the supervised uploads are refused too. */
    for(uint32_t version=BOARD_RADIO_PROFILE_VERSION;version<=BOARD_RADIO_PROFILE_LISTENER_SUPERVISED_VERSION;++version){
        struct board_radio_profile full=admitted;full.version=version;
        if(version>=BOARD_RADIO_PROFILE_LISTENER_VERSION){full.tcp_mode=1;full.peer_address[0]=10;}
        storage_digest_bytes(&full,sizeof(full),digest);
        assert(!startup_profile_valid(&full,digest,&id));
    }
    call_before_radio();
    shared.used=1;
    atomic_init(&recovery_state,1);
    {
        /* Init admission, task ownership, pre-init service calls drained once ONLINE, and call refusal. */
        struct board_radio_config c={.shared=&shared,.chip_id=&id,.recovery_state=&recovery_state,
            .station={.owner_task=task,.bootstrap_deadline=500,
                .wifi={.channel_count=2,.channels={{.frequency=2412},{.frequency=2437}}}},
            .security={.entropy=os_ce_entropy_bytes,.entropy_record=9,.beacon_record=9,
                .ticks_per_second=1000000,.command_timeout=1000},
            .network={.bootstrap=task,.clients={client_task},
                .network={.dhcp=1,.entropy_record=9,.tx_timeout=5,.address_timeout=5}},
            .startup_deadline_us=8000,.scan_timeout_us=1000,.connect_timeout_us=500,.security_timeout_us=700,
            .address_timeout_us=2000,.resolve_name="example.com",.resolve_bytes=11,.resolve_timeout=40,
            .scan_only=1,.associate=1,.address=1,.report_memory={arena_allocate,arena_release,&allocations}};
        c.scan_only=0;assert(!board_radio_init(&app,&c)&&!app.self);c.scan_only=1;
        c.chip_id=NULL;assert(!board_radio_init(&app,&c)&&!app.self);c.chip_id=&id;
        assert(board_radio_init(&app,&c));assert(!board_radio_init(&app,&c));
        scheduler=taskSCHEDULER_RUNNING;
        task=(TaskHandle_t)(uintptr_t)2;assert(board_radio_poll(&app)==BOARD_RADIO_INVALID);
        task=c.station.owner_task;
        staged=1;scan_events_left=0;scan_finished=0;entropy_is_ready=0;entropy_is_failed=0;ce_bytes=64;
        app.station.dispatcher.initialized=1;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.stage==SCANNING);
        scan_events_left=3;(void)board_radio_poll(&app);scan_finished=1;(void)board_radio_poll(&app);
        entropy_is_ready=1;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.stage==CONNECTING);
        app.station.wifi.link=AIC8800_WIFI_SECURITY_PENDING;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.stage==SECURING);
        app.station.wifi.link=AIC8800_WIFI_SECURED;app.station.supplicant.state=AIC8800_SUPPLICANT_AUTHORIZED;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.stage==ONLINE);
        station_result=A733_STATION_NETWORK;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING);
        /* Posted before the radio was built, kept through its start and performed once the network runs. */
        assert(atomic_load(&first_call.state)==SUNSTONE_NET_CALL_DONE&&first_call.result==1);
        refused_calls();
        station_result=A733_STATION_MANAGEMENT;ce_bytes=0;entropy_is_ready=0;scan_events_left=0;scan_finished=0;
        assert(board_radio_external_failure(&app)==BOARD_RADIO_RETAINED&&(atomic_load(&recovery_state)&4)&&
            atomic_load(&app.failed));
        a733_radio_report_release(&app.report);
        scan_calls=take_scan_calls=0;
    }
    /* The staged service with no credential: guard request, scan before anything else, no
     * entropy, connect or network, and a terminal SCANNED result with every access point recorded. */
    memset(&app,0,sizeof(app));staged=1;scan_events_left=3;scan_finished=0;report_used=0;
    unsigned begins_before=entropy_begins,connects_before=connects,network_before=network_calls,security_before=security_calls;
    struct board_radio_config scan_only={.shared=&shared,.chip_id=&id,.recovery_state=&recovery_state,
        .station={.owner_task=task,.bootstrap_deadline=500},
        .startup_deadline_us=8000,.scan_timeout_us=1000,.scan_only=1,.first_run_guard=1,
        .report_memory={arena_allocate,arena_release,&allocations}};
    atomic_store(&recovery_state,1);atomic_store(&app.failed,0);scheduler=taskSCHEDULER_NOT_STARTED;
    scan_only.scan_timeout_us=0;assert(!board_radio_init(&app,&scan_only)&&!app.self);scan_only.scan_timeout_us=1000;
    scan_only.report_memory.allocate=NULL;assert(!board_radio_init(&app,&scan_only)&&!app.self);
    scan_only.report_memory.allocate=arena_allocate;
    assert(board_radio_init(&app,&scan_only)&&guard_calls==1&&board_radio_report(&app));
    scheduler=taskSCHEDULER_RUNNING;app.station.dispatcher.initialized=1;time_us=100;
    /* The net client task has nothing to do and must not fail the station: the first probe run retained the radio
     * at its first poll because this returned -1 and revoked the owner's recovery state. */
    task=(TaskHandle_t)(uintptr_t)5;
    assert(board_radio_client_poll(&app)==0&&!(atomic_load(&recovery_state)&4)&&!atomic_load(&app.failed));
    task=scan_only.station.owner_task;
    assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&scan_calls==1&&app.stage==SCANNING);
    assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.stage==SCANNING&&take_scan_calls==1);
    assert(board_radio_report(&app)->ap_count==2&&board_radio_report(&app)->head.aps_reported==3);
    scan_finished=1;
    assert(board_radio_poll(&app)==BOARD_RADIO_SCANNED&&app.stage==SCANNED);
    assert(board_radio_poll(&app)==BOARD_RADIO_SCANNED&&scan_calls==1);
    {
        const struct a733_radio_report *report=board_radio_report(&app);
        assert(report->head.stage==A733_RADIO_STAGE_SCANNED&&!report->head.failed&&report->head.aps_reported==3);
        /* The scan's record keeps no SSID, though the scan heard both names. */
        static const uint8_t no_name[32];
        assert(report->ap_count==2&&!report->aps[0].ssid_bytes&&!memcmp(report->aps[0].ssid,no_name,32)&&
            report->aps[0].rssi_dbm==-41&&report->aps[0].channel==6);
        assert(!report->aps[1].ssid_bytes&&!memcmp(report->aps[1].ssid,no_name,32)&&report->aps[1].channel==36);
        uint8_t record[512];size_t bytes=a733_radio_report_encode(report,record,sizeof(record));
        assert(bytes==sizeof(report->head)+2*sizeof(struct a733_radio_result_ap)+sizeof(struct a733_radio_scan_counts));
        /* Three sightings of two BSSIDs: listed = sightings - merges. */
        assert(report->scan.sightings==3&&report->scan.merges==1&&report->scan.sightings-report->scan.merges==report->ap_count);
    }
    assert(entropy_begins==begins_before&&connects==connects_before&&network_calls==network_before&&security_calls==security_before);
    /* Shutdown: refused unless the transport is quiet, then only the platform is polled until DOWN. */
    {
        uint64_t before=app.station.transport.completed_transfers;(void)before;
        app.station.transport.pending=1;app.platform.host.state=SUNXI_SDIO_READY;
        assert(!board_radio_shutdown(&app,5000)&&shutdown_calls==0&&app.stage==SCANNED);
        app.station.transport.pending=0;app.station.transport.rx_paused=1;
        assert(!board_radio_shutdown(&app,5000)&&shutdown_calls==0);
        app.station.transport.rx_paused=0;shutdown_ok=0;
        assert(!board_radio_shutdown(&app,5000)&&shutdown_calls==1&&app.stage==SCANNED);
        shutdown_ok=1;
        assert(board_radio_shutdown(&app,5000)&&shutdown_calls==2&&app.stage==SHUTTING_DOWN);
        unsigned polls_before=station_calls;
        assert(board_radio_poll(&app)==BOARD_RADIO_SCANNED&&app.stage==SHUTTING_DOWN); /* Still shutting down. */
        assert(board_radio_poll(&app)==BOARD_RADIO_SCANNED&&app.stage==SHUTTING_DOWN);
        assert(board_radio_poll(&app)==BOARD_RADIO_DOWN&&app.stage==DOWN);
        assert(board_radio_poll(&app)==BOARD_RADIO_DOWN&&station_calls==polls_before&&platform_steps>=3);
        assert(!board_radio_shutdown(&app,5000)); /* Once. */
    }
    /* The association stage: scan, pick the credential's SSID with a usable RSN element, wait for the CE entropy, join on the
     * scan channel, start the four-way handshake and stop at SCANNED when the supplicant is authorized. The record names no
     * SSID and no key byte. */
    {
        a733_radio_report_release(&app.report);
        memset(&app,0,sizeof(app));scan_events_left=0;scan_finished=0;report_used=0;scheduler=taskSCHEDULER_NOT_STARTED;
        atomic_store(&recovery_state,1);
        unsigned begins=entropy_begins,secs=security_calls,conns=connects,nets=network_calls;
        struct board_radio_config assoc=scan_only;assoc.associate=1;assoc.connect_timeout_us=500;assoc.security_timeout_us=700;
        assoc.station.wifi.channel_count=2;assoc.station.wifi.channels[0].frequency=2412;assoc.station.wifi.channels[1].frequency=2437;
        assoc.security=(struct aic8800_supplicant_config){.entropy=os_ce_entropy_bytes,.entropy_record=9,.beacon_record=9,
            .ticks_per_second=1000000,.command_timeout=1000};
        assoc.enumeration_only=1;assert(!board_radio_init(&app,&assoc)&&!app.self);assoc.enumeration_only=0;
        assoc.connect_timeout_us=0;assert(!board_radio_init(&app,&assoc)&&!app.self);assoc.connect_timeout_us=500;
        assert(board_radio_init(&app,&assoc));scheduler=taskSCHEDULER_RUNNING;time_us=100;app.station.dispatcher.initialized=1;
        entropy_is_ready=0;entropy_is_failed=0;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.stage==SCANNING&&entropy_begins==begins+1);
        scan_events_left=3;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.assoc.candidates==2&&app.cand_found&&app.cand_frequency==2437);
        /* The candidate's RSN element came from the event's payload: the dispatcher's event carries no frame pointer. */
        assert(last_event&&!last_event->metadata.scan.frame&&app.cand_rsn_bytes==sizeof(rsn_psk_ccmp)&&
            !memcmp(app.cand_rsn,rsn_psk_ccmp,sizeof(rsn_psk_ccmp)));
        scan_finished=1;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.stage==STARTING&&app.assoc.stage==1);
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.stage==STARTING&&connects==conns&&entropy_begins==begins+1);
        entropy_is_ready=1;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.stage==CONNECTING&&connects==conns+1&&app.assoc.stage==3);
        assert(assoc_target.channel_index==1&&assoc_target.ssid_bytes==sizeof(cred_ssid)&&
            !memcmp(assoc_target.ssid,cred_ssid,sizeof(cred_ssid))&&
            !memcmp(assoc_target.bssid,"\x02\x00\x00\x00\x00\x01",6)&&assoc_target.security==AIC8800_WIFI_WPA2_PSK_CCMP&&
            assoc_target.connection_authority&&assoc_target.beacon_evidence==assoc_target.connection_authority);
        app.station.wifi.link=AIC8800_WIFI_SECURITY_PENDING;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.stage==SECURING&&security_calls==secs+1&&app.assoc.stage==5);
        assert(!memcmp(assoc_security.pmk,cred_pmk,32));assert(assoc_security.ap_rsn_bytes==sizeof(rsn_psk_ccmp));assert(assoc_security.entropy==os_ce_entropy_bytes);
        uint8_t zero[32]={0};assert(!memcmp(app.config.security.pmk,zero,32)); /* the board's copy is gone once the supplicant has it */
        app.station.supplicant.eapol_rx=2;app.station.supplicant.eapol_tx=2;
        app.station.wifi.link=AIC8800_WIFI_SECURED;app.station.supplicant.state=AIC8800_SUPPLICANT_AUTHORIZED;
        assert(board_radio_poll(&app)==BOARD_RADIO_SCANNED&&app.stage==SCANNED&&network_calls==nets);
        const struct a733_radio_report *report=board_radio_report(&app);
        assert(report->has_assoc&&report->assoc.stage==6&&report->assoc.eapol_rx==2&&report->assoc.eapol_tx==2&&
            report->assoc.link==AIC8800_WIFI_SECURED&&(report->assoc.flags&0x3f)==0x3f&&report->assoc.candidates==2);
        assert(!report->ap_count&&!report->aps&&report->scan.sightings==3&&report->head.aps_dropped==3);
        /* The passing candidate's RSN summary: CCMP group and pairwise, PSK, version 1. */
        assert(report->has_rsn&&report->rsn.check==A733_RADIO_RSN_PASSED&&report->rsn.group==4&&report->rsn.pairwise==1u<<4&&
            report->rsn.akm==1u<<2&&report->rsn.version==1&&!report->rsn.capabilities&&!report->rsn.parse_result&&
            report->rsn.flags==(1u|8u|16u));
        uint8_t record[512];size_t bytes=a733_radio_report_encode(report,record,sizeof(record));
        assert(bytes==a733_radio_report_bytes(report)&&bytes==sizeof(report->head)+
            sizeof(struct a733_radio_scan_counts)+sizeof(struct a733_radio_assoc)+sizeof(struct a733_radio_rsn)+
            sizeof(struct aic8800_transport_trace));
        assert(report->has_trace&&!report->has_fault&&(record[37]&32u)&&!memcmp(record+bytes-sizeof(struct aic8800_transport_trace),&report->trace,sizeof(struct aic8800_transport_trace)));
        for(size_t i=0;i+8<=bytes;++i)assert(memcmp(record+i,cred_ssid,8)&&memcmp(record+i,cred_pmk,8));
        a733_radio_report_release(&app.report);
        /* No candidate (here a missing credential) is a retry, not a failure: recovery waits wpa_supplicant's 5 s scan
         * interval before scanning again, inside the station's end. This profile's end (8 ms) comes first, so the wait
         * ends there and the station retains with the record. */
        memset(&app,0,sizeof(app));scan_events_left=0;scan_finished=0;report_used=0;scheduler=taskSCHEDULER_NOT_STARTED;atomic_store(&recovery_state,1);
        cred_present=0;assert(board_radio_init(&app,&assoc));scheduler=taskSCHEDULER_RUNNING;time_us=100;app.station.dispatcher.initialized=1;
        entropy_is_ready=1;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.stage==SCANNING);
        scan_events_left=3;scan_finished=1;
        (void)board_radio_poll(&app);
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&!app.cand_found&&connects==conns+1&&app.recover==RECOVER_BACKOFF&&
            app.retry_kind==RETRY_NETWORK&&app.recover_backoff_until==assoc.startup_deadline_us&&!atomic_load(&app.failed));
        assert((board_radio_state(&app)>>30)==RETRY_NETWORK&&(board_radio_state(&app)&(1u<<22))&&!(board_radio_state(&app)&(1u<<19)));
        time_us=assoc.startup_deadline_us;
        assert(board_radio_poll(&app)==BOARD_RADIO_RETAINED&&connects==conns+1);
        cred_present=1;
        /* Each RSN condition the PSK candidate test refuses, as the record names it. The results carry the credential's
         * SSID, none passes, and the summary comes from the strongest (-41 dBm). */
        {
            static const uint8_t wpa1[]={221,22,0x00,0x50,0xf2,1,1,0,0x00,0x50,0xf2,2,1,0,0x00,0x50,0xf2,2,1,0,0x00,0x50,0xf2,2};
            static const uint8_t mixed[]={48,24,1,0,0x00,0x0f,0xac,2,2,0,0x00,0x0f,0xac,4,0x00,0x0f,0xac,2,1,0,0x00,0x0f,0xac,2,0,0};
            static const uint8_t tkip_pairwise[]={48,20,1,0,0x00,0x0f,0xac,4,1,0,0x00,0x0f,0xac,2,1,0,0x00,0x0f,0xac,2,0,0};
            static const uint8_t transition_required[]={48,24,1,0,0x00,0x0f,0xac,4,1,0,0x00,0x0f,0xac,4,2,0,0x00,0x0f,0xac,2,0x00,0x0f,0xac,8,0xc0,0};
            static const uint8_t sae_only[]={48,20,1,0,0x00,0x0f,0xac,4,1,0,0x00,0x0f,0xac,4,1,0,0x00,0x0f,0xac,8,0x80,0};
            static const uint8_t sae_required[]={48,20,1,0,0x00,0x0f,0xac,4,1,0,0x00,0x0f,0xac,4,1,0,0x00,0x0f,0xac,8,0xc0,0};
            static const uint8_t short_count[]={48,12,1,0,0x00,0x0f,0xac,4,2,0,0x00,0x0f,0xac,4};
            const struct {const uint8_t *rsn;size_t bytes;const uint8_t *vendor;int parse;unsigned check,group,pairwise,akm,caps;} cases[]={
                {mixed,sizeof(mixed),wpa1,-1,A733_RADIO_RSN_GROUP_NOT_CCMP,2,1u<<4|1u<<2,1u<<2,0},  /* WPA/WPA2 mixed: group TKIP */
                {tkip_pairwise,sizeof(tkip_pairwise),NULL,0,A733_RADIO_RSN_PAIRWISE_NO_CCMP,4,1u<<2,1u<<2,0},
                {transition_required,sizeof(transition_required),NULL,0,A733_RADIO_RSN_MFP_REQUIRED,4,1u<<4,1u<<2|1u<<8,0xc0},
                {sae_required,sizeof(sae_required),NULL,0,A733_RADIO_RSN_MFP_REQUIRED,4,1u<<4,1u<<8,0xc0},
                {sae_only,sizeof(sae_only),NULL,0,A733_RADIO_RSN_NO_PSK,4,1u<<4,1u<<8,0x80},
                {short_count,sizeof(short_count),NULL,-4,A733_RADIO_RSN_MALFORMED,4,0,0,0},
                {rsn_psk_ccmp,sizeof(rsn_psk_ccmp),NULL,-10,A733_RADIO_RSN_OTHER,4,1u<<4,1u<<2,0}, /* the parser refuses */
                {NULL,0,NULL,0,A733_RADIO_RSN_NO_ELEMENT,A733_RADIO_RSN_SUITE_ABSENT,0,0,0},
            };
            for(unsigned k=0;k<sizeof(cases)/sizeof(cases[0]);++k){
                a733_radio_report_release(&app.report);
                memset(&app,0,sizeof(app));scan_events_left=0;scan_finished=0;report_used=0;scheduler=taskSCHEDULER_NOT_STARTED;
                atomic_store(&recovery_state,1);
                test_rsn=cases[k].rsn;test_rsn_bytes=cases[k].bytes;test_vendor=cases[k].vendor;
                test_vendor_bytes=cases[k].vendor?sizeof(wpa1):0;test_parse_result=cases[k].parse;
                assert(board_radio_init(&app,&assoc));scheduler=taskSCHEDULER_RUNNING;time_us=100;app.station.dispatcher.initialized=1;
                entropy_is_ready=1;
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.stage==SCANNING);
                scan_events_left=3;scan_finished=1;
                (void)board_radio_poll(&app);
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_BACKOFF&&!app.cand_found&&
                    app.assoc.candidates==2&&!(app.assoc.flags&4u));
                const struct a733_radio_report *refused=board_radio_report(&app);
                const struct a733_radio_rsn *s=&refused->rsn;
                if(!(refused->has_rsn&&s->check==cases[k].check&&s->group==cases[k].group&&s->pairwise==cases[k].pairwise&&
                    s->akm==cases[k].akm&&s->capabilities==cases[k].caps&&s->parse_result==(cases[k].rsn?cases[k].parse:0)&&
                    app.rsn_rssi==-41)){
                    fprintf(stderr,"RSN case %u: check %u group %u pairwise %x akm %x caps %x parse %d\n",
                        k,s->check,s->group,s->pairwise,s->akm,s->capabilities,s->parse_result);
                    assert(!"RSN summary");
                }
                uint8_t encoded[1024];uint32_t flags;
                assert(a733_radio_report_encode(refused,encoded,sizeof(encoded))==a733_radio_report_bytes(refused));
                memcpy(&flags,encoded+36,4);assert(flags&2048u); /* the summary follows the association tail */
            }
            test_rsn=rsn_psk_ccmp;test_rsn_bytes=sizeof(rsn_psk_ccmp);test_vendor=NULL;test_vendor_bytes=0;test_parse_result=0;
        }
        /* A CE failure ends the stage as a retained failure, flagged in the record. */
        a733_radio_report_release(&app.report);
        memset(&app,0,sizeof(app));scan_events_left=0;scan_finished=0;report_used=0;scheduler=taskSCHEDULER_NOT_STARTED;atomic_store(&recovery_state,1);
        assert(board_radio_init(&app,&assoc));scheduler=taskSCHEDULER_RUNNING;time_us=100;app.station.dispatcher.initialized=1;
        entropy_is_failed=1;
        assert(board_radio_poll(&app)==BOARD_RADIO_RETAINED&&(app.assoc.flags&64u));
        entropy_is_failed=0;entropy_is_ready=0;

        /* Credential residue on every exit path. Each run holds the test SSID and PMK in the places the real station keeps
         * them (target, connect command, held records, supplicant slots and configuration, key store, owner copies), ends
         * a different way, and then the whole board_radio object and the report arena must hold no 8-byte run of either. */
        enum {OK,HANDSHAKE_TIMEOUT,STARTUP_DEADLINE,BOARD_FAILED,STATION_RETAINED,CONNECT_TIMEOUT,STOP_OK,STOP_FAULT,PATHS};
        for(unsigned path=0;path<PATHS;++path){
            a733_radio_report_release(&app.report);
            memset(&app,0,sizeof(app));report_used=0;scheduler=taskSCHEDULER_NOT_STARTED;atomic_store(&recovery_state,1);
            platform_steps=0;entropy_is_ready=0;entropy_is_failed=0;scan_events_left=0;scan_finished=0;
            assert(board_radio_init(&app,&assoc));scheduler=taskSCHEDULER_RUNNING;time_us=100;app.station.dispatcher.initialized=1;
            assert(board_radio_poll(&app)==BOARD_RADIO_PENDING);scan_events_left=3;
            (void)board_radio_poll(&app);scan_finished=1;(void)board_radio_poll(&app);entropy_is_ready=1;
            (void)board_radio_poll(&app);assert(app.stage==CONNECTING&&app.cand_found);
            app.station.wifi.link=AIC8800_WIFI_SECURITY_PENDING;
            if(path!=CONNECT_TIMEOUT){(void)board_radio_poll(&app);assert(app.stage==SECURING);}
            /* The two timeouts run the failure shutdown, which reads back every step on its first poll. */
            abort_model=path==HANDSHAKE_TIMEOUT||path==CONNECT_TIMEOUT;abort_steps_left=abort_model;
            memcpy(app.diagnostic.payload,cred_ssid,sizeof(cred_ssid)); /* an owner copy of a record that carried the SSID */
            enum board_radio_result end;
            switch(path){
            case OK:
                app.station.wifi.link=AIC8800_WIFI_SECURED;app.station.supplicant.state=AIC8800_SUPPLICANT_AUTHORIZED;
                app.station.transport.trace_slow_id=36;app.station.transport.trace_slow_ms=5900;
                assert(board_radio_poll(&app)==BOARD_RADIO_SCANNED&&app.stage==SCANNED);
                if(assoc.associate){
                    /* Authorized: the trace alone names the slowest confirmation. */
                    assert(app.report.has_trace&&!app.report.has_fault&&app.report.trace.slow_id==36&&app.report.trace.slow_ms==5900);
                    uint8_t encoded[1024];size_t n=a733_radio_report_encode(&app.report,encoded,sizeof(encoded));
                    assert(n&&!(encoded[37]&16u)&&(encoded[37]&32u)&&!memcmp(encoded+n-sizeof(struct aic8800_transport_trace),&app.report.trace,sizeof(struct aic8800_transport_trace)));
                }
                app.station.transport.pending=0;app.station.transport.rx_paused=0;app.platform.host.state=SUNXI_SDIO_READY;shutdown_ok=1;
                assert(board_radio_shutdown(&app,5000));
                do end=board_radio_poll(&app);while(end==BOARD_RADIO_SCANNED);
                assert(end==BOARD_RADIO_DOWN&&app.stage==DOWN&&app.wiped);
                assert(board_radio_poll(&app)==BOARD_RADIO_DOWN); /* polled again after the wipe */
                break;
            case HANDSHAKE_TIMEOUT:{
                /* A key add awaiting its confirmation when the handshake bound passes. The key add's own bound lies inside
                 * the handshake's (aic8800_supplicant.c command_deadline), so the security worker has faulted and the
                 * transport fails the station: the record names the site. (A handshake bound that passes with nothing
                 * held is a retry: the handshake retry case below.) */
                app.station.security.state=AIC8800_SECURITY_WAITING;app.station.security.operation=AIC8800_SECURITY_ADD;
                app.station.security.expected_cfm=37;app.station.supplicant.initialized=1;app.station.supplicant.count=1;
                app.station.supplicant.actions[0].kind=AIC8800_SUPPLICANT_KEY;app.station.supplicant.action_active=1;
                app.station.supplicant.completed=1;
                app.station.transport.trace_tx_id=36;app.station.transport.trace_tx_flags=3;app.station.transport.trace_credit=4;
                app.station.transport.trace_status_reads=1;app.station.transport.irq_wait=1;irq_views=0;
                time_us=app.operation_deadline+1;
                {const enum a733_radio_state saved=station_result;station_result=A733_STATION_FAILED;
                 end=board_radio_poll(&app);station_result=saved;}
                const struct a733_radio_report *failed=&app.report;const struct aic8800_fault_site *f=&failed->fault;
                assert(failed->has_fault&&f->security==AIC8800_SECURITY_WAITING&&f->expected_cfm==37&&!f->cfm_bytes&&
                    (f->supplicant>>4)==1&&f->actions==(1u|2u|8u)&&f->ms==(uint16_t)((app.operation_deadline+1)/1000u));
                uint8_t encoded[1024];size_t n=a733_radio_report_encode(failed,encoded,sizeof(encoded));
                const struct aic8800_transport_trace *tr=&failed->trace;
                /* The failing poll's trail and its fault trace each read the controller view once. */
                assert(failed->has_trace&&irq_views==2&&tr->tx_id==36&&(tr->tx_flags&(1u|2u|8u))==(1u|2u|8u)&&tr->credit==4&&
                    tr->status_reads==1&&!tr->rx_records&&(tr->irq&(2u|4u|8u))==(2u|4u|8u)&&tr->held_type==255u);
                assert(n==a733_radio_report_bytes(failed)&&(encoded[37]&16u)&&(encoded[37]&32u)&&
                    !memcmp(encoded+n-sizeof(struct aic8800_transport_trace),tr,sizeof(struct aic8800_transport_trace))&&!memcmp(encoded+n-sizeof(struct aic8800_transport_trace)-16,f,16));
                /* The controller did not fault and moved no data: the function records' pad bytes stay zero. Its
                 * first fault fills them, in order, with struct a733_radio_sdio; a later one changes only the peak
                 * level and the longest read, which keep their largest values. */
                const size_t pads=offsetof(struct a733_radio_result_head,functions)+6;
                for(unsigned i=0;i<A733_RADIO_RESULT_FUNCTIONS;++i)assert(!encoded[pads+8*i]&&!encoded[pads+8*i+1]);
                struct a733_radio_report hosted=*failed;struct sunxi_sdio h={0};
                h.state=SUNXI_SDIO_FAULT;h.result=(struct sunxi_sdio_result){SUNXI_SDIO_CONTROLLER_ERROR,0,0x400000a4u,0x0801ad09u,2048,0};
                h.request.command=53;h.request.bytes=6144;h.response_seen=1;h.peak_level=1024;h.largest_read_blocks=12;
                a733_radio_report_sdio(&hosted,&h);
                h.result.interrupts=0x800u;h.peak_level=7;h.largest_read_blocks=300;a733_radio_report_sdio(&hosted,&h);
                const struct a733_radio_sdio expect={0x400000a4u,0x0801ad09u,2048,6144,1024,255,
                    (uint8_t)(SUNXI_SDIO_CONTROLLER_ERROR|16u|64u)};
                assert(a733_radio_report_encode(&hosted,encoded,sizeof(encoded))==n);
                for(unsigned i=0;i<A733_RADIO_RESULT_FUNCTIONS;++i)
                    assert(!memcmp(encoded+pads+8*i,(const uint8_t *)&expect+2*i,2));
                break;}
            case STARTUP_DEADLINE:time_us=assoc.startup_deadline_us;end=board_radio_poll(&app);break;
            case BOARD_FAILED:end=board_radio_external_failure(&app);break;
            case STATION_RETAINED:{
                enum a733_radio_state saved_result=station_result;station_result=A733_STATION_FAILED;
                end=board_radio_poll(&app);station_result=saved_result;break;}
            case STOP_OK:case STOP_FAULT:{
                unsigned polls=station_calls,steps=platform_steps,retains=retained;
                assert(board_radio_stop_result(&app,A733_STATION_PENDING)==BOARD_RADIO_INVALID&&!app.wiped);
                assert(board_radio_stop_result(&app,A733_STATION_DOWN)==BOARD_RADIO_INVALID&&!app.wiped);
                app.station.stop_requested=1;
                if(path==STOP_OK)app.platform.stage=RSTAGE_DOWN;
                else{app.station.fault=1;app.station.fail_line=501;app.station.fail_stage=3;
                    app.station.transport.pending=1;app.station.transport.rx_paused=1;app.platform.host.state=SUNXI_SDIO_ACTIVE;}
                struct a733_radio preserved=app.station;
                enum a733_radio_state stopped=path==STOP_OK?A733_STATION_DOWN:A733_STATION_FAILED;
                end=board_radio_stop_result(&app,stopped);
                assert(end==(path==STOP_OK?BOARD_RADIO_DOWN:BOARD_RADIO_RETAINED));
                assert(board_radio_stop_result(&app,stopped)==end);
                assert(station_calls==polls&&platform_steps==steps&&retained==retains);
                if(path==STOP_FAULT){
                    assert(!app.wiped&&!memcmp(&preserved,&app.station,sizeof(preserved))&&app.platform.host.state==SUNXI_SDIO_ACTIVE);
                    const uint8_t *owner=(const uint8_t *)&app.config.target;
                    for(size_t i=0;i<sizeof(app.config.target);++i)assert(!owner[i]);
                    owner=(const uint8_t *)&app.config.security;
                    for(size_t i=0;i<sizeof(app.config.security);++i)assert(!owner[i]);
                }
                break;}
            default:time_us=app.operation_deadline+1;end=board_radio_poll(&app);break; /* CONNECT_TIMEOUT */
            }
            if(path!=OK&&path!=STOP_OK){assert(end==BOARD_RADIO_RETAINED);if(path!=STOP_FAULT)assert(board_radio_poll(&app)==BOARD_RADIO_RETAINED);}
            if(path==STOP_FAULT)continue; /* Accepted transfer storage remains owned and unchanged. */
            assert(app.wiped);
            if(path==HANDSHAKE_TIMEOUT||path==CONNECT_TIMEOUT){
                /* An association miss with a failure shutdown that reads back every step: the record says the failure
                 * left nothing powered, the board's failure bit stays clear, and the platform is clean, which is what
                 * os_radio_failure_closed needs to close the station and complete the return with the record. */
                assert(abort_model&&app.platform.abort_done&&a733_radio_platform_clean(&app.platform));
                assert(!(atomic_load(&recovery_state)&4));
                const struct a733_radio_report *report=board_radio_report(&app);
                assert(report->head.failed&&(report->head.flags&256u)&&report->assoc.stage);
            }
            /* The report survives the wipe: the failure site and the tail were written before it. */
            assert(board_radio_report(&app)->has_assoc);
            const struct { const uint8_t *memory; size_t bytes; } places[]={{(const uint8_t *)&app,sizeof(app)},{report_arena,sizeof(report_arena)}};
            for(unsigned p=0;p<2;++p){
                const uint8_t *m=places[p].memory;size_t n=places[p].bytes;
                for(size_t i=0;i+8<=n;++i){
                    for(size_t k=0;k+8<=sizeof(cred_ssid);++k)if(!memcmp(m+i,cred_ssid+k,8)){fprintf(stderr,"path %u: SSID residue at %zu in %u\n",path,i,p);assert(!"credential residue");}
                    for(size_t k=0;k+8<=sizeof(cred_pmk);++k)if(!memcmp(m+i,cred_pmk+k,8)){fprintf(stderr,"path %u: PMK residue at %zu in %u\n",path,i,p);assert(!"credential residue");}
                }
            }
        }
        /* The address stage: after authorization the network starts with DHCP once the transport admits it and the owner
         * holds the four words of the network task's secret, the client resolves one name through the network task, and
         * the owner parks the network through the fence and stops at SCANNED with the address section last in the record.
         * Only the event-driven owner runs the network task; the board image refuses the stage. */
        {
            struct board_radio_config addr=assoc;addr.address=1;addr.address_timeout_us=2000;addr.resolve_name="example.com";
            addr.resolve_bytes=11;addr.resolve_timeout=40;addr.network.clients[0]=client_task;addr.network.bootstrap=task;
            addr.network.network=(struct aic8800_network_config){.dhcp=1,.entropy_record=9,.tx_timeout=5,.address_timeout=5};
            a733_radio_report_release(&app.report);memset(&app,0,sizeof(app));report_used=0;scheduler=taskSCHEDULER_NOT_STARTED;
            /* Refused: without association, without DHCP, without a name, with a name longer than the network takes. */
            struct board_radio_config bad=addr;bad.associate=0;
            assert(!board_radio_init(&app,&bad));memset(&app,0,sizeof(app));
            bad=addr;bad.network.network.dhcp=0;assert(!board_radio_init(&app,&bad));memset(&app,0,sizeof(app));
            bad=addr;bad.resolve_bytes=0;assert(!board_radio_init(&app,&bad));memset(&app,0,sizeof(app));
            bad=addr;bad.resolve_bytes=SUNSTONE_NET_NAME_BYTES;assert(!board_radio_init(&app,&bad));memset(&app,0,sizeof(app));
            bad=addr;bad.address_timeout_us=0;assert(!board_radio_init(&app,&bad));memset(&app,0,sizeof(app));
            bad=addr;bad.network.bootstrap=NULL;assert(!board_radio_init(&app,&bad));memset(&app,0,sizeof(app));
            enum {FENCED,NO_LEASE,DEADLINE,CASES};
            for(unsigned kind=0;kind<CASES;++kind){
                a733_radio_report_release(&app.report);
                memset(&app,0,sizeof(app));report_used=0;scheduler=taskSCHEDULER_NOT_STARTED;atomic_store(&recovery_state,1);
                platform_steps=0;entropy_is_ready=0;entropy_is_failed=0;scan_events_left=0;scan_finished=0;abort_model=0;
                ce_bytes=0;ce_draws=0;network_admit=0;resolver=-1;resolve_done=NULL;net_has_address=1;park_ok=1;
                unsigned nets=network_calls,parks=park_calls,resolves=net_resolves;
                assert(board_radio_init(&app,&addr));scheduler=taskSCHEDULER_RUNNING;time_us=100;app.station.dispatcher.initialized=1;
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING);scan_events_left=3;
                (void)board_radio_poll(&app);scan_finished=1;(void)board_radio_poll(&app);entropy_is_ready=1;
                (void)board_radio_poll(&app);assert(app.stage==CONNECTING&&app.cand_found);
                app.station.wifi.link=AIC8800_WIFI_SECURITY_PENDING;(void)board_radio_poll(&app);assert(app.stage==SECURING);
                app.station.wifi.link=AIC8800_WIFI_SECURED;app.station.supplicant.state=AIC8800_SUPPLICANT_AUTHORIZED;
                /* Authorized, but the reservoir is empty: no network yet, and the stage's bound has started. */
                time_us=500;
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.stage==SECURING&&app.assoc.stage==6&&
                    app.address_started&&app.operation_deadline==2500&&network_calls==nets&&app.report.has_trace);
                /* Words, but the transport is not yet idle: the next pass tries again. */
                ce_bytes=64;
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.stage==SECURING&&network_calls==nets&&
                    atomic_load(&app.net_random_put)==16&&!ce_bytes);
                network_admit=1;
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.stage==ONLINE&&network_calls==nets+1&&
                    atomic_load(&app.network_started)&&app.operation_deadline==2500);
                /* The network task took its secret's four words in the order the owner drew them; the owner tops the ring
                 * up from the reservoir. */
                for(unsigned i=0;i<ADDRESS_START_WORDS;++i)
                    assert(start_words[i]==((0xa0u+4u*i)|(0xa1u+4u*i)<<8|(0xa2u+4u*i)<<16|(0xa3u+4u*i)<<24));
                assert(atomic_load(&app.net_random_take)==ADDRESS_START_WORDS&&!atomic_load(&app.net_random_short));
                ce_bytes=8;station_result=A733_STATION_NETWORK;
                if(kind==FENCED){service_queries();++resolves;} /* the service also posted one name */
                /* The client posts one resolve for the stage's name, which wakes the owner. */
                unsigned wakes=owner_wakes;
                assert(client_poll()==0&&app.client_pending&&app.net_posted&&app.net_q.operation==SUNSTONE_NET_RESOLVE&&
                    owner_wakes==wakes+1);
                const uint32_t number=app.net_number;
                assert(client_poll()==0&&app.client_pending&&app.net_number==number); /* no answer yet */
                /* The resolve waits in the owner for the lease, which brings the name server. */
                net_has_address=0;
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&net_resolves==resolves&&atomic_load(&app.net_op));
                net_has_address=1;
                /* The DHCP and DNS observation the network made, as the record takes it, and frames the data worker
                 * refused, which the record saturates. */
                struct aic8800_netdev *n=&app.station.netdev;
                n->address_trace.record=(struct aic8800_address_record){.flags=AIC8800_ADDRESS_PRIVATE|AIC8800_ADDRESS_OFFER_MATCH,
                    .discovers=1,.offers=1,.requests=1,.acks=1,.queries=1,.responses=1,.ms_discover=250,.ms_offer=260,
                    .ms_request=261,.ms_ack=270,.ms_query=300,.ms_response=320,.lease_seconds=86400,.answers=1,.dns_servers=2,
                    .owner_cores=1};
                n->tx_refused=300;
                if(kind==DEADLINE){
                    time_us=2499;assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.stage==ONLINE);
                    /* A station poll that returns BUSY on every pass (a shared lock or clock held elsewhere) does not hold the
                     * stage past its bound. The trail names the BUSY poll, the last credit reading (saturating at 31), the
                     * frames put on the bus and received since the owner's previous poll and the frames packed (each
                     * saturating at 3), with bit 15 clear and the bound not yet passed; the next poll handled none. */
                    station_result=A733_STATION_BUSY;trail_depth=3;app.station.transport.credit_read=70;view_rint=view_imask=0;
                    net_sent+=20;n->rx_frames+=2;n->rx_dropped+=1;
                    assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.stage==ONLINE&&app.operation_deadline==2500);
                    assert(board_radio_trail(&app)==(1u<<21|31u<<16|3u<<5|3u<<3|3u<<1));
                    /* The receive path's state: frames waiting in the chip (status 5, saturating at 7), the card interrupt
                     * enabled in the mask but not latched, none pending in the driver, and the transport waiting for it. */
                    view_imask=SUNXI_SMHC_INT_SDIO;app.station.transport.raw_rx_status=9;app.station.transport.irq_wait=1;
                    assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&
                        board_radio_trail(&app)==(1u<<21|31u<<16|7u<<11|1u<<9|1u<<7|3u<<1));
                    view_imask=0;view_rint=SUNXI_SMHC_INT_SDIO;app.station.transport.raw_rx_status=0;
                    app.station.transport.irq_wait=0;app.platform.host.sdio_pending=1;
                    assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&
                        board_radio_trail(&app)==(1u<<21|31u<<16|1u<<10|1u<<8|3u<<1));
                    view_rint=0;app.platform.host.sdio_pending=0;
                    assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&board_radio_trail(&app)==(1u<<21|31u<<16|3u<<1));
                    time_us=2500;assert(board_radio_poll(&app)==BOARD_RADIO_RETAINED);
                    /* The failing poll writes the trail once more: the bound has passed. */
                    assert(board_radio_trail(&app)==(1u<<21|31u<<16|3u<<1|1u));
                    trail_depth=0;app.station.transport.credit_read=0;view_rint=view_imask=1u<<16;
                    assert(app.report.has_address&&(app.report.address.flags&AIC8800_ADDRESS_DEADLINE)&&!app.report.address.result&&
                        !(app.report.address.flags&AIC8800_ADDRESS_PUBLISHED)&&park_calls==parks);
                    station_result=A733_STATION_MANAGEMENT;continue;
                }
                /* The owner hands the resolve to the network task, which answers in a later pass and wakes the client. */
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.stage==ONLINE&&atomic_load(&app.net_random_put)==18&&
                    net_resolves==resolves+1);
                resolver=kind==FENCED;wakes=client_wakes;
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&client_wakes==wakes+1);
                wakes=owner_wakes;
                assert(client_poll()==0&&!app.client_pending&&owner_wakes==wakes+1&&
                    atomic_load(&app.address_result)==(kind==FENCED?SUNSTONE_NET_OK:SUNSTONE_NET_IO)+1u&&
                    atomic_load(&app.address_resolved)==(kind==FENCED));
                assert(client_poll()==0&&app.net_number==number&&net_resolves==resolves+1); /* one resolve only */
                if(kind==NO_LEASE){
                    /* The lease is gone when the owner looks: the stage fails without the fence. */
                    net_has_address=0;
                    assert(board_radio_poll(&app)==BOARD_RADIO_RETAINED&&park_calls==parks);
                    assert(app.report.has_address&&app.report.address.result==SUNSTONE_NET_IO+1u&&
                        !(app.report.address.flags&(AIC8800_ADDRESS_PUBLISHED|AIC8800_ADDRESS_FENCED|AIC8800_ADDRESS_RESOLVED)));
                    station_result=A733_STATION_MANAGEMENT;continue;
                }
                /* The fence: requested on each pass until the network task has parked; the first request stops its passes. */
                park_ok=0;
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.stage==ONLINE&&park_calls==parks+1&&n->parked);
                park_ok=1;station_result=A733_STATION_MANAGEMENT;
                assert(board_radio_poll(&app)==BOARD_RADIO_SCANNED&&app.stage==SCANNED&&park_calls==parks+2);
                assert(board_radio_poll(&app)==BOARD_RADIO_SCANNED&&park_calls==parks+2);
                const struct a733_radio_report *done=board_radio_report(&app);const struct aic8800_address_record *a=&done->address;
                /* The record's IP-task wakes and cores stay 0: the network runs on the owner. The resolve is the one DNS
                 * lookup, and the refused frames saturate at 255. */
                assert(done->has_address&&a->result==SUNSTONE_NET_OK+1u&&a->discovers==1&&a->acks==1&&a->ms_ack==270&&
                    a->lease_seconds==86400&&a->dns_servers==2&&a->answers==1&&!a->ip_wakes&&!a->ip_empty_wakes&&
                    !a->ip_cores&&a->owner_cores==1&&a->dns_lookups==1&&a->tx_dropped==255&&
                    a->flags==(AIC8800_ADDRESS_PRIVATE|AIC8800_ADDRESS_OFFER_MATCH|AIC8800_ADDRESS_PUBLISHED|AIC8800_ADDRESS_FENCED|
                        AIC8800_ADDRESS_RESOLVED));
                uint8_t encoded[1024];size_t bytes=a733_radio_report_encode(done,encoded,sizeof(encoded));
                /* The owner's flow section follows the address section on every return that reached the network. */
                assert(done->has_flow&&(encoded[38]&2u)&&!memcmp(encoded+bytes-80,&done->flow,80)&&done->flow.passes&&
                    (done->flow.in_use>>16&255u)==AIC8800_FRAME_CAP&&!done->flow.probe);
                assert(bytes==a733_radio_report_bytes(done)&&(encoded[37]&64u)&&(encoded[37]&32u)&&!memcmp(encoded+bytes-80-64,a,64)&&
                    !memcmp(encoded+bytes-80-64-sizeof(struct aic8800_transport_trace),&done->trace,sizeof(struct aic8800_transport_trace)));
                /* The answer's address is in neither the record nor the board object. */
                for(size_t i=0;i+4<=bytes;++i)assert(memcmp(encoded+i,answer,4));
                for(size_t i=0;i+4<=sizeof(app);++i)assert(memcmp((const uint8_t *)&app+i,answer,4));
            }
            station_result=A733_STATION_MANAGEMENT;ce_bytes=0;resolver=-1;
            /* Local services can run and shut down with no external DNS. */
            {
                struct board_radio_config serve=addr;serve.serve=1;
                serve.resolve_name=NULL;serve.resolve_bytes=0;
                serve.startup_deadline_us=5000000;
                struct board_radio_config bad=serve;bad.startup_deadline_us=ADDRESS_FENCE_BOUND_US;
                a733_radio_report_release(&app.report);memset(&app,0,sizeof(app));
                assert(!board_radio_init(&app,&bad));memset(&app,0,sizeof(app));
                bad=serve;bad.address=0;assert(!board_radio_init(&app,&bad));memset(&app,0,sizeof(app));
                report_used=0;scheduler=taskSCHEDULER_NOT_STARTED;atomic_store(&recovery_state,1);
                platform_steps=0;entropy_is_ready=0;entropy_is_failed=0;scan_events_left=0;scan_finished=0;abort_model=0;
                ce_bytes=0;ce_draws=0;network_admit=0;resolver=-1;resolve_done=NULL;net_has_address=1;park_ok=1;
                unsigned parks=park_calls,resolves=net_resolves;
                assert(board_radio_init(&app,&serve));scheduler=taskSCHEDULER_RUNNING;time_us=100;app.station.dispatcher.initialized=1;
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING);scan_events_left=3;
                (void)board_radio_poll(&app);scan_finished=1;(void)board_radio_poll(&app);entropy_is_ready=1;
                (void)board_radio_poll(&app);assert(app.stage==CONNECTING&&app.cand_found);
                app.station.wifi.link=AIC8800_WIFI_SECURITY_PENDING;(void)board_radio_poll(&app);assert(app.stage==SECURING);
                app.station.wifi.link=AIC8800_WIFI_SECURED;app.station.supplicant.state=AIC8800_SUPPLICANT_AUTHORIZED;
                time_us=500;ce_bytes=64;network_admit=1;
                for(unsigned i=0;i<3&&app.stage!=ONLINE;++i)(void)board_radio_poll(&app);
                assert(app.stage==ONLINE&&app.operation_deadline==serve.startup_deadline_us);
                ce_bytes=8;station_result=A733_STATION_NETWORK;
                assert(client_poll()==0&&!app.client_pending&&!atomic_load(&app.net_op));
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING);
                /* Keep serving until the owner needs time to drain its queues. */
                const uint64_t legacy_end=serve.startup_deadline_us-ADDRESS_FENCE_BOUND_US;
                time_us=legacy_end-1;
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.stage==ONLINE&&park_calls==parks&&!app.address_offline);
                struct sunstone_net_call discovery={.op=SUNSTONE_NET_CALL_DISCOVER_SSH,.task=task,
                    .name="bench",.port=22,.fingerprint={1},.serve_until=10000000};
                atomic_store(&call_head,&discovery);
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&discovery_active&&
                    discovery.result==1&&atomic_load(&discovery.state)==SUNSTONE_NET_CALL_DONE);
                char name[NET_SSH_NAME_MAX+1];
                struct sunstone_net_call rename={.op=SUNSTONE_NET_CALL_SSH_HOSTNAME,.task=task,
                    .name="renamed",.hostname=name};
                atomic_store(&call_head,&rename);
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&rename.result==1&&
                    atomic_load(&rename.state)==SUNSTONE_NET_CALL_DONE&&!strcmp(name,"renamed"));
                /* An application's service is published and withdrawn through the radio owner, under the same name. */
                static const uint8_t txt[]={4,'a','=','b','c'};
                struct sunstone_net_call publish={.op=SUNSTONE_NET_CALL_MDNS_PUBLISH,.task=task,.name="bench",
                    .type="_demo._tcp",.port=8080,.txt=txt,.txt_bytes=sizeof txt};
                atomic_store(&call_head,&publish);
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&publish.result==1&&publish.handle==2&&mdns_published==1&&
                    atomic_load(&publish.state)==SUNSTONE_NET_CALL_DONE);
                struct sunstone_net_call withdraw={.op=SUNSTONE_NET_CALL_MDNS_UNPUBLISH,.task=task,.handle=2};
                atomic_store(&call_head,&withdraw);
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&withdraw.result==1&&mdns_handle==-1&&
                    atomic_load(&withdraw.state)==SUNSTONE_NET_CALL_DONE);
                const uint64_t end=discovery.serve_until-FAILURE_SHUTDOWN_BOUND_US-ADDRESS_FENCE_BOUND_US;
                time_us=end-1;
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.stage==ONLINE&&park_calls==parks);
                /* The owner leaves the network running until the goodbye has left its control queue. */
                time_us=end;park_ok=0;
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&goodbye_pending&&park_calls==parks);
                goodbye_pending=false;
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.stage==ONLINE&&park_calls==parks+1);
                park_ok=1;station_result=A733_STATION_MANAGEMENT;time_us=end+1;
                assert(board_radio_poll(&app)==BOARD_RADIO_SCANNED&&app.stage==SCANNED&&park_calls==parks+2);
                const struct aic8800_address_record *a=&board_radio_report(&app)->address;
                assert(net_resolves==resolves&&!a->dns_lookups&&!a->result);
                assert(board_radio_report(&app)->has_address&&!(a->flags&AIC8800_ADDRESS_DEADLINE)&&
                    (a->flags&(AIC8800_ADDRESS_PUBLISHED|AIC8800_ADDRESS_FENCED))==(AIC8800_ADDRESS_PUBLISHED|AIC8800_ADDRESS_FENCED));
            }
            station_result=A733_STATION_MANAGEMENT;ce_bytes=0;resolver=-1;
            /* The data stage: after a resolved address the client opens a TCP connection to it on port 80, sends the
             * request, receives the header and exactly the body's bytes, and closes; the owner waits for the exchange
             * before the fence, and the record's data section follows the address section. */
            static const char request[]="GET /bytes HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n";
            struct board_radio_config data=addr;data.data=1;data.data_request=request;data.data_request_bytes=sizeof(request)-1;
            data.data_body_bytes=3000;data.startup_deadline_us=5000000;
            /* Refused: without the address stage, without a request, a request over one payload, no body, a startup
             * deadline that leaves the close and the fence no room. */
            bad=data;bad.address=0;assert(!board_radio_init(&app,&bad));memset(&app,0,sizeof(app));
            bad=data;bad.data_request_bytes=0;assert(!board_radio_init(&app,&bad));memset(&app,0,sizeof(app));
            bad=data;bad.data_request_bytes=SUNSTONE_NET_BYTES+1;assert(!board_radio_init(&app,&bad));memset(&app,0,sizeof(app));
            bad=data;bad.data_body_bytes=0;assert(!board_radio_init(&app,&bad));memset(&app,0,sizeof(app));
            bad=data;bad.startup_deadline_us=2000000;assert(!board_radio_init(&app,&bad));memset(&app,0,sizeof(app));
            for(unsigned variant=0;variant<=DATA_CASES;++variant){
                /* variant DATA_CASES: the resolve returns no address, and the stage ends without an exchange. */
                a733_radio_report_release(&app.report);
                memset(&app,0,sizeof(app));report_used=0;scheduler=taskSCHEDULER_NOT_STARTED;atomic_store(&recovery_state,1);
                platform_steps=0;entropy_is_ready=0;entropy_is_failed=0;scan_events_left=0;scan_finished=0;abort_model=0;
                ce_bytes=0;ce_draws=0;network_admit=1;resolver=-1;resolve_done=NULL;net_has_address=1;park_ok=1;
                data_variant=variant;data_request_seen=0;data_offset=0;data_chunk=0;data_closes=0;
                int head=snprintf((char *)data_response,sizeof(data_response),"HTTP/1.1 %s\r\nContent-Length: 3000\r\n\r\n",
                    variant==DATA_STATUS?"404 Not Found":"200 OK");
                data_header_bytes=(unsigned)head;
                data_response_bytes=data_header_bytes+3000u+(variant==DATA_EXCESS?1u:0u);
                for(unsigned i=data_header_bytes;i<data_response_bytes;++i)data_response[i]=(uint8_t)i;
                const unsigned parks=park_calls,notifies=net_notifies;
                assert(board_radio_init(&app,&data));scheduler=taskSCHEDULER_RUNNING;time_us=100;app.station.dispatcher.initialized=1;
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING);scan_events_left=3;
                (void)board_radio_poll(&app);scan_finished=1;(void)board_radio_poll(&app);entropy_is_ready=1;
                (void)board_radio_poll(&app);app.station.wifi.link=AIC8800_WIFI_SECURITY_PENDING;(void)board_radio_poll(&app);
                app.station.wifi.link=AIC8800_WIFI_SECURED;app.station.supplicant.state=AIC8800_SUPPLICANT_AUTHORIZED;
                time_us=500;ce_bytes=64;
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.stage==ONLINE&&app.operation_deadline==5000000);
                station_result=A733_STATION_NETWORK;ce_bytes=8;
                /* The resolve: posted, handed to the network task, answered, and taken by the client. */
                assert(client_poll()==0&&app.net_q.operation==SUNSTONE_NET_RESOLVE);
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING);resolver=variant!=DATA_CASES;
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING);
                assert(client_poll()==0&&
                    atomic_load(&app.address_result)==(variant==DATA_CASES?SUNSTONE_NET_IO:SUNSTONE_NET_OK)+1u);
                if(variant<DATA_CASES){
                    /* The open is submitted with the resolve's answer; the owner waits for the exchange. */
                    assert(app.data_step==1&&app.client_pending&&app.net_q.operation==SUNSTONE_NET_OPEN_TCP&&
                        !memcmp(app.data_peer,answer,4));
                    exchange(40);
                }
                assert(!atomic_load(&app.data_done)==(variant==DATA_CASES)&&!memcmp(app.data_peer,(uint8_t[4]){0},4));
                /* The record takes the radio's last unicast rate and the network task's drops, saturated at 255. */
                app.station.data.rx_rate=108;app.station.netdev.rx_dropped=300;
                station_result=A733_STATION_MANAGEMENT;
                for(unsigned polls=0;app.stage!=SCANNED;++polls)assert(polls<4&&board_radio_poll(&app)!=BOARD_RADIO_RETAINED);
                const struct a733_radio_report *done=board_radio_report(&app);struct a733_radio_data data_copy=done->data;
                /* Every reported data section gives its rate in Mbit/s; the cases below compare the other flags. */
                assert(!(data_copy.flags&A733_RADIO_DATA_RATE_MBIT)==!done->has_data);data_copy.flags&=(uint16_t)~A733_RADIO_DATA_RATE_MBIT;
                const struct a733_radio_data *d=&data_copy;
                assert(park_calls==parks+1&&done->has_address==1&&done->has_data==(variant!=DATA_CASES));
                if(variant==DATA_CASES)continue;
                /* Every exchange ends through the close of its one socket. The client published its request while the
                 * network task slept on the socket, which woke it (net_notify). */
                assert(data_closes==1&&d->step==6&&!net_open&&net_notifies>notifies);
                /* Reads: 5 bytes, the header less its last 2, then full payloads: the header ends in the third. The rounds
                 * are 10 us apart: the connect's answer waits one round for the handshake, and the request goes in the
                 * round after it; the first response bytes come one round after the request, the body three rounds after
                 * them. */
                switch(variant){
                case DATA_COMPLETE:
                    assert(d->flags==A733_RADIO_DATA_COMPLETE&&!d->result&&d->status==200&&d->body_bytes==3000&&
                        d->header_bytes==data_header_bytes&&d->receives==5&&d->us_connect==20&&d->us_first==20&&d->us_body==40&&
                        d->rx_rate==108&&d->rx_dropped==255);
                    break;
                case DATA_STATUS:
                    assert(d->flags==A733_RADIO_DATA_STATUS&&!d->result&&d->status==404&&!d->body_bytes&&
                        d->header_bytes==data_header_bytes&&d->receives==3);
                    break;
                case DATA_EXCESS: /* the fifth payload holds one byte more than the body's rest */
                    assert(d->flags==A733_RADIO_DATA_EXCESS&&!d->result&&d->status==200&&
                        d->body_bytes==2u*SUNSTONE_NET_BYTES-2u&&d->receives==5);
                    break;
                case DATA_TIMEOUT: /* the server stops after two chunks; the read's bound passes with nothing in the ring */
                    assert(d->flags==0&&d->result==SUNSTONE_NET_TIMEOUT+1u&&!d->stack_result&&!d->status&&
                        d->header_bytes==data_header_bytes-2u&&d->receives==2);
                    break;
                case DATA_DEADLINE:
                    assert(d->flags==A733_RADIO_DATA_DEADLINE&&!d->result&&d->receives==2&&!d->status);
                    break;
                }
                uint8_t encoded[1024];size_t n=a733_radio_report_encode(done,encoded,sizeof(encoded));
                /* The event build measures the exchange: its time split follows the data section. The models never block
                 * the owner in its online wait, so the waits stay zero; the window and its place in the record are what is
                 * checked. */
                const size_t t=done->has_timing?sizeof(done->timing):0;
                assert(t&&!done->timing.irq_wakes&&!done->timing.other_wakes);
                assert(done->has_flow&&(encoded[38]&2u)&&!memcmp(encoded+n-80,&done->flow,80));
                assert(n==a733_radio_report_bytes(done)&&(encoded[37]&128u)&&(encoded[37]&64u)&&
                    encoded[8]==A733_RADIO_RESULT_VERSION&&!!(encoded[38]&1u)==!!t&&!memcmp(encoded+n-80-t,&done->timing,t)&&
                    !memcmp(encoded+n-80-t-36,&done->data,36)&&!memcmp(encoded+n-80-t-100,&done->address,64));
                for(size_t i=0;i+4<=n;++i)assert(memcmp(encoded+i,answer,4));
                for(size_t i=0;i+4<=sizeof(app);++i)assert(memcmp((const uint8_t *)&app+i,answer,4));
            }
            /* The local peer: with config.lan the client first asks the local network for a measurement peer and runs the
             * measured exchange with it; with no answer after four asks it runs the HTTP exchange. A lan without data
             * is refused. */
            struct board_radio_config local=data;local.lan=1;local.lan_run=lan_run;local.startup_deadline_us=20000000;
            
            bad=local;bad.data=0;assert(!board_radio_init(&app,&bad));memset(&app,0,sizeof(app));
            for(unsigned variant=0;variant<LAN_CASES;++variant){
                a733_radio_report_release(&app.report);
                memset(&app,0,sizeof(app));report_used=0;scheduler=taskSCHEDULER_NOT_STARTED;atomic_store(&recovery_state,1);
                platform_steps=0;entropy_is_ready=0;entropy_is_failed=0;scan_events_left=0;scan_finished=0;abort_model=0;
                ce_bytes=0;ce_draws=0;network_admit=1;resolver=-1;resolve_done=NULL;net_has_address=1;park_ok=1;
                data_variant=DATA_COMPLETE;data_request_seen=0;data_offset=0;data_chunk=0;data_closes=0;
                int head=snprintf((char *)data_response,sizeof(data_response),"HTTP/1.1 200 OK\r\nContent-Length: 3000\r\n\r\n");
                data_header_bytes=(unsigned)head;data_response_bytes=data_header_bytes+3000u;
                lan_variant=variant;lan_asks=lan_closes=lan_go=lan_go_part=lan_ends=lan_down=lan_acks=lan_frames=lan_frame_at=lan_reports=0;
                lan_up=lan_end_at=lan_stall_until=0;lan_skipped=lan_jumped=0;lan_last_slot=-1;local_state=LOCAL_GO;
                net_full_passes=stream_full_passes=tx_waits=0;
                const unsigned parks=park_calls;
                assert(board_radio_init(&app,&local));scheduler=taskSCHEDULER_RUNNING;time_us=100;app.station.dispatcher.initialized=1;
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING);scan_events_left=3;
                (void)board_radio_poll(&app);scan_finished=1;(void)board_radio_poll(&app);entropy_is_ready=1;
                (void)board_radio_poll(&app);app.station.wifi.link=AIC8800_WIFI_SECURITY_PENDING;(void)board_radio_poll(&app);
                app.station.wifi.link=AIC8800_WIFI_SECURED;app.station.supplicant.state=AIC8800_SUPPLICANT_AUTHORIZED;
                app.station.wifi.state=AIC8800_WIFI_READY; /* the connect confirmed, as on the board */
                time_us=500;ce_bytes=64;
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.stage==ONLINE&&app.operation_deadline==20000000);
                station_result=A733_STATION_NETWORK;ce_bytes=8;
                assert(client_poll()==0&&app.net_q.operation==SUNSTONE_NET_RESOLVE);
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING);resolver=1;
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING);
                assert(client_poll()==0&&app.net_q.operation==SUNSTONE_NET_OPEN_UDP&&app.net_posted&&app.lan_step==1);
                /* The client runs to its end, the owner polling beside it. */
                exchange(200000);
                assert(!memcmp(app.lan_peer,(uint8_t[4]){0},4)&&!memcmp(app.data_peer,(uint8_t[4]){0},4)&&!net_open);
                station_result=A733_STATION_MANAGEMENT;
                for(unsigned n=0;app.stage!=SCANNED;++n)assert(n<4&&board_radio_poll(&app)!=BOARD_RADIO_RETAINED);
                const struct a733_radio_report *done=board_radio_report(&app);struct a733_radio_data data_copy=done->data;
                /* Every reported data section gives its rate in Mbit/s; the cases below compare the other flags. */
                assert(!(data_copy.flags&A733_RADIO_DATA_RATE_MBIT)==!done->has_data);data_copy.flags&=(uint16_t)~A733_RADIO_DATA_RATE_MBIT;
                const struct a733_radio_data *d=&data_copy;
                assert(park_calls==parks+1&&done->has_data&&d->step==6);
                switch(variant){
                case LAN_COMPLETE:case LAN_SKIP:case LAN_STALL:
                    /* Two asks, the discovery's close, the stream and the close; the record holds the download. The
                     * uploads outlasted the link: the TX ring filled, so sends were taken in part. */
                    assert(lan_asks==2&&lan_closes==2&&lan_ends==BOARD_RADIO_LAN_UPLOADS&&lan_up&&net_full_passes&&
                        lan_reports==BOARD_RADIO_LAN_UPLOADS&&lan_down==4194304u&&lan_acks==1&&!lan_frame_at);
                    assert(d->flags==(A733_RADIO_DATA_COMPLETE|A733_RADIO_DATA_LOCAL|A733_RADIO_DATA_ASKED|A733_RADIO_DATA_HEARD)&&!d->result&&!d->status&&
                        !d->header_bytes&&d->body_bytes==4194304u&&d->receives==2850&&d->us_connect==20&&d->us_first&&d->us_body);
                    /* Every slot is sent or skipped; LAN_SKIP's 100 ms jump skips the slots it covered. While LAN_STALL's
                     * peer reads nothing the ring fills and the client waits for room; its frames, taken in part, arrive
                     * whole, and the slots that passed meanwhile are skipped. */
                    assert(lan_last_slot==149&&lan_frames+lan_skipped==150&&(variant==LAN_SKIP?lan_skipped==2&&!stream_full_passes:
                        variant==LAN_STALL?lan_skipped&&stream_full_passes&&tx_waits:!lan_skipped&&!stream_full_passes));
                    break;
                case LAN_NONE:
                    /* Four unanswered asks, the discovery's close, then the HTTP exchange in full. */
                    assert(lan_asks==4&&lan_closes==1&&!lan_go&&data_closes==1);
                    assert(d->flags==(A733_RADIO_DATA_COMPLETE|A733_RADIO_DATA_ASKED)&&d->status==200&&d->body_bytes==3000);
                    break;
                case LAN_BAD_GO:
                    assert(lan_asks==2&&lan_closes==2&&!lan_up&&d->flags==(A733_RADIO_DATA_MALFORMED|A733_RADIO_DATA_LOCAL|A733_RADIO_DATA_ASKED|A733_RADIO_DATA_HEARD));
                    break;
                case LAN_OTHER_RUN:
                    /* Four asks each answered for another run: the client never connects, and runs the HTTP exchange. */
                    assert(lan_asks==4&&lan_closes==1&&!lan_go&&data_closes==1);
                    assert(d->flags==(A733_RADIO_DATA_COMPLETE|A733_RADIO_DATA_ASKED|A733_RADIO_DATA_HEARD)&&d->status==200&&
                        d->body_bytes==3000);
                    break;
                }
                /* The local exchange's window is its download: the owner saw it open after the last report, and the first
                 * byte came once the peer had read the upload's backlog. */
                assert(done->has_timing&&(variant==LAN_BAD_GO||variant==LAN_NONE||variant==LAN_OTHER_RUN||
                    (done->timing.us_window>=d->us_first+d->us_body&&done->timing.us_window<d->us_first+d->us_body+1000u)));
                uint8_t encoded[1024];size_t n=a733_radio_report_encode(done,encoded,sizeof(encoded));
                assert(n==a733_radio_report_bytes(done));
                for(size_t i=0;i+4<=n;++i)assert(memcmp(encoded+i,lan_address,4)&&memcmp(encoded+i,answer,4));
                for(size_t i=0;i+4<=sizeof(app);++i)assert(memcmp((const uint8_t *)&app+i,lan_address,4));
            }
            {
                /* Station run 1797209369332460136-9bd97cba: an OS run's exchange ended at a 50 s startup deadline, 48 s
                 * into a 600 s run, and the access point later disassociated the idle station. The OS profile's startup
                 * deadline is the radio's lifetime (apps/os/radio_profile.c; here 55 s, past the 20 s of the exchange
                 * above), and the traffic runs to it (traffic_bound). A link loss after 20 s is then a rejoin on
                 * wpa_supplicant's backoff (recover_*), bounded by the traffic's end. */
                a733_radio_report_release(&app.report);
                memset(&app,0,sizeof(app));report_used=0;scheduler=taskSCHEDULER_NOT_STARTED;atomic_store(&recovery_state,1);
                platform_steps=0;entropy_is_ready=0;entropy_is_failed=0;scan_events_left=0;scan_finished=0;abort_model=0;
                ce_bytes=0;ce_draws=0;network_admit=1;resolver=-1;resolve_done=NULL;net_has_address=1;park_ok=1;
                struct board_radio_config held=local;
                held.startup_deadline_us=55000000;
                assert(board_radio_init(&app,&held));scheduler=taskSCHEDULER_RUNNING;time_us=100;app.station.dispatcher.initialized=1;
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING);scan_events_left=3;
                (void)board_radio_poll(&app);scan_finished=1;(void)board_radio_poll(&app);entropy_is_ready=1;
                (void)board_radio_poll(&app);app.station.wifi.link=AIC8800_WIFI_SECURITY_PENDING;(void)board_radio_poll(&app);
                app.station.wifi.link=AIC8800_WIFI_SECURED;app.station.supplicant.state=AIC8800_SUPPLICANT_AUTHORIZED;
                app.station.wifi.state=AIC8800_WIFI_READY;
                time_us=500;ce_bytes=64;
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.stage==ONLINE&&app.operation_deadline==held.startup_deadline_us);
                station_result=A733_STATION_NETWORK;ce_bytes=8;
                /* The access point disassociates the station 21 s in. The station's own deadline is none once its
                 * firmware has started (the fake station's is the scan's). */
                app.station.deadline=A733_RADIO_NO_DEADLINE;time_us=local.startup_deadline_us+1000000u;
                const unsigned parks=park_calls,retires=retire_sec_calls,finishes=finish_sec_calls,conns=connects,
                    rearms=rearm_sec_calls,resumes=resume_net_calls,secs=security_calls;
                app.station.wifi.link=AIC8800_WIFI_LINK_DOWN;app.station.wifi.state=AIC8800_WIFI_READY;
                app.station.netdev.link_lost=1;app.station.netdev.parked=1;net_has_address=0;
                /* Recovery starts at the loss (not the stage's end) and parks the network. */
                for(unsigned n=0;app.recover!=RECOVER_RETIRE;++n)
                    assert(n<4&&board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover&&!atomic_load(&app.failed));
                assert(park_calls==parks+1&&retire_sec_calls==retires+1);
                station_result=A733_STATION_MANAGEMENT;
                app.station.supplicant.state=AIC8800_SUPPLICANT_RETIRED;
                /* One beacon interval, capped at the connect's span (this fixture's 500 us), then a direct connect, as
                 * wpa_supplicant reconnects to the same BSS (events.c:5176); bounded by the traffic's end. */
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&finish_sec_calls==finishes+1&&app.recover==RECOVER_BACKOFF&&
                    app.recover_backoff_until==time_us+(held.connect_timeout_us<RECOVER_BEACON_US?held.connect_timeout_us:RECOVER_BEACON_US));
                time_us=app.recover_backoff_until;
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_CONNECT&&connects==conns+1);
                app.station.wifi.link=AIC8800_WIFI_SECURITY_PENDING;
                /* The handshake again (this fixture's supplicant is not marked initialized, so it starts rather than
                 * rearms), then the network resumes. */
                app.station.wifi.link=AIC8800_WIFI_SECURITY_PENDING;
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_SECURITY&&
                    security_calls==secs+1&&rearm_sec_calls==rearms);
                app.station.wifi.link=AIC8800_WIFI_SECURED;app.station.supplicant.state=AIC8800_SUPPLICANT_AUTHORIZED;
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_RESUME);
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_NONE&&app.stage==ONLINE);
                assert(resume_net_calls==resumes+1&&app.recover_count==1&&!app.station.netdev.link_lost&&
                    !atomic_load(&app.failed)&&app.operation_deadline==held.startup_deadline_us);
                /* The lease comes back, and the exchange then runs to its end on the rejoined link; the record says the
                 * station rejoined (data flags bit 9). */
                net_has_address=1;station_result=A733_STATION_NETWORK;
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover_restored_us);
                data_variant=DATA_COMPLETE;data_request_seen=0;data_offset=0;data_chunk=0;data_closes=0;
                lan_variant=LAN_COMPLETE;lan_asks=lan_closes=lan_go=lan_go_part=lan_ends=lan_down=lan_acks=lan_frames=lan_frame_at=lan_reports=0;
                lan_up=lan_end_at=lan_stall_until=0;lan_skipped=lan_jumped=0;lan_last_slot=-1;local_state=LOCAL_GO;
                net_full_passes=stream_full_passes=tx_waits=0;resolver=1;
                assert(client_poll()==0&&app.net_q.operation==SUNSTONE_NET_RESOLVE);
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING);
                assert(board_radio_poll(&app)==BOARD_RADIO_PENDING);
                assert(client_poll()==0&&app.net_q.operation==SUNSTONE_NET_OPEN_UDP);
                exchange(200000);
                station_result=A733_STATION_MANAGEMENT;
                for(unsigned n=0;app.stage!=SCANNED;++n)assert(n<4&&board_radio_poll(&app)!=BOARD_RADIO_RETAINED);
                const struct a733_radio_report *done=board_radio_report(&app);
                assert(done->has_data&&(done->data.flags&A733_RADIO_DATA_REJOINED)&&(done->data.flags&A733_RADIO_DATA_COMPLETE)&&
                    !(done->data.flags&A733_RADIO_DATA_DEADLINE)&&!atomic_load(&app.failed));
            }
            station_result=A733_STATION_MANAGEMENT;ce_bytes=0;resolver=-1;
        }
        scheduler=taskSCHEDULER_NOT_STARTED;
    }
    /* A scan that does not finish in time retains the radio with no entropy involved. */
    a733_radio_report_release(&app.report);
    memset(&app,0,sizeof(app));scan_events_left=0;scan_finished=0;report_used=0;scheduler=taskSCHEDULER_NOT_STARTED;atomic_store(&recovery_state,1);
    assert(board_radio_init(&app,&scan_only));scheduler=taskSCHEDULER_RUNNING;time_us=100;app.station.dispatcher.initialized=1;
    assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.stage==SCANNING);
    time_us=1100;
    assert(board_radio_poll(&app)==BOARD_RADIO_RETAINED&&board_radio_report(&app)->head.failed==0);
    a733_radio_report_release(&app.report);
    /* The smallest probe: enumeration only. No widening request, no transport or firmware, and the owner
     * reports the terminal result as soon as the station says ENUMERATED. */
    {
        memset(&app,0,sizeof(app));scheduler=taskSCHEDULER_NOT_STARTED;atomic_store(&recovery_state,1);report_used=0;
        unsigned widen_before=fast_requests,saved=station_result,scans=scan_calls;
        struct board_radio_config probe=scan_only;probe.enumeration_only=1;probe.station.enumeration_only=1;
        assert(board_radio_init(&app,&probe)&&fast_requests==widen_before&&!app.platform.four_bit);
        scheduler=taskSCHEDULER_RUNNING;time_us=100;app.station.dispatcher.initialized=1;
        station_result=A733_STATION_ENUMERATED;
        assert(board_radio_poll(&app)==BOARD_RADIO_SCANNED&&app.stage==SCANNED&&scan_calls==scans); /* No scan was started. */
        assert(board_radio_poll(&app)==BOARD_RADIO_SCANNED);
        station_result=saved;a733_radio_report_release(&app.report);
    }
    /* The firmware stage widens: enumeration_only with four_bit asks for four bits at 25 MHz exactly once. */
    {
        memset(&app,0,sizeof(app));scheduler=taskSCHEDULER_NOT_STARTED;atomic_store(&recovery_state,1);report_used=0;
        unsigned widen_before=fast_requests;
        struct board_radio_config probe=scan_only;probe.enumeration_only=1;probe.four_bit=1;probe.station.enumeration_only=1;
        assert(board_radio_init(&app,&probe)&&fast_requests==widen_before+1&&app.platform.four_bit);
        /* The stored stage numbers do not order the stages: identified (6) comes before firmware (5) in time. */
        a733_radio_report_identity(&app.report,1,2);
        assert(app.report.head.stage==A733_RADIO_STAGE_IDENTIFIED);
        a733_radio_report_firmware(&app.report);
        assert(app.report.head.stage==A733_RADIO_STAGE_FIRMWARE);
        a733_radio_report_identity(&app.report,1,2);
        assert(app.report.head.stage==A733_RADIO_STAGE_FIRMWARE); /* Not lowered by a repeat. */
        a733_radio_report_release(&app.report);
    }
    /* Removed stage 4 is refused by profile validation. */
    {
        struct board_radio_profile bad={.version=BOARD_RADIO_PROFILE_SCAN_VERSION,.network_reserved={4u,0,0}};
        assert(!board_radio_profile_network_valid(&bad));
    }
    /* A failure with the failure shutdown running: each retain drives it, the failure is final (the board's failure
     * bit set, the station's site in the record) only when it is done, and a shutdown that never finishes is
     * given up on at the board's bound. A guard refusal is final at once and leaves the failure bit alone. */
    for(unsigned model=0;model<3;++model) {
        memset(&app,0,sizeof(app));scheduler=taskSCHEDULER_NOT_STARTED;atomic_store(&recovery_state,1);report_used=0;
        struct board_radio_config probe=scan_only;probe.enumeration_only=1;probe.station.enumeration_only=1;
        assert(board_radio_init(&app,&probe));scheduler=taskSCHEDULER_RUNNING;time_us=100;
        app.station.fail_line=777;app.station.fail_stage=3; /* The station decided: line 777, stage 3. */
        abort_model=model!=2;abort_steps_left=model==0?3:0;  /* 0: finishes in three polls; 1: never finishes. */
        app.platform.refused=model==2;
        if(model==0) {
            assert(board_radio_external_failure(&app)==BOARD_RADIO_PENDING&&!(atomic_load(&recovery_state)&4));
            assert(app.platform.aborting&&!app.platform.abort_done);
            assert(board_radio_external_failure(&app)==BOARD_RADIO_PENDING&&!(atomic_load(&recovery_state)&4));
            assert(board_radio_external_failure(&app)==BOARD_RADIO_RETAINED&&!(atomic_load(&recovery_state)&4)); /* Clean: nothing is powered, so no failure bit. */
            assert(app.platform.abort_done);
        } else if(model==1) {
            assert(board_radio_external_failure(&app)==BOARD_RADIO_PENDING&&!(atomic_load(&recovery_state)&4));
            time_us+=2900000;assert(board_radio_external_failure(&app)==BOARD_RADIO_PENDING);
            time_us+=200000;assert(board_radio_external_failure(&app)==BOARD_RADIO_RETAINED&&(atomic_load(&recovery_state)&4));
            assert(!app.platform.abort_done);
        } else {
            assert(board_radio_external_failure(&app)==BOARD_RADIO_RETAINED&&!(atomic_load(&recovery_state)&4));
        }
        assert(board_radio_report(&app)->head.fail_site==((777u<<16)|0x100u|3u)&&(model==1||board_radio_report(&app)->head.failed));
        a733_radio_report_release(&app.report);
    }
    abort_model=0;
    /* The profile-level entry: no WPA2 target makes a scan-only station with no crypto engine. */
    {
        struct board_radio_profile sp=admitted;sp.version=BOARD_RADIO_PROFILE_SCAN_VERSION;
        for(unsigned i=0;i<4;++i)sp.firmware_address[i]=0x43010000+0x10000*i; /* The overlap test above altered admitted. */
        memset(&sp.target,0,sizeof(sp.target));
        sp.ce_authority=sp.secure_ce_authority=0;memset(sp.ce_evidence,0,sizeof(sp.ce_evidence));
        memset(sp.entropy_evidence,0,sizeof(sp.entropy_evidence));sp.entropy_record=sp.characterization_record=0;
        sp.startup_test_record=sp.health_enable_epoch=0;sp.peer_port=sp.request_bytes=sp.response_bytes=0;
        sp.client_timeout_ticks=0;sp.client_deadline_us=0;sp.association_timeout_us=1000;sp.bootstrap_deadline_us=500;
        uint8_t sd[32];storage_digest_bytes(&sp,sizeof(sp),sd);
        assert(board_radio_profile_scan_only(&sp));assert(board_radio_profile_network_valid(&sp));assert(startup_profile_valid(&sp,sd,&id));assert(!board_radio_profile_scan_only(&admitted));
        /* A changed profile and a retained firmware span that overlaps another are refused. */
        sd[0]^=1;assert(!startup_profile_valid(&sp,sd,&id));sd[0]^=1;
        sp.firmware_address[1]=sp.firmware_address[0];storage_digest_bytes(&sp,sizeof(sp),sd);assert(!startup_profile_valid(&sp,sd,&id));
        sp.firmware_address[1]=0x43020000;storage_digest_bytes(&sp,sizeof(sp),sd);assert(startup_profile_valid(&sp,sd,&id));
        sp.association_timeout_us=0;storage_digest_bytes(&sp,sizeof(sp),sd);assert(!startup_profile_valid(&sp,sd,&id));
        sp.association_timeout_us=1000;sp.tcp_mode=1;storage_digest_bytes(&sp,sizeof(sp),sd);assert(!startup_profile_valid(&sp,sd,&id));
        sp.tcp_mode=0;storage_digest_bytes(&sp,sizeof(sp),sd);
        memset(&app,0,sizeof(app));scheduler=taskSCHEDULER_NOT_STARTED;atomic_store(&recovery_state,1);report_used=0;
        struct board_radio_ce_provider ce={0};uint8_t providers[16]={0};unsigned guards=guard_calls,begins_at=entropy_begins;
        assert(board_radio_startup(&app,&shared,&ce,providers,sizeof(providers),&sp,sd,&id,task,(TaskHandle_t)(uintptr_t)3,&recovery_state));
        assert(app.config.scan_only&&app.config.first_run_guard&&guard_calls==guards+1&&ce.used);
        assert(app.config.scan_timeout_us==1000&&app.startup_profile==&sp&&board_radio_report(&app)&&entropy_begins==begins_at);
        a733_radio_report_release(&app.report);

        /* USB Ethernet owns the network. Hold the shared module at firmware
         * startup for UART1 without starting a station scan or DHCP. */
        sp.network_reserved[0]=BOARD_RADIO_STAGE_SERVE;sp.network_reserved[1]=sp.network_dhcp=1;
        sp.address_timeout_ticks=sp.lease_cap_ticks=sp.client_timeout_ticks=sp.queue_timeout_ticks=40;
        sp.refill_timeout_us=sp.security_timeout_us=sp.command_timeout_us=sp.tx_timeout_us=1000;
        sp.startup_deadline_us=5000000;
        storage_digest_bytes(&sp,sizeof(sp),sd);
        wired=task;
        memset(&app,0,sizeof(app));report_used=0;ce=(struct board_radio_ce_provider){0};
        assert(board_radio_startup(&app,&shared,&ce,providers,sizeof(providers),&sp,sd,&id,task,client_task,&recovery_state));
        assert(app.config.station.firmware_only&&app.platform.four_bit&&!app.config.associate&&!app.config.address);
        const unsigned scans=scan_calls;
        scheduler=taskSCHEDULER_RUNNING;time_us=100;station_result=A733_STATION_ENUMERATED;
        app.station.firmware.state=AIC8800_FW_START_CONFIRMED;app.station.firmware.bt_patch_applied=1;
        assert(board_radio_poll(&app)==BOARD_RADIO_SCANNED&&app.report.head.stage==A733_RADIO_STAGE_FIRMWARE);
        assert(scan_calls==scans&&!app.scan_started&&!atomic_load(&app.network_started));
        a733_radio_report_release(&app.report);
        wired=NULL;station_result=A733_STATION_MANAGEMENT;
    }
    /* Link-loss recovery: unsolicited link loss parks the network, retires/finishes keys, backs off by one beacon
     * interval (102.4 ms), retries direct connect, falls back to passive scan on refusal after wpas_connection_failed's
     * 100 ms, reconnects, rearms security (wiping the owner's PMK copy) and resumes the network. Also verify
     * data-path loss issues an explicit firmware disconnect before retiring keys. */
    {
        memset(&app,0,sizeof(app));scheduler=taskSCHEDULER_NOT_STARTED;atomic_store(&recovery_state,1);report_used=0;
        scan_events_left=0;scan_finished=0;net_has_address=1;staged=1;park_ok=1;
        disconnect_calls=retire_sec_calls=finish_sec_calls=rearm_sec_calls=resume_net_calls=0;
        const unsigned scans0=scan_calls,conns0=connects,parks0=park_calls;
        struct board_radio_config rec=scan_only;
        rec.associate=1;rec.address=1;rec.serve=1;rec.scan_timeout_us=1000000;rec.connect_timeout_us=1000000;
        rec.security_timeout_us=1000000;rec.address_timeout_us=10000000;rec.startup_deadline_us=20000000;
        rec.resolve_timeout=5000;
        rec.station.wifi.channel_count=2;rec.station.wifi.channels[0].frequency=2412;rec.station.wifi.channels[1].frequency=2437;
        rec.security=(struct aic8800_supplicant_config){.entropy=os_ce_entropy_bytes,.entropy_record=9,.beacon_record=9,
            .ticks_per_second=1000000,.command_timeout=1000};
        rec.network=(struct sunstone_net_config){.bootstrap=task,.clients={client_task},
            .network={.dhcp=1,.entropy_record=9,.tx_timeout=5,.address_timeout=5}};
        assert(board_radio_init(&app,&rec));
        scheduler=taskSCHEDULER_RUNNING;time_us=1000;
        app.station.dispatcher.initialized=1;app.station.deadline=25000000;
        app.stage=ONLINE;app.operation_deadline=20000000;app.address_started=1;
        atomic_store(&app.network_started,1);
        app.cand_found=1;app.cand_frequency=2412;app.cand_rssi=-30;app.join_checked=1;
        app.seen_full=1;app.seen_mask=1;memcpy(app.cand_bssid,"\x02\x00\x00\x00\x00\x01",6);
        memcpy(app.cand_rsn,rsn_psk_ccmp,sizeof(rsn_psk_ccmp));app.cand_rsn_bytes=sizeof(rsn_psk_ccmp);
        app.station.netdev.initialized=1;app.station.netdev.net=&fake_net;
        app.station.supplicant.initialized=1;app.station.supplicant.state=AIC8800_SUPPLICANT_AUTHORIZED;
        app.station.transport.supplicant=&app.station.supplicant;app.station.transport.security=&app.station.security;
        struct net_sock listener={0};
        struct sunstone_net_call accept={.op=SUNSTONE_NET_CALL_ACCEPT,.task=client_task,.sock=&listener};
        assert(sunstone_net_call_post(&accept));
        app.station.wifi.link=AIC8800_WIFI_SECURED;app.station.wifi.state=AIC8800_WIFI_READY;
        app.station.netdev.link_lost=1;app.station.netdev.parked=1;net_has_address=0;
        station_result=A733_STATION_NETWORK;
        /* Packet loss starts recovery while a transfer still holds the network. */
        park_ok=0;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_PARK&&park_calls==parks0+1);
        assert(!retire_sec_calls&&!disconnect_calls);
        assert(atomic_load(&accept.state)==SUNSTONE_NET_CALL_DONE&&!accept.result);
        /* The access point disconnects as the transfer drains. No further interrupt follows. */
        park_ok=1;
        app.station.wifi.link=AIC8800_WIFI_LINK_DOWN;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_RETIRE);
        assert(park_calls==parks0+2&&retire_sec_calls==1&&!disconnect_calls);
        station_result=A733_STATION_MANAGEMENT;
        app.station.supplicant.state=AIC8800_SUPPLICANT_RETIRED;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&finish_sec_calls==1&&app.recover==RECOVER_BACKOFF);
        assert(app.recover_backoff_until==time_us+RECOVER_BEACON_US);
        /* Before backoff expires, stays in RECOVER_BACKOFF without connecting. */
        time_us+=RECOVER_BEACON_US-1;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_BACKOFF&&connects==conns0);
        /* A busy refusal on direct reconnect can retry at idle without a scan. */
        time_us+=1;
        app.station.transport.state=AIC8800_TRANSPORT_RUNTIME;
        app.station.data.state=AIC8800_DATA_IDLE;
        app.station.security.state=AIC8800_SECURITY_IDLE;
        connect_busy=1;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&!connect_busy&&app.recover==RECOVER_BACKOFF);
        assert(app.event_ready&&!app.recover_rescan&&!app.recover_backoff_until&&connects==conns0);
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_CONNECT&&connects==conns0+1);
        assert(assoc_target.channel_index==0&&app.recover_step_deadline==time_us+rec.connect_timeout_us);
        /* Direct reconnect refused (AP moved channel): a connection failure, so wpas_connection_failed's first wait,
         * 100 ms, and a rescan. */
        app.station.wifi.link=AIC8800_WIFI_LINK_DOWN;app.station.wifi.state=AIC8800_WIFI_READY;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_BACKOFF&&app.recover_rescan==1);
        assert(app.recover_backoff_until==time_us+100000u&&app.retry_kind==RETRY_CONNECT&&app.conn_failures==1);
        time_us=app.recover_backoff_until;
        /* The first full scan misses the network. A stale candidate must not trigger another connect. */
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_SCAN&&scan_calls==scans0+1);
        assert(!app.cand_found&&!app.seen_mask&&!app.seen_full);
        scan_finished=1;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_BACKOFF&&connects==conns0+1);
        assert(app.retry_kind==RETRY_LINK&&app.recover_backoff_until==time_us+4*RECOVER_BEACON_US);
        assert(app.station.netdev.parked&&!resume_net_calls);
        time_us=app.recover_backoff_until;
        /* The same access point returns on channel 6 with a weaker signal. */
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_SCAN&&scan_calls==scans0+2);
        scan_events_left=3;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_CONNECT&&connects==conns0+2);
        assert(app.seen_full&&app.cand_frequency==2437&&app.cand_rssi==-41&&assoc_target.channel_index==1);
        assert(!memcmp(assoc_target.bssid,"\x02\x00\x00\x00\x00\x01",6));
        app.station.wifi.link=AIC8800_WIFI_SECURITY_PENDING;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_SECURITY&&rearm_sec_calls==1);
        uint8_t z32[32]={0};assert(!memcmp(app.config.security.pmk,z32,32));
        app.station.wifi.link=AIC8800_WIFI_SECURED;app.station.supplicant.state=AIC8800_SUPPLICANT_AUTHORIZED;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_RESUME);
        /* Lose the authorized link before the owner reattaches the network. The old interface stays parked
         * until a fresh scan, association and handshake succeed. */
        app.station.wifi.link=AIC8800_WIFI_LINK_DOWN;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_RETIRE&&app.event_ready);
        assert(!resume_net_calls&&!app.recover_count&&app.station.netdev.parked&&app.station.netdev.link_lost);
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&retire_sec_calls==2);
        app.station.supplicant.state=AIC8800_SUPPLICANT_RETIRED;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&finish_sec_calls==2&&app.recover==RECOVER_BACKOFF);
        assert(app.retry_kind==RETRY_LINK&&!app.auth_failures&&app.recover_backoff_until==time_us+8*RECOVER_BEACON_US);
        time_us=app.recover_backoff_until;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_SCAN&&scan_calls==scans0+3);
        scan_events_left=3;scan_finished=1;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_CONNECT&&connects==conns0+3);
        app.station.wifi.link=AIC8800_WIFI_SECURITY_PENDING;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_SECURITY&&rearm_sec_calls==2);
        app.station.wifi.state=AIC8800_WIFI_READY; /* The scan and connection commands have completed. */
        app.station.wifi.link=AIC8800_WIFI_SECURED;app.station.supplicant.state=AIC8800_SUPPLICANT_AUTHORIZED;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_RESUME);
        /* A failed rekey just before attachment must leave the network parked. */
        static struct board_radio before;memcpy(&before,&app,sizeof(app));
        app.station.supplicant.state=AIC8800_SUPPLICANT_FAILED;disconnect_busy=1;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_PARK&&app.event_ready);
        assert(!resume_net_calls&&app.station.netdev.parked&&app.retry_kind==RETRY_LINK&&!app.auth_failures);
        memcpy(&app,&before,sizeof(app));disconnect_busy=0;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_NONE&&app.stage==ONLINE);
        assert(resume_net_calls==1&&app.recover_count==1&&!app.station.netdev.link_lost);
        assert(assoc_target.channel_index==1&&!app.join_checked);
        {
            /* Run bbd48ecd: `wifi join` with a changed credential re-associates through this recovery. The shell's own
             * connection is lost with the link, the service finishes with its last connection, and its end reaches the
             * owner before the new lease. That end is fenced like any other; it failed the radio as a stage without
             * a lease. (A measurement stage still fails without its lease: NO_LEASE above. A serve stage's end without
             * one parks: lwIP's DHCP never gives up, so no lease yet is not a station failure.) */
            memcpy(&before,&app,sizeof(app));
            const unsigned parks=park_calls;const enum a733_radio_state result=station_result;
            assert(!net_has_address&&!app.recover_restored_us);
            station_result=A733_STATION_NETWORK;
            struct sunstone_net_call end={.op=SUNSTONE_NET_CALL_END_SERVE,.task=client_task};
            assert(sunstone_net_call_post(&end));
            assert(board_radio_poll(&app)==BOARD_RADIO_SCANNED&&app.stage==SCANNED&&park_calls==parks+1);
            assert(end.result&&app.serve_ended&&!atomic_load(&app.address_result));
            assert(!atomic_load(&app.failed)&&app.address_offline&&app.report.has_address&&
                !(app.report.address.flags&AIC8800_ADDRESS_DEADLINE)&&(app.report.address.flags&AIC8800_ADDRESS_FENCED));
            memcpy(&app,&before,sizeof(app));station_result=result;
        }
        /* A full event queue has paused the next receive record. No scan or new interrupt wakes the owner. */
        station_result=A733_STATION_NETWORK;
        const uint8_t eapol[18]={[12]=0x88,0x8e,2,1};
        for(unsigned i=0;i<AIC8800_DISPATCH_EVENTS;++i)
            assert(aic8800_dispatch_push_event(&app.station.dispatcher,AIC8800_DISPATCH_EAPOL,1,NULL,eapol,sizeof eapol)==1);
        app.station.transport.rx_paused=1;app.station.transport.cursor=0;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.event_ready&&!app.station.transport.rx_paused);
        assert(!app.station.dispatcher.event_count&&!app.recover);
        app.station.transport.cursor=app.station.transport.rx_bytes;
        /* Keep service during rekey. On failure the firmware still reports the association, so disconnect explicitly. */
        net_has_address=1;app.station.supplicant.state=AIC8800_SUPPLICANT_HANDSHAKE;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&!app.recover&&!app.station.netdev.parked&&net_has_address);
        struct sunstone_net_call pending={.op=SUNSTONE_NET_CALL_ACCEPT,.task=client_task,.sock=&listener};
        assert(sunstone_net_call_post(&pending));
        app.station.supplicant.state=AIC8800_SUPPLICANT_FAILED;disconnect_busy=1;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_PARK&&!disconnect_calls&&app.event_ready);
        assert(!net_has_address&&app.station.netdev.link_lost&&atomic_load(&pending.state)==SUNSTONE_NET_CALL_DONE&&!pending.result);
        disconnect_busy=0;station_result=A733_STATION_MANAGEMENT;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_DISCONNECT&&disconnect_calls==1);
        app.station.wifi.link=AIC8800_WIFI_LINK_DOWN;app.station.wifi.state=AIC8800_WIFI_READY;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_RETIRE);
        /* Complete the 2nd recovery back to ONLINE, finish data_done with timeline phase_seen==3:
         * station_poll must not fire a late station_ask on the pass that parks the network and
         * transitions to SCANNED, and the subsequent orderly stop must complete cleanly. */
        app.station.supplicant.state=AIC8800_SUPPLICANT_RETIRED;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_BACKOFF);
        time_us=app.recover_backoff_until;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_CONNECT);
        app.station.wifi.link=AIC8800_WIFI_SECURITY_PENDING;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_SECURITY);
        app.station.wifi.link=AIC8800_WIFI_SECURED;app.station.supplicant.state=AIC8800_SUPPLICANT_AUTHORIZED;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_RESUME);
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_NONE&&app.stage==ONLINE);
        static struct radio_timeline dummy_tl;
        app.timeline=&dummy_tl;app.phase_seen=3u;app.station_asking=0;app.station_sampled=0;
        app.config.data=1;app.config.serve=0;
        app.station.transport.wifi=&app.station.wifi;app.station.transport.card=&app.platform.card;
        app.platform.card.host=&app.platform.host;app.platform.host.last_now=time_us;
        app.station.wifi.initialized=1;app.station.wifi.owner=&app.station.transport;
        app.station.wifi.state=AIC8800_WIFI_READY;app.station.wifi.confirm_ticks=1000;
        app.station.transport.deadline=app.station.deadline;
        time_us+=200000;net_has_address=1;
        atomic_store(&app.address_result,1);atomic_store(&app.data_done,1);
        station_result=A733_STATION_NETWORK;
        assert(board_radio_poll(&app)==BOARD_RADIO_SCANNED&&app.stage==SCANNED&&!app.station_asking);
        app.station.stop_requested=1;app.platform.stop_requested=1;app.platform.stage=RSTAGE_DOWN;app.platform.fault=0;
        assert(board_radio_stop_result(&app,A733_STATION_DOWN)==BOARD_RADIO_DOWN&&app.stage==DOWN&&app.wiped);
        a733_radio_report_release(&app.report);
    }
    /* Offline acquisition (docs/designs/radio-service-stages.md, "Retries"): a station that has never had a link. A
     * refused connection waits wpas_connection_failed's 100 ms; a handshake whose bound passes with nothing held, or
     * that the supplicant fails, disconnects, retires and waits wpas_auth_failed's 10 s, then 20 s; the first handshake
     * that completes hands back to the initial path, which starts the network. The serve stage's end at the idle point
     * stops at SCANNED with no failure. */
    {
        memset(&app,0,sizeof(app));scheduler=taskSCHEDULER_NOT_STARTED;atomic_store(&recovery_state,1);report_used=0;
        scan_events_left=0;scan_finished=0;net_has_address=0;staged=1;park_ok=1;
        disconnect_calls=retire_sec_calls=finish_sec_calls=rearm_sec_calls=resume_net_calls=0;
        struct board_radio_config off=scan_only;
        off.associate=1;off.address=1;off.serve=1;off.scan_timeout_us=1000000;off.connect_timeout_us=1000000;
        off.security_timeout_us=1000000;off.address_timeout_us=10000000;off.startup_deadline_us=200000000;
        off.resolve_timeout=5000;
        off.station.wifi.channel_count=2;off.station.wifi.channels[0].frequency=2412;off.station.wifi.channels[1].frequency=2437;
        off.security=(struct aic8800_supplicant_config){.entropy=os_ce_entropy_bytes,.entropy_record=9,.beacon_record=9,
            .ticks_per_second=1000000,.command_timeout=1000};
        off.network=(struct sunstone_net_config){.bootstrap=task,.clients={client_task},
            .network={.dhcp=1,.entropy_record=9,.tx_timeout=5,.address_timeout=5}};
        assert(board_radio_init(&app,&off));
        scheduler=taskSCHEDULER_RUNNING;time_us=1000;station_result=A733_STATION_MANAGEMENT;
        app.station.dispatcher.initialized=1;app.station.deadline=250000000;
        /* The scan hears the network (the candidate as assoc_candidate records it). */
#define HEAR() do{app.cand_found=1;app.cand_frequency=2437;memcpy(app.cand_bssid,"\x02\x00\x00\x00\x00\x01",6);\
        memcpy(app.cand_rsn,rsn_psk_ccmp,sizeof(rsn_psk_ccmp));app.cand_rsn_bytes=sizeof(rsn_psk_ccmp);}while(0)
        HEAR();app.station.wifi.state=AIC8800_WIFI_READY;
        /* The initial connect, refused. */
        app.stage=CONNECTING;app.operation_deadline=time_us+1000000;app.station.wifi.link=AIC8800_WIFI_LINK_DOWN;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_BACKOFF&&app.retry_kind==RETRY_CONNECT&&
            app.recover_backoff_until==time_us+100000u&&app.operation_deadline==off.startup_deadline_us&&!atomic_load(&app.failed));
        /* A busy refusal after consuming a scan requires a new scan after the network retry wait. */
        const unsigned scans=scan_calls,conns=connects;
        time_us=app.recover_backoff_until;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_SCAN&&scan_calls==scans+1);
        scan_finished=1;HEAR();connect_busy=1;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&!connect_busy&&app.recover==RECOVER_BACKOFF);
        assert(app.retry_kind==RETRY_NETWORK&&app.recover_backoff_until==time_us+5000000u&&connects==conns);
        time_us=app.recover_backoff_until;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_SCAN&&scan_calls==scans+2);
        HEAR();
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_CONNECT&&connects==conns+1);
        assert(app.recover_step_deadline==time_us+off.connect_timeout_us);
        app.station.wifi.link=AIC8800_WIFI_SECURITY_PENDING;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_SECURITY);
        app.station.wifi.link=AIC8800_WIFI_SECURITY_PENDING;app.station.supplicant.initialized=1;
        app.station.supplicant.state=AIC8800_SUPPLICANT_HANDSHAKE;
        app.station.transport.supplicant=&app.station.supplicant;app.station.transport.security=&app.station.security;
        /* Its bound passes with nothing held: disconnect, retire, finish, then wpas_auth_failed's first 10 s. */
        time_us=app.recover_step_deadline;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_DISCONNECT&&disconnect_calls==1&&
            app.retry_kind==RETRY_AUTH);
        app.station.wifi.link=AIC8800_WIFI_LINK_DOWN;app.station.wifi.state=AIC8800_WIFI_READY;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_RETIRE);
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&retire_sec_calls==1);
        app.station.supplicant.state=AIC8800_SUPPLICANT_RETIRED;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_BACKOFF&&finish_sec_calls==1&&
            app.recover_backoff_until==time_us+10000000u&&app.auth_failures==1);
        /* The next handshake: the supplicant fails it (a wrong passphrase); the wait becomes 20 s. */
        time_us=app.recover_backoff_until;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_SCAN);
        HEAR();assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_CONNECT);
        app.station.wifi.link=AIC8800_WIFI_SECURITY_PENDING;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_SECURITY&&rearm_sec_calls==1);
        app.station.supplicant.state=AIC8800_SUPPLICANT_FAILED;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_DISCONNECT&&disconnect_calls==2);
        app.station.wifi.link=AIC8800_WIFI_LINK_DOWN;app.station.wifi.state=AIC8800_WIFI_READY;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_RETIRE);
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&retire_sec_calls==2);
        app.station.supplicant.state=AIC8800_SUPPLICANT_RETIRED;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_BACKOFF&&
            app.recover_backoff_until==time_us+20000000u&&app.auth_failures==2);
        /* While it waits, the state word names the wait; the serve stage's end at this idle point stops the station. */
        assert((board_radio_state(&app)>>30)==RETRY_AUTH&&(board_radio_state(&app)&(1u<<22)));
        {
            static struct board_radio before;memcpy(&before,&app,sizeof(app));
            app.serve_ended=true;
            assert(board_radio_poll(&app)==BOARD_RADIO_SCANNED&&app.stage==SCANNED&&!app.recover&&!atomic_load(&app.failed));
            memcpy(&app,&before,sizeof(app));
        }
        /* The third handshake completes: both counts clear, and the network that never started starts from the
         * initial path's authorized branch. */
        time_us=app.recover_backoff_until;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_SCAN);
        HEAR();assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_CONNECT);
        app.station.wifi.link=AIC8800_WIFI_SECURITY_PENDING;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_SECURITY&&rearm_sec_calls==2);
        app.station.wifi.link=AIC8800_WIFI_SECURED;app.station.supplicant.state=AIC8800_SUPPLICANT_AUTHORIZED;
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_RESUME&&!app.auth_failures&&!app.conn_failures);
        assert(board_radio_poll(&app)==BOARD_RADIO_PENDING&&app.recover==RECOVER_NONE&&app.stage==SECURING&&!resume_net_calls);
        (void)board_radio_poll(&app);
        assert(app.address_started&&app.operation_deadline==off.startup_deadline_us&&!atomic_load(&app.failed));
#undef HEAR
        a733_radio_report_release(&app.report);
    }
    puts("PASS board radio (event owner): provider wiring, observed WPA2 checkpoints, the address, HTTP and local exchanges on the network task, link-loss recovery, offline acquisition retries, retained entropy fault and the scan-only staged service");
    return 0;
}
