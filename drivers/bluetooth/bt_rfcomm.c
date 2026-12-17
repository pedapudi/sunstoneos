/* SPDX-License-Identifier: Apache-2.0 */
/* Original implementation of RFCOMM1.2 and its GSM07.10 basic-mode framing. */
#include "sunstone_stack_callbacks.h"
#include "bt_rfcomm.h"
#include "bt_classic_memory.h"
enum action { OTHER, MUX, PN, DLC, MSC, DISC, PEER_MSC, PEER_CLOSE, CREDIT, DATA, MUX_ACCEPT, PN_ACCEPT, DLC_ACCEPT };
enum { PN_MAX_CREDITS = 7 };
static void copy(uint8_t *d,const uint8_t *s,size_t n){for(size_t i=0;i<n;++i)d[i]=s[i];}
static unsigned le16(const uint8_t *p){return p[0]|((unsigned)p[1]<<8);}
static uint64_t clock_now(const struct bt_rfcomm *q){return q->l2cap->acl->hci->transport.now;}
static int lower_disjoint(const struct bt_l2cap *l,const void *p,size_t n)
{
    if(!bt_l2cap_storage_disjoint(l,p,n))return 0;
    if(l->state==BT_L2CAP_OFF)return 1;
    return bt_acl_lower_disjoint(l->acl,p,n);
}
static struct bt_rfcomm_buffer *tx_data(struct bt_rfcomm *q)
{ return q->transmit ? q->transmit : q->tx; }
static const struct bt_rfcomm_buffer *tx_data_const(const struct bt_rfcomm *q)
{ return q->transmit ? q->transmit : q->tx; }
static unsigned tx_data_count(const struct bt_rfcomm *q)
{ return q->transmit ? q->transmit_count : BT_RFCOMM_DATA; }
static unsigned tx_total(const struct bt_rfcomm *q)
{ return tx_data_count(q) + BT_RFCOMM_CONTROL; }
static struct bt_rfcomm_buffer *tx_at(struct bt_rfcomm *q, unsigned i)
{
    const unsigned n = tx_data_count(q);
    return i < n ? &tx_data(q)[i] : &q->tx[BT_RFCOMM_DATA + (i - n)];
}
int bt_rfcomm_storage_disjoint(const struct bt_rfcomm *q,const void *p,size_t n)
{
    return bt_range_disjoint_empty(p,n,q,sizeof(*q)) &&
        bt_range_disjoint_empty(p,n,q->receive,(size_t)q->receive_count*sizeof(*q->receive)) &&
        bt_range_disjoint_empty(p,n,q->transmit && q->transmit!=q->tx ? q->transmit : NULL,
            q->transmit && q->transmit!=q->tx ? (size_t)q->transmit_count*sizeof(*q->transmit) : 0);
}
static int external(const struct bt_rfcomm *q,const void *p,size_t n)
{
    if(!p || !bt_rfcomm_storage_disjoint(q,p,n) || !bt_range_disjoint_empty(p,n,q->registry,sizeof(*q->registry)) ||
       !bt_range_disjoint_empty(p,n,q->registry->session,q->registry->sessions*sizeof(*q->registry->session))||
       !lower_disjoint(q->l2cap,p,n))return 0;
    for(unsigned i=0;i<q->registry->sessions;++i)if(q->registry->session[i] &&
        !bt_rfcomm_storage_disjoint(q->registry->session[i],p,n))return 0;
    return 1;
}
static const struct bt_l2cap_channel *channel(const struct bt_rfcomm *q)
{
    for(unsigned i=0;i<q->l2cap->channel_count;++i)if(q->l2cap->channels[i].generation==q->channel &&
        q->l2cap->channels[i].state!=BT_L2CAP_UNUSED)return &q->l2cap->channels[i];
    return 0;
}
static int live_link(const struct bt_l2cap *l,uint64_t link)
{
    for(unsigned i=0;i<l->acl->link_count;++i)if(l->acl->links[i].generation==link &&
        l->acl->links[i].state==BT_ACL_CONNECTED && !l->acl->links[i].flush_seen)return 1;
    return 0;
}
static int authorized(const struct bt_rfcomm *q)
{return SS_STACK_LOAD(bt_rfcomm_registry.authorize_service, q->registry->authorize_service)(q->registry->context,q->link,q->service_uuid,q->server)==1;}
static int fault(struct bt_rfcomm *q,enum bt_rfcomm_error e)
{q->phase=BT_RFCOMM_FAULT;if(q->error==BT_RFCOMM_NONE)q->error=e;return -1;}
int bt_rfcomm_registry_init(struct bt_rfcomm_registry *r,struct bt_l2cap *l,
    int (*psm)(void *,uint64_t,uint16_t,unsigned),int (*service)(void *,uint64_t,uint16_t,uint8_t),void *ctx,struct bt_rfcomm **sessions,unsigned count)
{
    if(!r || !l || !psm || !service || r->l2cap || l->state!=BT_L2CAP_OFF ||
       !count||count>BT_CLASSIC_HANDLES||!bt_classic_span(sessions,count,struct bt_rfcomm *)||
       !bt_range_disjoint(r,sizeof(*r),sessions,count*sizeof(*sessions))||
       !bt_l2cap_storage_disjoint(l,sessions,count*sizeof(*sessions))||
       !bt_l2cap_storage_disjoint(l,r,sizeof(*r)))return -1;
    for(unsigned i=0;i<count;++i)sessions[i]=NULL;
    *r=(struct bt_rfcomm_registry){.l2cap=l,.session=sessions,.sessions=count,.authorize_psm=psm,.authorize_service=service,.context=ctx};return 1;
}
static int registry_disjoint(const struct bt_rfcomm_registry *r)
{
    return lower_disjoint(r->l2cap,r,sizeof(*r))&&
        lower_disjoint(r->l2cap,r->session,r->sessions*sizeof(*r->session));
}
int bt_rfcomm_admit(void *p,uint64_t link,uint16_t psm,unsigned incoming)
{
    struct bt_rfcomm_registry *r=p;if(!r || !r->l2cap || !r->authorize_psm || !registry_disjoint(r))return -1;
    if(psm!=3)return SS_STACK_LOAD(bt_rfcomm_registry.authorize_psm, r->authorize_psm)(r->context,link,psm,incoming);
    for(unsigned i=0;i<r->sessions;++i) {
        struct bt_rfcomm *q=r->session[i];if(!q || q->link!=link)continue;
        if(!incoming) {
            if(!q->incoming && q->phase==BT_RFCOMM_OFF && !q->channel)
                return SS_STACK_LOAD(bt_rfcomm_registry.authorize_psm, r->authorize_psm)(r->context,link,psm,0);
            return -1;
        }
        if(!q->incoming || q->phase!=BT_RFCOMM_LISTENING || q->channel || clock_now(q)>=q->deadline)return 0;
        for(unsigned k=0;k<r->l2cap->channel_count;++k)if(r->l2cap->channels[k].state!=BT_L2CAP_UNUSED &&
            r->l2cap->channels[k].link==link && r->l2cap->channels[k].psm==3)return 0;
        if(!live_link(r->l2cap,link) || !authorized(q))return -1;
        int allow=SS_STACK_LOAD(bt_rfcomm_registry.authorize_psm, r->authorize_psm)(r->context,link,psm,1);if(allow!=1)return allow;
        /* L2CAP publishes this generation synchronously after this callback.
         * A refused allocation creates no channel and grants no ownership. */
        q->admission=r->l2cap->next_channel;return 1;
    }
    return incoming ? 0 : -1;
}
int bt_rfcomm_begin_with_buffers(struct bt_rfcomm *q,struct bt_rfcomm_registry *r,const struct bt_sdp *s,
    unsigned record,unsigned endpoint,uint16_t mtu,uint16_t receive_mtu,
    struct bt_rfcomm_rx_slot *receive,unsigned receive_count,
    struct bt_rfcomm_buffer *transmit,unsigned transmit_count,uint64_t bound)
{
    if(!q || !r || !s || !r->l2cap || q->phase!=BT_RFCOMM_OFF || r->l2cap->state!=BT_L2CAP_ACTIVE ||
       r->l2cap->authorize!=bt_rfcomm_admit || r->l2cap->context!=r || s->l2cap!=r->l2cap ||
       mtu<23 || mtu>BT_RFCOMM_MTU || bound<=r->l2cap->acl->hci->transport.now ||
       !bt_range_disjoint_empty(q,sizeof(*q),r,sizeof(*r)) ||
       !bt_range_disjoint_empty(q,sizeof(*q),r->session,r->sessions*sizeof(*r->session)) || !bt_range_disjoint_empty(q,sizeof(*q),s,sizeof(*s)) ||
       !lower_disjoint(r->l2cap,q,sizeof(*q)) || !registry_disjoint(r))return -1;
    if((receive != NULL) != (receive_count != 0))return -1;
    if((transmit != NULL) != (transmit_count != 0))return -1;
    const size_t bytes=(size_t)receive_count*sizeof(*receive);
    const size_t tx_bytes=(size_t)transmit_count*sizeof(*transmit);
    if(receive && (!bt_classic_span(receive,receive_count,struct bt_rfcomm_rx_slot) ||
       !bt_range_disjoint(receive,bytes,q,sizeof(*q)) || !bt_range_disjoint(receive,bytes,s,sizeof(*s)) ||
       !bt_range_disjoint(receive,bytes,r,sizeof(*r)) ||
       !bt_range_disjoint(receive,bytes,r->session,r->sessions*sizeof(*r->session)) ||
       !lower_disjoint(r->l2cap,receive,bytes)))return -1;
    if(transmit && (!bt_classic_span(transmit,transmit_count,struct bt_rfcomm_buffer) ||
       !bt_range_disjoint(transmit,tx_bytes,q,sizeof(*q)) || !bt_range_disjoint(transmit,tx_bytes,s,sizeof(*s)) ||
       !bt_range_disjoint(transmit,tx_bytes,r,sizeof(*r)) ||
       !bt_range_disjoint(transmit,tx_bytes,r->session,r->sessions*sizeof(*r->session)) ||
       (receive && !bt_range_disjoint(transmit,tx_bytes,receive,bytes)) ||
       !lower_disjoint(r->l2cap,transmit,tx_bytes)))return -1;
    const struct bt_sdp_record *rec=bt_sdp_record(s,record);
    if(!rec || !rec->matches_class || endpoint>=rec->endpoints)return -1;
    const struct bt_sdp_endpoint *ep=&rec->endpoint[endpoint];
    if(!ep->rfcomm_channel || ep->rfcomm_channel>30 || (ep->l2cap_psm && ep->l2cap_psm!=3) ||
       SS_STACK_LOAD(bt_rfcomm_registry.authorize_service, r->authorize_service)(r->context,s->link,s->service_uuid,ep->rfcomm_channel)!=1)return -1;
    unsigned slot=r->sessions;
    for(unsigned i=0;i<r->sessions;++i) {
        if(!r->session[i]){if(slot==r->sessions)slot=i;continue;}
        if(r->session[i]->link==s->link || !bt_rfcomm_storage_disjoint(r->session[i],q,sizeof(*q)) ||
           (receive && !bt_rfcomm_storage_disjoint(r->session[i],receive,bytes)) ||
           (transmit && !bt_rfcomm_storage_disjoint(r->session[i],transmit,tx_bytes)))return -1;
    }
    if(slot==r->sessions)return 0;
    for(unsigned i=0;i<r->l2cap->channel_count;++i)if(r->l2cap->channels[i].state!=BT_L2CAP_UNUSED &&
       r->l2cap->channels[i].link==s->link && r->l2cap->channels[i].psm==3)return -1;
    *q=(struct bt_rfcomm){.registry=r,.l2cap=r->l2cap,.link=s->link,.deadline=bound,.mtu=mtu,
        .server=ep->rfcomm_channel,.dlci=(uint8_t)(ep->rfcomm_channel*2),.service_uuid=s->service_uuid,.next_serial=1,
        .transmit=transmit ? transmit : q->tx,.transmit_count=transmit ? transmit_count : BT_RFCOMM_DATA,
        .receive=receive ? receive : q->default_receive,.receive_count=receive ? receive_count : BT_RFCOMM_DATA};
    r->session[slot]=q;
    uint64_t identity;
    if(!receive_mtu)receive_mtu=r->l2cap->local_mtu;
    int result=bt_l2cap_open_with_mtu(r->l2cap,q->link,3,receive_mtu,bound,&identity);
    if(result!=1){r->session[slot]=0;*q=(struct bt_rfcomm){0};return result;}
    for(unsigned i=0;i<receive_count;++i)receive[i]=(struct bt_rfcomm_rx_slot){0};
    for(unsigned i=0;i<transmit_count;++i)transmit[i]=(struct bt_rfcomm_buffer){0};
    q->channel=identity;q->phase=BT_RFCOMM_OPENING;return 1;
}
int bt_rfcomm_begin_with_receive(struct bt_rfcomm *q,struct bt_rfcomm_registry *r,const struct bt_sdp *s,
    unsigned record,unsigned endpoint,uint16_t mtu,uint16_t receive_mtu,
    struct bt_rfcomm_rx_slot *receive,unsigned receive_count,uint64_t bound)
{return bt_rfcomm_begin_with_buffers(q,r,s,record,endpoint,mtu,receive_mtu,receive,receive_count,NULL,0,bound);}
int bt_rfcomm_begin(struct bt_rfcomm *q,struct bt_rfcomm_registry *r,const struct bt_sdp *s,
    unsigned record,unsigned endpoint,uint16_t mtu,uint64_t bound)
{return bt_rfcomm_begin_with_buffers(q,r,s,record,endpoint,mtu,0,NULL,0,NULL,0,bound);}
int bt_rfcomm_listen(struct bt_rfcomm *q,struct bt_rfcomm_registry *r,uint64_t link,
    uint16_t uuid,uint8_t server,uint16_t mtu,uint64_t bound)
{
    if(!q || !r || !r->l2cap || q->phase!=BT_RFCOMM_OFF || r->l2cap->state!=BT_L2CAP_ACTIVE ||
       r->l2cap->authorize!=bt_rfcomm_admit || r->l2cap->context!=r || !uuid || !server || server>30 ||
       mtu<23 || mtu>BT_RFCOMM_MTU || bound<=r->l2cap->acl->hci->transport.now ||
       !bt_range_disjoint_empty(q,sizeof(*q),r,sizeof(*r)) ||
       !bt_range_disjoint_empty(q,sizeof(*q),r->session,r->sessions*sizeof(*r->session)) || !lower_disjoint(r->l2cap,q,sizeof(*q)) ||
       !registry_disjoint(r))return -1;
    unsigned slot=r->sessions;
    for(unsigned i=0;i<r->sessions;++i) {
        if(!r->session[i]){if(slot==r->sessions)slot=i;continue;}
        if(r->session[i]->link==link || !bt_rfcomm_storage_disjoint(r->session[i],q,sizeof(*q)))return -1;
    }
    /* 0: the link is not secured yet. The listener then admits nothing until
     * it is (bt_rfcomm_admit), so it can be bound when the link connects and
     * the peer's channel request, sent once its own security completes, never
     * finds the server channel missing. */
    if(!live_link(r->l2cap,link) || SS_STACK_LOAD(bt_rfcomm_registry.authorize_service, r->authorize_service)(r->context,link,uuid,server)<0)return -1;
    if(slot==r->sessions)return 0;
    for(unsigned i=0;i<r->l2cap->channel_count;++i)if(r->l2cap->channels[i].state!=BT_L2CAP_UNUSED &&
        r->l2cap->channels[i].link==link && r->l2cap->channels[i].psm==3)return -1;
    *q=(struct bt_rfcomm){.registry=r,.l2cap=r->l2cap,.link=link,.deadline=bound,.mtu=mtu,
        .server=server,.dlci=(uint8_t)(server*2),.service_uuid=uuid,.next_serial=1,
        .transmit=q->tx,.transmit_count=BT_RFCOMM_DATA,
        .receive=q->default_receive,.receive_count=BT_RFCOMM_DATA,
        .incoming=1,.phase=BT_RFCOMM_LISTENING};r->session[slot]=q;return 1;
}
static int adopt(struct bt_rfcomm *q)
{
    if(!q->incoming || q->channel || !q->admission)return 0;
    for(unsigned i=0;i<q->l2cap->channel_count;++i) {
        const struct bt_l2cap_channel *c=&q->l2cap->channels[i];
        if(c->generation!=q->admission || c->state==BT_L2CAP_UNUSED)continue;
        if(c->psm!=3 || c->link!=q->link)return 0; /* Refused allocation may leave the number unused. */
        q->channel=c->generation;q->phase=BT_RFCOMM_OPENING;return 1;
    }
    return 0;
}
/* Reflected x^8+x^2+x+1, initial ones, complemented remainder. */
static uint8_t fcs(const uint8_t *p,unsigned n)
{
    unsigned r=255;
    for(unsigned i=0;i<n;++i){r^=p[i];for(unsigned b=0;b<8;++b)r=(r>>1)^((r&1) ? 0xe0u : 0u);}
    return (uint8_t)~r;
}
static unsigned length_put(uint8_t *p,unsigned n)
{p[0]=(uint8_t)((n<<1)|(n<128));if(n<128)return 1;p[1]=(uint8_t)(n>>7);return 2;}
static int length_get(const uint8_t *p,size_t n,unsigned *value,unsigned *width)
{
    if(!n)return 0;*value=p[0]>>1;*width=1;
    if(!(p[0]&1)){if(n<2)return 0;*value|=(unsigned)p[1]<<7;*width=2;}return 1;
}
static struct bt_rfcomm_buffer *free_tx(struct bt_rfcomm *q,unsigned data)
{
    if(data) {
        struct bt_rfcomm_buffer *slots=tx_data(q);
        const unsigned count=tx_data_count(q);
        for(unsigned i=0;i<count;++i)if(slots[i].state==BT_RFCOMM_FREE)return &slots[i];
        return 0;
    }
    for(unsigned i=BT_RFCOMM_DATA;i<BT_RFCOMM_SLOTS;++i)if(q->tx[i].state==BT_RFCOMM_FREE)return &q->tx[i];
    return 0;
}
static int frame(struct bt_rfcomm *q,unsigned dlci,unsigned control,unsigned cr,const uint8_t *p,
    unsigned n,unsigned grant,unsigned action,uint64_t deadline,uint64_t *serial)
{
    struct bt_rfcomm_buffer *b=free_tx(q,action==DATA);if(!b)return 0;
    if(q->next_serial==UINT64_MAX)return fault(q,BT_RFCOMM_EXHAUSTED);
    uint8_t bytes[BT_RFCOMM_MTU+SS_CLASSIC_RFCOMM_UIH_OVERHEAD];
    bytes[0]=(uint8_t)((dlci<<2)|(cr<<1)|1);bytes[1]=(uint8_t)control;
    unsigned at=2+length_put(bytes+2,n),covered=(control&0xef)==0xef ? 2 : at;
    if(grant)bytes[at++]=(uint8_t)grant;
    copy(bytes+at,p,n);at+=n;bytes[at++]=fcs(bytes,covered);
    *b=(struct bt_rfcomm_buffer){.serial=q->next_serial++,.deadline=deadline,.length=at,.action=action,.grant=grant,.state=BT_RFCOMM_QUEUED};
    copy(b->bytes,bytes,at);if(serial)*serial=b->serial;return 1;
}
static int mcc(struct bt_rfcomm *q,unsigned type,unsigned command,const uint8_t *p,unsigned n,unsigned action)
{
    if(n>BT_RFCOMM_MTU-3)return fault(q,BT_RFCOMM_PROTOCOL);
    uint8_t bytes[BT_RFCOMM_MTU];bytes[0]=(uint8_t)(type|(command<<1)|1);
    unsigned at=1+length_put(bytes+1,n);copy(bytes+at,p,n);
    return frame(q,0,0xef,!q->incoming,bytes,at+n,0,action,a733_deadline_after_saturating(clock_now(q),q->l2cap->ertx_us),0);
}
static uint8_t initial_credits(const struct bt_rfcomm *q)
{return q->receive_count<PN_MAX_CREDITS ? (uint8_t)q->receive_count : PN_MAX_CREDITS;}
static int start(struct bt_rfcomm *q)
{
    unsigned a=q->next_action;if(!a)return 1;
    struct bt_rfcomm_buffer *b=free_tx(q,0);if(!b)return 1;
    uint64_t serial=q->next_serial;int result;
    if(a==MUX || a==DLC || a==DISC)
        result=frame(q,a==MUX ? 0 : q->dlci,a==DISC ? 0x53 : 0x3f,!q->incoming,0,0,0,a,a733_deadline_after_saturating(clock_now(q),q->l2cap->ertx_us),0);
    else if(a==PN) {
        const uint8_t grant=initial_credits(q);
        uint8_t p[8]={q->dlci,0xf0,7,0,(uint8_t)q->mtu,(uint8_t)(q->mtu>>8),0,grant};
        result=mcc(q,0x80,1,p,8,a);if(result==1){b->grant=grant;q->reserved_credits+=grant;}
    } else {
        uint8_t p[2]={(uint8_t)((q->dlci<<2)|3),0x8d};result=mcc(q,0xe0,1,p,2,a);
    }
    if(result==1){q->request=serial;q->waiting=a;q->request_sent=0;q->timer=0;q->next_action=0;}
    return result<0 ? -1 : 1;
}
static void done(struct bt_rfcomm *q,unsigned next)
{q->request=0;q->waiting=0;q->request_sent=0;q->timer=0;q->next_action=next;}
static int eligible(const struct bt_rfcomm *q,const struct bt_l2cap_pdu *p,unsigned action)
{return q->waiting==action && q->request_sent && p->first_record>q->request_after;}
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
static void measure_grant(struct bt_rfcomm *q,unsigned credits,uint64_t accepted_us)
{
    struct bt_rfcomm_receive_measurement *m=&q->receive_measurement;
    ++m->grant_frames;
    m->credits_granted+=credits;
    if(!q->rx_credits && m->empty_since_us && !m->empty_restored_us)
        m->empty_restored_us=accepted_us;
}
static void measure_receive(struct bt_rfcomm *q)
{
    struct bt_rfcomm_receive_measurement *m=&q->receive_measurement;
    ++m->frames;
    /* Require a subsequent data frame so the final receive and its credit
     * refill cannot add an idle interval after the completed stream. */
    if(m->empty_restored_us) {
        const uint64_t elapsed=m->empty_restored_us-m->empty_since_us;
        ++m->empty_windows;
        m->empty_us+=elapsed;
        if(elapsed>m->empty_max_us)m->empty_max_us=elapsed;
        m->empty_since_us=m->empty_restored_us=0;
    }
    if(!q->rx_credits)m->empty_since_us=clock_now(q);
}
static void measure_tx_init(struct bt_rfcomm *q)
{
    struct bt_rfcomm_transmit_measurement *tm=&q->transmit_measurement;
    tm->credits_init=q->tx_credits;
    tm->credits_min=q->tx_credits;
    tm->credits_last=q->tx_credits;
    tm->credits_min_valid=1;
}
static void measure_tx_grant(struct bt_rfcomm *q,unsigned grant)
{
    if(!grant)return;
    struct bt_rfcomm_transmit_measurement *tm=&q->transmit_measurement;
    ++tm->credit_grants_in;
    tm->credits_in+=grant;
    tm->credits_last=q->tx_credits;
    if(tm->empty_since_us) {
        const uint64_t now=clock_now(q);
        const uint64_t elapsed=now>tm->empty_since_us ? now-tm->empty_since_us : 0;
        tm->empty_us+=elapsed;
        if(elapsed>tm->empty_max_us)tm->empty_max_us=elapsed;
        tm->empty_since_us=0;
    }
}
static void measure_tx_stall(struct bt_rfcomm *q)
{
    struct bt_rfcomm_transmit_measurement *tm=&q->transmit_measurement;
    if(!tm->empty_since_us) {
        tm->empty_since_us=clock_now(q);
        ++tm->credit_stalls;
    }
}
static void measure_tx_submit(struct bt_rfcomm *q)
{
    struct bt_rfcomm_transmit_measurement *tm=&q->transmit_measurement;
    ++tm->frames;
    tm->credits_last=q->tx_credits;
    if(!tm->credits_min_valid || q->tx_credits<tm->credits_min) {
        tm->credits_min=q->tx_credits;
        tm->credits_min_valid=1;
    }
}
static void measure_tx_close(struct bt_rfcomm *q)
{
    struct bt_rfcomm_transmit_measurement *tm=&q->transmit_measurement;
    if(tm->empty_since_us) {
        const uint64_t now=clock_now(q);
        const uint64_t elapsed=now>tm->empty_since_us ? now-tm->empty_since_us : 0;
        tm->empty_us+=elapsed;
        if(elapsed>tm->empty_max_us)tm->empty_max_us=elapsed;
        tm->empty_since_us=0;
    }
}
#endif
static int transmit_results(struct bt_rfcomm *q)
{
    const struct bt_l2cap_pdu *l2tx=bt_l2cap_tx_pdus_const(q->l2cap);
    const unsigned l2tx_count=bt_l2cap_tx_count(q->l2cap);
    const unsigned slots=tx_total(q);
    for(unsigned i=0;i<slots;++i) {
        struct bt_rfcomm_buffer *b=tx_at(q,i);if(b->state!=BT_RFCOMM_SUBMITTED)continue;
        const struct bt_l2cap_pdu *p=0;
        for(unsigned j=0;j<l2tx_count;++j)if(l2tx[j].state!=BT_L2CAP_FREE && l2tx[j].serial==b->lower_serial)p=&l2tx[j];
        if(!p || p->channel!=q->channel)return fault(q,BT_RFCOMM_LOWER);
        if(!b->accepted && p->accepted==p->length) {
            b->accepted=1;
            if(b->grant>q->reserved_credits || b->grant>q->receive_count-q->rx_credits)return fault(q,BT_RFCOMM_PROTOCOL);
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
            if(b->action==CREDIT)measure_grant(q,b->grant,p->accepted_at);
#endif
            q->reserved_credits-=b->grant;
            for(unsigned g=0;g<b->grant;++g)q->receive[q->rx_credits++].credit_after=p->accepted_after;
            if(q->request==b->serial){q->request_sent=1;q->request_after=p->accepted_after;
                q->timer=a733_deadline_after_saturating(p->accepted_at,b->action==DLC ? 60000000 : 20000000);}
            if(b->action==PEER_MSC)q->peer_msc=1;
            if(b->action==MUX_ACCEPT){q->mux_open=1;q->mux_after=p->accepted_after;}
            if(b->action==PN_ACCEPT){q->pn_ready=1;q->pn_after=p->accepted_after;}
            if(b->action==DLC_ACCEPT){q->dlc_open=1;q->dlc_after=p->accepted_after;
                if(q->phase==BT_RFCOMM_NEGOTIATING)q->next_action=MSC;}
            if(b->action==PEER_CLOSE)q->wire_closed=1;
        }
        if(p->state==BT_L2CAP_COMPLETED || p->state==BT_L2CAP_FAILED) {
            unsigned failed=p->state==BT_L2CAP_FAILED;
            if(bt_l2cap_release_result(q->l2cap,p->serial)!=1)return fault(q,BT_RFCOMM_LOWER);
            b->lower_serial=0;
            if(b->action==DATA)b->state=failed ? BT_RFCOMM_CANCELLED : BT_RFCOMM_RETIRED;
            else *b=(struct bt_rfcomm_buffer){0};
            if(failed)return fault(q,BT_RFCOMM_LOWER);
        }
    }
    return 1;
}
static int submit(struct bt_rfcomm *q)
{
    const unsigned slots=tx_total(q);
    for(;;) {
        struct bt_rfcomm_buffer *b=0;
        for(unsigned i=0;i<slots;++i) {
            struct bt_rfcomm_buffer *t=tx_at(q,i);if(t->state!=BT_RFCOMM_QUEUED)continue;
            if(t->action==DATA) {
                if(q->phase!=BT_RFCOMM_OPEN || clock_now(q)>=t->deadline){t->state=BT_RFCOMM_CANCELLED;continue;}
                if(!q->tx_credits){
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
                    measure_tx_stall(q);
#endif
                    continue;
                }
            }
            if(!b || t->serial<b->serial)b=t;
        }
        if(!b)return 1;
        uint64_t serial;int result=bt_l2cap_send(q->l2cap,q->channel,b->bytes,b->length,
            a733_deadline_after_saturating(clock_now(q),q->l2cap->ertx_us),&serial);
        if(result<0)return fault(q,BT_RFCOMM_LOWER);
        if(!result)return 1;
        b->lower_serial=serial;b->state=BT_RFCOMM_SUBMITTED;
        if(b->action==DATA){
            --q->tx_credits;
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
            measure_tx_submit(q);
#endif
        }
    }
}
static int refuse_dlc(struct bt_rfcomm *q,unsigned dlci,unsigned pf)
{return frame(q,dlci,0x0f|(pf ? 0x10 : 0),q->incoming,0,0,0,OTHER,a733_deadline_after_saturating(clock_now(q),q->l2cap->ertx_us),0);}
static int control(struct bt_rfcomm *q,const struct bt_l2cap_pdu *rx,const uint8_t *p,unsigned n)
{
    if(q->incoming && (!q->mux_open || rx->first_record<=q->mux_after))return fault(q,BT_RFCOMM_PROTOCOL);
    unsigned size,w;if(n<2 || !(p[0]&1) || !length_get(p+1,n-1,&size,&w) || size!=n-1-w)return fault(q,BT_RFCOMM_PROTOCOL);
    unsigned type=p[0]&0xfc,command=(p[0]>>1)&1;const uint8_t *v=p+1+w;
    if(type==0x80) {
        if(size!=8)return fault(q,BT_RFCOMM_PROTOCOL);
        unsigned dlci=v[0]&63;
        if(command) {
            if(dlci!=q->dlci)return refuse_dlc(q,dlci,1);
            if(q->incoming && q->phase==BT_RFCOMM_NEGOTIATING && !q->pn_pending) {
                if(!q->mux_open || rx->first_record<=q->mux_after)return fault(q,BT_RFCOMM_PROTOCOL);
                if((v[1]&0xf0)!=0xf0)return fault(q,BT_RFCOMM_UNSUPPORTED);
                unsigned mtu=le16(v+4);if(mtu<23)return fault(q,BT_RFCOMM_PROTOCOL);
                if(mtu>q->mtu)mtu=q->mtu;
                struct bt_rfcomm_buffer *b=free_tx(q,0);if(!b)return 0;
                const uint8_t grant=initial_credits(q);
                uint8_t answer[8]={(uint8_t)dlci,0xe0,(uint8_t)(v[2]&63),0,(uint8_t)mtu,(uint8_t)(mtu>>8),0,grant};
                int result=mcc(q,type,0,answer,8,PN_ACCEPT);
                if(result==1){q->mtu=(uint16_t)mtu;q->tx_credits=v[7]&7;q->pn_pending=1;
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
                    measure_tx_init(q);
#endif
                    b->grant=grant;q->reserved_credits+=grant;}return result;
            }
            /* Renegotiation cannot reset credit ownership or increase N1. */
            if(q->phase!=BT_RFCOMM_OPEN || (v[1]&0xf0) || le16(v+4)<23)return refuse_dlc(q,dlci,1);
            uint8_t answer[8];copy(answer,v,8);answer[0]=(uint8_t)dlci;answer[1]=0;answer[2]&=63;answer[3]=0;
            unsigned mtu=le16(v+4);if(mtu>q->mtu)mtu=q->mtu;
            /* A decrease would invalidate copied frames and retained capacity. */
            if(mtu!=q->mtu)return refuse_dlc(q,dlci,1);
            answer[4]=(uint8_t)mtu;answer[5]=(uint8_t)(mtu>>8);answer[6]=answer[7]=0;return mcc(q,type,0,answer,8,OTHER);
        }
        if(dlci!=q->dlci || !eligible(q,rx,PN))return 1;
        if((v[1]&0xf0)!=0xe0)return fault(q,BT_RFCOMM_UNSUPPORTED);
        unsigned mtu=le16(v+4);if(mtu<23 || mtu>q->mtu)return fault(q,BT_RFCOMM_PROTOCOL);
        q->mtu=(uint16_t)mtu;q->tx_credits=v[7]&7;
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
        measure_tx_init(q);
#endif
        done(q,DLC);return 1;
    }
    if(type==0xe0) {
        if((size!=2 && size!=3) || (v[0]&3)!=3 || !(v[1]&1) || (size==3 && !(v[2]&1)))return fault(q,BT_RFCOMM_PROTOCOL);
        if((v[0]>>2)!=q->dlci)return command ? refuse_dlc(q,v[0]>>2,1) : 1;
        if(command && (!q->dlc_open || (q->incoming && rx->first_record<=q->dlc_after)))return refuse_dlc(q,q->dlci,1);
        if(command) {int result=mcc(q,type,0,v,size,PEER_MSC);if(result==1)q->modem_status=v[1];return result;}
        if(eligible(q,rx,MSC)){if(size!=2 || (v[1]&~2u)!=0x8d)return fault(q,BT_RFCOMM_PROTOCOL);q->own_msc=1;done(q,0);}return 1;
    }
    if(!command)return 1;
    if(type==0x20)return mcc(q,type,0,v,size,OTHER);
    if(type==0x90) {
        if((size!=1 && size!=8) || (v[0]&3)!=3)return fault(q,BT_RFCOMM_PROTOCOL);
        if((v[0]>>2)!=q->dlci)return refuse_dlc(q,v[0]>>2,1);
        uint8_t a[8]={v[0],3,3,0,0x11,0x13,0x7f,0x3f};
        if(size==8) {
            unsigned mask=le16(v+6)&0x3f7f;
            if(v[1]!=3)mask&=~1u;
            if((v[2]&3)!=3)mask&=~2u;
            if(v[2]&4)mask&=~4u;
            if(v[2]&8)mask&=~8u;
            if(v[2]&0x30)mask&=~16u;
            if(v[4]!=0x11)mask&=~32u;if(v[5]!=0x13)mask&=~64u;
            mask&=~((unsigned)(v[3]&63)<<8);a[6]=(uint8_t)mask;a[7]=(uint8_t)(mask>>8);
        }
        return mcc(q,type,0,a,8,OTHER);
    }
    if(type==0x50) {
        if(size!=2 || (v[0]&3)!=3)return fault(q,BT_RFCOMM_PROTOCOL);
        if((v[0]>>2)!=q->dlci)return refuse_dlc(q,v[0]>>2,1);
        int result=mcc(q,type,0,v,size,OTHER);if(result==1)q->line_status=v[1]&15;return result;
    }
    if(type==0xa0 || type==0x60)return fault(q,BT_RFCOMM_UNSUPPORTED);
    if(type==0x10)return 1; /* Never answer NSC with another NSC. */
    return mcc(q,0x10,0,p,1,OTHER);
}
static void enter_close(struct bt_rfcomm *q,uint64_t bound)
{
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    measure_tx_close(q);
#endif
    if(q->phase==BT_RFCOMM_CLOSING && q->close_deadline<bound)bound=q->close_deadline;
    q->phase=BT_RFCOMM_CLOSING;q->close_deadline=bound;done(q,0);
    const unsigned slots=tx_total(q);
    for(unsigned i=0;i<slots;++i) {
        struct bt_rfcomm_buffer *b=tx_at(q,i);
        if(b->state!=BT_RFCOMM_QUEUED || b->action==PEER_CLOSE)continue;
        q->reserved_credits-=b->grant;
        if(b->action==DATA)b->state=BT_RFCOMM_CANCELLED;else *b=(struct bt_rfcomm_buffer){0};
    }
}
static int receive_frame(struct bt_rfcomm *q,const struct bt_l2cap_pdu *rx)
{
    const uint8_t *p=rx->bytes+4;size_t n=rx->length-4;
    unsigned length,w;if(n<4 || !(p[0]&1) || !length_get(p+2,n-2,&length,&w))return fault(q,BT_RFCOMM_PROTOCOL);
    unsigned dlci=p[0]>>2,cr=(p[0]>>1)&1,ctl=p[1]&0xef,pf=!!(p[1]&0x10),at=2+w;
    unsigned credit=ctl==0xef && dlci && pf;
    if(n!=at+credit+length+1 || p[n-1]!=fcs(p,ctl==0xef ? 2 : at))return fault(q,BT_RFCOMM_PROTOCOL);
    if(ctl!=0xef) {
        if(length || w!=1 || !pf)return fault(q,BT_RFCOMM_PROTOCOL);
        if(ctl==0x63 || ctl==0x0f) {
            if(cr!=!q->incoming)return fault(q,BT_RFCOMM_PROTOCOL);
            unsigned a=dlci==0 ? MUX : dlci==q->dlci ? q->waiting : OTHER;
            if(!a || !eligible(q,rx,a))return 1;
            if(ctl==0x0f && (a==MUX || a==PN || a==DLC || a==MSC || a==DISC))return fault(q,BT_RFCOMM_REFUSED);
            if(a!=MUX && a!=DLC && a!=DISC)return 1;
            if(a==MUX)done(q,PN);else if(a==DLC){q->dlc_open=1;done(q,MSC);}else {done(q,0);q->wire_closed=1;}
            return 1;
        }
        if(cr!=q->incoming)return fault(q,BT_RFCOMM_PROTOCOL);
        if(ctl==0x2f) {
            if(!q->incoming || q->phase!=BT_RFCOMM_NEGOTIATING)return refuse_dlc(q,dlci,1);
            unsigned action;
            if(!dlci && !q->mux_pending && !q->mux_open)action=MUX_ACCEPT;
            else if(dlci==q->dlci && q->pn_ready && rx->first_record>q->pn_after && !q->dlc_pending && !q->dlc_open)action=DLC_ACCEPT;
            else return refuse_dlc(q,dlci,1);
            int result=frame(q,dlci,0x73,1,0,0,0,action,a733_deadline_after_saturating(clock_now(q),q->l2cap->ertx_us),0);
            if(result==1){if(action==MUX_ACCEPT)q->mux_pending=1;else q->dlc_pending=1;}return result;
        }
        if(ctl!=0x43)return fault(q,BT_RFCOMM_PROTOCOL);
        if(dlci && dlci!=q->dlci)return refuse_dlc(q,dlci,1);
        int result=frame(q,dlci,0x73,q->incoming,0,0,0,PEER_CLOSE,a733_deadline_after_saturating(clock_now(q),q->l2cap->ertx_us),0);
        if(result==1)enter_close(q,a733_deadline_after_saturating(clock_now(q),20000000));return result;
    }
    if(cr!=q->incoming || (!dlci && pf))return fault(q,BT_RFCOMM_PROTOCOL);
    if(!dlci)return control(q,rx,p+at,length);
    if(dlci!=q->dlci)return refuse_dlc(q,dlci,pf);
    /* The channel is closed on the wire and only its L2CAP channel is left. Linux sends credits even after its own DISC. */
    if(q->phase==BT_RFCOMM_CLOSING && q->wire_closed)return 1;
    /* The frame size leaves out the credit octet (RFCOMM 1.2 6.5.2), which a full frame may carry too. */
    if((q->phase!=BT_RFCOMM_OPEN && !(q->phase==BT_RFCOMM_CLOSING && !q->wire_closed && q->dlc_open)) ||
       length>q->mtu)return fault(q,BT_RFCOMM_PROTOCOL);
    unsigned grant=credit ? p[at++] : 0;
    if(grant>UINT32_MAX-q->tx_credits)return fault(q,BT_RFCOMM_PROTOCOL);
    struct bt_rfcomm_buffer *b=0;
    if(length) {
        unsigned credit_index=q->rx_credits;
        for(unsigned i=0;i<q->rx_credits;++i)if(rx->first_record>q->receive[i].credit_after){credit_index=i;break;}
        if(credit_index==q->rx_credits)return fault(q,BT_RFCOMM_PROTOCOL);
        for(unsigned i=0;i<q->receive_count;++i)if(q->receive[i].frame.state==BT_RFCOMM_FREE){b=&q->receive[i].frame;break;}
        if(!b)return fault(q,BT_RFCOMM_PROTOCOL);
        if(q->next_serial==UINT64_MAX)return fault(q,BT_RFCOMM_EXHAUSTED);
        *b=(struct bt_rfcomm_buffer){.serial=q->next_serial++,.length=length,.state=BT_RFCOMM_RECEIVED};
        copy(b->bytes,p+at,length);--q->rx_credits;
        for(unsigned i=credit_index;i<q->rx_credits;++i)q->receive[i].credit_after=q->receive[i+1].credit_after;
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
        measure_receive(q);
#endif
    }
    q->tx_credits+=grant;
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    measure_tx_grant(q,grant);
#endif
    return 1;
}
static int close_lower(struct bt_rfcomm *q,const struct bt_l2cap_channel *c)
{
    if(clock_now(q)>=q->close_deadline)return fault(q,BT_RFCOMM_EXPIRED);
    unsigned submitted=0;
    const unsigned slots=tx_total(q);
    for(unsigned i=0;i<slots;++i)submitted+=tx_at(q,i)->state==BT_RFCOMM_SUBMITTED;
    if(c->state==BT_L2CAP_OPEN && q->wire_closed && !q->closing_lower && !submitted) {
        int result=bt_l2cap_close(q->l2cap,q->channel,q->close_deadline);
        if(result<0)return fault(q,BT_RFCOMM_LOWER);if(result==1)q->closing_lower=1;
    }
    if(c->state==BT_L2CAP_CLOSED && c->completion==BT_L2CAP_CONFIRMED) {
        for(unsigned i=0;i<slots;++i) {
            struct bt_rfcomm_buffer *b=tx_at(q,i);
            if(b->state==BT_RFCOMM_SUBMITTED)return 1;
            if(b->state==BT_RFCOMM_QUEUED) {
                if(b->action==DATA)b->state=BT_RFCOMM_CANCELLED;else *b=(struct bt_rfcomm_buffer){0};
            }
        }
        int result=bt_l2cap_release_channel(q->l2cap,q->channel);
        if(result<0)return fault(q,BT_RFCOMM_LOWER);if(result==1){q->phase=BT_RFCOMM_CLOSED;return 0;}
    }
    return 1;
}
/* The session's ACL link has ended: its matched Disconnection Complete closed
 * every channel on it, and the controller holds nothing more of it. */
static int link_ended(const struct bt_rfcomm *q)
{
    for(unsigned i=0;i<q->l2cap->acl->link_count;++i)
        if(q->l2cap->acl->links[i].generation==q->link)return q->l2cap->acl->links[i].state==BT_ACL_CLOSED;
    return 1;
}
/* Close a session whose link ended without its security authority, which ended
 * with the link: nothing is admitted or sent any more, frames that arrived are
 * discarded, and the confirmed lower channel is released (HFP 1.9 section 4.3:
 * the service level connection goes with its RFCOMM channel). */
static int wind_down(struct bt_rfcomm *q)
{
    if(transmit_results(q)!=1)return fault(q,BT_RFCOMM_LOWER);
    if(q->incoming && !q->channel && !adopt(q)){q->phase=BT_RFCOMM_CLOSED;return 0;}
    const struct bt_l2cap_channel *c=channel(q);if(!c || c->link!=q->link)return fault(q,BT_RFCOMM_LOWER);
    for(unsigned i=0;i<BT_L2CAP_PDUS;++i){const struct bt_l2cap_pdu *rx=&q->l2cap->rx[i];
        if(rx->state==BT_L2CAP_RECEIVED && rx->channel==q->channel &&
           bt_l2cap_release_receive(q->l2cap,rx->serial)!=1)return fault(q,BT_RFCOMM_LOWER);}
    q->held_rx=0;
    if(q->phase!=BT_RFCOMM_CLOSING)enter_close(q,a733_deadline_after_saturating(clock_now(q),20000000));
    q->wire_closed=1;
    if(c->state==BT_L2CAP_CLOSED && c->completion==BT_L2CAP_CONFIRMED)return close_lower(q,c);
    return 1;
}
int bt_rfcomm_step(struct bt_rfcomm *q,unsigned budget,uint64_t bound)
{
    if(!q || q->phase==BT_RFCOMM_OFF || q->phase==BT_RFCOMM_FAULT)return -1;
    if(q->phase==BT_RFCOMM_CLOSED)return 0;
    /* As bt_rfcomm_pump: an ended link or a listener awaiting security is no fault. */
    if(!link_ended(q) && !authorized(q) && (!q->incoming || q->channel || q->admission))
        return fault(q,BT_RFCOMM_SECURITY);
    if(bt_l2cap_step(q->l2cap,budget,bound)!=1)return fault(q,BT_RFCOMM_LOWER);
    return bt_rfcomm_pump(q);
}
int bt_rfcomm_pump(struct bt_rfcomm *q)
{
    if(!q || q->phase==BT_RFCOMM_OFF)return -1;
    if(q->phase==BT_RFCOMM_CLOSED)return 0;
    if(link_ended(q))return wind_down(q); /* A session at fault closes here too: nothing of it outlives its link. */
    if(q->phase==BT_RFCOMM_FAULT)return -1;
    if(!authorized(q)) {
        if(!q->incoming || q->channel || q->admission)return fault(q,BT_RFCOMM_SECURITY);
        if(clock_now(q)>=q->deadline){q->error=BT_RFCOMM_EXPIRED;q->phase=BT_RFCOMM_CLOSED;return 0;}
        bt_h4_wait(&q->l2cap->acl->hci->transport,q->deadline);return 1;
    }
    if(transmit_results(q)!=1)return fault(q,BT_RFCOMM_LOWER);
    if(q->incoming && !q->channel) {
        if(!adopt(q)) {
            if(clock_now(q)>=q->deadline){q->error=BT_RFCOMM_EXPIRED;q->phase=BT_RFCOMM_CLOSED;return 0;}
            bt_h4_wait(&q->l2cap->acl->hci->transport,q->deadline);return 1;
        }
    }
    const struct bt_l2cap_channel *c=channel(q);if(!c || c->link!=q->link)return fault(q,BT_RFCOMM_LOWER);
    if(c->state==BT_L2CAP_QUARANTINED)return fault(q,BT_RFCOMM_LOWER);
    if(q->phase==BT_RFCOMM_OPENING && c->state==BT_L2CAP_OPEN) {
        const unsigned cap=c->remote_mtu<c->local_mtu ? c->remote_mtu : c->local_mtu;
        const unsigned short_header=SS_CLASSIC_RFCOMM_UIH_OVERHEAD-1;
        if(cap<23+short_header)return fault(q,BT_RFCOMM_UNSUPPORTED);
        unsigned maximum=cap-short_header;
        if(maximum>=128)--maximum; /* The second Length octet starts at 128 data bytes. */
        if(q->mtu>maximum)q->mtu=(uint16_t)maximum;
        q->phase=BT_RFCOMM_NEGOTIATING;q->next_action=q->incoming ? 0 : MUX;
    }
    if(q->phase==BT_RFCOMM_NEGOTIATING && q->own_msc && q->peer_msc)q->phase=BT_RFCOMM_OPEN;
    uint64_t now=clock_now(q);
    if(q->phase==BT_RFCOMM_CLOSING && now>=q->close_deadline)return fault(q,BT_RFCOMM_EXPIRED);
    if(((q->phase==BT_RFCOMM_OPENING || q->phase==BT_RFCOMM_NEGOTIATING) && now>=q->deadline) ||
       (q->timer && now>=q->timer)) {
        q->error=BT_RFCOMM_EXPIRED;enter_close(q,a733_deadline_after_saturating(now,20000000));q->wire_closed=1;
    }
    if(q->phase==BT_RFCOMM_CLOSING)bt_h4_wait(&q->l2cap->acl->hci->transport,q->close_deadline);
    if(q->phase==BT_RFCOMM_OPENING || q->phase==BT_RFCOMM_NEGOTIATING)bt_h4_wait(&q->l2cap->acl->hci->transport,q->deadline);
    if(q->timer)bt_h4_wait(&q->l2cap->acl->hci->transport,q->timer);
    const struct bt_l2cap_pdu *rx=0;
    for(unsigned i=0;i<BT_L2CAP_PDUS;++i) {
        const struct bt_l2cap_pdu *p=&q->l2cap->rx[i];
        if(p->state==BT_L2CAP_RECEIVED && p->channel==q->channel && (!rx || p->serial<rx->serial))rx=p;
    }
    if(rx) {
        int result=q->closing_lower ? 1 : receive_frame(q,rx);
        if(result<0){q->held_rx=rx->serial;return -1;}
        if(result==1 && bt_l2cap_release_receive(q->l2cap,rx->serial)!=1)return fault(q,BT_RFCOMM_LOWER);
    }
    if(c->state==BT_L2CAP_CLOSED && q->phase!=BT_RFCOMM_CLOSING)enter_close(q,a733_deadline_after_saturating(now,20000000));
    if(q->phase==BT_RFCOMM_CLOSING && (q->wire_closed || q->closing_lower || c->state==BT_L2CAP_CLOSED))return close_lower(q,c);
    if(q->phase==BT_RFCOMM_OPEN) {
        unsigned free=0;for(unsigned i=0;i<q->receive_count;++i)free+=q->receive[i].frame.state==BT_RFCOMM_FREE;
        const unsigned in_flight=q->rx_credits+q->reserved_credits;
        if(free>in_flight) {
            const unsigned pending=free-in_flight;
            const unsigned batch=q->receive_count/4u;
            if(!q->rx_window_opened || pending>=batch || in_flight<=q->receive_count/2u) {
                unsigned grant=pending>UINT8_MAX ? UINT8_MAX : pending;
                int result=frame(q,q->dlci,0xff,!q->incoming,0,0,grant,CREDIT,a733_deadline_after_saturating(now,q->l2cap->ertx_us),0);
                if(result<0)return -1;
                if(result==1){
                    q->reserved_credits+=grant;
                    if(in_flight+grant==q->receive_count)q->rx_window_opened=1;
                }
            }
        }
    }
    if(start(q)!=1)return -1;
    return c->state==BT_L2CAP_OPEN ? submit(q) : 1;
}
int bt_rfcomm_send(struct bt_rfcomm *q,const uint8_t *p,size_t n,uint64_t bound,uint64_t *serial)
{
    if(!q || q->phase!=BT_RFCOMM_OPEN || !n || n>q->mtu || bound<=clock_now(q) ||
       !external(q,p,n) || !external(q,serial,sizeof(*serial)) || !bt_range_disjoint_empty(p,n,serial,sizeof(*serial)) || !authorized(q))return -1;
    return frame(q,q->dlci,0xef,!q->incoming,p,(unsigned)n,0,DATA,bound,serial);
}
const struct bt_rfcomm_buffer *bt_rfcomm_receive(const struct bt_rfcomm *q)
{
    const struct bt_rfcomm_buffer *first=NULL;
    if(q)for(unsigned i=0;i<q->receive_count;++i) {
        const struct bt_rfcomm_buffer *frame=&q->receive[i].frame;
        if(frame->state==BT_RFCOMM_RECEIVED && (!first || frame->serial<first->serial))first=frame;
    }
    return first;
}
const struct bt_rfcomm_buffer *bt_rfcomm_result(const struct bt_rfcomm *q)
{
    const struct bt_rfcomm_buffer *first=NULL;
    if(q) {
        const struct bt_rfcomm_buffer *slots=tx_data_const(q);
        const unsigned count=tx_data_count(q);
        for(unsigned i=0;i<count;++i) {
            const struct bt_rfcomm_buffer *frame=&slots[i];
            if((frame->state==BT_RFCOMM_RETIRED || frame->state==BT_RFCOMM_CANCELLED) &&
               (!first || frame->serial<first->serial))first=frame;
        }
    }
    return first;
}
int bt_rfcomm_release_receive(struct bt_rfcomm *q,uint64_t serial)
{
    if(!q || !serial)return -1;
    for(unsigned i=0;i<q->receive_count;++i) {
        struct bt_rfcomm_buffer *frame=&q->receive[i].frame;
        if(frame->serial==serial && frame->state==BT_RFCOMM_RECEIVED){*frame=(struct bt_rfcomm_buffer){0};return 1;}
    }
    return -1;
}
int bt_rfcomm_release_result(struct bt_rfcomm *q,uint64_t serial)
{
    if(!q || !serial)return -1;
    struct bt_rfcomm_buffer *slots=tx_data(q);
    const unsigned count=tx_data_count(q);
    for(unsigned i=0;i<count;++i)if(slots[i].serial==serial &&
       (slots[i].state==BT_RFCOMM_RETIRED || slots[i].state==BT_RFCOMM_CANCELLED))
        {slots[i]=(struct bt_rfcomm_buffer){0};return 1;}
    return -1;
}
int bt_rfcomm_close(struct bt_rfcomm *q,uint64_t bound)
{
    if(!q || q->phase==BT_RFCOMM_OFF || q->phase==BT_RFCOMM_CLOSED || q->phase==BT_RFCOMM_CLOSING ||
       bound<=clock_now(q) || q->l2cap->state!=BT_L2CAP_ACTIVE)return -1;
    if(link_ended(q)){enter_close(q,bound);q->wire_closed=1;return 1;}
    /* A listener that admitted nothing closes at once, secured or not. */
    if(q->incoming && !q->channel && !q->admission){q->phase=BT_RFCOMM_CLOSED;return 1;}
    if(!authorized(q))return -1;
    if(q->incoming && !q->channel && !adopt(q)) {q->phase=BT_RFCOMM_CLOSED;return 1;}
    unsigned normal=q->phase==BT_RFCOMM_OPEN;
    enter_close(q,bound);if(normal)q->next_action=DISC;else q->wire_closed=1;
    if(q->held_rx){if(bt_l2cap_release_receive(q->l2cap,q->held_rx)!=1)return fault(q,BT_RFCOMM_LOWER);q->held_rx=0;}
    return 1;
}
int bt_rfcomm_release(struct bt_rfcomm *q)
{
    if(!q || q->phase!=BT_RFCOMM_CLOSED)return -1;
    const unsigned slots=tx_total(q);
    for(unsigned i=0;i<slots;++i)if(tx_at(q,i)->state!=BT_RFCOMM_FREE)return 0;
    for(unsigned i=0;i<q->receive_count;++i)if(q->receive[i].frame.state!=BT_RFCOMM_FREE)return 0;
    for(unsigned i=0;i<q->registry->sessions;++i)if(q->registry->session[i]==q) {
        q->registry->session[i]=0;*q=(struct bt_rfcomm){0};return 1;
    }
    return -1;
}
