/* SPDX-License-Identifier: Apache-2.0 */
/* Original bounded implementation of Bluetooth Core BR/EDR L2CAP basic mode.
 * Published kernel wire structures are retained in external reference fixtures. */
#include "sunstone_stack_callbacks.h"
#include "bt_l2cap.h"
#include "bt_classic_memory.h"
#include "a733_range.h"
static uint16_t get16(const uint8_t *p) {return (uint16_t)p[0]|((uint16_t)p[1]<<8);}
static void put16(uint8_t *p,unsigned n) {p[0]=(uint8_t)n;p[1]=(uint8_t)(n>>8);}
static void copy(uint8_t *d,const uint8_t *s,size_t n) {for(size_t i=0;i<n;++i)d[i]=s[i];}
static int equal(const uint8_t *a,const uint8_t *b,size_t n)
{for(size_t i=0;i<n;++i)if(a[i]!=b[i])return 0;return 1;}
int bt_l2cap_storage_disjoint(const struct bt_l2cap *l, const void *p, size_t n)
{
    return bt_range_disjoint_empty(l,sizeof(*l),p,n) &&
        bt_range_disjoint_empty(l->channels,l->channel_count*sizeof(*l->channels),p,n) &&
        bt_range_disjoint_empty(l->links,l->acl ? l->acl->link_count*sizeof(*l->links) : 0,p,n) &&
        bt_range_disjoint_empty(l->tx_pool,l->tx_pool ? (size_t)l->tx_count*sizeof(*l->tx_pool) : 0,p,n);
}
static int outside(const struct bt_l2cap *q,const void *p,size_t n)
{
    return !n||(bt_l2cap_storage_disjoint(q,p,n)&&bt_acl_lower_disjoint(q->acl,p,n));
}
static int fault(struct bt_l2cap *q,enum bt_l2cap_error e)
{q->state=BT_L2CAP_FAULT;q->error=e;return e==BT_L2CAP_CAPACITY ? BT_L2CAP_EXHAUSTED : -1;}
/* The peer broke the protocol. That says nothing about the controller or the other links, so it ends this link only. */
enum { PEER=-3 };
static int step_failure(struct bt_l2cap *q,int result,enum bt_l2cap_fault_stage stage)
{
    q->fault_stage=stage;
    return result;
}
static unsigned link_index(const struct bt_l2cap *q,uint64_t generation)
{
    for(unsigned i=0;i<q->acl->link_count;++i)if(generation && q->acl->links[i].generation==generation)return i;
    return q->acl->link_count;
}
static int live(const struct bt_l2cap *q,uint64_t generation)
{
    unsigned i=link_index(q,generation);
    return i<q->acl->link_count && q->acl->links[i].state==BT_ACL_CONNECTED && !q->acl->links[i].flush_seen;
}
static struct bt_l2cap_channel *channel(struct bt_l2cap *q,unsigned cid,uint64_t link)
{
    for(unsigned i=0;i<q->channel_count;++i)if(q->channels[i].state!=BT_L2CAP_UNUSED &&
       q->channels[i].local_cid==cid && (!link || q->channels[i].link==link))return &q->channels[i];
    return 0;
}
static struct bt_l2cap_channel *owned_channel(struct bt_l2cap *q,uint64_t generation)
{
    for(unsigned i=0;i<q->channel_count;++i)if(generation && q->channels[i].state!=BT_L2CAP_UNUSED &&
        q->channels[i].generation==generation)return &q->channels[i];
    return 0;
}
static int waiting(const struct bt_l2cap_channel *c)
{return c->state==BT_L2CAP_CONNECTING || c->state==BT_L2CAP_CONFIGURING || c->state==BT_L2CAP_DISCONNECTING;}
static void confirmed(struct bt_l2cap_channel *c)
{c->state=BT_L2CAP_CLOSED;c->completion=BT_L2CAP_CONFIRMED;c->timer=BT_L2CAP_TIMER_NONE;c->request_id=0;}
static void quarantine(struct bt_l2cap_channel *c,enum bt_l2cap_channel_result reason)
{c->state=BT_L2CAP_QUARANTINED;c->completion=reason;c->timer=BT_L2CAP_TIMER_NONE;}
/* Nothing more is taken from this link. Its channels are quarantined until the owner has disconnected it. */
static void break_link(struct bt_l2cap *q,unsigned li)
{
    const uint64_t generation=q->acl->links[li].generation;
    q->links[li].broken=1;q->links[li].assembling=BT_L2CAP_PDUS;
    for(unsigned i=0;i<BT_L2CAP_PDUS;++i)if(q->rx[i].link==generation &&
        (q->rx[i].state==BT_L2CAP_PARTIAL || q->rx[i].state==BT_L2CAP_SIGNAL))q->rx[i].state=BT_L2CAP_FREE;
    for(unsigned i=0;i<q->channel_count;++i)if(q->channels[i].link==generation &&
        q->channels[i].state!=BT_L2CAP_UNUSED && q->channels[i].state!=BT_L2CAP_CLOSED)
        quarantine(&q->channels[i],BT_L2CAP_LINK_UNCERTAIN);
}
int bt_l2cap_link_broken(const struct bt_l2cap *q,uint64_t generation)
{
    const unsigned li=link_index(q,generation);
    return li<q->acl->link_count && q->links[li].broken;
}
static struct bt_l2cap_pdu *pdu(struct bt_l2cap_pdu *pool,unsigned count,uint64_t serial)
{
    for(unsigned i=0;i<count;++i)if(pool[i].state!=BT_L2CAP_FREE && pool[i].serial==serial)return &pool[i];
    return 0;
}
static struct bt_l2cap_pdu *free_pdu(struct bt_l2cap_pdu *pool,unsigned count)
{for(unsigned i=0;i<count;++i)if(pool[i].state==BT_L2CAP_FREE)return &pool[i];return 0;}
static int deadline(struct bt_l2cap *q,uint64_t *d)
{
    uint64_t now=q->acl->hci->transport.now;
    if(!a733_deadline_after(now,q->timeout_us,d))return fault(q,BT_L2CAP_TIMEOUT);
    return 1;
}
static int transport_deadline(struct bt_l2cap *q,uint64_t *d)
{
    uint64_t now=q->acl->hci->transport.now;
    if(!a733_deadline_after(now,q->ertx_us,d))return fault(q,BT_L2CAP_TIMEOUT);
    return 1;
}
static int emit(struct bt_l2cap *q,uint64_t link,unsigned cid,const uint8_t *bytes,size_t n,
                uint64_t bound,unsigned application,uint64_t *serial)
{
    struct bt_l2cap_pdu *p=free_pdu(bt_l2cap_tx_pdus(q),bt_l2cap_tx_count(q));
    if(!p)return 0;
    if(q->next_serial==UINT64_MAX)return fault(q,BT_L2CAP_CAPACITY);
    *p=(struct bt_l2cap_pdu){.serial=q->next_serial++,.link=link,.deadline=bound,
        .length=n+4,.application=application,.cid=(uint16_t)cid,.state=BT_L2CAP_TRANSMITTING};
    put16(p->bytes,(unsigned)n);put16(p->bytes+2,cid);copy(p->bytes+4,bytes,n);
    if(serial)*serial=p->serial;return 1;
}
static int command(struct bt_l2cap *q,uint64_t link,unsigned code,unsigned id,
                   const uint8_t *bytes,unsigned n,uint64_t bound,uint64_t *serial)
{
    uint8_t cmd[BT_L2CAP_SIGNAL_MTU];
    if(n>sizeof(cmd)-4 || !id)return fault(q,BT_L2CAP_PROTOCOL);
    cmd[0]=(uint8_t)code;cmd[1]=(uint8_t)id;put16(cmd+2,n);copy(cmd+4,bytes,n);
    return emit(q,link,1,cmd,n+4,bound,0,serial);
}
static int request(struct bt_l2cap *q,struct bt_l2cap_channel *c,unsigned code,const uint8_t *p,unsigned n)
{
    unsigned li=link_index(q,c->link);if(li==q->acl->link_count)return -1;
    unsigned id=q->links[li].next_id;
    /* An ID is reused only after the complete sequential identifier rotation.
     * Do not reuse it on the same CID: a response carries no host generation. */
    if(c->used_ids[id/8]&(1u<<(id%8)))return BT_L2CAP_EXHAUSTED;
    if(q->links[li].rotation_broken && (q->links[li].local_used[id/8]&(1u<<(id%8))))return BT_L2CAP_EXHAUSTED;
    for(unsigned i=0;i<q->channel_count;++i)if(q->channels[i].link==c->link && q->channels[i].request_id==id)return 0;
    struct bt_l2cap_pdu *tx=bt_l2cap_tx_pdus(q);
    const unsigned tx_count=bt_l2cap_tx_count(q);
    for(unsigned i=0;i<tx_count;++i)if(tx[i].state!=BT_L2CAP_FREE &&
        tx[i].link==c->link && tx[i].request_id==id)return 0;
    uint64_t serial,bound;if(transport_deadline(q,&bound)!=1)return -1;
    int r=command(q,c->link,code,id,p,n,bound,&serial);
    if(r==1) {
        q->links[li].next_id=id==255 ? 1 : id+1;c->request_reused=!!(q->links[li].local_used[id/8]&(1u<<(id%8)));
        q->links[li].local_used[id/8]|=(uint8_t)(1u<<(id%8));c->used_ids[id/8]|=(uint8_t)(1u<<(id%8));
        c->request_code=code;c->request_id=id;c->timer=BT_L2CAP_TIMER_NONE;
        c->request_serial=serial;c->request_sent=0;c->request_after=0;
        struct bt_l2cap_pdu *out=pdu(tx,tx_count,serial);out->channel=c->generation;out->request_id=id;
    }
    return r;
}
static int configure(struct bt_l2cap *q,struct bt_l2cap_channel *c,unsigned empty)
{
    uint8_t bytes[8]={0};put16(bytes,c->remote_cid);
    bytes[4]=1;bytes[5]=2;put16(bytes+6,c->local_mtu);
    int r=request(q,c,4,bytes,empty ? 4 : 8);
    if(r==1)c->need_config=0;return r;
}
static int disconnect(struct bt_l2cap *q,struct bt_l2cap_channel *c)
{
    uint8_t bytes[4];put16(bytes,c->remote_cid);put16(bytes+2,c->local_cid);
    int r=request(q,c,6,bytes,4);if(r==1)c->state=BT_L2CAP_DISCONNECTING;return r;
}
static int initialize(struct bt_l2cap *q,struct bt_acl *a,uint16_t mtu,uint64_t timeout,uint64_t ertx,
                  int (*authorize)(void *,uint64_t,uint16_t,unsigned),void *context,const struct bt_h4_binding *bootstrap,
                  struct bt_l2cap_link *links,struct bt_l2cap_channel *channels,unsigned count,
                  struct bt_l2cap_pdu *tx_pool,unsigned tx_count)
{
    if(!q || !a || !a->hci || a->hci->self!=a->hci || a->hci->acl_owner!=a || a->l2cap_owner ||
       q->state!=BT_L2CAP_OFF || a->state!=BT_ACL_ACTIVE || !authorize ||
       mtu<48 || mtu>BT_L2CAP_MTU || timeout<1000000 || timeout>60000000 || ertx<60000000 || ertx>300000000 ||
       !bt_acl_lower_disjoint(a,q,sizeof(*q)))return -1;
    if((tx_pool != NULL) != (tx_count != 0))return -1;
    if(tx_pool && tx_count < BT_L2CAP_PDUS)return -1;
    size_t link_bytes=a->link_count*sizeof(*links),channel_bytes=count*sizeof(*channels);
    size_t tx_bytes=(size_t)tx_count*sizeof(*tx_pool);
    if(!count||count>=BT_L2CAP_DYNAMIC_CIDS||!bt_classic_span(links,a->link_count,struct bt_l2cap_link)||
       !bt_classic_span(channels,count,struct bt_l2cap_channel)||
       !bt_range_disjoint(q,sizeof(*q),links,link_bytes)||!bt_range_disjoint(q,sizeof(*q),channels,channel_bytes)||
       !bt_range_disjoint(links,link_bytes,channels,channel_bytes)||
       !bt_acl_lower_disjoint(a,links,link_bytes)||!bt_acl_lower_disjoint(a,channels,channel_bytes))return -1;
    if(tx_pool && (!bt_classic_span(tx_pool,tx_count,struct bt_l2cap_pdu) ||
       !bt_range_disjoint(q,sizeof(*q),tx_pool,tx_bytes) ||
       !bt_range_disjoint(links,link_bytes,tx_pool,tx_bytes) ||
       !bt_range_disjoint(channels,channel_bytes,tx_pool,tx_bytes) ||
       !bt_acl_lower_disjoint(a,tx_pool,tx_bytes)))return -1;
    if(bootstrap&&(bootstrap!=&a->hci->transport.binding||!bootstrap->firmware_generation||
        !bootstrap->uart_generation||SS_STACK_LOAD(bt_h4_binding.current, bootstrap->current)(bootstrap->context,bootstrap->firmware_generation,bootstrap->uart_generation)!=1))return -1;
    for(unsigned i=0;i<BT_ACL_TX_SLOTS;++i)if(a->packets[i].state!=BT_ACL_TX_FREE)return -1;
    if(!bootstrap)for(unsigned i=0;i<a->hci->transport.count;++i){
        const struct bt_h4_record *r=&a->hci->transport.records[i];
        if(r->owner!=BT_H4_FREE&&r->type==2)return -1;
    }
    if((!bootstrap&&(a->hci->transport.staged || a->hci->transport.assembling!=a->hci->transport.count)) ||
       a->hci->command!=BT_HCI_IDLE)return -1;
    for(unsigned i=0;i<a->link_count;++i)if(a->links[i].state!=BT_ACL_UNUSED &&
       a->links[i].state!=BT_ACL_CONNECTED && a->links[i].state!=BT_ACL_CLOSED)return -1;
    *q=(struct bt_l2cap){.acl=a,.links=links,.channels=channels,.channel_count=count,
        .tx_pool=tx_pool,.tx_count=tx_pool ? tx_count : BT_L2CAP_PDUS,
        .timeout_us=timeout,.ertx_us=ertx,.local_mtu=mtu,.next_channel=1,.next_cid=0x40,
        .authorize=authorize,.context=context,.next_serial=1,.state=BT_L2CAP_ACTIVE};
    for(unsigned i=0;i<a->link_count;++i)links[i]=(struct bt_l2cap_link){.next_id=1,.assembling=BT_L2CAP_PDUS};
    for(unsigned i=0;i<count;++i)channels[i]=(struct bt_l2cap_channel){0};
    for(unsigned i=0;i<tx_count;++i)tx_pool[i]=(struct bt_l2cap_pdu){0};
    a->l2cap_owner=q;return 1;
}
int bt_l2cap_init(struct bt_l2cap *q,struct bt_acl *a,uint16_t mtu,uint64_t timeout,uint64_t ertx,
                  int (*authorize)(void *,uint64_t,uint16_t,unsigned),void *context,
                  struct bt_l2cap_link *links,struct bt_l2cap_channel *channels,unsigned count)
{return initialize(q,a,mtu,timeout,ertx,authorize,context,NULL,links,channels,count,NULL,0);}
int bt_l2cap_init_with_tx(struct bt_l2cap *q,struct bt_acl *a,uint16_t mtu,uint64_t timeout,uint64_t ertx,
                          int (*authorize)(void *,uint64_t,uint16_t,unsigned),void *context,
                          struct bt_l2cap_link *links,struct bt_l2cap_channel *channels,unsigned count,
                          struct bt_l2cap_pdu *tx_pool,unsigned tx_count)
{return initialize(q,a,mtu,timeout,ertx,authorize,context,NULL,links,channels,count,tx_pool,tx_count);}
int bt_l2cap_init_bootstrap(struct bt_l2cap *q,struct bt_acl *a,uint16_t mtu,uint64_t timeout,uint64_t ertx,
                  int (*authorize)(void *,uint64_t,uint16_t,unsigned),void *context,const struct bt_h4_binding *binding,
                  struct bt_l2cap_link *links,struct bt_l2cap_channel *channels,unsigned count)
{return binding?initialize(q,a,mtu,timeout,ertx,authorize,context,binding,links,channels,count,NULL,0):-1;}
/* After a channel took next_cid and next_channel: the next of each. CIDs go round, past those still in use: there are
 * fewer channel records than CIDs (initialize). */
static void channel_taken(struct bt_l2cap *q)
{
    ++q->next_channel;
    unsigned used;
    do {
        q->next_cid=q->next_cid==0xffff ? 0x40 : q->next_cid+1;used=0;
        for(unsigned i=0;i<q->channel_count;++i)
            if(q->channels[i].state!=BT_L2CAP_UNUSED && q->channels[i].local_cid==q->next_cid)used=1;
    } while(used);
}
int bt_l2cap_open_with_mtu(struct bt_l2cap *q,uint64_t link,uint16_t psm,uint16_t receive_mtu,
                          uint64_t bound,uint64_t *identity)
{
    if(!q || q->state!=BT_L2CAP_ACTIVE || !identity || !outside(q,identity,sizeof(*identity)) ||
       receive_mtu<48 || receive_mtu>BT_L2CAP_MTU ||
       !live(q,link) || !(psm&1) || (psm&0x100) || bound<=q->acl->hci->transport.now)return -1;
    unsigned slot=q->channel_count;
    if(q->next_channel==UINT64_MAX)return BT_L2CAP_EXHAUSTED;
    for(unsigned i=0;i<q->channel_count;++i)if(q->channels[i].state==BT_L2CAP_UNUSED){slot=i;break;}
    if(slot==q->channel_count)return BT_L2CAP_EXHAUSTED;
    if(!free_pdu(bt_l2cap_tx_pdus(q),bt_l2cap_tx_count(q)))return 0;
    if(SS_STACK_LOAD(bt_l2cap.authorize, q->authorize)(q->context,link,psm,0)!=1)return -1;
    struct bt_l2cap_channel c={.generation=q->next_channel,.link=link,.deadline=bound,.local_cid=(uint16_t)q->next_cid,
        .psm=psm,.local_mtu=receive_mtu,.remote_mtu=672,.state=BT_L2CAP_CONNECTING};
    uint8_t bytes[4];put16(bytes,psm);put16(bytes+2,c.local_cid);
    int r=request(q,&c,2,bytes,4);
    if(r==1){q->channels[slot]=c;*identity=c.generation;channel_taken(q);}return r;
}
int bt_l2cap_open(struct bt_l2cap *q,uint64_t link,uint16_t psm,uint64_t bound,uint64_t *identity)
{return q ? bt_l2cap_open_with_mtu(q,link,psm,q->local_mtu,bound,identity) : -1;}
int bt_l2cap_close(struct bt_l2cap *q,uint64_t identity,uint64_t bound)
{
    if(!q || q->state!=BT_L2CAP_ACTIVE || bound<=q->acl->hci->transport.now)return -1;
    struct bt_l2cap_channel *c=owned_channel(q,identity);
    if(!c || c->state!=BT_L2CAP_OPEN || !live(q,c->link))return -1;
    uint64_t old=c->deadline;c->deadline=bound;int r=disconnect(q,c);if(r!=1)c->deadline=old;return r;
}
int bt_l2cap_send(struct bt_l2cap *q,uint64_t identity,const uint8_t *p,size_t n,uint64_t bound,uint64_t *serial)
{
    if(!q || q->state!=BT_L2CAP_ACTIVE || !serial || !outside(q,serial,sizeof(*serial)) ||
       !outside(q,p,n) || !bt_range_disjoint_empty(p,n,serial,sizeof(*serial)) || n>BT_L2CAP_MTU ||
       bound<=q->acl->hci->transport.now)return -1;
    struct bt_l2cap_channel *c=owned_channel(q,identity);
    if(!c || c->state!=BT_L2CAP_OPEN || !live(q,c->link) || n>c->remote_mtu)return -1;
    int result=emit(q,c->link,c->remote_cid,p,n,bound,1,serial);
    if(result==1)pdu(bt_l2cap_tx_pdus(q),bt_l2cap_tx_count(q),*serial)->channel=c->generation;return result;
}
int bt_l2cap_release_channel(struct bt_l2cap *q,uint64_t identity)
{
    if(!q || q->state!=BT_L2CAP_ACTIVE)return -1;
    struct bt_l2cap_channel *c=owned_channel(q,identity);
    if(!c || c->state!=BT_L2CAP_CLOSED || c->completion!=BT_L2CAP_CONFIRMED)return -1;
    unsigned li=link_index(q,c->link);
    if(li==q->acl->link_count || q->links[li].assembling!=BT_L2CAP_PDUS)return 0;
    struct bt_l2cap_pdu *tx=bt_l2cap_tx_pdus(q);
    const unsigned tx_count=bt_l2cap_tx_count(q);
    for(unsigned i=0;i<tx_count;++i)if(tx[i].state!=BT_L2CAP_FREE && tx[i].channel==identity)return 0;
    for(unsigned i=0;i<BT_L2CAP_PDUS;++i)if(q->rx[i].state!=BT_L2CAP_FREE && q->rx[i].channel==identity)return 0;
    *c=(struct bt_l2cap_channel){0};return 1;
}
int bt_l2cap_retire_link(struct bt_l2cap *q,uint64_t generation)
{
    if(!q || q->state!=BT_L2CAP_ACTIVE)return -1;
    const unsigned li=link_index(q,generation);
    if(li==q->acl->link_count)return -1;
    const enum bt_acl_link_state state=q->acl->links[li].state;
    if(state!=BT_ACL_CLOSED && state!=BT_ACL_WAIT_REQUEST)return -1;
    for(unsigned i=0;i<q->channel_count;++i)if(q->channels[i].state!=BT_L2CAP_UNUSED && q->channels[i].link==generation)return 0;
    const struct bt_l2cap_pdu *tx=bt_l2cap_tx_pdus(q);
    const unsigned tx_count=bt_l2cap_tx_count(q);
    for(unsigned i=0;i<tx_count;++i)if(tx[i].state!=BT_L2CAP_FREE && tx[i].link==generation)return 0;
    for(unsigned i=0;i<BT_L2CAP_PDUS;++i)if(q->rx[i].state!=BT_L2CAP_FREE && q->rx[i].link==generation)return 0;
    if(q->links[li].assembling!=BT_L2CAP_PDUS)return 0;
    const int retired=bt_acl_retire(q->acl,generation);
    /* The next link in this slot starts its own identifier rotation and request cache. */
    if(retired==1)q->links[li]=(struct bt_l2cap_link){.next_id=1,.assembling=BT_L2CAP_PDUS};
    return retired;
}
/* Parse complete TLVs before updating either direction's negotiated MTU.
 * Mandatory unknown options are echoed; hints are ignored. */
static int options(const uint8_t *p,unsigned n,unsigned *mtu,uint8_t *reply,unsigned *reply_n)
{
    unsigned result=0,seen=0,unacceptable=0,unknown=0;*reply_n=0;
    for(unsigned at=0;at<n;) {
        if(n-at<2 || p[at+1]>n-at-2)return -1;
        unsigned type=p[at]&0x7f,len=p[at+1],flag=type<8 ? 1u<<type : 0;
        if((flag && (seen&flag)) || ((type==1 || type==2) && len!=2) || (type==4 && len!=9))return -1;
        seen|=flag;at+=len+2;
    }
    seen=0;
    for(unsigned at=0;at<n;) {
        if(n-at<2 || p[at+1]>n-at-2)return -1;
        unsigned type=p[at]&0x7f,len=p[at+1],size=len+2;
        unsigned flag=type<8 ? 1u<<type : 0;
        if(flag && (seen&flag))return -1;seen|=flag;
        if(type==1) {
            if(len!=2)return -1;
            unsigned value=get16(p+at+2);
            if(value<48) {result=1;unacceptable=1;if(*reply_n+4>38){*reply_n=0;return 2;}
                reply[(*reply_n)++]=1;reply[(*reply_n)++]=2;put16(reply+*reply_n,48);*reply_n+=2;}
            else *mtu=value;
        } else if(type==4) {
            if(len!=9)return -1;
            if(p[at+2]) {result=1;unacceptable=1;if(*reply_n+11>38){*reply_n=0;return 2;}
                reply[(*reply_n)++]=4;reply[(*reply_n)++]=9;
                for(unsigned j=0;j<9;++j)reply[(*reply_n)++]=0;}
        } else if(type==2) {
            if(len!=2)return -1;
            if(get16(p+at+2)!=0xffff) {result=1;unacceptable=1;if(*reply_n+4>38){*reply_n=0;return 2;}
                reply[(*reply_n)++]=2;reply[(*reply_n)++]=2;put16(reply+*reply_n,0xffff);*reply_n+=2;}
        } else if(!(p[at]&0x80)) {
            if(*reply_n+size>38){*reply_n=0;return 2;}
            copy(reply+*reply_n,p+at,size);*reply_n+=size;result=3;unknown=1;
        }
        at+=size;
    }
    if(unknown && unacceptable){*reply_n=0;return 2;}
    return (int)result;
}
static void ready(struct bt_l2cap_channel *c)
{if(c->state==BT_L2CAP_CONFIGURING && c->input_done && c->output_done)c->state=BT_L2CAP_OPEN;}
static int start_timer(struct bt_l2cap *q,struct bt_l2cap_channel *c,enum bt_l2cap_timer timer)
{
    uint64_t now=q->acl->hci->transport.now,interval=timer==BT_L2CAP_RTX ? q->timeout_us : q->ertx_us;
    if(!a733_deadline_after(now,interval,&c->timer_deadline))return fault(q,BT_L2CAP_TIMEOUT);
    c->timer=timer;return 1;
}
static int pending_response(struct bt_l2cap *q,struct bt_l2cap_channel *c)
{
    /* Repeated Pending cannot extend an already-running ERTX indefinitely. */
    return c->timer==BT_L2CAP_ERTX ? 1 : start_timer(q,c,BT_L2CAP_ERTX);
}
static int response(struct bt_l2cap *q,struct bt_l2cap_pdu *rx,const uint8_t *cmd,unsigned n)
{
    unsigned code=cmd[0],id=cmd[1];const uint8_t *p=cmd+4;
    struct bt_l2cap_channel *c=0;
    for(unsigned i=0;i<q->channel_count;++i)if(waiting(&q->channels[i]) && q->channels[i].link==rx->link &&
       q->channels[i].request_id==id && q->channels[i].request_sent &&
       rx->first_record>q->channels[i].request_after){c=&q->channels[i];break;}
    if(!c)return 1; /* Invalid, duplicate or late identifier: silently discard. */
    if(code==1) {if(c->request_reused)return PEER;
        if(n<2)return PEER;c->result=get16(p);
        if(c->request_code==6)return PEER;
        c->timer=BT_L2CAP_TIMER_NONE;
        if(c->remote_cid) {int r=disconnect(q,c);return r<0 ? fault(q,BT_L2CAP_CAPACITY) : r;}
        confirmed(c);return 1;}
    if(code!=c->request_code+1)return 1;
    if(code==3) {
        if(n!=8)return PEER;
        if(c->state!=BT_L2CAP_CONNECTING)return 1;
        unsigned result=get16(p+4);
        /* Non-success endpoints may be invalid (Core Vol3A4.3). A reused
         * identifier then has no endpoint with which to exclude an old reply. */
        if(result && c->request_reused)return PEER;
        if(result==1)return pending_response(q,c);
        if(result){c->result=(uint16_t)result;confirmed(c);return 1;}
        if(get16(p+2)!=c->local_cid)return 1;
        unsigned remote=get16(p);if(remote<0x40 || get16(p+6))return PEER;
        for(unsigned i=0;i<q->channel_count;++i)if(q->channels[i].state!=BT_L2CAP_UNUSED &&
           q->channels[i].link==c->link && q->channels[i].remote_cid==remote)return PEER;
        c->remote_cid=(uint16_t)remote;c->state=BT_L2CAP_CONFIGURING;c->request_id=0;c->timer=BT_L2CAP_TIMER_NONE;c->need_config=1;return 1;
    }
    if(code==5) {
        if(n<6 || (get16(p+2)&~1u))return PEER;
        if(get16(p)!=c->local_cid || c->state!=BT_L2CAP_CONFIGURING)return 1;
        unsigned result=get16(p+4),mtu=c->local_mtu,outn;uint8_t out[BT_L2CAP_SIGNAL_MTU];
        int parsed=options(p+6,n-6,&mtu,out,&outn);
        if(parsed<0 || (result==0 && parsed))return PEER;
        if(result==4)return pending_response(q,c);
        c->timer=BT_L2CAP_TIMER_NONE;
        if(result==0 && mtu<=c->local_mtu && mtu>=48) {
            c->local_mtu=(uint16_t)mtu;
            if(get16(p+2)&1) {c->need_config=2;c->request_id=0;c->timer=BT_L2CAP_TIMER_NONE;return 1;}
            c->input_done=1;c->request_id=0;c->timer=BT_L2CAP_TIMER_NONE;ready(c);return 1;
        }
        c->result=(uint16_t)result;
        if(result==1 && mtu>=48 && mtu<=c->local_mtu && c->config_retries<2) {
            ++c->config_retries;c->local_mtu=(uint16_t)mtu;c->need_config=1;c->request_id=0;c->timer=BT_L2CAP_TIMER_NONE;return 1;
        }
        int r=disconnect(q,c);return r<0 ? fault(q,BT_L2CAP_CAPACITY) : r;
    }
    if(code==7) {
        if(n!=4)return PEER;
        if(get16(p)!=c->remote_cid || get16(p+2)!=c->local_cid ||
           c->state!=BT_L2CAP_DISCONNECTING)return 1;
        confirmed(c);return 1;
    }
    return 1;
}
static unsigned reject(uint8_t *reply,unsigned id,unsigned reason,unsigned local,unsigned remote)
{
    reply[0]=1;reply[1]=(uint8_t)id;unsigned n=reason==2 ? 6 : reason==1 ? 4 : 2;
    put16(reply+2,n);put16(reply+4,reason);
    if(reason==1)put16(reply+6,BT_L2CAP_SIGNAL_MTU);
    if(reason==2){put16(reply+6,local);put16(reply+8,remote);}return n+4;
}
static int peer_request(struct bt_l2cap *q,struct bt_l2cap_pdu *rx,const uint8_t *cmd,unsigned n)
{
    unsigned li=link_index(q,rx->link);if(li==q->acl->link_count)return fault(q,BT_L2CAP_OWNERSHIP);
    struct bt_l2cap_link *const peer=&q->links[li];
    /* A repeated request gets its saved response. The same identifier on another request starts a new one, whether or
     * not the peer used all the others first (Core Vol 3 Part A 4 asks that of it). */
    for(unsigned i=0;i<BT_L2CAP_RECENT_REQUESTS;++i) {
        struct bt_l2cap_request *const seen=&peer->requests[i];
        if(!seen->length || seen->request[1]!=cmd[1])continue;
        if(seen->length!=n+4 || !equal(seen->request,cmd,n+4)){seen->length=0;continue;}
        if(pdu(bt_l2cap_tx_pdus(q),bt_l2cap_tx_count(q),seen->reply_serial))return 1;
        uint64_t bound;if(transport_deadline(q,&bound)!=1)return -1;
        int result=emit(q,rx->link,1,seen->reply,seen->reply_length,bound,0,&seen->reply_serial);
        if(result==1)pdu(bt_l2cap_tx_pdus(q),bt_l2cap_tx_count(q),seen->reply_serial)->channel=seen->channel;return result;
    }
    if(!free_pdu(bt_l2cap_tx_pdus(q),bt_l2cap_tx_count(q)))return 0;
    unsigned code=cmd[0],id=cmd[1],rn=0;const uint8_t *p=cmd+4;
    uint8_t reply[BT_L2CAP_SIGNAL_MTU]={0};reply[0]=(uint8_t)(code+1);reply[1]=(uint8_t)id;
    struct bt_l2cap_channel *c=0,updated={0};unsigned slot=q->channel_count;
    uint64_t bound;if(transport_deadline(q,&bound)!=1)return -1;
    if(code==2) {
        if(n!=4)return PEER;
        unsigned psm=get16(p),remote=get16(p+2),result=0;
        for(unsigned i=0;i<q->channel_count;++i) {
            if(q->channels[i].state==BT_L2CAP_UNUSED && slot==q->channel_count)slot=i;
            if(q->channels[i].state!=BT_L2CAP_UNUSED && q->channels[i].link==rx->link &&
               q->channels[i].remote_cid==remote)result=7;
        }
        if(remote<0x40)result=6;
        if(!(psm&1) || (psm&0x100))result=2;
        if(!result) {int allow=SS_STACK_LOAD(bt_l2cap.authorize, q->authorize)(q->context,rx->link,(uint16_t)psm,1);
            if(allow!=1)result=allow<0 ? 3 : 2;}
        if(!result && (slot==q->channel_count || q->next_channel==UINT64_MAX))result=4;
        unsigned local=0;
        if(!result) {
            local=q->next_cid;c=&q->channels[slot];updated=(struct bt_l2cap_channel){
                .generation=q->next_channel,.link=rx->link,.deadline=bound,.local_cid=(uint16_t)local,.remote_cid=(uint16_t)remote,
                .psm=(uint16_t)psm,.local_mtu=q->local_mtu,.remote_mtu=672,
                .need_config=1,.state=BT_L2CAP_CONFIGURING};
        }
        put16(reply+4,local);put16(reply+6,remote);put16(reply+8,result);rn=12;
    } else if(code==4) {
        if(n<4 || (get16(p+2)&~1u))return PEER;
        c=channel(q,get16(p),rx->link);
        if(!c || (c->state!=BT_L2CAP_CONFIGURING && c->state!=BT_L2CAP_OPEN)) {
            rn=reject(reply,id,2,get16(p),c ? c->remote_cid : 0);c=0;
        } else {
            updated=*c;unsigned options_n=n-4,flags=get16(p+2),outn=0,result=0;
            put16(reply+4,c->remote_cid);put16(reply+6,flags);rn=10;
            if(options_n>sizeof(updated.config)-updated.config_length) {
                result=2;updated.config_length=0;
            } else {
                copy(updated.config+updated.config_length,p+4,options_n);updated.config_length+=options_n;
                /* Each fragment must contain complete options. */
                unsigned ignored=c->remote_mtu;uint8_t temporary[BT_L2CAP_SIGNAL_MTU];unsigned tempn;
                if(options(p+4,options_n,&ignored,temporary,&tempn)<0)return PEER;
                if(!(flags&1)) {
                    unsigned mtu=c->remote_mtu;
                    int parsed=options(updated.config,updated.config_length,&mtu,reply+10,&outn);
                    if(parsed<0)return PEER;result=(unsigned)parsed;
                    updated.config_length=0;
                    if(!result){updated.remote_mtu=(uint16_t)mtu;updated.output_done=0;}
                }
            }
            put16(reply+8,result);rn+=outn;ready(&updated);
        }
    } else if(code==6) {
        if(n!=4)return PEER;
        c=channel(q,get16(p),rx->link);
        if(!c || c->remote_cid!=get16(p+2) || c->state==BT_L2CAP_CLOSED) {
            rn=reject(reply,id,2,get16(p),get16(p+2));c=0;
        } else {copy(reply+4,p,4);rn=8;updated=*c;confirmed(&updated);}
    } else if(code==8) {unsigned echoed=n<=44 ? n : 0;copy(reply+4,p,echoed);rn=echoed+4;}
    else if(code==10) {
        if(n!=2)return PEER;
        unsigned type=get16(p);put16(reply+4,type);
        if(type==2){rn=12;reply[8]=0x80;}
        else if(type==3){rn=16;reply[8]=2;}
        else {rn=8;put16(reply+6,1);}
    } else rn=reject(reply,id,0,0,0);
    put16(reply+2,rn-4);
    uint64_t serial;int r=emit(q,rx->link,1,reply,rn,bound,0,&serial);
    if(r!=1)return r;
    if(c) {
        if(code==4 && !(get16(p+2)&1) && !get16(reply+8))updated.output_serial=serial;
        *c=updated;pdu(bt_l2cap_tx_pdus(q),bt_l2cap_tx_count(q),serial)->channel=c->generation;
        if(code==2)channel_taken(q);
    }
    struct bt_l2cap_request *const saved=&peer->requests[peer->next_request];
    peer->next_request=(peer->next_request+1)%BT_L2CAP_RECENT_REQUESTS;
    saved->channel=c ? c->generation : 0;saved->reply_serial=serial;saved->length=n+4;saved->reply_length=rn;
    copy(saved->request,cmd,n+4);copy(saved->reply,reply,rn);return 1;
}
static int response_code(unsigned code)
{return code==1 || code==3 || code==5 || code==7 || code==9 || code==11 ||
        code==0x13 || code==0x15 || code==0x18 || code==0x1a;}
static void signal_fault_header(struct bt_l2cap *q,unsigned code)
{
    /* Core 5.4 Vol 3 Part A §4. Only the defined command code, with no
     * transaction identifier, channel identifiers or command body. */
    q->fault_header=code>=1 && code<=0x1a ? (uint8_t)code : 0;
}
static int signal(struct bt_l2cap *q,struct bt_l2cap_pdu *r)
{
    if(r->cursor==4) {
        /* Validate the entire bounded command list before processing its first
         * command. No partially parsed options/lengths reach channel state. */
        for(size_t at=4;at<r->length;) {
            if(r->length-at<4)return PEER;
            if(get16(r->bytes+at+2)>r->length-at-4) {
                signal_fault_header(q,r->bytes[at]);
                return PEER;
            }
            at+=4+get16(r->bytes+at+2);
        }
        if(r->length-4>BT_L2CAP_SIGNAL_MTU) {
            for(size_t at=4;at<r->length;at+=4+get16(r->bytes+at+2)) {
                if(r->bytes[at+1] && !response_code(r->bytes[at])) {
                    uint8_t reply[10];unsigned n=reject(reply,r->bytes[at+1],1,0,0);
                    uint64_t bound;if(transport_deadline(q,&bound)!=1)return -1;
                    int result=emit(q,r->link,1,reply,n,bound,0,0);if(result!=1)return result;break;
                }
            }
            r->state=BT_L2CAP_FREE;return 1;
        }
    }
    if(r->cursor==r->length){r->state=BT_L2CAP_FREE;return 1;}
    const uint8_t *cmd=r->bytes+r->cursor;unsigned n=get16(cmd+2);
    int result=1;
    if(cmd[1])result=response_code(cmd[0]) ? response(q,r,cmd,n) : peer_request(q,r,cmd,n);
    if(result==1){r->cursor+=n+4;if(r->cursor==r->length)r->state=BT_L2CAP_FREE;}
    else if(result<0)signal_fault_header(q,cmd[0]);
    return result;
}
static int receive_acl(struct bt_l2cap *q,const struct bt_h4_record *record)
{
    const uint8_t *p=record->storage.bytes;unsigned flags=get16(p),h=flags&0xfff,pb=(flags>>12)&3;
    size_t n=get16(p+2);unsigned li=q->acl->link_count;
    if((flags&0xc000) || (pb!=1 && pb!=2) || n!=record->length-4)return fault(q,BT_L2CAP_PROTOCOL);
    for(unsigned i=0;i<q->acl->link_count;++i)if(q->acl->links[i].handle==h &&
       q->acl->links[i].state==BT_ACL_CONNECTED && !q->acl->links[i].flush_seen){li=i;break;}
    if(li==q->acl->link_count) {
        /* Peer data may precede Disconnection Complete after a local Disconnect, and the
         * link layer may have read past the peer's own disconnection or a flush already.
         * The link's channels are quarantined or closed, so discard the frame and
         * any partial PDU; a later continuation on a restored link then faults. */
        for(unsigned i=0;i<q->acl->link_count;++i)if(q->acl->links[i].handle_valid && q->acl->links[i].handle==h &&
           q->acl->links[i].state>=BT_ACL_CONNECTED && q->acl->links[i].state<=BT_ACL_CLOSED) {
            if(q->links[i].assembling!=BT_L2CAP_PDUS){q->rx[q->links[i].assembling].state=BT_L2CAP_FREE;q->links[i].assembling=BT_L2CAP_PDUS;}
            return bt_acl_receive_release(q->acl,record->serial)==1 ? 1 : fault(q,BT_L2CAP_LOWER);
        }
        /* A handle no link has any more: an LE link's, or a Classic one's, that ended as this data was on its way. */
        return bt_acl_receive_release(q->acl,record->serial)==1 ? 1 : fault(q,BT_L2CAP_LOWER);
    }
    if(!n || q->links[li].broken)return bt_acl_receive_release(q->acl,record->serial);
    struct bt_l2cap_pdu *r;
    if(pb==2) {
        if(q->links[li].assembling!=BT_L2CAP_PDUS)return PEER;
        r=free_pdu(q->rx,BT_L2CAP_PDUS);if(!r)return 0;
        uint64_t bound;if(deadline(q,&bound)!=1)return -1;
        if(q->next_serial==UINT64_MAX)return fault(q,BT_L2CAP_CAPACITY);
        *r=(struct bt_l2cap_pdu){.serial=q->next_serial++,.link=q->acl->links[li].generation,
            .deadline=bound,.first_record=record->serial,.state=BT_L2CAP_PARTIAL};
        q->links[li].assembling=(unsigned)(r-q->rx);
    } else {
        if(q->links[li].assembling==BT_L2CAP_PDUS)return PEER;
        r=&q->rx[q->links[li].assembling];
    }
    if(n>sizeof(r->bytes)-r->length)return PEER;
    copy(r->bytes+r->length,p+4,n);r->length+=n;
    if(r->length>=2) {
        size_t expected=(size_t)get16(r->bytes)+4;
        if(expected>sizeof(r->bytes) || r->length>expected)return PEER;
        if(r->length==expected) {
            r->cid=get16(r->bytes+2);q->links[li].assembling=BT_L2CAP_PDUS;
            if(r->cid==1){r->state=BT_L2CAP_SIGNAL;r->cursor=4;}
            else {
                struct bt_l2cap_channel *c=channel(q,r->cid,r->link);
                if(!c || c->state!=BT_L2CAP_OPEN)r->state=BT_L2CAP_FREE;
                else if(r->length-4>c->local_mtu)return PEER;
                else {r->state=BT_L2CAP_RECEIVED;r->channel=c->generation;}
            }
        }
    }
    return bt_acl_receive_release(q->acl,record->serial)==1 ? 1 : fault(q,BT_L2CAP_LOWER);
}
static int lower_results(struct bt_l2cap *q)
{
    struct bt_l2cap_pdu *tx=bt_l2cap_tx_pdus(q);
    const unsigned tx_count=bt_l2cap_tx_count(q);
    /* Inspect submission progress without releasing the lower owner early. */
    for(unsigned i=0;i<BT_ACL_TX_SLOTS;++i)if(q->fragments[i].acl_serial) {
        struct bt_l2cap_fragment *f=&q->fragments[i];struct bt_l2cap_pdu *p=pdu(tx,tx_count,f->pdu_serial);
        if(!p)return fault(q,BT_L2CAP_OWNERSHIP);
        for(unsigned j=0;j<BT_ACL_TX_SLOTS;++j)if(q->acl->packets[j].serial==f->acl_serial &&
            q->acl->packets[j].state!=BT_ACL_TX_FREE) {
            enum bt_acl_tx_state state=q->acl->packets[j].state;
            if(!f->accepted && (state==BT_ACL_SENT || state==BT_ACL_CREDIT_RETIRED || state==BT_ACL_FLUSHED)) {
                p->accepted+=f->length;f->accepted=1;
                if(p->accepted==p->length) {
                    p->accepted_after=q->acl->hci->transport.next_serial-1;
                    p->accepted_at=q->acl->hci->transport.now;
                }
                if(p->accepted==p->length)for(unsigned k=0;k<q->channel_count;++k) {
                    if(q->channels[k].request_serial==p->serial && waiting(&q->channels[k])) {
                        q->channels[k].request_sent=1;
                        q->channels[k].request_after=q->acl->hci->transport.next_serial-1;
                        if(start_timer(q,&q->channels[k],BT_L2CAP_RTX)!=1)return -1;
                    }
                    if(q->channels[k].output_serial==p->serial) {
                        q->channels[k].output_done=1;ready(&q->channels[k]);
                    }
                }
            }
            break;
        }
    }
    for(const struct bt_acl_packet *done;(done=bt_acl_result(q->acl));) {
        struct bt_l2cap_fragment *f=0;
        for(unsigned i=0;i<BT_ACL_TX_SLOTS;++i)if(q->fragments[i].acl_serial==done->serial){f=&q->fragments[i];break;}
        if(!f)return fault(q,BT_L2CAP_OWNERSHIP);
        struct bt_l2cap_pdu *p=pdu(tx,tx_count,f->pdu_serial);if(!p || !p->leases)return fault(q,BT_L2CAP_OWNERSHIP);
        if(done->state!=BT_ACL_CREDIT_RETIRED || done->uncertain)p->failed=1;
        if(bt_acl_release(q->acl,done->serial)!=1)return fault(q,BT_L2CAP_LOWER);
        --p->leases;f->acl_serial=0;
    }
    for(unsigned i=0;i<tx_count;++i) {
        struct bt_l2cap_pdu *p=&tx[i];if(p->state!=BT_L2CAP_TRANSMITTING)continue;
        if(!live(q,p->link)) {p->failed=1;p->cursor=p->length;}
        if(p->application)for(unsigned k=0;k<q->channel_count;++k) {
            const struct bt_l2cap_channel *c=&q->channels[k];
            if(c->generation==p->channel && c->state!=BT_L2CAP_OPEN) {
                p->failed=1;if(!p->cursor)p->cursor=p->length;
            }
        }
        if(p->cursor==p->length && !p->leases) {
            if(p->application)p->state=p->failed ? BT_L2CAP_FAILED : BT_L2CAP_COMPLETED;
            /* Signalling that its link's end cut off has nobody left to answer; the step closes that link's channels. */
            else if(p->failed && live(q,p->link))return fault(q,BT_L2CAP_LOWER);
            else p->state=BT_L2CAP_FREE;
        }
    }
    return 1;
}
static int transmit(struct bt_l2cap *q)
{
    struct bt_l2cap_pdu *tx=bt_l2cap_tx_pdus(q);
    const unsigned tx_count=bt_l2cap_tx_count(q);
    for(;;) {
        struct bt_l2cap_pdu *p=0;
        for(unsigned i=0;i<tx_count;++i)if(tx[i].state==BT_L2CAP_TRANSMITTING &&
           tx[i].cursor<tx[i].length && (!p || tx[i].serial<p->serial))p=&tx[i];
        if(!p || !live(q,p->link))return 1;
        if(p->request_id && !p->cursor) {
            struct bt_l2cap_channel *c=owned_channel(q,p->channel);
            unsigned li=link_index(q,p->link);
            if(li==q->acl->link_count)return fault(q,BT_L2CAP_OWNERSHIP);
            if(!c || !waiting(c) || c->request_id!=p->request_id || c->request_serial!=p->serial) {
                /* This ID never reached the lower owner. Do not count its enqueue
                 * as evidence of the complete wire rotation required for reuse. */
                q->links[li].rotation_broken=1;p->state=BT_L2CAP_FREE;continue;
            }
            if(c->request_reused && q->links[li].rotation_broken)return fault(q,BT_L2CAP_CAPACITY);
        }
        if(p->application)for(unsigned k=0;k<q->channel_count;++k) {
            const struct bt_l2cap_channel *c=&q->channels[k];
            if(c->generation==p->channel && c->state!=BT_L2CAP_OPEN) {
                p->failed=1;
                if(!p->cursor){p->cursor=p->length;p->state=BT_L2CAP_FAILED;p=0;break;}
            }
        }
        if(!p)continue;
        struct bt_l2cap_fragment *f=0;
        for(unsigned i=0;i<BT_ACL_TX_SLOTS;++i)if(!q->fragments[i].acl_serial){f=&q->fragments[i];break;}
        if(!f)return 1;
        size_t n=p->length-p->cursor;if(n>q->acl->mtu)n=q->acl->mtu;
        uint64_t serial;int r=bt_acl_submit(q->acl,p->link,p->cursor ? 1 : 2,p->bytes+p->cursor,n,p->deadline,&serial);
        if(r<0)return fault(q,BT_L2CAP_LOWER);
        if(r!=1)return 1;
        *f=(struct bt_l2cap_fragment){.acl_serial=serial,.pdu_serial=p->serial,.length=n};
        p->cursor+=n;++p->leases;
    }
}
int bt_l2cap_step(struct bt_l2cap *q,unsigned budget,uint64_t bound)
{
    if(!q || q->state!=BT_L2CAP_ACTIVE || !bound || !budget || budget>BT_H4_BUDGET)return -1;
    struct bt_l2cap_pdu *tx=bt_l2cap_tx_pdus(q);
    const unsigned tx_count=bt_l2cap_tx_count(q);
    for(unsigned i=0;i<tx_count;++i) {
        if(tx[i].state==BT_L2CAP_TRANSMITTING && bound>tx[i].deadline)bound=tx[i].deadline;
    }
    if(q->acl->hci->transport.now>=bound)
        return step_failure(q,fault(q,BT_L2CAP_TIMEOUT),BT_L2CAP_FAULT_DEADLINE);
    if(bt_acl_step(q->acl,budget,bound)!=1)
        return step_failure(q,fault(q,BT_L2CAP_LOWER),BT_L2CAP_FAULT_ACL);
    /* A partial PDU that its peer never completes, or whose link has ended. */
    for(unsigned i=0;i<BT_L2CAP_PDUS;++i)if(q->rx[i].state==BT_L2CAP_PARTIAL) {
        const unsigned li=link_index(q,q->rx[i].link);
        if(q->acl->hci->transport.now>=q->rx[i].deadline || q->acl->links[li].state==BT_ACL_CLOSED)break_link(q,li);
        else bt_h4_wait(&q->acl->hci->transport,q->rx[i].deadline);
    }
    if(lower_results(q)!=1)return step_failure(q,-1,BT_L2CAP_FAULT_RESULTS);
    for(unsigned i=0;i<q->channel_count;++i) {
        struct bt_l2cap_channel *c=&q->channels[i];if(c->state==BT_L2CAP_UNUSED)continue;
        unsigned li=link_index(q,c->link);
        if(li==q->acl->link_count)
            return step_failure(q,fault(q,BT_L2CAP_OWNERSHIP),BT_L2CAP_FAULT_RESULTS);
        if(q->acl->links[li].state==BT_ACL_CLOSED)confirmed(c);
        else if(!live(q,c->link))quarantine(c,BT_L2CAP_LINK_UNCERTAIN);
        else if(waiting(c)) {
            uint64_t now=q->acl->hci->transport.now;
            if(now>=c->deadline)quarantine(c,BT_L2CAP_CALLER_EXPIRED);
            else if(c->timer!=BT_L2CAP_TIMER_NONE && now>=c->timer_deadline)
                quarantine(c,c->timer==BT_L2CAP_RTX ? BT_L2CAP_RTX_EXPIRED : BT_L2CAP_ERTX_EXPIRED);
            else {
                bt_h4_wait(&q->acl->hci->transport,c->deadline);
                if(c->timer!=BT_L2CAP_TIMER_NONE)bt_h4_wait(&q->acl->hci->transport,c->timer_deadline);
            }
        }
    }
    const struct bt_h4_record *record=0;
    for(unsigned i=0;i<q->acl->hci->transport.count;++i) {
        const struct bt_h4_record *v=&q->acl->hci->transport.records[i];
        if(v->owner==BT_H4_OWNED && v->type==2 && v->serial<=q->acl->seen_record &&
           (!record || v->serial<record->serial))record=v;
    }
    if(record) {
        int result=receive_acl(q,record);
        if(result==PEER) {
            for(unsigned i=0;i<q->acl->link_count;++i)
                if(live(q,q->acl->links[i].generation) && q->acl->links[i].handle==(get16(record->storage.bytes)&0xfff))break_link(q,i);
            result=bt_acl_receive_release(q->acl,record->serial)==1 ? 1 : fault(q,BT_L2CAP_LOWER);
        }
        if(result<0) {
            /* HCI ACL header PB bits describe framing only. */
            q->fault_header=record->length>=4 ? (record->storage.bytes[1]>>4)&3 : UINT8_MAX;
            return step_failure(q,result,BT_L2CAP_FAULT_RECEIVE);
        }
    }
    struct bt_l2cap_pdu *r=0;
    for(unsigned i=0;i<BT_L2CAP_PDUS;++i)if(q->rx[i].state==BT_L2CAP_SIGNAL &&
       (!r || q->rx[i].serial<r->serial))r=&q->rx[i];
    if(r) {int result=signal(q,r);
        if(result==PEER)break_link(q,link_index(q,r->link));
        else if(result<0)return step_failure(q,result,BT_L2CAP_FAULT_SIGNAL);}
    for(unsigned i=0;i<q->channel_count;++i)if(q->channels[i].state==BT_L2CAP_CONFIGURING && q->channels[i].need_config) {
        int result=configure(q,&q->channels[i],q->channels[i].need_config==2);
        if(result<0)return step_failure(q,fault(q,BT_L2CAP_CAPACITY),BT_L2CAP_FAULT_CONFIGURE);
        break;
    }
    const int result=transmit(q);
    return result<0 ? step_failure(q,result,BT_L2CAP_FAULT_TRANSMIT) : result;
}
static const struct bt_l2cap_pdu *oldest(const struct bt_l2cap_pdu *pool,unsigned count,unsigned receive)
{
    const struct bt_l2cap_pdu *p=0;
    for(unsigned i=0;i<count;++i)if((receive ? pool[i].state==BT_L2CAP_RECEIVED :
       pool[i].state==BT_L2CAP_COMPLETED || pool[i].state==BT_L2CAP_FAILED) && (!p || pool[i].serial<p->serial))p=&pool[i];
    return p;
}
const struct bt_l2cap_pdu *bt_l2cap_receive(const struct bt_l2cap *q)
{return q && q->state!=BT_L2CAP_OFF ? oldest(q->rx,BT_L2CAP_PDUS,1) : 0;}
const struct bt_l2cap_pdu *bt_l2cap_result(const struct bt_l2cap *q)
{return q && q->state!=BT_L2CAP_OFF ? oldest(bt_l2cap_tx_pdus_const(q),bt_l2cap_tx_count(q),0) : 0;}
int bt_l2cap_release_receive(struct bt_l2cap *q,uint64_t serial)
{
    if(!q || q->state!=BT_L2CAP_ACTIVE)return -1;
    struct bt_l2cap_pdu *p=pdu(q->rx,BT_L2CAP_PDUS,serial);if(!p || p->state!=BT_L2CAP_RECEIVED)return -1;
    p->state=BT_L2CAP_FREE;return 1;
}
int bt_l2cap_release_result(struct bt_l2cap *q,uint64_t serial)
{
    if(!q || q->state!=BT_L2CAP_ACTIVE)return -1;
    struct bt_l2cap_pdu *p=pdu(bt_l2cap_tx_pdus(q),bt_l2cap_tx_count(q),serial);
    if(!p || (p->state!=BT_L2CAP_COMPLETED && p->state!=BT_L2CAP_FAILED))return -1;
    p->state=BT_L2CAP_FREE;return 1;
}
const struct bt_h4_record *bt_l2cap_other(const struct bt_l2cap *q)
{
    if(!q || q->state==BT_L2CAP_OFF)return 0;const struct bt_h4_record *record=0;
    for(unsigned i=0;i<q->acl->hci->transport.count;++i) {
        const struct bt_h4_record *r=&q->acl->hci->transport.records[i];
        if(r->owner==BT_H4_OWNED && r->type!=2 && r->serial<=q->acl->seen_record &&
           (!record || r->serial<record->serial))record=r;
    }
    return record;
}
int bt_l2cap_release_other(struct bt_l2cap *q,uint64_t serial)
{
    if(!q || q->state!=BT_L2CAP_ACTIVE)return -1;
    for(unsigned i=0;i<q->acl->hci->transport.count;++i) {
        const struct bt_h4_record *r=&q->acl->hci->transport.records[i];
        if(r->serial==serial && r->type!=2 && r->owner==BT_H4_OWNED && r->serial<=q->acl->seen_record)
            return bt_acl_receive_release(q->acl,serial);
    }
    return -1;
}
