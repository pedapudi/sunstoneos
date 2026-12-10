#include "bt_le.h"

/* HCI opcodes and events (Core 5.4 Vol 4 Part E 7). */
#define OP_DISCONNECT 0x0406u
#define OP_SET_FLOW 0x0c31u
#define OP_HOST_BUFFER_SIZE 0x0c33u
#define OP_HOST_COMPLETED 0x0c35u
#define OP_LE_SET_EVENT_MASK 0x2001u
#define OP_LE_READ_BUFFER_SIZE 0x2002u
#define OP_LE_CREATE_CONNECTION 0x200du
#define OP_LE_CREATE_CONNECTION_CANCEL 0x200eu
#define OP_LE_CONNECTION_UPDATE 0x2013u
#define OP_LE_PARAM_REPLY 0x2020u
#define OP_LE_PARAM_NEGATIVE_REPLY 0x2021u
#define EV_DISCONNECTION_COMPLETE 0x05u
#define EV_COMMAND_COMPLETE 0x0eu
#define EV_COMMAND_STATUS 0x0fu
#define EV_COMPLETED_PACKETS 0x13u
#define EV_LE_META 0x3eu
#define LE_CONNECTION_COMPLETE 0x01u
#define LE_CONNECTION_UPDATE_COMPLETE 0x03u
#define LE_REMOTE_PARAM_REQUEST 0x06u
/* The LE events this host handles: Connection Complete, Advertising Report, Connection Update Complete, Read Remote
 * Features Complete, Long Term Key Request (the specification's default, bits 0 to 4) and Remote Connection Parameter
 * Request (bit 5), so that a peer's link-layer request reaches the application (Vol 6 Part B 5.1.7.2). */
#define LE_EVENTS 0x3fu
/* Linux's LE connection defaults (hci_alloc_dev, net/bluetooth/hci_core.c:2480-2485): scan interval and window
 * 0x0060 (60 ms, continuous while initiating). */
#define SCAN_CONNECT 0x0060u
/* Unacceptable Connection Parameters (Vol 1 Part F 2.60), the reason for a rejected link-layer request. */
#define UNACCEPTABLE_PARAMETERS 0x3bu
/* L2CAP LE signalling codes (Vol 3 Part A 4) and the Security Manager's (Vol 3 Part H 3.3). */
#define SIG_COMMAND_REJECT 0x01u
#define SIG_PARAMETER_UPDATE_REQUEST 0x12u
#define SIG_PARAMETER_UPDATE_RESPONSE 0x13u
#define SMP_PAIRING_REQUEST 0x01u
#define SMP_PAIRING_FAILED 0x05u
#define SMP_SECURITY_REQUEST 0x0bu
#define SMP_PAIRING_NOT_SUPPORTED 0x05u
#define ATT_NOTIFICATION 0x1bu
#define ATT_COMMAND 0x40u
/* Setup steps, in order. */
enum { SETUP_BUFFERS = 1, SETUP_HOST_BUFFERS, SETUP_FLOW, SETUP_EVENTS, SETUP_DONE };
#ifdef BT_LE_HOST_BUFFER_PROBE
/* A diagnostic build only (docs/designs/bluetooth-le-api.md, "A full ring"): the controller refused Host Buffer Size
 * (251, 0, 1, 0) with 0x11. Three parameter sets, each with its own hypothesis, go in one run, each answered by its own
 * Command Complete: (a) the synchronous fields as the controller's own SCO buffers, 255 bytes x 4; (b) two ACL packets
 * instead of one; (c) Zephyr v4.2.1's values for a host-only build with SMP and one connection (CONFIG_BT_BUF_ACL_RX_SIZE
 * 69; BT_BUF_HCI_ACL_RX_COUNT = 10 event buffers + 2 ACL - 1 - 1 = 10). The first accepted set is sent again so that it is
 * the one in force, then Set Controller To Host Flow Control. The setup then ends with a fault whose detail holds the
 * four statuses, a in bits 24 to 31, b, c, and flow control in bits 0 to 7 (0xff when not sent). */
static const uint8_t probe_sets[3][7]={{251,0,255,1,0,4,0},{251,0,0,2,0,0,0},{69,0,0,10,0,0,0}};
#endif
#define NO_LINK 0xffffffffu

/* The drivers build freestanding, without the C library. */
static void copy(uint8_t *to,const uint8_t *from,size_t n){for(size_t i=0;i<n;++i)to[i]=from[i];}
static int same(const uint8_t *a,const uint8_t *b,size_t n){for(size_t i=0;i<n;++i)if(a[i]!=b[i])return 0;return 1;}
static uint16_t le16(const uint8_t *p){return (uint16_t)(p[0]|p[1]<<8);}
static void put16(uint8_t *p,unsigned v){p[0]=(uint8_t)v;p[1]=(uint8_t)(v>>8);}
static int fault(struct bt_le *le){le->state=BT_LE_FAULT;return -2;}
static struct bt_le_link *at(const struct bt_le *le,unsigned i){return bt_le_link(le,i);}
static int live(const struct bt_le_link *l){return l->state==BT_LE_CONNECTED||l->state==BT_LE_DISCONNECTING;}
static unsigned find(const struct bt_le *le,unsigned handle)
{
    for(unsigned i=0;i<le->count;++i)if(live(at(le,i))&&at(le,i)->handle==handle)return i;
    return NO_LINK;
}
static void params_put(uint8_t *p,const struct bt_le_params *q)
{put16(p,q->interval_min);put16(p+2,q->interval_max);put16(p+4,q->latency);put16(p+6,q->supervision);}
/* The specification's bounds for connection parameters (Vol 4 Part E 7.8.12): interval 7.5 ms to 4 s, latency below
 * 500, supervision 100 ms to 32 s and longer than (1 + latency) x interval_max x 2. */
static int params_valid(const struct bt_le_params *q)
{
    return q->interval_min>=6&&q->interval_max<=0x0c80&&q->interval_min<=q->interval_max&&q->latency<=0x01f3&&
        q->supervision>=0x000a&&q->supervision<=0x0c80&&
        (uint32_t)q->supervision*4u>(1u+q->latency)*(uint32_t)q->interval_max;
}

static void link_reset(struct bt_le_link *l)
{
    l->status=l->reason=0;l->handle=0;l->want=0;
    l->connected=l->current=(struct bt_le_params){0};l->updates=l->params_changed=0;
    l->request=BT_LE_REQUEST_NONE;
    l->tx_head=l->tx_tail=l->large_used=l->small_used=l->unacked=0;
    l->rx_used=l->rx_open=l->held=l->to_return=0;
    l->frames_in=l->frames_out=l->dropped=l->overflow=l->signal_replies=l->smp_replies=0;
}
int bt_le_init(struct bt_le *le,struct bt_hci *h,uint64_t command_timeout_us,void *links,size_t stride,unsigned count,
               unsigned att_mtu)
{
    if(!le||!h||h->self!=h||h->state!=BT_HCI_IDENTIFIED||h->acl_owner||!command_timeout_us||!links||!count||
       ((uintptr_t)links&15u)||(stride&15u)||att_mtu<BT_LE_ATT_MTU_DEFAULT||att_mtu>BT_LE_ATT_MTU_MAX||
       stride<sizeof(struct bt_le_link)+BT_LE_LINK_BUFFERS(count,att_mtu))return -1;
    *le=(struct bt_le){0};
    le->hci=h;le->command_timeout_us=command_timeout_us;
    le->base=links;le->stride=stride;le->count=count;le->att_mtu=att_mtu;le->connecting=NO_LINK;
    le->pdu_max=BT_LE_PDU_MAX(att_mtu);
    for(unsigned i=0;i<count;++i){
        struct bt_le_link *l=at(le,i);
        *l=(struct bt_le_link){0};
        l->rx=(uint8_t *)l+sizeof(*l);l->rx_capacity=BT_LE_RX_BYTES(count,att_mtu);
        l->large=l->rx+l->rx_capacity;l->small=l->large+BT_LE_TX_LARGE*(4u+att_mtu);
    }
    h->acl_owner=le;
    le->setup=SETUP_BUFFERS;le->state=BT_LE_SETUP;
#ifdef BT_LE_HOST_BUFFER_PROBE
    le->probe[3]=0xff;
#endif
    return 1;
}
int bt_le_connect(struct bt_le *le,unsigned i,uint8_t type,const uint8_t address[6],const struct bt_le_params *q,
                  uint64_t deadline)
{
    if(!le||i>=le->count||!address||type>1||!q||!params_valid(q))return -1;
    if(le->state==BT_LE_SETUP||le->connecting!=NO_LINK)return 0;
    struct bt_le_link *l=at(le,i);
    if(le->state!=BT_LE_IDLE||l->state!=BT_LE_FREE)return -1;
    link_reset(l);
    l->peer_type=type;copy(l->peer,address,6);l->connect_by=deadline;l->requested=*q;
    l->want=OP_LE_CREATE_CONNECTION;l->state=BT_LE_CONNECTING;le->connecting=i;
    return 1;
}
static void closed(struct bt_le *le,unsigned i);
int bt_le_disconnect(struct bt_le *le,unsigned i)
{
    if(!le||i>=le->count)return -1;
    struct bt_le_link *l=at(le,i);
    if(l->state==BT_LE_CONNECTING){
        /* Not yet sent: closes at once. Sent: cancelled once the controller has acknowledged it. */
        if(l->want==OP_LE_CREATE_CONNECTION){l->status=0x02;closed(le,i);return 1;}
        l->state=BT_LE_CANCELLING;
        if(!(le->awaiting&&le->op_link==i))l->want=OP_LE_CREATE_CONNECTION_CANCEL;
        return 1;
    }
    if(l->state==BT_LE_CANCELLING||l->state==BT_LE_DISCONNECTING||l->state==BT_LE_CLOSED)return 1;
    if(l->state!=BT_LE_CONNECTED)return -1;
    l->want=OP_DISCONNECT;l->state=BT_LE_DISCONNECTING;
    return 1;
}
int bt_le_param_reply(struct bt_le *le,unsigned i,int accept,const struct bt_le_params *q)
{
    if(!le||i>=le->count)return -1;
    struct bt_le_link *l=at(le,i);
    if(l->state!=BT_LE_CONNECTED||l->request==BT_LE_REQUEST_NONE||l->want)return -1;
    const struct bt_le_params *use=q?q:&l->request_params;
    if(accept&&!params_valid(use))return -1;
    l->reply_params=*use;
    if(l->request==BT_LE_REQUEST_LL)l->want=accept?OP_LE_PARAM_REPLY:OP_LE_PARAM_NEGATIVE_REPLY;
    else{
        /* The signalling response first (result 0 accepted, 1 rejected), then the update the central performs. */
        const uint8_t r[6]={SIG_PARAMETER_UPDATE_RESPONSE,l->request_id,2,0,(uint8_t)(accept?0:1),0};
        const int sent=bt_le_send(le,i,BT_LE_CID_SIGNAL,0,r,6);
        if(sent!=1)return sent;
        ++l->signal_replies;
        if(accept)l->want=OP_LE_CONNECTION_UPDATE;
    }
    l->request=BT_LE_REQUEST_NONE;
    return 1;
}
/* Not while H4 still reads a packet from the link's frames. */
void bt_le_link_free(struct bt_le *le,unsigned i)
{
    if(le&&i<le->count&&at(le,i)->state==BT_LE_CLOSED&&!(le->sending&&le->sending_link==i))
        {link_reset(at(le,i));at(le,i)->state=BT_LE_FREE;}
}
int bt_le_send(struct bt_le *le,unsigned i,unsigned cid,unsigned large,const uint8_t *p,size_t n)
{
    if(!le||i>=le->count||(!p&&n)||cid<BT_LE_CID_ATT||cid>BT_LE_CID_SMP)return -1;
    struct bt_le_link *l=at(le,i);
    if(l->state!=BT_LE_CONNECTED)return -1;
    uint8_t *bytes;
    if(cid==BT_LE_CID_ATT){
        if(large>=BT_LE_TX_LARGE||!n||n>le->att_mtu)return -1;
        if(l->large_used&(1u<<large))return 0;
        l->large_used|=1u<<large;bytes=l->large+large*(4u+le->att_mtu);
    }else{
        if(!n||n+4>BT_LE_SMALL_FRAME)return -1;
        unsigned s=0;
        while(s<BT_LE_TX_SMALL&&(l->small_used&(1u<<s)))++s;
        if(s==BT_LE_TX_SMALL)return 0;
        l->small_used|=1u<<s;bytes=l->small+s*BT_LE_SMALL_FRAME;
    }
    put16(bytes,(unsigned)n);put16(bytes+2,cid);copy(bytes+4,p,n);
    struct bt_le_frame *f=&l->tx[l->tx_head%BT_LE_TX_FRAMES];
    f->bytes=bytes;f->length=(uint16_t)(4+n);f->sent=0;
    ++l->tx_head;
    return 1;
}

/* --- received data ------------------------------------------------------------------------------------------------- */
static unsigned free_bytes(const struct bt_le_link *l){return l->rx_capacity-l->rx_used;}
/* Return kept packets while the store keeps room for the whole share beside the reserve: (share - held) x H bytes. */
static void release(const struct bt_le *le,struct bt_le_link *l)
{
    while(l->held){
        const unsigned open=l->held<=le->share?le->share-l->held+1u:0u; /* packets the share then lets in */
        if((uint64_t)open*le->host_length+le->reserve>free_bytes(l))return;
        --l->held;++l->to_return;
    }
}
/* The oldest PDU, complete, leaves the store. */
static void consume(const struct bt_le *le,struct bt_le_link *l)
{
    const unsigned size=4u+le16(l->rx);
    for(unsigned k=size;k<l->rx_used;++k)l->rx[k-size]=l->rx[k];
    l->rx_used-=size;l->rx_open-=size;
    release(le,l);
}
/* The incomplete PDU after the complete ones leaves the store. */
static void discard_open(const struct bt_le *le,struct bt_le_link *l)
{
    l->rx_used=l->rx_open;
    release(le,l);
}
/* Notifications and ATT commands are the PDUs that the protocol does not limit to one outstanding. */
static int unbounded(unsigned cid,const uint8_t *payload,unsigned n)
{return cid==BT_LE_CID_ATT&&n&&(payload[0]==ATT_NOTIFICATION||(payload[0]&ATT_COMMAND));}
static int signal_frame(struct bt_le *le,unsigned i,const uint8_t *p,unsigned n)
{
    struct bt_le_link *l=at(le,i);
    if(n<4)return 1;
    const unsigned code=p[0],id=p[1];
    /* Responses to requests this host never sent, and a reject, need no answer. */
    if(code==SIG_COMMAND_REJECT||code==SIG_PARAMETER_UPDATE_RESPONSE||!id)return 1;
    if(code==SIG_PARAMETER_UPDATE_REQUEST&&n==12&&l->request==BT_LE_REQUEST_NONE&&!l->want){
        l->request=BT_LE_REQUEST_L2CAP;l->request_id=(uint8_t)id;
        l->request_params=(struct bt_le_params){le16(p+4),le16(p+6),le16(p+8),le16(p+10)};
        return 1;
    }
    /* A second update request while one is pending is refused (result 1); anything else is not understood (reason 0). */
    uint8_t r[6]={SIG_COMMAND_REJECT,(uint8_t)id,2,0,0,0};
    if(code==SIG_PARAMETER_UPDATE_REQUEST){r[0]=SIG_PARAMETER_UPDATE_RESPONSE;r[4]=1;}
    const int q=bt_le_send(le,i,BT_LE_CID_SIGNAL,0,r,6);
    if(q==1)++l->signal_replies;
    return q;
}
static int smp_frame(struct bt_le *le,unsigned i,const uint8_t *p,unsigned n)
{
    if(!n||(p[0]!=SMP_PAIRING_REQUEST&&p[0]!=SMP_SECURITY_REQUEST))return 1;
    const uint8_t r[2]={SMP_PAIRING_FAILED,SMP_PAIRING_NOT_SUPPORTED};
    const int q=bt_le_send(le,i,BT_LE_CID_SMP,0,r,2);
    if(q==1)++at(le,i)->smp_replies;
    return q;
}
/* Complete PDUs at the head of the store that this object answers itself: signalling, the Security Manager, and frames
 * on channels that are not open. Stops at an ATT PDU, which the upper layer takes, or at a reply without room. */
static void answer(struct bt_le *le,unsigned i)
{
    struct bt_le_link *l=at(le,i);
    while(l->rx_open){
        const unsigned length=le16(l->rx),cid=le16(l->rx+2);
        if(cid==BT_LE_CID_ATT)return;
        int r=1;
        if(cid==BT_LE_CID_SIGNAL)r=signal_frame(le,i,l->rx+4,length);
        else if(cid==BT_LE_CID_SMP)r=smp_frame(le,i,l->rx+4,length);
        else ++l->dropped; /* no connection-oriented channel is open */
        if(r<0){fault(le);return;}
        if(!r)return;
        consume(le,l);
    }
}
/* One ACL packet of link i. A PDU starts with PB 0b10 and continues with 0b01; its L2CAP header gives its length. A
 * packet within the link's share always fits; one beyond it is kept only for a bounded PDU with room. A packet that is
 * not kept goes back to the controller at once. */
static int acl(struct bt_le *le,unsigned i,const struct bt_h4_record *rec)
{
    struct bt_le_link *l=at(le,i);
    const uint8_t *p=rec->storage.bytes;
    if(rec->length<4||le16(p+2)+4u!=rec->length)return fault(le);
    const unsigned pb=(le16(p)>>12)&3u,n=le16(p+2);
    const uint8_t *data=p+4;
    if(pb!=1&&pb!=2)return fault(le);
    if(n>le->host_length)return fault(le); /* longer than Host Buffer Size allows */
    const int within=l->held<le->share;
    if(pb==2){
        if(l->rx_used>l->rx_open){++l->dropped;discard_open(le,l);} /* the previous PDU never completed */
        const unsigned length=n>=4?le16(data):0,cid=n>=4?le16(data+2):0;
        if(n<4||length>le->pdu_max||n-4>length){++l->dropped;++l->to_return;return 1;}
        if(!within&&(unbounded(cid,data+4,n-4)||n>free_bytes(l))){++l->overflow;++l->to_return;return 1;}
        copy(l->rx+l->rx_open,data,n);
        l->rx_used+=n;
    }else{
        if(l->rx_used==l->rx_open){++l->dropped;++l->to_return;return 1;} /* nothing to continue */
        const uint8_t *h=l->rx+l->rx_open;
        const unsigned length=le16(h),stored=l->rx_used-l->rx_open-4u;
        if(stored+n>length){++l->dropped;++l->to_return;discard_open(le,l);return 1;}
        if(!within&&(unbounded(le16(h+2),h+4,stored)||n>free_bytes(l)))
            {++l->overflow;++l->to_return;discard_open(le,l);return 1;}
        copy(l->rx+l->rx_used,data,n);
        l->rx_used+=n;
    }
    if(++l->held>le->held_max)le->held_max=l->held;
    if(l->rx_used-l->rx_open-4u==le16(l->rx+l->rx_open)){++l->frames_in;l->rx_open=l->rx_used;}
    release(le,l);
    answer(le,i);
    return le->state==BT_LE_FAULT?-2:1;
}
/* Number Of Completed Packets: the controller's buffers come back. Entries for handles no link holds, which the
 * controller may report around a disconnection, are counted and otherwise ignored. */
static int completed(struct bt_le *le,const uint8_t *p,unsigned n)
{
    const unsigned count=p[2];
    if(n!=1+4*count)return fault(le);
    for(unsigned k=0;k<count;++k){
        const unsigned i=find(le,le16(p+3+4*k)&0xfffu),done=le16(p+5+4*k);
        if(i==NO_LINK){++le->unknown;continue;}
        if(done>at(le,i)->unacked)return fault(le);
        at(le,i)->unacked-=done;le->acl_credits+=done;
    }
    return 1;
}
/* The controller discards the link's unacknowledged packets and frees their buffers, and takes the host's packets of the
 * link as freed as well (Vol 4 Part E 4.3): the credits come back and nothing is returned. */
static void closed(struct bt_le *le,unsigned i)
{
    struct bt_le_link *l=at(le,i);
    if(le->sending&&le->sending_link==i)le->sending=2; /* the borrowed packet still leaves; its frame is gone */
    le->acl_credits+=l->unacked;l->unacked=0;
    l->state=BT_LE_CLOSED;l->want=0;l->request=BT_LE_REQUEST_NONE;
    l->tx_head=l->tx_tail=l->large_used=l->small_used=0;
    l->rx_used=l->rx_open=l->held=l->to_return=0;
    if(le->connecting==i)le->connecting=NO_LINK;
}
/* A command the controller refused or answered with the wrong event: the fault names it. */
static int refused(struct bt_le *le,unsigned event,unsigned status)
{
    le->fault_detail=(uint32_t)le->op<<16|event<<8|status;
    return fault(le);
}
static int acknowledgement(struct bt_le *le,const uint8_t *p,unsigned event,unsigned n)
{
    const unsigned status=event==EV_COMMAND_COMPLETE?p[5]:p[2];
    le->awaiting=0;
    struct bt_le_link *l=le->op_link<le->count?at(le,le->op_link):0;
    switch(le->op){
    case OP_LE_READ_BUFFER_SIZE:{
        if(event!=EV_COMMAND_COMPLETE||n!=7||status)return refused(le,event,status);
        unsigned length=le16(p+6),count=p[8];
        if(!count){ /* shared with BR/EDR: Read Buffer Size's ACL length and count */
            const uint8_t *b=le->hci->identity.buffer_size;
            length=le16(b);count=le16(b+3);
        }
        if(length<27||!count)return fault(le);
        le->acl_length=(uint16_t)length;le->acl_capacity=le->acl_credits=count;
        le->host_length=(uint16_t)(length<BT_LE_PACKET_MAX?length:BT_LE_PACKET_MAX);
        le->share=(le->pdu_max+4u+le->host_length-1u)/le->host_length;
        if(le->share*le->count>0xffffu)return fault(le); /* Host_Total_Num_ACL_Data_Packets is 16 bits */
        le->reserve=BT_LE_RESERVE_BYTES(le->count,le->att_mtu);
        le->setup=SETUP_HOST_BUFFERS;
        return 1;
    }
#ifdef BT_LE_HOST_BUFFER_PROBE
    case OP_HOST_BUFFER_SIZE:case OP_SET_FLOW:{
        if(event!=EV_COMMAND_COMPLETE)return refused(le,event,status);
        if(le->op==OP_SET_FLOW){le->probe[3]=(uint8_t)status;goto probed;}
        if(le->probe_at<3)le->probe[le->probe_at]=(uint8_t)status;
        else if(status){le->probe[3]=0xfe;goto probed;} /* the accepted set refused when sent again */
        unsigned first=0;
        while(first<3&&le->probe[first])++first;
        if(++le->probe_at<3)return 1;
        if(first==3)goto probed;
        if(le->probe_at==3&&first!=2)return 1; /* send the first accepted set again */
        le->setup=SETUP_FLOW;
        return 1;
    probed:
        le->fault_detail=(uint32_t)le->probe[0]<<24|(uint32_t)le->probe[1]<<16|(uint32_t)le->probe[2]<<8|le->probe[3];
        return fault(le);
    }
    case OP_LE_SET_EVENT_MASK:
#else
    case OP_HOST_BUFFER_SIZE:case OP_SET_FLOW:case OP_LE_SET_EVENT_MASK:
#endif
        if(event!=EV_COMMAND_COMPLETE||status)return refused(le,event,status);
        if(++le->setup==SETUP_DONE)le->state=BT_LE_IDLE;
        return 1;
    case OP_LE_CREATE_CONNECTION:
        if(!l)return fault(le);
        if(status){l->status=(uint8_t)status;closed(le,le->op_link);}
        else if(l->state==BT_LE_CANCELLING)l->want=OP_LE_CREATE_CONNECTION_CANCEL;
        return 1;
    case OP_LE_CREATE_CONNECTION_CANCEL:
        /* Command Disallowed means the connection completed first; LE Connection Complete follows either way. */
        return 1;
    case OP_DISCONNECT:
        if(status&&l&&l->state==BT_LE_DISCONNECTING){l->status=(uint8_t)status;closed(le,le->op_link);}
        return 1;
    case OP_LE_CONNECTION_UPDATE:case OP_LE_PARAM_REPLY:case OP_LE_PARAM_NEGATIVE_REPLY:
        /* A refusal leaves the parameters as they are; a success ends in LE Connection Update Complete. */
        if(status&&l&&!l->status)l->status=(uint8_t)status;
        return 1;
    default:return fault(le);
    }
}
static int connection_complete(struct bt_le *le,const uint8_t *p,unsigned n)
{
    if(n!=19)return fault(le);
    const unsigned i=le->connecting;
    if(i==NO_LINK)return -1;
    struct bt_le_link *l=at(le,i);
    const unsigned status=p[3];
    if(status){l->status=(uint8_t)status;closed(le,i);return 1;}
    /* The central role, with the advertiser this link asked for. */
    if(p[6]!=0||p[7]!=l->peer_type||!same(p+8,l->peer,6))return fault(le);
    le->connecting=NO_LINK;
    l->handle=le16(p+4)&0xfffu;
    l->current=(struct bt_le_params){le16(p+14),le16(p+14),le16(p+16),le16(p+18)};
    l->connected=l->current;
    const int cancelled=l->state==BT_LE_CANCELLING;
    l->state=BT_LE_CONNECTED;l->want=0;
    if(cancelled)bt_le_disconnect(le,i);
    return 1;
}
int bt_le_record(struct bt_le *le,const struct bt_h4_record *rec)
{
    if(!le||!rec||le->state==BT_LE_OFF)return -1;
    if(le->state==BT_LE_FAULT)return -2;
    const uint8_t *p=rec->storage.bytes;
    if(rec->type==2){
        if(rec->length<4)return fault(le);
        const unsigned i=find(le,le16(p)&0xfffu);
        if(i==NO_LINK){++le->unknown;return 1;}
        if(at(le,i)->state==BT_LE_DISCONNECTING){++at(le,i)->to_return;return 1;} /* the link is going */
        return acl(le,i,rec);
    }
    if(rec->type!=4||rec->length<2)return -1;
    const unsigned event=p[0],n=p[1];
    if(n+2u!=rec->length)return -1;
    if(le->awaiting&&rec->tag==le->tag&&((event==EV_COMMAND_COMPLETE&&n>=4&&le16(p+3)==le->op)||
                                         (event==EV_COMMAND_STATUS&&n==4&&le16(p+4)==le->op)))
        return acknowledgement(le,p,event,n);
    /* Host Number Of Completed Packets has no event; one only reports invalid parameters (Vol 4 Part E 7.3.40). */
    if(event==EV_COMMAND_COMPLETE&&n>=4&&le16(p+3)==OP_HOST_COMPLETED){le->op=OP_HOST_COMPLETED;return refused(le,event,p[5]);}
    if(event==EV_COMPLETED_PACKETS&&n>=1)return completed(le,p,n);
    if(event==EV_DISCONNECTION_COMPLETE&&n==4){
        const unsigned i=find(le,le16(p+3)&0xfffu);
        if(i==NO_LINK)return -1;
        if(p[2])return fault(le);
        at(le,i)->reason=p[5];closed(le,i);
        return 1;
    }
    if(event==EV_LE_META&&n>=1){
        if(p[2]==LE_CONNECTION_COMPLETE)return connection_complete(le,p,n);
        if(p[2]==LE_CONNECTION_UPDATE_COMPLETE&&n==10){
            const unsigned i=find(le,le16(p+4)&0xfffu);
            if(i==NO_LINK)return -1;
            struct bt_le_link *l=at(le,i);
            if(!p[3]){l->current=(struct bt_le_params){le16(p+6),le16(p+6),le16(p+8),le16(p+10)};
                ++l->updates;l->params_changed=1;}
            return 1;
        }
        if(p[2]==LE_REMOTE_PARAM_REQUEST&&n==11){
            const unsigned i=find(le,le16(p+3)&0xfffu);
            if(i==NO_LINK)return -1;
            struct bt_le_link *l=at(le,i);
            /* The link layer runs one procedure at a time, so a second request cannot arrive before the answer. */
            if(l->request!=BT_LE_REQUEST_NONE)return fault(le);
            l->request=BT_LE_REQUEST_LL;
            l->request_params=(struct bt_le_params){le16(p+5),le16(p+7),le16(p+9),le16(p+11)};
            return 1;
        }
    }
    return -1;
}

/* --- transmission -------------------------------------------------------------------------------------------------- */
static int issue(struct bt_le *le,uint16_t op,unsigned link,const uint8_t *p,size_t n,uint64_t now)
{
    const int r=bt_hci_request(le->hci,op,p,n,now+le->command_timeout_us);
    if(r<0)return fault(le);
    if(r==1){le->awaiting=1;le->op=op;le->op_link=link;le->tag=le->hci->command_tag;}
    return r;
}
static int setup_command(struct bt_le *le,uint64_t now)
{
    uint8_t p[8]={0};
    switch(le->setup){
    case SETUP_BUFFERS:return issue(le,OP_LE_READ_BUFFER_SIZE,NO_LINK,p,0,now);
    case SETUP_HOST_BUFFERS:
#ifdef BT_LE_HOST_BUFFER_PROBE
        if(le->probe_at<3)return issue(le,OP_HOST_BUFFER_SIZE,NO_LINK,probe_sets[le->probe_at],7,now);
        {unsigned first=0;while(le->probe[first])++first;
         return issue(le,OP_HOST_BUFFER_SIZE,NO_LINK,probe_sets[first],7,now);}
#endif
        /* ACL packets of host_length bytes, no synchronous packets, share x links ACL packets. */
        put16(p,le->host_length);p[2]=0;put16(p+3,le->share*le->count);put16(p+5,0);
        return issue(le,OP_HOST_BUFFER_SIZE,NO_LINK,p,7,now);
    case SETUP_FLOW:p[0]=0x01;return issue(le,OP_SET_FLOW,NO_LINK,p,1,now); /* ACL on, synchronous off */
    case SETUP_EVENTS:p[0]=LE_EVENTS;return issue(le,OP_LE_SET_EVENT_MASK,NO_LINK,p,8,now);
    default:return 1;
    }
}
static int link_command(struct bt_le *le,unsigned i,uint64_t now)
{
    struct bt_le_link *l=at(le,i);
    uint8_t p[25]={0};size_t n=0;
    const uint16_t op=l->want;
    switch(op){
    case OP_LE_CREATE_CONNECTION:
        put16(p,SCAN_CONNECT);put16(p+2,SCAN_CONNECT);
        p[4]=0;                         /* no filter accept list: the peer address below */
        p[5]=l->peer_type;copy(p+6,l->peer,6);
        p[12]=0;                        /* own address: the controller's public address */
        params_put(p+13,&l->requested);
        put16(p+21,0);put16(p+23,0);    /* connection event length: no preference */
        n=25;break;
    case OP_LE_CREATE_CONNECTION_CANCEL:break;
    case OP_DISCONNECT:put16(p,l->handle);p[2]=0x13;n=3;break;
    case OP_LE_PARAM_REPLY:case OP_LE_CONNECTION_UPDATE:
        put16(p,l->handle);params_put(p+2,&l->reply_params);put16(p+10,0);put16(p+12,0);n=14;break;
    case OP_LE_PARAM_NEGATIVE_REPLY:put16(p,l->handle);p[2]=UNACCEPTABLE_PARAMETERS;n=3;break;
    default:l->want=0;return 1;
    }
    const int r=issue(le,op,i,p,n,now);
    if(r==1)l->want=0;
    return r;
}
/* Host Number Of Completed Packets for every link with packets to return (Vol 4 Part E 7.3.40). */
static int return_packets(struct bt_le *le,uint64_t now)
{
    uint8_t p[1+4*16];unsigned count=0;
    for(unsigned i=0;i<le->count&&count<16;++i){
        const struct bt_le_link *l=at(le,i);
        if(!live(l)||!l->to_return)continue;
        put16(p+1+4*count,l->handle);put16(p+3+4*count,l->to_return);++count;
    }
    if(!count)return 1;
    p[0]=(uint8_t)count;
    const int r=bt_hci_host_completed(le->hci,p,1+4*count,now+le->command_timeout_us);
    if(r<0)return fault(le);
    if(r==1){
        ++le->returns;
        for(unsigned k=0;k<count;++k){at(le,find(le,le16(p+1+4*k)))->to_return-=le16(p+3+4*k);le->returned+=le16(p+3+4*k);}
    }
    return 1;
}
/* The next packet of link i's oldest frame. PB 0b00 starts a PDU on LE-U, 0b01 continues it (Vol 4 Part E 5.4.2). */
static int send_packet(struct bt_le *le,unsigned i,uint64_t now)
{
    struct bt_le_link *l=at(le,i);
    struct bt_le_frame *f=&l->tx[l->tx_tail%BT_LE_TX_FRAMES];
    const unsigned left=f->length-f->sent,size=left<le->acl_length?left:le->acl_length;
    const unsigned flags=(f->sent?1u:0u)<<12;
    const int r=bt_h4_acl(&le->hci->transport,(uint16_t)(l->handle|flags),f->bytes+f->sent,size,
                          now+le->command_timeout_us);
    if(r<0)return fault(le);
    if(r==1){f->sent=(uint16_t)(f->sent+size);--le->acl_credits;++l->unacked;le->sending=1;le->sending_link=i;}
    return 1;
}
static void frame_sent(struct bt_le *le,unsigned i)
{
    struct bt_le_link *l=at(le,i);
    struct bt_le_frame *f=&l->tx[l->tx_tail%BT_LE_TX_FRAMES];
    if(f->sent<f->length)return;
    if(f->bytes>=l->small)l->small_used&=~(1u<<(unsigned)((f->bytes-l->small)/BT_LE_SMALL_FRAME));
    else l->large_used&=~(1u<<(unsigned)((f->bytes-l->large)/(4u+le->att_mtu)));
    ++l->tx_tail;++l->frames_out;
}
int bt_le_advance(struct bt_le *le,uint64_t now)
{
    if(!le||le->state==BT_LE_OFF||le->state==BT_LE_FAULT)return -1;
    const struct bt_h4 *t=&le->hci->transport;
    /* The packet H4 borrowed has gone once its last byte is accepted. */
    if(le->sending&&t->tx_offset==t->tx_length){if(le->sending==1)frame_sent(le,le->sending_link);le->sending=0;}
    for(unsigned i=0;i<le->count;++i){
        struct bt_le_link *l=at(le,i);
        if(l->state==BT_LE_CONNECTING&&now>=l->connect_by)bt_le_disconnect(le,i);
        if(l->state==BT_LE_CONNECTED)answer(le,i);
    }
    if(le->state==BT_LE_FAULT)return -1;
    if(!le->awaiting){
        if(le->state==BT_LE_SETUP){if(setup_command(le,now)<0)return -1;}
        else for(unsigned k=0;k<le->count&&!le->awaiting;++k)
            if(at(le,k)->want&&link_command(le,k,now)<0)return -1;
    }
    if(le->state==BT_LE_IDLE&&t->tx_offset==t->tx_length&&return_packets(le,now)<0)return -1;
    /* One packet at a time, the links in turn. */
    if(!le->sending&&le->acl_credits&&t->tx_offset==t->tx_length)
        for(unsigned k=0;k<le->count;++k){
            const unsigned i=(le->next_tx+k)%le->count;
            const struct bt_le_link *l=at(le,i);
            if(l->state!=BT_LE_CONNECTED||l->tx_head==l->tx_tail)continue;
            if(send_packet(le,i,now)<0)return -1;
            le->next_tx=i+1;
            break;
        }
    return 1;
}
const uint8_t *bt_le_receive(const struct bt_le *le,unsigned i,size_t *n)
{
    if(!le||i>=le->count||!n)return 0;
    const struct bt_le_link *l=at(le,i);
    if(l->state!=BT_LE_CONNECTED||!l->rx_open||le16(l->rx+2)!=BT_LE_CID_ATT)return 0;
    *n=le16(l->rx);
    return l->rx+4;
}
void bt_le_receive_release(struct bt_le *le,unsigned i)
{
    size_t n;
    if(bt_le_receive(le,i,&n)){consume(le,at(le,i));answer(le,i);}
}
uint64_t bt_le_next_deadline(const struct bt_le *le,uint64_t until)
{
    if(!le)return until;
    for(unsigned i=0;i<le->count;++i){
        const struct bt_le_link *l=at(le,i);
        if(l->state==BT_LE_CONNECTING&&l->connect_by<until)until=l->connect_by;
    }
    return until;
}
