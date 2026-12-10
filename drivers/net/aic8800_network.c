#include "aic8800_network.h"
#include "aic8800_ceiling.h"
#include "a733_radio_profile.h"
#include <limits.h>
#include "aic8800_data.h"
#include "aic8800_security.h"
#include "aic8800_supplicant.h"
#include "aic8800_runtime.h"
#include "aic8800_firmware.h"
#include "a733_range.h"
#include "FreeRTOS_IP_Private.h"
#include "FreeRTOS_DHCP.h"
#include "FreeRTOS_TCP_IP.h"
#include "FreeRTOS_IP_Timers.h"
#include "FreeRTOS_Stream_Buffer.h"
#include "NetworkBufferManagement.h"
#include "task.h"
#include <string.h>
static struct aic8800_network *stack_owner;
extern void sunstone_net_event(void) __attribute__((weak));
static void owner_event(void){if(sunstone_net_event)sunstone_net_event();}
/* The frames, taken once from sunstone_net_memory when the stack first starts (FreeRTOSIPConfig.h). */
static uint8_t (*network_buffers)[1536];
_Static_assert(ipBUFFER_PADDING+ipconfigNETWORK_MTU+ipSIZE_OF_ETH_HEADER<=1536,"network pool capacity");
int aic8800_network_storage_valid(const void *p,size_t bytes,const struct aic8800_network_config *c)
{
    if(!c||!c->transport||!c->transport->initialized)return 0;
    const struct aic8800_sdio_transport *t=c->transport;
    if(t->firmware)for(unsigned i=0;i<AIC8800_FIRMWARE_BLOBS;++i)
        if(!a733_ranges_disjoint_optional_second(p,bytes,t->firmware->config.blobs[i].data,
            t->firmware->config.blobs[i].bytes))return 0;
    return a733_ranges_disjoint_optional_second(p,bytes,t->receive_owner,t->receive_owner_bytes)&&
        a733_ranges_disjoint_optional_second(p,bytes,t,sizeof(*t))&&
        t->card&&a733_ranges_disjoint_optional_second(p,bytes,t->card,sizeof(*t->card))&&
        t->card->host&&a733_ranges_disjoint_optional_second(p,bytes,t->card->host,sizeof(*t->card->host))&&
        a733_ranges_disjoint_optional_second(p,bytes,t->data,sizeof(struct aic8800_data))&&
        a733_ranges_disjoint_optional_second(p,bytes,t->wifi,sizeof(struct aic8800_wifi))&&
        a733_ranges_disjoint_optional_second(p,bytes,t->security,sizeof(struct aic8800_security))&&
        a733_ranges_disjoint_optional_second(p,bytes,t->supplicant,sizeof(struct aic8800_supplicant))&&
        a733_ranges_disjoint_optional_second(p,bytes,t->runtime,sizeof(struct aic8800_runtime))&&
        a733_ranges_disjoint_optional_second(p,bytes,t->firmware,sizeof(struct aic8800_firmware));
}
static int authority_for(const struct aic8800_sdio_transport *t,uint64_t generation)
{
    /* A liveness request in flight (aic8800_wifi_probe) leaves the link as it was (aic8800_data.c linked()). */
    if(!t||!t->wifi||!t->data||t->state!=AIC8800_TRANSPORT_RUNTIME||
        (t->wifi->state!=AIC8800_WIFI_READY&&!(t->wifi->probing&&t->wifi->state!=AIC8800_WIFI_FAULT))||
        t->wifi->association_generation!=generation)return 0;
    if(t->wifi->link==AIC8800_WIFI_ASSOCIATED_OPEN)
        return t->data->open_authority&&t->data->open_generation==generation;
    return t->wifi->link==AIC8800_WIFI_SECURED&&t->supplicant&&
        t->supplicant->state==AIC8800_SUPPLICANT_AUTHORIZED&&aic8800_security_open(t->security);
}
/* Room for the stack. TCP data that found the queue full waits in its socket's stream (aic8800_network_tx_room). Once
 * the owner has taken half the queue, the IP task is told, and it re-checks every socket with data: the half left
 * queued keeps the bus busy while the IP task refills the rest. */
static void room(struct aic8800_network *n)
{
    if(uxQueueSpacesAvailable(n->tx)>=AIC8800_NETWORK_TX_SLOTS/2u&&atomic_exchange(&n->room_wanted,0)){
        atomic_store(&n->room_ready,1);++n->room_posts;(void)xSendEventToIPTask(eTCPTimerEvent);}
}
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
/* The RX measurement's small datagrams (CEILING_ACK_US), one per call when due; a lag of more than 5 ms restarts the
 * schedule rather than sending a burst. */
static void ceiling_acks(struct aic8800_network *n,struct aic8800_sdio_transport *t)
{
    struct aic8800_ceiling *c=n->ceiling;
    if(!CEILING_ACK_US||!c->have_template)return;
    const uint32_t us=aic8800_ceiling_us(c);
    if(!c->ack_started||(us-c->ack_next_us>5000u&&us-c->ack_next_us<0x80000000u)){
        c->ack_started=1;c->ack_next_us=us;t->data->confirm=CEILING_ACK_CONFIRM;}
    if(us-c->ack_next_us>=0x80000000u)return;
    uint64_t deadline;
    if(!a733_deadline_after(t->card->host->last_now,n->config.tx_timeout,&deadline))return;
    if(deadline>t->deadline)deadline=t->deadline;
    const unsigned bytes=ceiling_packet(c,c->acks_packed,0,CEILING_ACK_IP_BYTES);
    if(aic8800_transport_send_data_class(t,c->scratch,bytes,0,1u,deadline)){
        ++c->acks_packed;c->ack_next_us+=CEILING_ACK_US;n->active=1;}
}
/* The board's TCP frames to the peer give the ceiling its addresses (owner). */
static void ceiling_template(struct aic8800_ceiling *c,const uint8_t *p,unsigned bytes)
{
    if(!c||c->have_template||bytes<54||p[12]!=8||p[13]!=0||p[14]!=0x45||p[23]!=6||
       ((unsigned)p[36]<<8|p[37])!=CEILING_PORT)return;
    memcpy(c->ethernet,p,14);memcpy(c->source,p+26,4);memcpy(c->destination,p+30,4);c->have_template=1;
}
/* The ceiling's TX measurement (aic8800_ceiling.h): packs its datagrams instead of the adapter's queues, which wait. */
static void ceiling_send(struct aic8800_network *n,struct aic8800_sdio_transport *t)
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
        owner_event();return;
    }
    c->cap=ceiling_segments[c->segment].cap;c->vo_on=ceiling_segments[c->segment].vo;
    c->confirm=ceiling_segments[c->segment].confirm;
    uint64_t deadline;
    if(!a733_deadline_after(t->card->host->last_now,n->config.tx_timeout,&deadline))return;
    if(deadline>t->deadline)deadline=t->deadline;
    if(c->vo_on&&us-c->vo_next_us<0x80000000u&&c->head.vo_packed<CEILING_VO){
        const uint32_t id=c->head.vo_packed;const unsigned bytes=ceiling_datagram(c,id,1);
        if(aic8800_transport_send_data_class(t,c->scratch,bytes,1,3u,deadline)){
            c->vo[id]=(struct aic8800_ceiling_vo){id,us,0};c->head.vo=++c->head.vo_packed;
            c->vo_next_us+=CEILING_VO_US;n->active=1;}
    }
    for(;;){
        const unsigned bytes=ceiling_datagram(c,c->next_id,0);
        if(!aic8800_transport_send_data_class(t,c->scratch,bytes,0,1u,deadline))break;
        ++c->next_id;c->head.be_packed=c->next_id;n->active=1;
    }
}
static void drop_queued(struct aic8800_network *n)
{
    struct aic8800_network_packet packet;
    taskENTER_CRITICAL();if(n->ack_full){n->ack_full=0;++n->tx_dropped;}taskEXIT_CRITICAL();
    while(xQueueReceive(n->urgent,&packet,0)==pdPASS||xQueueReceive(n->tx,&packet,0)==pdPASS)++n->tx_dropped;
    room(n);
}
/* A frame for the urgent lane (AIC8800_NETWORK_URGENT_SLOTS): ARP, ICMP, or a TCP segment with no payload whose only
 * flags are ACK and PSH. A SYN, FIN or RST stays in order behind the data before it. */
/* The ICMP sequence of an IPv4 echo of `type` (8 a request, 0 a reply), for the radio's event timeline; -1 for any
 * other frame. */
static int echo_sequence(const uint8_t *p,size_t bytes,unsigned type)
{
    if(bytes<34||p[12]!=8||p[13]!=0||(p[14]>>4)!=4||p[23]!=1)return -1;
    const unsigned ihl=(p[14]&15u)*4u;
    if(ihl<20||14u+ihl+8u>bytes||p[14+ihl]!=type)return -1;
    return p[14+ihl+6]<<8|p[14+ihl+7];
}
/* The acknowledgement number of an IPv4 TCP segment with no payload and the ACK flag alone; 0 with *ack unset for any
 * other frame. */
static int pure_ack(const uint8_t *p,size_t bytes,uint32_t *ack)
{
    if(bytes<54||p[12]!=8||p[13]!=0||(p[14]>>4)!=4||p[23]!=6)return 0;
    const unsigned ihl=(p[14]&15u)*4u,total=(unsigned)p[16]<<8|p[17];
    if(ihl<20||14u+total>bytes||total<ihl+20u)return 0;
    const uint8_t *tcp=p+14+ihl;
    if(total!=ihl+(tcp[12]>>4)*4u||tcp[13]!=0x10u)return 0;
    *ack=(uint32_t)tcp[8]<<24|(uint32_t)tcp[9]<<16|(uint32_t)tcp[10]<<8|tcp[11];
    return 1;
}
/* Whether two frames are of one TCP connection: the same addresses and ports. */
static int same_connection(const uint8_t *a,const uint8_t *b)
{
    const unsigned ihl=(a[14]&15u)*4u;
    return (b[14]&15u)*4u==ihl&&!memcmp(a+26,b+26,8)&&!memcmp(a+14+ihl,b+14+ihl,4);
}
/* Puts a pure acknowledgement in the slot when the slot is empty, or when the slot holds one of the same connection
 * that this one acknowledges beyond. IP task. */
static int ack_slot(struct aic8800_network *n,const struct aic8800_network_packet *packet,uint32_t ack)
{
    int taken=0;
    taskENTER_CRITICAL();
    if(!n->ack_full||(same_connection(n->ack.ethernet,packet->ethernet)&&(int32_t)(ack-n->ack_number)>0)){
        if(n->ack_full)++n->acks_replaced;
        n->ack.generation=packet->generation;n->ack.queued=packet->queued;n->ack.bytes=packet->bytes;
        memcpy(n->ack.ethernet,packet->ethernet,packet->bytes);n->ack_number=ack;n->ack_full=1;taken=1;
    }
    taskEXIT_CRITICAL();
    return taken;
}
static int urgent(const uint8_t *p,size_t bytes)
{
    const unsigned type=(unsigned)p[12]<<8|p[13];
    if(type==0x0806)return 1;
    if(type!=0x0800||bytes<34||(p[14]>>4)!=4)return 0;
    const unsigned ihl=(p[14]&15u)*4u,total=(unsigned)p[16]<<8|p[17];
    if(ihl<20||total<ihl||14u+total>bytes)return 0;
    if(p[23]==1)return 1;
    if(p[23]!=6||total<ihl+20u)return 0;
    const uint8_t *tcp=p+14+ihl;const unsigned header=(tcp[12]>>4)*4u;
    return header>=20&&total==ihl+header&&!(tcp[13]&~0x18u)&&(tcp[13]&0x10u);
}
int aic8800_network_ready(const struct aic8800_network *n)
{return n&&n->initialized&&!atomic_load(&n->offline)&&!atomic_load(&n->failed)&&atomic_load(&n->ready);}
static int address_expired(const struct aic8800_network *n)
{
    if(!n->config.dhcp||atomic_load_explicit(&n->offline,memory_order_acquire))return 0;
    unsigned first=atomic_load(&n->address_sequence);if(first&1)return -1;
    TickType_t start=atomic_load(&n->lease_started),limit=atomic_load(&n->lease_ticks);
    if(!atomic_load(&n->address_ready)){start=atomic_load(&n->address_started);limit=n->config.address_timeout;}
    int expired=(TickType_t)(xTaskGetTickCount()-start)>=limit;
    return first==atomic_load(&n->address_sequence)?expired:-1;
}
int aic8800_network_address(const struct aic8800_network *n,uint8_t value[4])
{
    if(!aic8800_network_ready(n)||!atomic_load(&n->address_ready)||atomic_load(&n->address_failed)||address_expired(n)!=0)return 0;
    uint32_t address=atomic_load(&n->address_value);if(value)memcpy(value,&address,4);return 1;
}
int aic8800_network_status(const struct aic8800_network *n,uint32_t values[4])
{
    if(!aic8800_network_address(n,NULL))return 0;
    unsigned first=atomic_load(&n->address_sequence);if(first&1)return 0;
    values[0]=atomic_load(&n->address_value);values[1]=atomic_load(&n->mask_value);
    values[2]=atomic_load(&n->gateway_value);values[3]=atomic_load(&n->dns_value);
    return first==atomic_load(&n->address_sequence)&&aic8800_network_address(n,NULL);
}
static void address_revoke(struct aic8800_network *n)
{atomic_store(&n->address_ready,0);if(!atomic_exchange(&n->address_failed,1))owner_event();}
void aic8800_network_ip_step(void)
{
    struct aic8800_network *n=stack_owner;if(!n||!n->config.dhcp)return;
    if(atomic_load(&n->failed)||atomic_load(&n->address_failed)||address_expired(n)==1)address_revoke(n);
    /* The stack has already copied this lease into its renewal timer. Clear
     * the retained option before a later ACK can reuse it. Only a freshly
     * parsed option 51 may authorize another native lease publication. */
    if(n->endpoint.xDHCPData.eDHCPState==eLeasedAddress)n->endpoint.xDHCPData.ulLeaseTime=0;
}
eDHCPCallbackAnswer_t xApplicationDHCPHook_Multi(eDHCPCallbackPhase_t phase,NetworkEndPoint_t *endpoint,IP_Address_t *address)
{
    (void)phase;(void)address;struct aic8800_network *n=stack_owner;
    if(!n||endpoint!=&n->endpoint||!n->config.dhcp||atomic_load(&n->offline)||atomic_load(&n->failed)||atomic_load(&n->address_failed))return eDHCPStopNoChanges;
    if(address_expired(n)==1)address_revoke(n);
    if(phase==eDHCPPhasePreRequest)endpoint->xDHCPData.ulLeaseTime=0;
    return atomic_load(&n->address_failed)?eDHCPStopNoChanges:eDHCPContinue;
}
void vApplicationIPNetworkEventHook_Multi(eIPCallbackEvent_t event,NetworkEndPoint_t *endpoint)
{
    struct aic8800_network *n=stack_owner;if(!n||endpoint!=&n->endpoint)return;
    if(event!=eNetworkUp){atomic_store(&n->address_ready,0);owner_event();return;}
    if(address_expired(n)==1)address_revoke(n);
    if(atomic_load(&n->offline)||atomic_load(&n->failed)||atomic_load(&n->address_failed))return;
    uint32_t ip=endpoint->ipv4_settings.ulIPAddress;
    if(n->config.dhcp){
        /* The hook precedes the stack's default/minimum lease substitution.
         * Use only the server-supplied half-lease, never an invented default. */
        uint32_t half=endpoint->xDHCPData.ulLeaseTime;
        if(endpoint->xDHCPData.eDHCPState!=eLeasedAddress||!half||!ip||
            (n->leased_address&&n->leased_address!=ip)){address_revoke(n);return;}
        uint64_t ticks=2*(uint64_t)half;
        atomic_fetch_add(&n->address_sequence,1);
        atomic_store(&n->lease_ticks,ticks<n->config.lease_cap?(TickType_t)ticks:n->config.lease_cap);
        atomic_store(&n->lease_started,xTaskGetTickCount());n->leased_address=ip;
    }else atomic_fetch_add(&n->address_sequence,1);
    atomic_store(&n->address_value,ip);atomic_store(&n->mask_value,endpoint->ipv4_settings.ulNetMask);
    atomic_store(&n->gateway_value,endpoint->ipv4_settings.ulGatewayAddress);
    atomic_store(&n->dns_value,endpoint->ipv4_settings.ulDNSServerAddresses[0]);
    atomic_fetch_add(&n->address_sequence,1);atomic_store(&n->address_ready,ip!=0);
    owner_event();
}
static uint16_t be16(const uint8_t *p){return (uint16_t)(p[0]<<8|p[1]);}
static uint32_t be32(const uint8_t *p){return (uint32_t)p[0]<<24|(uint32_t)p[1]<<16|(uint32_t)p[2]<<8|p[3];}
/* An IPv4 TCP segment's header, or NULL: *payload its data bytes. */
static const uint8_t *tcp_header(const uint8_t *p,size_t bytes,unsigned *payload)
{
    if(bytes<54||p[12]!=8||p[13]!=0||(p[14]>>4)!=4||p[23]!=6)return NULL;
    const unsigned ihl=(p[14]&15u)*4u,total=be16(p+16);
    if(ihl<20||14u+total>bytes||total<ihl+20u)return NULL;
    const uint8_t *tcp=p+14+ihl;const unsigned header=(tcp[12]>>4)*4u;
    if(header<20||total<ihl+header)return NULL;
    *payload=total-ihl-header;return tcp;
}
/* A segment's timestamp option (RFC 7323): 1 with its value and echo. */
static int tcp_stamp(const uint8_t *tcp,uint32_t *value,uint32_t *echo)
{
    const unsigned header=(tcp[12]>>4)*4u;
    for(unsigned at=20;at+2<=header;){
        const uint8_t kind=tcp[at];
        if(!kind)break;
        if(kind==1){++at;continue;}
        if(tcp[at+1]<2||at+tcp[at+1]>header)break;
        if(kind==8&&tcp[at+1]==10){*value=be32(tcp+at+2);*echo=be32(tcp+at+6);return 1;}
        at+=tcp[at+1];
    }
    return 0;
}
static void sample_time(uint32_t *s,unsigned n,unsigned sum,unsigned max,uint64_t us)
{
    const uint32_t v=us>UINT32_MAX?UINT32_MAX:(uint32_t)us;
    ++s[n];s[sum]+=v;if(v>s[max])s[max]=v;
}
/* struct aic8800_tcp_trace, receive side: one frame handed to the stack. Owner task. */
void aic8800_tcp_received(struct aic8800_tcp_trace *k,const uint8_t *p,size_t bytes,uint64_t now)
{
    unsigned length;const uint8_t *tcp=tcp_header(p,bytes,&length);
    if(!tcp||!length)return;
    const uint32_t peer=be32(p+26);const uint16_t from=be16(tcp),to=be16(tcp+2);
    if(!k->have_peer){k->peer=peer;k->peer_port=from;k->local_port=to;k->have_peer=1;}
    else if(peer!=k->peer||from!=k->peer_port||to!=k->local_port)return;
    if(now){
        ++k->sample[AIC8800_TCPS_SEGMENTS];
        if(!k->pending_since)k->pending_since=now;
        uint32_t value,echo;
        if(tcp_stamp(tcp,&value,&echo))
            for(unsigned i=0;i<k->stamps&&i<AIC8800_TCP_STAMPS;++i){
                const unsigned at=(k->stamps-1u-i)%AIC8800_TCP_STAMPS;
                if(k->stamp[at]!=echo)continue;
                const uint64_t rtt=now-k->stamp_at[at];
                uint32_t *s=k->sample;const uint32_t v=rtt>UINT32_MAX?UINT32_MAX:(uint32_t)rtt;
                if(!s[AIC8800_TCPS_RTT_N]++||v<s[AIC8800_TCPS_RTT_MIN])s[AIC8800_TCPS_RTT_MIN]=v;
                s[AIC8800_TCPS_RTT_SUM]+=v;if(v>s[AIC8800_TCPS_RTT_MAX])s[AIC8800_TCPS_RTT_MAX]=v;
                break;
            }
    }
    const uint32_t seq=be32(tcp+4),end=seq+length;
    ++k->count[AIC8800_TCP_SEGMENTS];
    if(!k->have_next){k->next=seq;k->have_next=1;}
    if((int32_t)(end-k->next)<=0){++k->count[AIC8800_TCP_DUPLICATES];return;}
    if((int32_t)(seq-k->next)>0){
        ++k->count[AIC8800_TCP_OUT_OF_ORDER];
        for(unsigned i=0;i<k->ranges;++i)
            if((int32_t)(seq-k->end[i])<=0&&(int32_t)(end-k->start[i])>=0){
                if((int32_t)(seq-k->start[i])<0)k->start[i]=seq;
                if((int32_t)(end-k->end[i])>0)k->end[i]=end;
                return;
            }
        if(k->ranges<AIC8800_TCP_RANGES){k->start[k->ranges]=seq;k->end[k->ranges]=end;++k->ranges;}
        else ++k->count[AIC8800_TCP_RANGES_FULL];
        return;
    }
    const unsigned gaps=k->ranges;k->next=end;
    for(unsigned i=0;i<k->ranges;)
        if((int32_t)(k->start[i]-k->next)<=0){
            if((int32_t)(k->end[i]-k->next)>0)k->next=k->end[i];
            --k->ranges;k->start[i]=k->start[k->ranges];k->end[i]=k->end[k->ranges];i=0;
        }else ++i;
    if(gaps)++k->count[AIC8800_TCP_FILLS];
}
/* struct aic8800_tcp_trace, transmit side: one frame the stack writes, the frame_index-th the device committed. IP task
 * (the owner in the network task's device). */
void aic8800_tcp_sent(struct aic8800_tcp_trace *k,const uint8_t *p,size_t bytes,uint64_t now,uint64_t frame_index)
{
    unsigned length;const uint8_t *tcp=tcp_header(p,bytes,&length);
    if(!tcp)return;
    const unsigned header=(tcp[12]>>4)*4u;
    if(tcp[13]&0x02u)for(unsigned at=20;at+2<=header;){
        const uint8_t kind=tcp[at];
        if(!kind)break;
        if(kind==1){++at;continue;}
        if(tcp[at+1]<2||at+tcp[at+1]>header)break;
        if(kind==3&&tcp[at+1]==3)k->count[AIC8800_TCP_WINDOW_SCALE]=tcp[at+2]+1u;
        at+=tcp[at+1];
    }
    if(length||tcp[13]!=0x10u)return;
    const uint32_t window=be16(tcp+14);
    if(!k->count[AIC8800_TCP_ACKS]++||window<k->count[AIC8800_TCP_WINDOW_MIN])k->count[AIC8800_TCP_WINDOW_MIN]=window;
    k->count[AIC8800_TCP_WINDOW_LAST]=window;
    if(!now||!k->have_peer||be16(tcp)!=k->local_port||be16(tcp+2)!=k->peer_port)return;
    uint32_t *s=k->sample;
    ++s[AIC8800_TCPS_ACKS];
    const uint32_t ack=be32(tcp+8);
    if(k->have_ack&&(int32_t)(ack-k->last_ack)>0){
        const uint32_t acked=ack-k->last_ack;s[AIC8800_TCPS_ACKED_SUM]+=acked;
        if(acked>s[AIC8800_TCPS_ACKED_MAX])s[AIC8800_TCPS_ACKED_MAX]=acked;
    }
    if(!k->have_ack||(int32_t)(ack-k->last_ack)>0){k->last_ack=ack;k->have_ack=1;}
    if(k->pending_since){
        const uint64_t delay=now-k->pending_since;k->pending_since=0;
        const uint32_t v=delay>UINT32_MAX?UINT32_MAX:(uint32_t)delay;
        s[AIC8800_TCPS_ACK_DELAY_SUM]+=v;if(v>s[AIC8800_TCPS_ACK_DELAY_MAX])s[AIC8800_TCPS_ACK_DELAY_MAX]=v;
    }
    uint32_t value,echo;
    if(tcp_stamp(tcp,&value,&echo)&&(!k->stamps||k->stamp[(k->stamps-1u)%AIC8800_TCP_STAMPS]!=value)){
        const unsigned at=k->stamps%AIC8800_TCP_STAMPS;k->stamp[at]=value;k->stamp_at[at]=now;++k->stamps;}
    /* The oldest entry gives way when the flight is full; its times are then not taken. */
    if(k->flight_next-k->flight_confirmed>=AIC8800_TCP_FLIGHT){
        ++k->flight_confirmed;if(k->flight_bus<k->flight_confirmed)k->flight_bus=k->flight_confirmed;}
    const unsigned at=(unsigned)(k->flight_next++%AIC8800_TCP_FLIGHT);
    k->flight[at].at=now;k->flight[at].frame=frame_index;
}
void aic8800_tcp_progress(struct aic8800_tcp_trace *k,uint64_t bus_frames,uint64_t confirmed_frames,uint64_t now)
{
    for(;k->flight_bus<k->flight_next;++k->flight_bus){
        const unsigned at=(unsigned)(k->flight_bus%AIC8800_TCP_FLIGHT);
        if(k->flight[at].frame>=bus_frames)break;
        sample_time(k->sample,AIC8800_TCPS_BUS_N,AIC8800_TCPS_BUS_SUM,AIC8800_TCPS_BUS_MAX,now-k->flight[at].at);
    }
    for(;k->flight_confirmed<k->flight_bus;++k->flight_confirmed){
        const unsigned at=(unsigned)(k->flight_confirmed%AIC8800_TCP_FLIGHT);
        if(k->flight[at].frame>=confirmed_frames)break;
        sample_time(k->sample,AIC8800_TCPS_CONFIRM_N,AIC8800_TCPS_CONFIRM_SUM,AIC8800_TCPS_CONFIRM_MAX,
            now-k->flight[at].at);
    }
}
static uint16_t bump(uint16_t v){return v==UINT16_MAX?v:(uint16_t)(v+1u);}
int aic8800_address_private(const uint8_t a[4])
{return a[0]==10||(a[0]==172&&(a[1]&0xf0u)==16)||(a[0]==192&&a[1]==168);}
void aic8800_address_trace_start(struct aic8800_address_trace *t,const uint8_t mac[6],uint64_t start_us)
{memset(t,0,sizeof(*t));memcpy(t->mac,mac,6);t->start_us=start_us;}
/* The UDP payload of an unfragmented IPv4 frame, with its ports and length; NULL for anything else. */
static const uint8_t *udp_payload(const uint8_t *p,size_t n,uint16_t *sport,uint16_t *dport,size_t *length)
{
    if(n<42||p[12]!=8||p[13]!=0||(p[14]>>4)!=4)return NULL;
    size_t ihl=(size_t)(p[14]&15u)*4u,total=be16(p+16);
    if(ihl<20||p[23]!=17||(be16(p+20)&0x3fffu)||total<ihl+8||total>n-14)return NULL;
    const uint8_t *u=p+14+ihl;size_t datagram=be16(u+4);
    if(datagram<8||datagram>total-ihl)return NULL;
    *sport=be16(u);*dport=be16(u+2);*length=datagram-8;return u+8;
}
/* One option of a BOOTP message (RFC 2131: options after the 236-byte fixed part and the magic cookie); NULL when it
 * is absent or the walk meets a length past the end. */
static const uint8_t *dhcp_option(const uint8_t *m,size_t n,uint8_t code,uint8_t *bytes)
{
    if(n<240||be32(m+236)!=0x63825363u)return NULL;
    for(size_t i=240;i<n&&m[i]!=255;){
        if(!m[i]){++i;continue;}
        if(n-i<2||m[i+1]>n-i-2)return NULL;
        if(m[i]==code){*bytes=m[i+1];return m+i+2;}
        i+=2u+m[i+1];
    }
    return NULL;
}
static void dhcp_reply(struct aic8800_address_trace *t,unsigned type,const uint8_t *m,size_t n,uint32_t ms)
{
    struct aic8800_address_record *r=&t->record;uint8_t bytes=0;
    const uint8_t *server=dhcp_option(m,n,54,&bytes);uint32_t server_id=server&&bytes==4?be32(server):0;
    if(type==2){
        /* The stack requests the first offer of its transaction. */
        if(!r->offers){r->ms_offer=ms;t->offer_address=be32(m+16);t->offer_server=server_id;}
        r->offers=bump(r->offers);return;
    }
    if(type!=5&&type!=6){r->ignored=bump(r->ignored);return;}
    if(!r->acks&&!r->naks)r->ms_ack=ms;
    if(type==6){r->naks=bump(r->naks);return;}
    if(!r->acks){
        if(aic8800_address_private(m+16))r->flags|=AIC8800_ADDRESS_PRIVATE;
        if(r->offers&&be32(m+16)==t->offer_address)r->flags|=AIC8800_ADDRESS_OFFER_MATCH;
        if(r->offers&&server_id&&server_id==t->offer_server)r->flags|=AIC8800_ADDRESS_SERVER_MATCH;
        const uint8_t *value=dhcp_option(m,n,3,&bytes);
        if(value&&bytes>=4){r->flags|=AIC8800_ADDRESS_ROUTER;if(aic8800_address_private(value))r->flags|=AIC8800_ADDRESS_ROUTER_PRIVATE;}
        if((value=dhcp_option(m,n,51,&bytes))&&bytes==4){r->flags|=AIC8800_ADDRESS_LEASE_TIME;r->lease_seconds=be32(value);}
        if((value=dhcp_option(m,n,6,&bytes)))r->dns_servers=(uint8_t)(bytes/4u);
    }
    r->acks=bump(r->acks);
}
void aic8800_address_observe(struct aic8800_address_trace *t,int sent,const uint8_t *p,size_t n,uint64_t now_us)
{
    uint16_t sport=0,dport=0;size_t length=0;const uint8_t *m;
    if(!t||!p||!(m=udp_payload(p,n,&sport,&dport,&length)))return;
    struct aic8800_address_record *r=&t->record;
    uint64_t elapsed=now_us>t->start_us?(now_us-t->start_us)/1000u:0;uint32_t ms=elapsed>UINT32_MAX?UINT32_MAX:(uint32_t)elapsed;
    if(sent&&dport==53){
        if(length<12)return;
        t->dns_id=be16(m);t->dns_set=1;if(!r->queries)r->ms_query=ms;r->queries=bump(r->queries);return;
    }
    if(!sent&&sport==53){
        if(length<12||!t->dns_set||be16(m)!=t->dns_id||!(m[2]&0x80u)){r->ignored=bump(r->ignored);return;}
        if(!r->responses){r->ms_response=ms;r->rcode=m[3]&15u;r->answers=be16(m+6);r->flags|=AIC8800_ADDRESS_DNS_MATCH;}
        r->responses=bump(r->responses);return;
    }
    if(sent?(sport!=68||dport!=67):(sport!=67||dport!=68))return;
    uint8_t bytes=0;const uint8_t *type=dhcp_option(m,length,53,&bytes);
    if(!type||bytes!=1||m[0]!=(sent?1:2)||m[1]!=1||m[2]!=6){if(!sent)r->ignored=bump(r->ignored);return;}
    if(sent){
        t->xid=be32(m+4);t->xid_set=1;
        if(dhcp_option(m,length,12,&bytes))r->flags|=AIC8800_ADDRESS_HOSTNAME_SENT;
        if(*type==1){if(!r->discovers)r->ms_discover=ms;r->discovers=bump(r->discovers);}
        else if(*type==3){if(!r->requests)r->ms_request=ms;r->requests=bump(r->requests);}
        return;
    }
    /* Only this station's transaction: its identifier and the station's own hardware address. */
    if(!t->xid_set||be32(m+4)!=t->xid||memcmp(m+28,t->mac,6)){r->ignored=bump(r->ignored);return;}
    dhcp_reply(t,*type,m,length,ms);
}
static int dhcp_packet(const uint8_t *p,size_t bytes)
{
    if(bytes<42||p[12]!=8||p[13]!=0||p[14]!=0x45||p[23]!=17)return 0;
    return p[34]==0&&p[35]==68&&p[36]==0&&p[37]==67;
}
void aic8800_network_fault(struct aic8800_network *n)
{if(n&&n->initialized){atomic_store(&n->ready,0);if(!atomic_exchange(&n->failed,1))owner_event();}}
static BaseType_t link_status(NetworkInterface_t *interface)
{return aic8800_network_ready(interface->pvArgument)?pdTRUE:pdFALSE;}
static BaseType_t output(NetworkInterface_t *interface,NetworkBufferDescriptor_t *const descriptor,BaseType_t release)
{
    struct aic8800_network *n=interface->pvArgument;BaseType_t result=pdFAIL;
    if(descriptor&&descriptor->pucEthernetBuffer&&descriptor->xDataLength>=14&&descriptor->xDataLength<=1514&&aic8800_network_ready(n)) {
        const uint8_t *p=descriptor->pucEthernetBuffer;
        if(n->timeline)aic8800_tcp_sent(&n->tcp,p,descriptor->xDataLength,0,0);
        if(!(p[12]==0x88&&p[13]==0x8e)&&(aic8800_network_address(n,NULL)||
            (n->config.dhcp&&!atomic_load(&n->address_failed)&&address_expired(n)==0&&dhcp_packet(p,descriptor->xDataLength)))) {
            struct aic8800_network_packet packet={.generation=n->generation,.queued=xTaskGetTickCount(),.bytes=(uint16_t)descriptor->xDataLength};
            memcpy(packet.ethernet,p,packet.bytes);
            /* Never waits: the IP task must stay free to receive. TCP data checks for room first and waits in its
             * stream (aic8800_network_tx_room); a frame that still finds the queue full is refused and counted. */
            const unsigned lane=!urgent(p,packet.bytes);QueueHandle_t q=lane?n->tx:n->urgent;
            uint32_t ack;
            result=!lane&&pure_ack(p,packet.bytes,&ack)&&ack_slot(n,&packet,ack)?pdPASS:xQueueSend(q,&packet,0);
            radio_timeline_log(n->timeline,RADIO_TL_ENQUEUE,lane|(result==pdPASS?0u:2u),(unsigned)uxQueueMessagesWaiting(q));
            const int echo=n->timeline&&result==pdPASS?echo_sequence(p,packet.bytes,0):-1;
            if(echo>=0)radio_timeline_log(n->timeline,RADIO_TL_ECHO_REPLY,(unsigned)echo&255u,(unsigned)uxQueueMessagesWaiting(q));
            if(result==pdPASS)owner_event();
            else ++n->tx_refused;
        }
    }
    if(descriptor&&release!=pdFALSE)vReleaseNetworkBufferAndDescriptor(descriptor);
    return result;
}
size_t uxNetworkInterfaceAllocateRAMToBuffers(NetworkBufferDescriptor_t descriptors[ipconfigNUM_NETWORK_BUFFER_DESCRIPTORS])
{
    for(unsigned i=0;i<ipconfigNUM_NETWORK_BUFFER_DESCRIPTORS;++i){
        NetworkBufferDescriptor_t *p=&descriptors[i];memcpy(network_buffers[i],&p,sizeof(p));
        p->pucEthernetBuffer=network_buffers[i]+ipBUFFER_PADDING;
    }
    return sizeof(network_buffers[0])-ipBUFFER_PADDING;
}
BaseType_t xApplicationGetRandomNumber(uint32_t *value)
{
    struct aic8800_network *n=stack_owner;
    int r=n&&!atomic_load(&n->failed)&&value?n->config.random32(n->config.entropy_context,value):-1;
    if(r==1)return pdTRUE;
    /* The stack handles pdFALSE per use, so a temporary shortage or contention
     * (0) fails only this call. Any other refusal closes output. */
    if(value)*value=0;
    if(r!=0)aic8800_network_fault(n);
    return pdFALSE;
}
uint32_t ulApplicationGetNextSequenceNumber(uint32_t source,uint16_t sport,uint32_t destination,uint16_t dport)
{
    uint32_t value=0;struct aic8800_network *n=stack_owner;
    if(!n||atomic_load(&n->failed)||n->config.sequence(n->config.entropy_context,source,sport,destination,dport,&value)!=1)
        aic8800_network_fault(n);
    /* The stack hook has no failure result. Failed entropy closes pfOutput
     * synchronously, so this placeholder can never authorize an outgoing SYN. */
    return value;
}
int aic8800_network_activate(struct aic8800_network *n,const struct aic8800_network_config *c)
{
    if(!n||!c||n->initialized||stack_owner||!aic8800_network_storage_valid(n,sizeof(*n),c)||!c->transport||!c->transport->wifi||!c->transport->data||
        !c->tx_timeout||!c->queue_timeout||c->dhcp>1||
        (c->dhcp&&(!c->address_timeout||c->address_timeout>portMAX_DELAY/2||!c->lease_cap||c->lease_cap>portMAX_DELAY/2))||!c->entropy_record||!c->random32||!c->sequence)return 0;
    if(c->transport->receive_owner){
        if(!c->dispatcher||c->transport->receive_owner!=c->dispatcher||
            c->transport->receive_owner_bytes!=sizeof(*c->dispatcher)||!c->dispatcher->initialized||
            c->dispatcher->faulted||c->dispatcher->entered||c->dispatcher->transport!=c->transport)return 0;
    }else if(c->dispatcher)return 0;
    uint64_t generation=c->transport->wifi->association_generation;
    if(!generation||!authority_for(c->transport,generation)||
        c->transport->entered||c->transport->pending||c->transport->data_tx||c->transport->security_tx||
        c->transport->data->state!=AIC8800_DATA_IDLE||c->transport->card->state!=SDIO_CARD_READY||
        c->transport->card->host->state!=SUNXI_SDIO_READY)return 0;
    if(a733_ranges_overlap_or_wrap(n,sizeof(*n),c,sizeof(*c)))return 0;
    memset(n,0,sizeof(*n));n->initialized=1;n->config=*c;n->generation=generation;
    if(c->transport->data){n->seen_sent=c->transport->data->frames_sent;n->seen_expired=c->transport->data->frames_expired;}
    aic8800_address_trace_start(&n->address_trace,c->transport->wifi->mac,c->transport->card->host->last_now);
    if(c->dispatcher)n->receive=c->dispatcher;
    else{
        if(!aic8800_dispatch_init(&n->local_dispatcher,c->transport)){aic8800_network_fault(n);return 0;}
        n->receive=&n->local_dispatcher;
    }
    n->tx=xQueueCreateStatic(AIC8800_NETWORK_TX_SLOTS,sizeof(struct aic8800_network_packet),n->tx_storage,&n->tx_queue);
    n->urgent=xQueueCreateStatic(AIC8800_NETWORK_URGENT_SLOTS,sizeof(struct aic8800_network_packet),n->urgent_storage,&n->urgent_queue);
    if(!n->tx||!n->urgent){aic8800_network_fault(n);return 0;}
    n->interface=(NetworkInterface_t){.pcName="wifi",.pvArgument=n,.pfInitialise=link_status,.pfOutput=output,.pfGetPhyLinkStatus=link_status};
    FreeRTOS_AddNetworkInterface(&n->interface);
    FreeRTOS_FillEndPoint(&n->interface,&n->endpoint,c->address,c->netmask,c->gateway,c->dns,c->transport->wifi->mac);
    n->endpoint.bits.bWantDHCP=c->dhcp;atomic_store(&n->address_started,xTaskGetTickCount());
    if(!network_buffers&&!(network_buffers=sunstone_net_memory(sizeof(*network_buffers)*ipconfigNUM_NETWORK_BUFFER_DESCRIPTORS))){
        aic8800_network_fault(n);return 0;
    }
    stack_owner=n;atomic_store(&n->ready,1);
    if(FreeRTOS_IPInit_Multi()!=pdPASS){aic8800_network_fault(n);return 0;}
#ifdef A733_SMP_NETWORK_CORE
    /* The IP task runs alone on the network core (include/a733_smp_placement.h), away from the radio owner on core 0. */
    vTaskCoreAffinitySet(FreeRTOS_GetIPTaskHandle(),A733_SMP_NETWORK_MASK);
#endif
    n->stack_started=1;return 1;
}
static void close_link(struct aic8800_network *n)
{
    atomic_store(&n->ready,0);atomic_fetch_add(&n->offline_request,1);
    atomic_store_explicit(&n->offline,1,memory_order_release);atomic_store(&n->address_ready,0);
    IPStackEvent_t wake={eNoEvent,NULL};(void)xSendEventStructToIPTask(&wake,0);
}
/* Count the frames the data worker has put on the bus or dropped at their deadline since the last poll, which it does
 * while it packs more, and take its result once every packed frame has left; 0 when that result is not ordinary. */
static int collect(struct aic8800_network *n,struct aic8800_sdio_transport *t)
{
    const struct aic8800_data *d=t->data;
    if(d->frames_sent!=n->seen_sent||d->frames_expired!=n->seen_expired){
        n->tx_bus_completions+=d->frames_sent-n->seen_sent;n->tx_dropped+=d->frames_expired-n->seen_expired;
        n->seen_sent=d->frames_sent;n->seen_expired=d->frames_expired;owner_event();
    }
    struct aic8800_data_result result;
    if(!n->active||d->state!=AIC8800_DATA_DONE||!aic8800_transport_take_data_result(t,&result))return 1;
    if(result.eapol||(!result.bus_transferred&&!result.expired))return 0;
    n->active=0;owner_event();return 1;
}
/* The firmware dropped the station and no transfer, command, CFM deadline or
 * security operation is outstanding, so no completion remains uncertain. */
static int lost_cleanly(const struct aic8800_network *n,const struct aic8800_sdio_transport *t)
{
    const struct aic8800_supplicant *s=t->supplicant;
    return !n->active&&t->wifi->state==AIC8800_WIFI_READY&&!t->wifi->command_deadline&&
        t->data->state==AIC8800_DATA_IDLE&&!t->data_tx&&!t->security_tx&&
        (!t->security||t->security->state==AIC8800_SECURITY_IDLE)&&
        (!s||(s->state!=AIC8800_SUPPLICANT_FAULT&&!s->count&&!s->action_active&&!s->port_pending))&&
        atomic_load(&n->offline_request)!=UINT_MAX;
}
int aic8800_network_tx_room(void)
{
    struct aic8800_network *n=stack_owner;
    if(!n||!n->initialized||!n->tx||!aic8800_network_ready(n))return 1; /* output drops it; TCP retransmits */
    /* Wanted before the check: a slot the owner frees after this check then sees the request (room). */
    atomic_store(&n->room_wanted,1);
    return uxQueueSpacesAvailable(n->tx)!=0;
}
/* IP task: re-arm every TCP socket that holds data, so the timer check that follows sends what has room. */
static void wake_senders(void)
{
    const ListItem_t *end=listGET_END_MARKER(&xBoundTCPSocketsList);
    for(const ListItem_t *i=listGET_HEAD_ENTRY(&xBoundTCPSocketsList);i!=end;i=listGET_NEXT(i)){
        FreeRTOS_Socket_t *s=listGET_LIST_ITEM_OWNER(i);
        if(s->u.xTCP.txStream&&uxStreamBufferGetSize(s->u.xTCP.txStream))s->u.xTCP.usTimeout=1u;
    }
    vIPSetTCPTimerExpiredState(pdTRUE);
}
uint64_t aic8800_network_tx_refused(const struct aic8800_network *n){return n?n->tx_refused:0;}
void aic8800_network_pools(unsigned *free,unsigned *lowest,unsigned *events)
{
    const int started=stack_owner&&stack_owner->stack_started;
    *free=started?(unsigned)uxGetNumberOfFreeNetworkBuffers():0u;*lowest=started?(unsigned)uxGetMinimumFreeNetworkBuffers():0u;
    *events=started&&xNetworkEventQueue?(unsigned)uxQueueSpacesAvailable(xNetworkEventQueue):0u;
}
unsigned aic8800_network_tx_depth(const struct aic8800_network *n)
{
    if(!n||!n->initialized||!n->tx)return 0u;
    const struct aic8800_data *d=n->config.transport->data;
    return (unsigned)(uxQueueMessagesWaiting(n->urgent)+uxQueueMessagesWaiting(n->tx))+n->ack_full+n->owns_current+
        (n->active&&d?d->frames:0u);
}
int aic8800_network_lost(const struct aic8800_network *n)
{return n&&n->initialized&&!atomic_load(&n->failed)&&atomic_load(&n->lost);}
void aic8800_network_poll(struct aic8800_network *n)
{
    if(!n||!n->initialized)return;
    n->address_trace.record.owner_cores|=(uint8_t)(1u<<portGET_CORE_ID());
    struct aic8800_sdio_transport *t=n->config.transport;
    if(address_expired(n)==1)address_revoke(n);
    /* A stopped or paused adapter sends nothing it has queued, so it drops those frames at once: that frees the IP task
     * if its output is waiting for a slot, and the stack's down or offline fence can then run without waiting out the
     * queue's bound. Output queues nothing new while the adapter is not ready. */
    if(atomic_load(&n->failed)){drop_queued(n);if(n->stack_started&&!n->down_sent){FreeRTOS_NetworkDown(&n->interface);n->down_sent=1;}return;}
    if(atomic_load(&n->offline)){
        drop_queued(n);
        /* Offline, the adapter queues and sends nothing new, but the transport's accepted bus operation and the frame
         * it already took must finish: aic8800_network_offline_ready waits for that frame, and a bus request nobody
         * polls reaches its own deadline although the controller has finished it (run 1796843029872964901-a983ea13:
         * a 512-byte read with data-over and the IDMAC's receive set, polled by no one for its 100 ms). Received data
         * frames are dropped. */
        if(!t->pending&&!t->held&&!n->active)return;
        aic8800_dispatch_poll(n->receive);
        if(n->receive->faulted||t->state==AIC8800_TRANSPORT_FAULT||!collect(n,t)){aic8800_network_fault(n);return;}
        struct aic8800_data_frame frame;
        if(t->held&&aic8800_dispatch_peek_data(n->receive,&frame)){
            ++n->rx_dropped;if(!aic8800_dispatch_consume_data(n->receive))aic8800_network_fault(n);}
        return;
    }
    aic8800_dispatch_poll(n->receive);
    if(n->receive->faulted||t->state==AIC8800_TRANSPORT_FAULT||!t->wifi||t->wifi->association_generation!=n->generation||
        t->wifi->link==AIC8800_WIFI_LINK_UNRESOLVED){aic8800_network_fault(n);return;}
    if(t->wifi->link==AIC8800_WIFI_LINK_DOWN){
        if(collect(n,t)&&lost_cleanly(n,t)){atomic_store(&n->lost,1);close_link(n);}
        else aic8800_network_fault(n);
        return;
    }
    atomic_store(&n->ready,authority_for(t,n->generation));
    if(!collect(n,t)){aic8800_network_fault(n);return;}
    if(t->held){
        struct aic8800_data_frame frame;
        if(!aic8800_dispatch_peek_data(n->receive,&frame))return; /* Other dispatcher retains raw/control ownership. */
        if(frame.generation!=n->generation){aic8800_network_fault(n);return;}
        aic8800_address_observe(&n->address_trace,0,frame.ethernet,frame.bytes,t->card->host->last_now);
        if(aic8800_ceiling_received(n->ceiling,frame.ethernet,frame.bytes,frame.sequence,frame.tid,frame.amsdu)){
            if(!aic8800_dispatch_consume_data(n->receive))aic8800_network_fault(n);else owner_event();
            return;
        }
        NetworkBufferDescriptor_t *buffer=aic8800_network_ready(n)?pxGetNetworkBufferWithDescriptor(frame.bytes,0):NULL;
        if(buffer){
            memcpy(buffer->pucEthernetBuffer,frame.ethernet,frame.bytes);buffer->xDataLength=frame.bytes;
            if(n->timeline)aic8800_tcp_received(&n->tcp,frame.ethernet,frame.bytes,0);
            buffer->pxInterface=&n->interface;buffer->pxEndPoint=&n->endpoint;
            IPStackEvent_t event={eNetworkRxEvent,buffer};
            const int echo=n->timeline?echo_sequence(frame.ethernet,frame.bytes,8):-1;
            if(echo>=0)radio_timeline_log(n->timeline,RADIO_TL_ECHO_RX,(unsigned)echo&255u,
                xNetworkEventQueue?(unsigned)uxQueueMessagesWaitingFromISR(xNetworkEventQueue):0u);
            if(xSendEventStructToIPTask(&event,0)==pdPASS)++n->rx_packets;
            else{vReleaseNetworkBufferAndDescriptor(buffer);++n->rx_dropped;}
        }else ++n->rx_dropped;
        if(!aic8800_dispatch_consume_data(n->receive))aic8800_network_fault(n);
        else owner_event(); /* Another queued TX or buffered RX may now proceed. */
        return;
    }
    /* Pack queued frames into the data worker while it takes them (aic8800_data_send): frames queued while a transfer
     * or a buffer reading is in flight go together in the next transfer, as the vendor's aggregation sends them. A
     * packed frame is copied, so its queue slot is free at once. */
    if(n->ceiling){
        t->data->ceiling=n->ceiling;
        const unsigned mode=atomic_load_explicit(&n->ceiling->mode,memory_order_acquire);
        if(mode==CEILING_TX){ceiling_send(n,t);return;}
        if(mode==CEILING_RX)ceiling_acks(n,t);
        if(mode==CEILING_STOP){
            n->ceiling->head.rx_end_us=aic8800_ceiling_us(n->ceiling);n->ceiling->head.rx_dropped=(uint32_t)n->rx_dropped;
            memset(n->ceiling->ethernet,0,14);memset(n->ceiling->source,0,4);memset(n->ceiling->destination,0,4);
            memset(n->ceiling->scratch,0,sizeof(n->ceiling->scratch));
            atomic_store_explicit(&n->ceiling->mode,CEILING_STOPPED,memory_order_release);
        }
    }
    A733_PROFILE_BEGIN(queue);
    for(;;){
        /* An empty queue is seen from its count alone: a receive takes the scheduler's cross-core lock, which cost
         * about 0.8 us a call (run 1796847385247123140-45917259) on every one of the owner's 16 service steps per
         * frame. A frame queued after the look is not missed: its sender wakes the owner after queueing it
         * (output, above), and the owner looks again. */
        if(!n->owns_current&&uxQueueMessagesWaitingFromISR(n->urgent)&&xQueueReceive(n->urgent,&n->current,0)==pdPASS){
            n->owns_current=1;n->current_urgent=1;
            radio_timeline_log(n->timeline,RADIO_TL_DEQUEUE,0,(unsigned)uxQueueMessagesWaitingFromISR(n->urgent));
            const int echo=n->timeline?echo_sequence(n->current.ethernet,n->current.bytes,0):-1;
            if(echo>=0)radio_timeline_log(n->timeline,RADIO_TL_ECHO_WRITE,(unsigned)echo&255u,
                (unsigned)uxQueueMessagesWaitingFromISR(n->tx));}
        if(!n->owns_current&&n->ack_full){
            taskENTER_CRITICAL();
            if(n->ack_full){
                n->current.generation=n->ack.generation;n->current.queued=n->ack.queued;n->current.bytes=n->ack.bytes;
                memcpy(n->current.ethernet,n->ack.ethernet,n->ack.bytes);n->ack_full=0;n->owns_current=1;n->current_urgent=1;
            }
            taskEXIT_CRITICAL();
            if(n->owns_current)radio_timeline_log(n->timeline,RADIO_TL_DEQUEUE,2,0);}
        if(!n->owns_current&&uxQueueMessagesWaitingFromISR(n->tx)&&xQueueReceive(n->tx,&n->current,0)==pdPASS){
            n->owns_current=1;n->current_urgent=0;room(n);
            radio_timeline_log(n->timeline,RADIO_TL_DEQUEUE,1,(unsigned)uxQueueMessagesWaitingFromISR(n->tx));}
        if(!n->owns_current){A733_PROFILE_END(A733_PROFILE_TX_QUEUE,queue);return;}
        if(n->current.generation!=n->generation){aic8800_network_fault(n);return;}
        if((TickType_t)(xTaskGetTickCount()-n->current.queued)>=n->config.queue_timeout){++n->tx_dropped;n->owns_current=0;owner_event();continue;}
        if(!aic8800_network_ready(n))return;
        if(!aic8800_network_address(n,NULL)&&!(n->config.dhcp&&!atomic_load(&n->address_failed)&&address_expired(n)==0&&dhcp_packet(n->current.ethernet,n->current.bytes))){
            ++n->tx_dropped;n->owns_current=0;owner_event();continue;
        }
        uint64_t now=t->card->host->last_now;
        uint64_t deadline;
        if(!a733_deadline_after(now,n->config.tx_timeout,&deadline)){aic8800_network_fault(n);return;}
        if(deadline>t->deadline)deadline=t->deadline;
        if(!aic8800_transport_send_data_ahead(t,n->current.ethernet,n->current.bytes,n->current_urgent,deadline)){
            A733_PROFILE_END(A733_PROFILE_TX_QUEUE,queue);return;}
        ceiling_template(n->ceiling,n->current.ethernet,n->current.bytes);
        n->active=1;n->owns_current=0;aic8800_address_observe(&n->address_trace,1,n->current.ethernet,n->current.bytes,now);
    }
}

/* Invoked by the existing IP-task trace before its current event is processed.
 * The marker is appended after down processing, so its receipt fences earlier
 * RX/output events too. Future timer/output callbacks see offline until resume. */
/* Core 0's load (include/core_load.h), in an image that keeps it: the IP task's event wait has returned. */
extern void core_load_ip_event(void) __attribute__((weak));
void aic8800_network_ip_event(unsigned event,void *data)
{
    if(core_load_ip_event)core_load_ip_event();
    struct aic8800_network *n=stack_owner;if(!n)return;
    /* Every return from the IP task's event wait passes here once: its wake count and the cores it woke on. */
    atomic_fetch_add_explicit(&n->ip_wakes,1,memory_order_relaxed);
    if(event==(unsigned)eNoEvent)atomic_fetch_add_explicit(&n->ip_empty_wakes,1,memory_order_relaxed);
    atomic_fetch_or_explicit(&n->ip_cores,1u<<portGET_CORE_ID(),memory_order_relaxed);
    if(n->timeline){
        const NetworkBufferDescriptor_t *b=event==(unsigned)eNetworkRxEvent?data:NULL;
        const int echo=b&&b->pucEthernetBuffer?echo_sequence(b->pucEthernetBuffer,b->xDataLength,8):-1;
        const unsigned queued=xNetworkEventQueue?(unsigned)uxQueueMessagesWaitingFromISR(xNetworkEventQueue):0u;
        if(echo>=0)radio_timeline_log(n->timeline,RADIO_TL_ECHO_TAKE,(unsigned)echo&255u,queued);
        else radio_timeline_log(n->timeline,RADIO_TL_IP_EVENT,event,queued);
    }
    if(atomic_exchange(&n->room_ready,0))wake_senders();
    if(!atomic_load(&n->offline))return;
    configASSERT(xIsCallingFromIPTask());
    unsigned epoch=atomic_load_explicit(&n->offline_request,memory_order_acquire);
    if(n->config.dhcp&&atomic_load_explicit(&n->resume_request,memory_order_acquire)==epoch&&
       atomic_load(&n->offline_ack)==epoch){
        /* Only the IP task retires the old lease and starts acquisition timing.
         * A concurrently recorded terminal failure must survive this request. */
        if(atomic_load(&n->failed)||atomic_load(&n->address_failed))return;
        atomic_fetch_add(&n->address_sequence,1);
        n->leased_address=0;atomic_store(&n->address_started,xTaskGetTickCount());
        atomic_store(&n->lease_started,0);atomic_store(&n->lease_ticks,0);
        atomic_store(&n->address_ready,0);atomic_store(&n->address_value,0);
        atomic_store(&n->mask_value,0);atomic_store(&n->gateway_value,0);atomic_store(&n->dns_value,0);
        memset(&n->endpoint.ipv4_settings,0,sizeof(n->endpoint.ipv4_settings));
        n->endpoint.xDHCPData.ulLeaseTime=0;
        atomic_fetch_add(&n->address_sequence,1);
        atomic_store(&n->ready,1);atomic_store_explicit(&n->offline,0,memory_order_release);
        /* The normal stack event performs vDHCPProcess(pdTRUE), including
         * fresh transaction ID, socket creation and offer/server reset. */
        FreeRTOS_NetworkDown(&n->interface);owner_event();return;
    }
    if(n->offline_queued==epoch&&event==eNoEvent&&data==&n->offline_marker){
        atomic_store(&n->address_ready,0);
        atomic_store_explicit(&n->offline_ack,epoch,memory_order_release);owner_event();return;
    }
    if(n->offline_queued==epoch)return;
    n->interface.bits.bInterfaceUp=pdFALSE;
    prvProcessNetworkDownEvent(&n->interface);
    if(n->config.dhcp){
        /* Down processing stopped the timer and closed its socket. Park both
         * states before the fence so an already queued DHCP event is inert. */
        n->endpoint.xDHCPData.eDHCPState=eNotUsingLeasedAddress;
        n->endpoint.xDHCPData.eExpectedState=eNotUsingLeasedAddress;
    }
    IPStackEvent_t marker={eNoEvent,&n->offline_marker};
    if(xSendEventStructToIPTask(&marker,0)==pdPASS)n->offline_queued=epoch;
}
int aic8800_network_offline(struct aic8800_network *n)
{
    if(!n||n!=stack_owner||!aic8800_network_address(n,NULL)||
       atomic_load(&n->offline)||atomic_load(&n->address_failed)||
       atomic_load(&n->offline_request)==UINT_MAX||n->active)return 0;
    close_link(n);return 1;
}
int aic8800_network_offline_ready(struct aic8800_network *n)
{
    if(!n||!atomic_load(&n->offline)||atomic_load(&n->failed)||
       atomic_load_explicit(&n->offline_ack,memory_order_acquire)!=atomic_load(&n->offline_request))return 0;
    if(n->active)return 0;
    if(n->owns_current){n->owns_current=0;++n->tx_dropped;}
    drop_queued(n);return 1;
}
int aic8800_network_resume(struct aic8800_network *n)
{
    if(!aic8800_network_offline_ready(n)||atomic_load(&n->address_failed)||
       !authority_for(n->config.transport,n->config.transport->wifi->association_generation)||
       !aic8800_transport_attachment_ready(n->config.transport))return 0;
    /* No IP callback can still hold an old ready=true observation across the
     * acknowledged FIFO fence. No new callback reads generation while offline. */
    n->generation=n->config.transport->wifi->association_generation;
    if(n->config.dhcp){
        unsigned epoch=atomic_load(&n->offline_request);
        if(atomic_load(&n->resume_request)!=epoch){
            atomic_store_explicit(&n->resume_request,epoch,memory_order_release);
            IPStackEvent_t wake={eNoEvent,NULL};(void)xSendEventStructToIPTask(&wake,0);
        }
        atomic_store(&n->lost,0);return 1;
    }
    atomic_store(&n->lost,0);
    atomic_store(&n->ready,1);atomic_store_explicit(&n->offline,0,memory_order_release);
    FreeRTOS_NetworkDown(&n->interface);return 1;
}
