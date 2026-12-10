/* The radio's measurement of the frames it passes: the TCP order and acknowledgements of the data connection
 * (aic8800_tcp_trace.h) and the address stage's DHCP and DNS exchange (aic8800_address_trace.h). */
#include "aic8800_tcp_trace.h"
#include "aic8800_address_trace.h"
#include <string.h>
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
/* struct aic8800_tcp_trace, transmit side: one frame the stack writes, the frame_index-th the device committed. Owner
 * task. */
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
