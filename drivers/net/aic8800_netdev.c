/* The AIC8800 as the network task's device (include/aic8800_netdev.h). */
#include "aic8800_netdev.h"
#include "a733_range.h"
#include "aic8800_data.h"
#include "aic8800_supplicant.h"
#include "sunstone_deadline.h"
#include "task.h"
#include <string.h>
#ifdef SUNSTONE_RADIO_CEILING
#include "aic8800_ceiling.h"
#endif
void *sunstone_net_memory(size_t bytes);
void sunstone_net_memory_release(void *memory);
/* The network task asks for zeroed memory; the image's allocator may hand out used pages. */
static void *zeroed(void *ctx,size_t bytes)
{
    (void)ctx;
    void *p=sunstone_net_memory(bytes);
    if(p)memset(p,0,bytes);
    return p;
}
static void release(void *ctx,void *p,size_t bytes){(void)ctx;(void)bytes;sunstone_net_memory_release(p);}
static void wake_task(void *ctx)
{
    struct aic8800_netdev *n=ctx;
    atomic_store_explicit(&n->wake,1,memory_order_release);
    xTaskNotifyGive(n->owner);
}
static void wake_app(void *ctx,struct net_sock *s){(void)s;xTaskNotifyGive(((struct aic8800_netdev *)ctx)->client);}
static unsigned tx_room(void *ctx)
{
    struct aic8800_netdev *n=ctx;
    n->room=n->parked?0u:aic8800_transport_data_room(n->transport);
    return n->room;
}
static uint8_t *tx_reserve(void *ctx,size_t bytes)
{
    struct aic8800_netdev *n=ctx;
    n->frame=aic8800_transport_data_reserve(n->transport,bytes);
    if(!n->frame)n->refused=1;
    return (uint8_t *)n->frame;
}
#ifdef SUNSTONE_RADIO_CEILING
/* The ceiling's datagram to the peer: its Ethernet header and IPv4 addresses from the board's own frames to the peer,
 * UDP between CEILING_PORT on both ends without a checksum, and the payload's magic, id, the time it was packed and
 * whether it is a VO frame. */
static unsigned ceiling_datagram(struct aic8800_ceiling *c,uint32_t id,int vo)
{
    const unsigned ip=vo?CEILING_VO_IP_BYTES:CEILING_BE_IP_BYTES;uint8_t *p=c->scratch,*q=p+14;
    memcpy(p,c->ethernet,14);
    memset(q,0,ip);q[0]=0x45;q[2]=(uint8_t)(ip>>8);q[3]=(uint8_t)ip;q[6]=0x40;q[8]=64;q[9]=17;
    if(vo)q[1]=0xc0; /* DSCP CS6, which an access point maps to user priority 6, AC_VO */
    memcpy(q+12,c->source,4);memcpy(q+16,c->destination,4);
    uint32_t sum=0;for(unsigned i=0;i<20;i+=2)sum+=(uint32_t)q[i]<<8|q[i+1];
    while(sum>>16)sum=(sum&0xffffu)+(sum>>16);
    q[10]=(uint8_t)(~sum>>8);q[11]=(uint8_t)~sum;
    q[20]=q[22]=(uint8_t)(CEILING_PORT>>8);q[21]=q[23]=(uint8_t)CEILING_PORT;q[24]=(uint8_t)((ip-20u)>>8);q[25]=(uint8_t)(ip-20u);
    const uint32_t words[3]={CEILING_MAGIC_TX,id,aic8800_ceiling_us(c)};memcpy(q+28,words,sizeof(words));q[40]=(uint8_t)!!vo;
    return 14u+ip;
}
/* The board's TCP frames to the peer give the ceiling its addresses. */
static void ceiling_template(struct aic8800_ceiling *c,const uint8_t *p,unsigned bytes)
{
    if(!c||c->have_template||bytes<54||p[12]!=8||p[13]!=0||p[14]!=0x45||p[23]!=6||
       ((unsigned)p[36]<<8|p[37])!=CEILING_PORT)return;
    memcpy(c->ethernet,p,14);memcpy(c->source,p+26,4);memcpy(c->destination,p+30,4);c->have_template=1;
}
/* The ceiling's TX measurement: packs its datagrams in place of the network task's output, which waits. */
static void ceiling_send(struct aic8800_netdev *n,struct aic8800_sdio_transport *t)
{
    struct aic8800_ceiling *c=n->ceiling;
    const uint32_t us=aic8800_ceiling_us(c);
    if(!c->started){
        c->started=1;c->head.tx_start_us=c->head.segment_us[0]=us;c->vo_next_us=us;c->head.credit_pool=t->credit_pool;}
    /* The segment now running: each starts when the one before has run its length, and its VO frames, if any, from its
     * start rather than in a burst making up for the segments before. */
    while(c->segment<CEILING_SEGMENTS&&us-c->head.segment_us[c->segment]>=ceiling_segments[c->segment].us)
        if(++c->segment<CEILING_SEGMENTS){c->head.segment_us[c->segment]=us;c->vo_next_us=us;}
    if(!c->have_template||c->segment>=CEILING_SEGMENTS){
        c->confirm=0;c->head.tx_end_us=us;atomic_store_explicit(&c->mode,CEILING_TX_DONE,memory_order_release);
        return;
    }
    c->cap=ceiling_segments[c->segment].cap;c->vo_on=ceiling_segments[c->segment].vo;
    c->confirm=ceiling_segments[c->segment].confirm;
    uint64_t deadline;
    if(!a733_deadline_after(t->card->host->last_now,n->tx_timeout,&deadline))return;
    if(deadline>t->deadline)deadline=t->deadline;
    if(c->vo_on&&us-c->vo_next_us<0x80000000u&&c->head.vo_packed<CEILING_VO){
        const uint32_t id=c->head.vo_packed;const unsigned bytes=ceiling_datagram(c,id,1);
        if(aic8800_transport_send_data_class(t,c->scratch,bytes,1,3u,deadline)){
            c->vo[id]=(struct aic8800_ceiling_vo){id,us,0};c->head.vo=++c->head.vo_packed;
            c->vo_next_us+=CEILING_VO_US;}
    }
    for(;;){
        const unsigned bytes=ceiling_datagram(c,c->next_id,0);
        if(!aic8800_transport_send_data_class(t,c->scratch,bytes,0,1u,deadline))break;
        ++c->next_id;c->head.be_packed=c->next_id;
    }
}
/* The measurement's turn in a poll: 1 while it transmits, when it has packed in place of the pass. At its stop it
 * records the receive's end and erases the peer's addresses. */
static int ceiling_step(struct aic8800_netdev *n)
{
    struct aic8800_ceiling *c=n->ceiling;
    if(!c)return 0;
    n->transport->data->ceiling=c;
    const unsigned mode=atomic_load_explicit(&c->mode,memory_order_acquire);
    if(mode==CEILING_TX){ceiling_send(n,n->transport);return 1;}
    if(mode==CEILING_STOP){
        c->head.rx_end_us=aic8800_ceiling_us(c);c->head.rx_dropped=(uint32_t)n->rx_dropped;
        memset(c->ethernet,0,14);memset(c->source,0,4);memset(c->destination,0,4);memset(c->scratch,0,sizeof(c->scratch));
        atomic_store_explicit(&c->mode,CEILING_STOPPED,memory_order_release);
    }
    return 0;
}
static int ceiling_holds(const struct aic8800_netdev *n){return aic8800_ceiling_active(n->ceiling,CEILING_TX);}
#else
static int ceiling_holds(const struct aic8800_netdev *n){(void)n;return 0;}
#endif
static void tx_commit(void *ctx,size_t bytes,unsigned priority)
{
    /* The 802.1D user priority's access category (lmac_mac.h enum mac_ac: 0 BK, 1 BE, 2 VI, 3 VO), as the vendor's
     * rwnx_tid2hwq maps a frame's priority. */
    static const uint8_t ac[8]={1,0,0,1,2,2,3,3};
    struct aic8800_netdev *n=ctx;struct aic8800_sdio_transport *t=n->transport;
    const uint64_t now=t->card->host->last_now;
    uint64_t deadline;
    if(!a733_deadline_after(now,n->tx_timeout,&deadline)||deadline>t->deadline)deadline=t->deadline;
    aic8800_address_observe(&n->address_trace,1,n->frame,bytes,now);
    if(n->trace)aic8800_tcp_sent(&n->tcp,n->frame,bytes);
#ifdef SUNSTONE_RADIO_CEILING
    ceiling_template(n->ceiling,n->frame,(unsigned)bytes); /* before the commit moves the frame's header */
#endif
    if(aic8800_transport_data_commit(t,bytes,ac[priority&7u],deadline))++n->tx_frames;
    else{++n->tx_refused;n->refused=1;}
    if(n->room)--n->room;
}
static void tx_flush(void *ctx){aic8800_transport_data_flush(((struct aic8800_netdev *)ctx)->transport);}
static const struct net_dev_ops ops={tx_room,tx_reserve,tx_commit,tx_flush};
static void deliver(void *ctx,const uint8_t *frame,size_t len)
{
    struct aic8800_netdev *n=ctx;
    if(n->trace)aic8800_tcp_received(&n->tcp,frame,len);
    net_rx(n->net,frame,len,n->now);++n->rx_frames;++n->received;
}
static int fault(struct aic8800_netdev *n){n->failed=1;return 0;}
static int linked(const struct aic8800_netdev *n,const struct aic8800_sdio_transport *t)
{
    const struct aic8800_wifi *w=t->wifi;
    return w&&w->association_generation==n->generation&&
        (w->link==AIC8800_WIFI_ASSOCIATED_OPEN||w->link==AIC8800_WIFI_SECURITY_PENDING||w->link==AIC8800_WIFI_SECURED);
}
int aic8800_netdev_activate(struct aic8800_netdev *n,const struct aic8800_network_config *c,TaskHandle_t owner,
    TaskHandle_t client)
{
    if(!n||n->initialized||!c||!c->transport||!c->dispatcher||!c->random32||!c->tx_timeout||!owner||!client)return 0;
    struct aic8800_sdio_transport *t=c->transport;
    if(t->receive_owner!=c->dispatcher||!c->dispatcher->initialized||c->dispatcher->faulted||!t->wifi||!t->data||
        !t->wifi->association_generation||!aic8800_transport_attachment_ready(t)||!aic8800_transport_data_room(t))return 0;
    memset(n,0,sizeof(*n));
    n->transport=t;n->dispatcher=c->dispatcher;n->owner=owner;n->client=client;n->tx_timeout=c->tx_timeout;
    n->generation=t->wifi->association_generation;n->sent_base=t->data->frames_sent;n->now=sunstone_deadline_now_us();
    struct net_env env={.alloc=zeroed,.release=release,.wake_app=wake_app,.wake_task=wake_task,.ctx=n};
    for(unsigned i=0;i<4u;++i){
        uint32_t w;
        if(c->random32(c->entropy_context,&w)!=1){memset(&env,0,sizeof env);return 0;}
        memcpy(env.secret+4u*i,&w,4);
    }
    n->dev=(struct net_dev){.ops=&ops,.ctx=n,.mtu=1500,
        /* The most one receive transfer carries (network/net.h rx_burst). */
        .rx_burst=57344};
    memcpy(n->dev.mac,t->wifi->mac,6);
    /* A gap is held as long as the vendor holds one (network/reorder.h). A held MPDU takes at most the largest MPDU
     * this station accepts: 11,454 bytes, the VHT maximum MPDU length its capabilities declare (aic8800_wifi.c
     * ME_CONFIG, VHT capabilities bits 1:0 = 2; HT's 7,935-byte A-MSDU is smaller). An A-MSDU subframe kept as an
     * Ethernet frame with its 2-byte length takes no more than it did in the MPDU (a 14-byte subframe header and an
     * 8-byte SNAP header become a 14-byte Ethernet header). The store, 64 of them per TID, is about 733 KB. */
    reorder_init(&n->reorder,50000,AIC8800_MPDU_BYTES,deliver,n,zeroed,release);
    aic8800_address_trace_start(&n->address_trace,t->wifi->mac,t->card->host->last_now);
    n->net=net_create(&env,&n->dev,NULL);
    memset(env.secret,0,sizeof env.secret);
    if(!n->net)return 0;
    if(c->dhcp)net_dhcp_start(n->net,n->now);
    else{
        const uint8_t *a=c->address,*m=c->netmask,*g=c->gateway;
        net_set_address(n->net,(uint32_t)a[0]<<24|(uint32_t)a[1]<<16|(uint32_t)a[2]<<8|a[3],
            (uint32_t)m[0]<<24|(uint32_t)m[1]<<16|(uint32_t)m[2]<<8|m[3],
            (uint32_t)g[0]<<24|(uint32_t)g[1]<<16|(uint32_t)g[2]<<8|g[3]);
    }
    t->data->confirm=1;n->initialized=1;return 1;
}
/* Hands each data MPDU the transport holds to reordering, or drops it while parked. Reordering follows the vendor
 * (rwnx_rx.c reord_process_unit): only MPDUs the firmware marks for it, and never a group frame, which has its own
 * sequence numbers. An unmarked unicast QoS MPDU first releases its TID's held MPDUs, as the vendor's
 * reord_flush_tid does: the TID no longer has an agreement, so no later MPDU would fill their gaps. The transport gives
 * an A-MSDU's subframes one at a time from one held record; they are one MPDU with the first's sequence number, so
 * reordering takes them between one begin and one end and holds, releases or drops them together. */
static int drain(struct aic8800_netdev *n)
{
    struct aic8800_sdio_transport *t=n->transport;
    struct aic8800_data_frame f;
    unsigned follow=0;
    while(aic8800_dispatch_peek_data(n->dispatcher,&f)){
        if(f.generation!=n->generation)return 0;
        const uint8_t *record=t->data->held_record;
        if(n->parked)++n->rx_dropped;
#ifdef SUNSTONE_RADIO_CEILING
        /* The receive measurement counts and takes the peer's datagrams; the network task never sees them. */
        else if(aic8800_ceiling_received(n->ceiling,f.ethernet,f.bytes,f.sequence,f.tid,f.amsdu)){}
#endif
        else{
            aic8800_address_observe(&n->address_trace,0,f.ethernet,f.bytes,t->card->host->last_now);
            if(follow)++n->rx_subframes;
            else{
                const int unicast=!(f.ethernet[0]&1u);
                if(!f.reorder&&f.tid<REORDER_TIDS&&unicast)reorder_flush(&n->reorder,f.tid);
                const uint64_t lost=n->reorder.dropped_no_memory;
                reorder_begin(&n->reorder,f.reorder&&f.tid<REORDER_TIDS&&unicast?f.tid:REORDER_NO_TID,
                    (uint16_t)(f.sequence>>4),n->now);
                n->rx_dropped+=n->reorder.dropped_no_memory-lost;
            }
            reorder_add(&n->reorder,f.ethernet,f.bytes);
        }
        if(!aic8800_dispatch_consume_data(n->dispatcher))return 0;
        follow=f.amsdu&&t->data->held&&t->data->held_record==record;
        if(!follow)reorder_end(&n->reorder,n->now);
    }
    return 1;
}
int aic8800_netdev_poll(struct aic8800_netdev *n)
{
    if(!n||!n->initialized||n->failed)return 0;
    struct aic8800_sdio_transport *t=n->transport;
    n->now=sunstone_deadline_now_us();
    /* Step the transport, and keep stepping while it parses a received transfer, so the transfer's frames reach the
     * stack in one pass and its end is seen at once. */
    for(;;){
        const uint64_t progress=t->progress;
        aic8800_dispatch_poll(n->dispatcher);
        if(n->dispatcher->faulted||t->state==AIC8800_TRANSPORT_FAULT||!linked(n,t)||!drain(n))return fault(n);
        if(t->progress==progress||t->cursor>=t->rx_bytes)break;
    }
    /* The last packed frames have left: taking the result returns the worker to idle, ready to pack. */
    struct aic8800_data_result result;
    if(t->data->state==AIC8800_DATA_DONE&&!t->data->result.eapol)(void)aic8800_transport_take_data_result(t,&result);
    if(n->parked)return 1;
    if(reorder_deadline(&n->reorder)<=n->now)reorder_timers(&n->reorder,n->now);
    if(n->received&&!t->held&&t->cursor>=t->rx_bytes){
        net_rx_end(n->net,n->now);n->received=0;++n->rx_transfers;n->next=0;
    }
#ifdef SUNSTONE_RADIO_CEILING
    if(ceiling_step(n))return 1;
#endif
    const int woken=atomic_exchange_explicit(&n->wake,0,memory_order_acq_rel);
    if(woken||n->next<=n->now||(n->starved&&aic8800_transport_data_room(t))){
        n->refused=0;
        n->next=net_pass(n->net,n->now);
        n->starved=n->refused||!n->room;
    }
    return 1;
}
int aic8800_netdev_work(const struct aic8800_netdev *n,uint64_t now)
{
    if(!n||!n->initialized||n->failed)return 0;
    const struct aic8800_sdio_transport *t=n->transport;const struct aic8800_data *d=t->data;
    /* A result to take, unless the supplicant's action holds it (aic8800_transport_take_data_result). */
    if(d->state==AIC8800_DATA_DONE&&!d->result.eapol&&!(t->supplicant&&t->supplicant->action_active))return 1;
    return !n->parked&&!ceiling_holds(n)&&(atomic_load_explicit(&n->wake,memory_order_acquire)||n->next<=now||
        reorder_deadline(&n->reorder)<=now||(n->starved&&aic8800_transport_data_room(t)));
}
uint64_t aic8800_netdev_deadline(const struct aic8800_netdev *n)
{
    if(!n||!n->initialized||n->failed||n->parked||ceiling_holds(n))return UINT64_MAX;
    const uint64_t held=reorder_deadline(&n->reorder);
    return held<n->next?held:n->next;
}
int aic8800_netdev_park(struct aic8800_netdev *n)
{
    if(!n||!n->initialized)return 0;
    n->parked=1;
    const struct aic8800_sdio_transport *t=n->transport;
    return !t->data_tx&&t->data->state==AIC8800_DATA_IDLE;
}
unsigned aic8800_netdev_tx_depth(const struct aic8800_netdev *n)
{
    const struct aic8800_data *d=n&&n->initialized?n->transport->data:NULL;
    return d&&d->state==AIC8800_DATA_REQUEST&&!d->result.eapol?d->frames:0u;
}
uint64_t aic8800_netdev_sent(const struct aic8800_netdev *n)
{return n&&n->initialized?n->transport->data->frames_sent-n->sent_base:0u;}
