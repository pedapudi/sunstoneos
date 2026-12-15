/* The AIC8800 as the network task's device (include/aic8800_netdev.h). */
#include <sunstone_stack_callbacks.h>
#include "aic8800_netdev.h"
#include "a733_range.h"
#include "aic8800_data.h"
#include "aic8800_supplicant.h"
#include "sunstone_deadline.h"
#include "sunstone_net_memory.h"
#include "task.h"
#include "a733_radio_profile.h"
#include <string.h>
#ifdef SUNSTONE_RADIO_CEILING
#include "aic8800_ceiling.h"
#endif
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
/* The task that sleeps on the socket: a service's, when it set one (net_sock_set_app), else the radio's client. */
static void wake_app(void *ctx,struct net_sock *s)
{
    TaskHandle_t app=(TaskHandle_t)net_sock_app(s);
    xTaskNotifyGive(app?app:((struct aic8800_netdev *)ctx)->client);
}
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
static unsigned ceiling_packet(struct aic8800_ceiling *c,uint32_t id,int vo,unsigned ip)
{
    uint8_t *p=c->scratch,*q=p+14;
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
static unsigned ceiling_datagram(struct aic8800_ceiling *c,uint32_t id,int vo)
{ return ceiling_packet(c,id,vo,vo?CEILING_VO_IP_BYTES:CEILING_BE_IP_BYTES); }
/* The RX measurement's small datagrams (CEILING_ACK_US), one per poll when due; a lag of more than 5 ms restarts the
 * schedule rather than sending a burst. They go only while polls run, which the peer's datagrams cause. */
static void ceiling_acks(struct aic8800_netdev *n,struct aic8800_sdio_transport *t)
{
    struct aic8800_ceiling *c=n->ceiling;
    if(!CEILING_ACK_US||!c->have_template)return;
    const uint32_t us=aic8800_ceiling_us(c);
    if(!c->ack_started||(us-c->ack_next_us>5000u&&us-c->ack_next_us<0x80000000u)){
        c->ack_started=1;c->ack_next_us=us;t->data->confirm=CEILING_ACK_CONFIRM;}
    if(us-c->ack_next_us>=0x80000000u)return;
    uint64_t deadline;
    if(!a733_deadline_after(t->card->host->last_now,n->tx_timeout,&deadline))return;
    if(deadline>t->deadline)deadline=t->deadline;
    const unsigned bytes=ceiling_packet(c,c->acks_packed,0,CEILING_ACK_IP_BYTES);
    if(aic8800_transport_send_data_class(t,c->scratch,bytes,0,1u,deadline)){++c->acks_packed;c->ack_next_us+=CEILING_ACK_US;}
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
    if(mode==CEILING_RX)ceiling_acks(n,n->transport);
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
/* An access point disassociates a station it has heard nothing from for its stated idle period, so a station with
 * nothing to say sends it a frame within that period. Half the period leaves a second frame in time if one is lost. Any
 * frame put out restarts the time. */
static void keepalive_restart(struct aic8800_netdev *n)
{
    const uint64_t limit=(uint64_t)n->transport->wifi->ap_max_idle*1024000u;
    n->keepalive=limit?n->now+limit/2u:UINT64_MAX;
}
static void tx_commit(void *ctx,size_t bytes,unsigned priority)
{
    A733_PROFILE_BEGIN(packed);
    /* The 802.1D user priority's access category (lmac_mac.h enum mac_ac: 0 BK, 1 BE, 2 VI, 3 VO), as the vendor's
     * rwnx_tid2hwq maps a frame's priority. */
    static const uint8_t ac[8]={1,0,0,1,2,2,3,3};
    struct aic8800_netdev *n=ctx;struct aic8800_sdio_transport *t=n->transport;
    const uint64_t now=t->card->host->last_now;
    uint64_t deadline;
    if(!a733_deadline_after(now,n->tx_timeout,&deadline)||deadline>t->deadline)deadline=t->deadline;
    aic8800_address_observe(&n->address_trace,1,n->frame,bytes,now);
    if(n->trace)aic8800_tcp_sent(&n->tcp,n->frame,bytes,now,n->tx_frames);
#ifdef SUNSTONE_RADIO_CEILING
    ceiling_template(n->ceiling,n->frame,(unsigned)bytes); /* before the commit moves the frame's header */
#endif
    if(aic8800_transport_data_commit(t,bytes,ac[priority&7u],deadline)){++n->tx_frames;keepalive_restart(n);}
    else{++n->tx_refused;n->refused=1;}
    if(n->room)--n->room;
    A733_PROFILE_END(A733_PROFILE_NET_TX,packed);
}
static void tx_flush(void *ctx){aic8800_transport_data_flush(((struct aic8800_netdev *)ctx)->transport);}
static const struct net_dev_ops ops={tx_room,tx_reserve,tx_commit,tx_flush};
/* The frame is wpa_supplicant's (events.c wnm_bss_keep_alive): an IPv4 frame with nothing in it to the access point
 * itself, a data frame under the link's keys, so it also counts where the access point accepts only protected ones. The
 * data worker pads it. The firmware's own null data frame every 60 s did not keep a link (run
 * 1797318731678835126-728bf40b). */
static void keepalive_send(struct aic8800_netdev *n)
{
    uint8_t *f=tx_reserve(n,14);
    if(!f)return;
    memcpy(f,n->transport->wifi->target.bssid,6);memcpy(f+6,n->dev.mac,6);f[12]=0x08;f[13]=0x00;
    tx_commit(n,14,0);tx_flush(n);
}
/* A pass that ran out of room waits for room, not for the time. */
static int keepalive_due(const struct aic8800_netdev *n,uint64_t now){return !n->starved&&n->keepalive<=now;}
static void deliver(void *ctx,const uint8_t *frame,size_t len)
{
    struct aic8800_netdev *n=ctx;
    if(n->trace)aic8800_tcp_received(&n->tcp,frame,len,n->now);
    A733_PROFILE_BEGIN(input);
    net_rx(n->net,frame,len,n->now);++n->rx_frames;++n->received;
    A733_PROFILE_END(A733_PROFILE_NET_RX,input);
}
static int fault(struct aic8800_netdev *n){n->failed=1;return 0;}
static int linked(const struct aic8800_netdev *n,const struct aic8800_sdio_transport *t)
{
    const struct aic8800_wifi *w=t->wifi;
    return w&&w->association_generation==n->generation&&
        (w->link==AIC8800_WIFI_ASSOCIATED_OPEN||w->link==AIC8800_WIFI_SECURITY_PENDING||w->link==AIC8800_WIFI_SECURED);
}
static int rx_frame(void *ctx,const struct aic8800_data_frame *f,int follow,int last);
int aic8800_netdev_activate(struct aic8800_netdev *n,const struct aic8800_network_config *c,TaskHandle_t owner,
    TaskHandle_t client)
{
    if(!n||n->initialized||!c||!c->transport||!c->dispatcher||!c->random32||!c->tx_timeout||!owner||!client)return 0;
    struct aic8800_sdio_transport *t=c->transport;
    if(t->dispatcher!=c->dispatcher||!c->dispatcher->initialized||c->dispatcher->faulted||!t->wifi||!t->data||
        !t->wifi->association_generation||!aic8800_transport_attachment_ready(t)||!aic8800_transport_data_room(t))return 0;
    memset(n,0,sizeof(*n));
    n->transport=t;n->dispatcher=c->dispatcher;n->owner=owner;n->client=client;n->tx_timeout=c->tx_timeout;
    n->dhcp=c->dhcp;memcpy(n->address,c->address,4);memcpy(n->netmask,c->netmask,4);memcpy(n->gateway,c->gateway,4);
    n->generation=t->wifi->association_generation;n->sent_base=t->data->frames_sent;n->now=sunstone_deadline_now_us();
    n->expired_base=t->data->frames_expired;
    struct net_env env={.alloc=SS_STACK_BIND(net_env.alloc, zeroed),.release=SS_STACK_BIND(net_env.release, release),.wake_app=SS_STACK_BIND(net_env.wake_app, wake_app),.wake_task=SS_STACK_BIND(NetEnv.wake_task, wake_task),.ctx=n};
    for(unsigned i=0;i<4u;++i){
        uint32_t w;
        if(SS_STACK_LOAD(aic8800_network_config.random32, c->random32)(c->entropy_context,&w)!=1){memset(&env,0,sizeof env);return 0;}
        memcpy(env.secret+4u*i,&w,4);
    }
    SS_STACK_TARGET(net_env.shared_alloc, 0);
    SS_STACK_TARGET(net_env.shared_release, 0);
    SS_STACK_TABLE(net_dev_ops.tx_room, ops, tx_room);
    SS_STACK_TABLE(net_dev_ops.tx_reserve, ops, tx_reserve);
    SS_STACK_TABLE(net_dev_ops.tx_commit, ops, tx_commit);
    SS_STACK_TABLE(net_dev_ops.tx_flush, ops, tx_flush);
    n->dev=(struct net_dev){.ops=&ops,.ctx=n,.mtu=1500,
        /* The most one receive transfer carries (network/net.h rx_burst). */
        .rx_burst=57344};
    memcpy(n->dev.mac,t->wifi->mac,6);
    /* A gap is held as long as the vendor holds one (network/reorder.h). A held MPDU takes at most the largest MPDU
     * this station accepts: 11,454 bytes, the VHT maximum MPDU length its capabilities declare (aic8800_wifi.c
     * ME_CONFIG, VHT capabilities bits 1:0 = 2; HT's 7,935-byte A-MSDU is smaller). An A-MSDU subframe kept as an
     * Ethernet frame with its 2-byte length takes no more than it did in the MPDU (a 14-byte subframe header and an
     * 8-byte SNAP header become a 14-byte Ethernet header). The store, 64 of them per TID, is about 733 KB. */
    reorder_init(&n->reorder,50000,AIC8800_MPDU_BYTES,SS_STACK_BIND(reorder.deliver, deliver),n,
        SS_STACK_BIND(reorder.alloc, zeroed),SS_STACK_BIND(reorder.release, release));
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
    if(c->time_port){
        const uint8_t *a=c->time_server;
        net_time_server(n->net,(uint32_t)a[0]<<24|(uint32_t)a[1]<<16|(uint32_t)a[2]<<8|a[3],c->time_port);
    }
    /* Data frames carry host id 0, as the vendor's do (rwnx_tx.c:665-667): a confirmation asked on each transfer made
     * the access point re-send (docs/radio-data.md). The chip's count of free buffers, read before every transfer,
     * tells the transport when frames have left (aic8800_sdio_transport.c). */
    aic8800_transport_set_rx(t,SS_STACK_BIND(aic8800_sdio_transport.rx_cb, rx_frame),n);
    keepalive_restart(n);n->initialized=1;return 1;
}
/* Hands each data MPDU from the transport's single receive loop to reordering,
 * or drops it while parked. Reordering follows the vendor (rwnx_rx.c
 * reord_process_unit): only MPDUs the firmware marks for it, and never a group
 * frame, which has its own sequence numbers. An unmarked unicast QoS MPDU first
 * releases its TID's held MPDUs. A-MSDU subframes share one sequence number, so
 * reordering takes them between one begin and one end. */
static int rx_frame(void *ctx,const struct aic8800_data_frame *f,int follow,int last)
{
    struct aic8800_netdev *n=ctx;
    if(f->generation!=n->generation)return -1;
    if(n->parked){++n->rx_dropped;return 1;}
#ifdef SUNSTONE_RADIO_CEILING
    /* The receive measurement counts and takes the peer's datagrams; the network task never sees them. */
    /* An MPDU's last subframe still closes the reordering the first one opened. */
    if(aic8800_ceiling_received(n->ceiling,f->ethernet,f->bytes,f->sequence,f->tid,f->amsdu)){
        if(last)reorder_end(&n->reorder,n->now);
        return 1;
    }
#endif
    A733_PROFILE_BEGIN(drained);
    aic8800_address_observe(&n->address_trace,0,f->ethernet,f->bytes,n->transport->card->host->last_now);
    if(follow)++n->rx_subframes;
    else{
        const int unicast=!(f->ethernet[0]&1u);
        if(!f->reorder&&f->tid<REORDER_TIDS&&unicast)reorder_flush(&n->reorder,f->tid);
        const uint64_t lost=n->reorder.dropped_no_memory;
        reorder_begin(&n->reorder,f->reorder&&f->tid<REORDER_TIDS&&unicast?f->tid:REORDER_NO_TID,
            (uint16_t)(f->sequence>>4),n->now);
        n->rx_dropped+=n->reorder.dropped_no_memory-lost;
    }
    reorder_add(&n->reorder,f->ethernet,f->bytes);
    if(last)reorder_end(&n->reorder,n->now);
    A733_PROFILE_END(A733_PROFILE_NET_DRAIN,drained);
    return 1;
}
/* The measurement's frames on the bus and confirmed (struct aic8800_netdev trace): the committed frames map in order
 * onto the data worker's frames sent or expired since activation, and each ordinary transfer is confirmed in transfer
 * order (docs/radio-data.md), so a transfer's confirmation covers the frames sent up to its end. Transfers seen in one
 * poll are counted as one, so a confirmation covers at least the frames of its own transfer. Without confirmations
 * (aic8800_data confirm 0, the default) no frame counts as confirmed and the frames in the chip are not sampled. */
static void trace_progress(struct aic8800_netdev *n)
{
    const struct aic8800_data *d=n->transport->data;
    if(!n->trace_based){n->trace_based=1;n->confirm_base=d->confirmations;n->transfer_base=n->transfer_seen=d->transfers;}
    const uint64_t bus=d->frames_sent-n->sent_base+d->frames_expired-n->expired_base;
    if(d->transfers!=n->transfer_seen){
        n->transfer_seen=d->transfers;
        if(n->transfer_head-n->transfer_tail==AIC8800_NETDEV_TRANSFERS)++n->transfer_tail;
        const unsigned at=n->transfer_head++%AIC8800_NETDEV_TRANSFERS;
        n->transfer[at].count=d->transfers-n->transfer_base;n->transfer[at].frames=bus;
    }
    const uint64_t confirmed=d->confirmations-n->confirm_base;
    for(;n->transfer_tail!=n->transfer_head;++n->transfer_tail){
        const unsigned at=n->transfer_tail%AIC8800_NETDEV_TRANSFERS;
        if(n->transfer[at].count>confirmed)break;
        n->confirmed_frames=n->transfer[at].frames;
    }
    aic8800_tcp_progress(&n->tcp,bus,n->confirmed_frames,n->now);
    if(!d->confirm)return;
    const uint64_t in_chip=bus-n->confirmed_frames;
    if(in_chip>n->in_chip_max)n->in_chip_max=in_chip>UINT32_MAX?UINT32_MAX:(uint32_t)in_chip;
}
int aic8800_netdev_poll_at(struct aic8800_netdev *n,uint64_t now)
{
    if(!n||!n->initialized||n->failed)return 0;
    struct aic8800_sdio_transport *t=n->transport;
    n->now=now;
    A733_PROFILE_BEGIN(dispatch);
    aic8800_transport_poll_at(t,now);
    A733_PROFILE_END(A733_PROFILE_NET_DISPATCH,dispatch);
    if(n->dispatcher->faulted||t->state==AIC8800_TRANSPORT_FAULT)return fault(n);
    if(!linked(n,t)||t->data_link_lost||t->wifi->pktloss_detected) {
        if(t->wifi->link==AIC8800_WIFI_LINK_UNRESOLVED||t->wifi->state==AIC8800_WIFI_FAULT)return fault(n);
        if(!n->link_lost)(void)aic8800_netdev_link_down(n,now);
        struct aic8800_data_result result;
        if(t->data->state==AIC8800_DATA_DONE&&!t->data->result.eapol)(void)aic8800_transport_take_data_result(t,&result);
        return 1;
    }
    /* The last packed frames have left: taking the result returns the worker to idle, ready to pack. */
    struct aic8800_data_result result;
    if(t->data->state==AIC8800_DATA_DONE&&!t->data->result.eapol)(void)aic8800_transport_take_data_result(t,&result);
    if(n->parked)return 1;
    if(reorder_deadline(&n->reorder)<=n->now)reorder_timers(&n->reorder,n->now);
    if(n->received&&!t->rx_paused&&t->cursor>=t->rx_bytes){
        A733_PROFILE_BEGIN(ended);
        net_rx_end(n->net,n->now);n->received=0;++n->rx_transfers;n->next=0;
        A733_PROFILE_END(A733_PROFILE_NET_RX_END,ended);
    }
#ifdef SUNSTONE_RADIO_CEILING
    if(ceiling_step(n))return 1;
#endif
    const int woken=atomic_exchange_explicit(&n->wake,0,memory_order_acq_rel);
    if(woken||n->next<=n->now||keepalive_due(n,n->now)||(n->starved&&aic8800_transport_data_room(t))){
        n->refused=0;
        A733_PROFILE_BEGIN(passed);
        n->next=net_pass(n->net,n->now);
        if(n->keepalive<=n->now)keepalive_send(n);
        A733_PROFILE_END(A733_PROFILE_NET_PASS,passed);
        n->starved=n->refused||!n->room;
    }
    if(n->trace)trace_progress(n);
    return 1;
}
int aic8800_netdev_poll(struct aic8800_netdev *n)
{ return aic8800_netdev_poll_at(n,sunstone_deadline_now_us()); }
int aic8800_netdev_work(const struct aic8800_netdev *n,uint64_t now)
{
    if(!n||!n->initialized||n->failed)return 0;
    const struct aic8800_sdio_transport *t=n->transport;const struct aic8800_data *d=t->data;
    /* A result to take, unless the supplicant's action holds it (aic8800_transport_take_data_result). */
    if(d->state==AIC8800_DATA_DONE&&!d->result.eapol&&!(t->supplicant&&t->supplicant->action_active))return 1;
    return !n->parked&&!ceiling_holds(n)&&(atomic_load_explicit(&n->wake,memory_order_acquire)||n->next<=now||
        keepalive_due(n,now)||reorder_deadline(&n->reorder)<=now||(n->starved&&aic8800_transport_data_room(t)));
}
uint64_t aic8800_netdev_deadline(const struct aic8800_netdev *n)
{
    if(!n||!n->initialized||n->failed||n->parked||ceiling_holds(n))return UINT64_MAX;
    const uint64_t held=reorder_deadline(&n->reorder),keep=n->starved?UINT64_MAX:n->keepalive;
    const uint64_t first=held<n->next?held:n->next;
    return first<keep?first:keep;
}
int aic8800_netdev_park(struct aic8800_netdev *n)
{
    if(!n||!n->initialized)return 0;
    n->parked=1;
    const struct aic8800_sdio_transport *t=n->transport;
    return !t->data_tx&&t->data->state==AIC8800_DATA_IDLE;
}
int aic8800_netdev_link_down(struct aic8800_netdev *n,uint64_t now)
{
    if(!n||!n->initialized||n->failed)return 0;
    if(!n->link_lost) {
        n->link_lost=1;n->parked=1;n->received=0;n->starved=0;n->refused=0;
        reorder_reset(&n->reorder);
        net_link_down(n->net,now);
    }
    const struct aic8800_sdio_transport *t=n->transport;
    return !t->data_tx&&t->data->state==AIC8800_DATA_IDLE;
}
int aic8800_netdev_resume(struct aic8800_netdev *n,uint64_t now)
{
    if(!n||!n->initialized||n->failed||!n->link_lost||!n->parked)return 0;
    struct aic8800_sdio_transport *t=n->transport;
    if(n->dispatcher->faulted||t->state!=AIC8800_TRANSPORT_RUNTIME||!t->wifi||!t->data||
        t->wifi->association_generation<=n->generation||
        (t->wifi->link!=AIC8800_WIFI_SECURED&&t->wifi->link!=AIC8800_WIFI_ASSOCIATED_OPEN)||
        !aic8800_transport_attachment_ready(t)||!aic8800_transport_data_room(t))return 0;
    n->generation=t->wifi->association_generation;
    n->link_lost=0;n->parked=0;n->received=0;n->starved=0;n->refused=0;n->next=0;n->now=now;
    t->data_link_lost=0;
    aic8800_address_trace_start(&n->address_trace,t->wifi->mac,t->card->host->last_now);
    net_link_up(n->net,now);
    if(n->dhcp)net_dhcp_start(n->net,now);
    else{
        const uint8_t *a=n->address,*m=n->netmask,*g=n->gateway;
        net_set_address(n->net,(uint32_t)a[0]<<24|(uint32_t)a[1]<<16|(uint32_t)a[2]<<8|a[3],
            (uint32_t)m[0]<<24|(uint32_t)m[1]<<16|(uint32_t)m[2]<<8|m[3],
            (uint32_t)g[0]<<24|(uint32_t)g[1]<<16|(uint32_t)g[2]<<8|g[3]);
    }
    aic8800_transport_set_rx(t,rx_frame,n);
    keepalive_restart(n);return 1;
}
unsigned aic8800_netdev_tx_depth(const struct aic8800_netdev *n)
{
    const struct aic8800_data *d=n&&n->initialized?n->transport->data:NULL;
    return d&&d->state==AIC8800_DATA_REQUEST&&!d->result.eapol?d->frames:0u;
}
uint64_t aic8800_netdev_sent(const struct aic8800_netdev *n)
{return n&&n->initialized?n->transport->data->frames_sent-n->sent_base:0u;}
