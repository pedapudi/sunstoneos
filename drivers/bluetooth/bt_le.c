#include "bt_le.h"

/* HCI opcodes and events (Core 5.4 Vol 4 Part E 7). */
#define OP_DISCONNECT 0x0406u
#define OP_LE_SET_EVENT_MASK 0x2001u
#define OP_LE_READ_BUFFER_SIZE 0x2002u
#define OP_LE_READ_LOCAL_FEATURES 0x2003u
#define OP_LE_CREATE_CONNECTION 0x200du
#define OP_LE_CREATE_CONNECTION_CANCEL 0x200eu
#define OP_LE_CONNECTION_UPDATE 0x2013u
#define OP_LE_READ_REMOTE_FEATURES 0x2016u
#define OP_LE_PARAM_REPLY 0x2020u
#define OP_LE_PARAM_NEGATIVE_REPLY 0x2021u
#define OP_LE_SET_DATA_LENGTH 0x2022u
#define OP_LE_READ_MAX_DATA_LENGTH 0x202fu
#define OP_LE_SET_PHY 0x2032u
#define EV_DISCONNECTION_COMPLETE 0x05u
#define EV_COMMAND_COMPLETE 0x0eu
#define EV_COMMAND_STATUS 0x0fu
#define EV_COMPLETED_PACKETS 0x13u
#define EV_LE_META 0x3eu
#define LE_CONNECTION_COMPLETE 0x01u
#define LE_CONNECTION_UPDATE_COMPLETE 0x03u
#define LE_REMOTE_FEATURES_COMPLETE 0x04u
#define LE_REMOTE_PARAM_REQUEST 0x06u
#define LE_DATA_LENGTH_CHANGE 0x07u
#define LE_PHY_UPDATE_COMPLETE 0x0cu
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
#define UPDATE_HCI_PENDING UINT16_MAX
/* Initial LE signalling response timer bounds (Core Vol 3 Part A 6.2.1). */
#define LE_SIGNAL_RTX_MIN_US UINT64_C(1000000)
#define LE_SIGNAL_RTX_MAX_US UINT64_C(60000000)
#define SMP_PAIRING_REQUEST 0x01u
#define SMP_PAIRING_FAILED 0x05u
#define SMP_SECURITY_REQUEST 0x0bu
#define SMP_PAIRING_NOT_SUPPORTED 0x05u
#define ATT_NOTIFICATION 0x1bu
#define ATT_COMMAND 0x40u
/* Setup steps, in order. */
enum { SETUP_BUFFERS = 1, SETUP_FEATURES, SETUP_LENGTH, SETUP_EVENTS, SETUP_DONE };
enum { REJECT_NONE, REJECT_SEND, REJECT_WAIT };
enum { TRANSPORT_IDLE, TRANSPORT_FEATURES, TRANSPORT_WAIT_FEATURES, TRANSPORT_PHY,
       TRANSPORT_WAIT_PHY, TRANSPORT_LENGTH, TRANSPORT_WAIT_LENGTH };
#define LE_PHY_2M_MASK 0x02u
/* LL procedure timeout (Core 5.4 Vol 6 Part B 5.2). The application can
 * use the link during a feature exchange or PHY change. */
#define LE_PROCEDURE_US UINT64_C(40000000)
#define LE_DEFAULT_OCTETS 27u
#define LE_DEFAULT_TIME 328u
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

/* Core 5.4 Vol 6 Part B 4.6, feature octets 0 and 1. */
static unsigned transport_features(const uint8_t *p)
{
    return ((p[0]&0x20u)?SS_BLE_DATA_LENGTH:0u)|((p[1]&1u)?SS_BLE_PHY_2M:0u);
}
static struct ss_ble_data_length data_length(const uint8_t *p)
{
    return (struct ss_ble_data_length){le16(p),le16(p+2),le16(p+4),le16(p+6)};
}
static int valid_length(const struct ss_ble_data_length *p)
{
    return p->tx_octets>=LE_DEFAULT_OCTETS&&p->tx_octets<=251&&
        p->rx_octets>=LE_DEFAULT_OCTETS&&p->rx_octets<=251&&
        p->tx_us>=LE_DEFAULT_TIME&&p->tx_us<=17040&&p->rx_us>=LE_DEFAULT_TIME&&p->rx_us<=17040;
}
static void transport_start(const struct bt_le *le,struct bt_le_link *l)
{
    const int read=le->usable_features&&le->read_peer_features&&(!l->peripheral||le->peripheral_feature_exchange);
    l->transport=(struct ss_ble_transport){
        .length={LE_DEFAULT_OCTETS,LE_DEFAULT_TIME,LE_DEFAULT_OCTETS,LE_DEFAULT_TIME},
        .maximum=le->maximum_length,.local_features=le->local_features,
        .tx_phy=1,.rx_phy=1,
        .peer_status=read?SS_BLE_TRANSPORT_PENDING:SS_BLE_TRANSPORT_UNAVAILABLE,
        .length_status=SS_BLE_TRANSPORT_UNAVAILABLE,.phy_status=SS_BLE_TRANSPORT_UNAVAILABLE,
    };
    l->transport_step=read?TRANSPORT_FEATURES:TRANSPORT_IDLE;
    l->transport_changed=1;
}
static void peer_features(const struct bt_le *le,struct bt_le_link *l,unsigned status,unsigned features)
{
    const unsigned usable=le->usable_features&features;
    l->transport.peer_status=(uint16_t)status;
    l->transport.peer_features=(uint8_t)features;
    if(!status){
        if(usable&SS_BLE_DATA_LENGTH)l->transport.length_status=SS_BLE_TRANSPORT_PENDING;
        if(usable&SS_BLE_PHY_2M)l->transport.phy_status=SS_BLE_TRANSPORT_PENDING;
    }
    l->transport_step=l->transport.phy_status==SS_BLE_TRANSPORT_PENDING?TRANSPORT_PHY:
        l->transport.length_status==SS_BLE_TRANSPORT_PENDING?TRANSPORT_LENGTH:TRANSPORT_IDLE;
    l->transport_changed=1;
}
static void phy_status(struct bt_le_link *l,unsigned status)
{
    l->transport.phy_status=(uint16_t)status;
    l->transport_step=l->transport.length_status==SS_BLE_TRANSPORT_PENDING?TRANSPORT_LENGTH:TRANSPORT_IDLE;
    l->transport_changed=1;
}

static void link_reset(struct bt_le_link *l)
{
    l->status=l->reason=0;l->handle=0;l->want=0;
    l->peripheral=l->confirmed=0;
    l->connected=l->current=(struct bt_le_params){0};l->params_changed=l->timing_generation=0;
    l->update=BT_LE_UPDATE_IDLE;l->update_id=0;
    l->request=BT_LE_REQUEST_NONE;
    l->transport_step=TRANSPORT_IDLE;l->transport_changed=0;l->transport_by=0;
    l->tx_head=l->tx_tail=l->large_used=l->small_used=l->smp_used=l->unacked=0;
    l->rx_used=l->rx_open=l->skip=l->undecided=0;
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    l->rx_timestamps=0;
#endif
    l->security=0;
    l->frames_in=l->frames_out=l->dropped=l->overflow=l->signal_replies=l->smp_replies=0;
}
int bt_le_init(struct bt_le *le,struct bt_hci *h,uint64_t command_timeout_us,void *links,size_t stride,unsigned count,
               unsigned att_mtu)
{
    if(!le||!h||h->self!=h||h->state!=BT_HCI_IDENTIFIED||h->le_owner||!command_timeout_us||!links||!count||
       ((uintptr_t)links&15u)||(stride&15u)||att_mtu<BT_LE_ATT_MTU_DEFAULT||att_mtu>BT_LE_ATT_MTU_MAX||
       stride<sizeof(struct bt_le_link)+BT_LE_LINK_BUFFERS(count,att_mtu))return -1;
    *le=(struct bt_le){0};
    le->hci=h;le->command_timeout_us=command_timeout_us;
    le->base=links;le->stride=stride;le->count=count;le->att_mtu=att_mtu;le->connecting=le->accepting=NO_LINK;
    le->pdu_max=BT_LE_PDU_MAX(att_mtu);
    le->read_peer_features=(h->identity.supported_commands[27]>>5)&1u;
    for(unsigned i=0;i<count;++i){
        struct bt_le_link *l=at(le,i);
        *l=(struct bt_le_link){0};
        l->rx=(uint8_t *)l+sizeof(*l);l->rx_capacity=BT_LE_RX_BYTES(count,att_mtu);
        l->large=l->rx+BT_LE_RX_STORAGE_BYTES(count,att_mtu);l->small=l->large+BT_LE_TX_LARGE*(4u+att_mtu);
        l->smp=l->small+BT_LE_TX_SMALL*BT_LE_SMALL_FRAME;
    }
    h->le_owner=le;
    le->setup=SETUP_BUFFERS;le->state=BT_LE_SETUP;
    return 1;
}
int bt_le_connect(struct bt_le *le,unsigned i,uint8_t type,const uint8_t address[6],const struct bt_le_params *q,
                  uint64_t deadline)
{
    if(!le||i>=le->count||!address||type>1||!q||!params_valid(q))return -1;
    if(le->state==BT_LE_SETUP||le->connecting!=NO_LINK||le->accepting!=NO_LINK)return 0;
    struct bt_le_link *l=at(le,i);
    if(le->state!=BT_LE_IDLE||l->state!=BT_LE_FREE)return -1;
    link_reset(l);
    l->peer_type=type;copy(l->peer,address,6);l->procedure_by=deadline;l->requested=*q;
    l->want=OP_LE_CREATE_CONNECTION;l->state=BT_LE_CONNECTING;le->connecting=i;
    return 1;
}
int bt_le_accept(struct bt_le *le,unsigned i)
{
    if(le->state!=BT_LE_IDLE||i>=le->count||at(le,i)->state!=BT_LE_FREE)return -1;
    if(le->connecting!=NO_LINK||le->accepting!=NO_LINK)return 0;
    le->accepting=i;
    return 1;
}
void bt_le_accept_cancel(struct bt_le *le){le->accepting=NO_LINK;}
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
    if(l->state!=BT_LE_CONNECTED||l->request==BT_LE_REQUEST_NONE)return -1;
    /* The central may fulfill a peripheral's L2CAP request with the LL Connection Parameters Request procedure. */
    const int responding_to_update=l->update==BT_LE_UPDATE_L2CAP_WAIT&&l->request==BT_LE_REQUEST_LL;
    if(l->want||(accept&&l->update!=BT_LE_UPDATE_IDLE&&!responding_to_update))return 0;
    const struct bt_le_params *use=q?q:&l->request_params;
    if(accept&&!params_valid(use))return -1;
    if(accept)l->reply_params=*use;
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
static void update_l2cap(struct bt_le_link *l)
{
    l->update=BT_LE_UPDATE_L2CAP_QUEUED;l->update_method=SS_BLE_PARAM_UPDATE_L2CAP;
    l->update_command_status=0xff;l->update_status=UPDATE_HCI_PENDING;
}
int bt_le_update_params(struct bt_le *le,unsigned i,const struct bt_le_params *q,uint64_t deadline)
{
    if(!le||i>=le->count||!q||!params_valid(q))return -1;
    struct bt_le_link *l=at(le,i);
    if(l->state!=BT_LE_CONNECTED)return -1;
    if(l->want||l->request!=BT_LE_REQUEST_NONE||l->update!=BT_LE_UPDATE_IDLE)return 0;
    l->procedure_by=deadline;l->reply_params=*q;
    if(l->peripheral&&!le->ll_param_request)update_l2cap(l);
    else{
        l->want=OP_LE_CONNECTION_UPDATE;l->update=BT_LE_UPDATE_QUEUED;
        l->update_command_status=0xff;l->update_method=SS_BLE_PARAM_UPDATE_HCI;
    }
    return 1;
}
static void update_done(struct bt_le_link *l,unsigned status)
{
    l->update_result=l->current;l->update_generation=l->timing_generation;
    l->update_status=(uint16_t)status;l->update=BT_LE_UPDATE_DONE;
}
static int timed_update(const struct bt_le_link *l)
{
    return l->update==BT_LE_UPDATE_QUEUED||l->update==BT_LE_UPDATE_L2CAP_QUEUED||l->update==BT_LE_UPDATE_COMMAND||
        l->update==BT_LE_UPDATE_WAIT||l->update==BT_LE_UPDATE_PEER_WAIT||l->update==BT_LE_UPDATE_L2CAP_WAIT;
}
/* Expiration wins over results the owner observes at or after the deadline. Returns 1 when the link starts closing. */
static int expire_update(struct bt_le *le,unsigned i,uint64_t now)
{
    struct bt_le_link *l=at(le,i);
    if(l->state!=BT_LE_CONNECTED||now<l->procedure_by||!timed_update(l))return 0;
    if(l->update==BT_LE_UPDATE_QUEUED||l->update==BT_LE_UPDATE_L2CAP_QUEUED){
        if(l->update==BT_LE_UPDATE_QUEUED)l->want=0;
        update_done(l,SS_BLE_PARAM_UPDATE_TIMEOUT);
        return 0;
    }
    /* HCI update completions identify only the handle. Retire it before another update can start. */
    if(l->update!=BT_LE_UPDATE_PEER_WAIT)update_done(l,SS_BLE_PARAM_UPDATE_TIMEOUT);
    (void)bt_le_disconnect(le,i);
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
    }else if(cid==BT_LE_CID_SMP){
        if(!n||n>BT_LE_SMP_PDU_MAX)return -1;
        if(l->smp_used)return 0;
        l->smp_used=1;bytes=l->smp;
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
static unsigned free_bytes(const struct bt_le_link *l)
{
    unsigned used=l->rx_used;
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    used-=l->rx_timestamps*BT_LE_RX_TIMESTAMP_BYTES;
#endif
    return l->rx_capacity-used;
}
/* The two high length bits carry the security level at first-fragment receipt. */
static unsigned rx_length(const uint8_t *p){return le16(p)&0x3fffu;}
static void consume(struct bt_le_link *l,unsigned offset)
{
    const unsigned size=4u+rx_length(l->rx+offset)+BT_LE_RX_TIMESTAMP_BYTES;
    for(unsigned k=offset+size;k<l->rx_used;++k)l->rx[k-size]=l->rx[k];
    l->rx_used-=size;l->rx_open-=size;
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    --l->rx_timestamps;
#endif
}
static int signal_frame(struct bt_le *le,unsigned i,const uint8_t *p,unsigned n)
{
    struct bt_le_link *l=at(le,i);
    if(n<4)return 1;
    const unsigned code=p[0],id=p[1];
    if(!id)return 1;
    if(code==SIG_COMMAND_REJECT||code==SIG_PARAMETER_UPDATE_RESPONSE){
        if(l->update==BT_LE_UPDATE_L2CAP_WAIT&&id==l->update_id&&l->update_command_status==0xffu){
            if(expire_update(le,i,le->hci->transport.now))return 0;
            unsigned result=2;
            if(le16(p+2)==n-4u){
                if(code==SIG_COMMAND_REJECT&&n>=6)result=1;
                if(code==SIG_PARAMETER_UPDATE_RESPONSE&&n==6)result=le16(p+4);
            }
            if(result<=1){
                l->update_command_status=(uint8_t)result;
                if(result)update_done(l,UNACCEPTABLE_PARAMETERS);
                else if(l->update_status!=UPDATE_HCI_PENDING)l->update=BT_LE_UPDATE_DONE;
            }
        }
        return 1;
    }
    if(!l->peripheral&&code==SIG_PARAMETER_UPDATE_REQUEST&&n==12&&l->request==BT_LE_REQUEST_NONE&&!l->want){
        l->request=BT_LE_REQUEST_L2CAP;l->request_id=(uint8_t)id;
        l->request_params=(struct bt_le_params){le16(p+4),le16(p+6),le16(p+8),le16(p+10)};
        return 1;
    }
    /* A second update request while one is pending is refused (result 1); anything else is not understood (reason 0). */
    uint8_t r[6]={SIG_COMMAND_REJECT,(uint8_t)id,2,0,0,0};
    if(!l->peripheral&&code==SIG_PARAMETER_UPDATE_REQUEST){r[0]=SIG_PARAMETER_UPDATE_RESPONSE;r[4]=1;}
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
        const unsigned length=rx_length(l->rx),cid=le16(l->rx+2);
        if(cid==BT_LE_CID_ATT||(cid==BT_LE_CID_SMP&&le->security))return;
        int r=1;
        if(cid==BT_LE_CID_SIGNAL)r=signal_frame(le,i,l->rx+4,length);
        else if(cid==BT_LE_CID_SMP)r=smp_frame(le,i,l->rx+4,length);
        else ++l->dropped; /* no connection-oriented channel is open */
        if(r<0){fault(le);return;}
        if(!r)return;
        consume(l,0);
    }
}
/* Whether a PDU of `length` bytes on cid, whose first payload byte is `first`, may enter the store: a bounded kind
 * whenever it fits, an unbounded one only if the store keeps the bounded kinds' room, BT_LE_BOUNDED x (P + 4) bytes,
 * beside it. `stored` bytes of it are in the store already. */
static int admit(const struct bt_le *le,const struct bt_le_link *l,unsigned cid,unsigned length,uint8_t first,
                 unsigned stored)
{
    const unsigned need=length+4u-stored;
    const int open=cid==BT_LE_CID_ATT&&(first==ATT_NOTIFICATION||(first&ATT_COMMAND));
    const int other=cid!=BT_LE_CID_ATT&&cid!=BT_LE_CID_SIGNAL&&cid!=BT_LE_CID_SMP;
    const unsigned keep=open||other?BT_LE_BOUNDED*(le->pdu_max+4u):0u;
    return (uint64_t)need+keep<=free_bytes(l);
}
/* A PDU that does not enter the store: the rest of its packets are skipped. Unbounded kinds count in overflow, which a
 * full store means; a bounded kind without room, which only a peer outside the protocol's limits causes, in dropped. */
static void refuse(struct bt_le_link *l,unsigned cid,unsigned length,uint8_t first,unsigned received)
{
    if(cid==BT_LE_CID_ATT&&(first==ATT_NOTIFICATION||(first&ATT_COMMAND)))++l->overflow;else ++l->dropped;
    l->skip=length-received;
}
/* One ACL packet of link i. A PDU starts with PB 0b10 and continues with 0b01; its L2CAP header gives its length. The
 * controller sends without host flow control, so every packet is taken at once: into the store, or skipped with its
 * PDU when admit() refuses it. An ATT PDU whose first packet holds only the L2CAP header waits for its opcode. */
static int acl(struct bt_le *le,unsigned i,const struct bt_h4_record *rec)
{
    struct bt_le_link *l=at(le,i);
    const uint8_t *p=rec->storage.bytes;
    if(rec->length<4||le16(p+2)+4u!=rec->length)return fault(le);
    const unsigned pb=(le16(p)>>12)&3u,n=le16(p+2);
    const uint8_t *data=p+4;
    if(pb!=1&&pb!=2)return fault(le);
    if(pb==2){
        if(l->rx_used>l->rx_open){++l->dropped;l->rx_used=l->rx_open;} /* the previous PDU never completed */
        if(l->skip){++l->dropped;l->skip=0;}
        l->undecided=0;
        const unsigned length=n>=4?le16(data):0,cid=n>=4?le16(data+2):0;
        if(n<4||length>le->pdu_max||n-4>length){++l->dropped;l->skip=n>=4&&n-4<=length?length-(n-4):0;return 1;}
        if(cid==BT_LE_CID_ATT&&n==4&&length){
            if(4u>free_bytes(l)){++l->dropped;l->skip=length;return 1;}
            l->undecided=1;
        }else if(!admit(le,l,cid,length,n>4?data[4]:0,0)){refuse(l,cid,length,n>4?data[4]:0,n-4);return 1;}
        copy(l->rx+l->rx_open,data,n);
        put16(l->rx+l->rx_open,length|((unsigned)l->security<<14));
        l->rx_used+=n;
    }else{
        if(l->skip){l->skip=n<l->skip?l->skip-n:0;return 1;}
        if(l->rx_used==l->rx_open){++l->dropped;return 1;} /* nothing to continue */
        const uint8_t *h=l->rx+l->rx_open;
        const unsigned length=rx_length(h),stored=l->rx_used-l->rx_open-4u;
        if(stored+n>length){++l->dropped;l->rx_used=l->rx_open;l->undecided=0;return 1;}
        if(l->undecided&&n){
            l->undecided=0;
            if(!admit(le,l,BT_LE_CID_ATT,length,data[0],4u)){
                l->rx_used=l->rx_open;refuse(l,BT_LE_CID_ATT,length,data[0],n);return 1;
            }
        }
        copy(l->rx+l->rx_used,data,n);
        l->rx_used+=n;
    }
    const uint8_t *frame=l->rx+l->rx_open;
    if(!l->undecided&&l->rx_used-l->rx_open-4u==rx_length(frame)){
        ++l->frames_in;
        /* A confirmation completes the transaction at receipt, even behind a request waiting for the event ring. */
        if(rx_length(frame)==1&&le16(frame+2)==BT_LE_CID_ATT&&frame[4]==0x1e){
            l->confirmed=1;
            l->rx_used=l->rx_open;
        }else{
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
            copy(l->rx+l->rx_used,(const uint8_t *)&rec->received_ticks,BT_LE_RX_TIMESTAMP_BYTES);
            l->rx_used+=BT_LE_RX_TIMESTAMP_BYTES;
            ++l->rx_timestamps;
#endif
            l->rx_open=l->rx_used;
        }
    }
    answer(le,i);
    return le->state==BT_LE_FAULT?-2:1;
}
/* Number Of Completed Packets: the controller's buffers come back. Entries for handles no link holds, which the
 * controller may report around a disconnection, are counted and otherwise ignored. */
static int completed(struct bt_le *le,const uint8_t *p,unsigned n)
{
    const unsigned count=p[2];
    if(n!=1+4*count)return fault(le);
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    unsigned credited=0;
#endif
    for(unsigned k=0;k<count;++k){
        const unsigned i=find(le,le16(p+3+4*k)&0xfffu),done=le16(p+5+4*k);
        if(i==NO_LINK){if(!le->hci->acl_owner)++le->unknown;continue;}
        if(done>at(le,i)->unacked)return fault(le);
        at(le,i)->unacked-=done;le->acl_credits+=done;
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
        credited+=done;
#endif
    }
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    if(credited){++le->nocp_events;le->nocp_packets+=credited;le->credit_stalled=0;}
#endif
    return le->hci->acl_owner?-1:1; /* a Classic host reads its own entries next */
}
/* The controller discards the link's unacknowledged packets and frees their buffers (Vol 4 Part E 4.3): the credits
 * come back. */
static void closed(struct bt_le *le,unsigned i)
{
    struct bt_le_link *l=at(le,i);
    if(le->sending&&le->sending_link==i)le->sending=2; /* the borrowed packet still leaves; its frame is gone */
    le->acl_credits+=l->unacked;l->unacked=0;
    l->state=BT_LE_CLOSED;l->want=0;l->request=BT_LE_REQUEST_NONE;
    l->tx_head=l->tx_tail=l->large_used=l->small_used=l->smp_used=0;
    l->rx_used=l->rx_open=l->skip=l->undecided=0;
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    l->rx_timestamps=0;
#endif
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
            /* A Classic host counts those buffers as its own, so the two cannot both use them. */
            if(le->hci->acl_owner)return refused(le,event,0xffu);
            const uint8_t *b=le->hci->identity.buffer_size;
            length=le16(b);count=le16(b+3);
        }
        if(length<27||!count)return fault(le);
        le->acl_length=(uint16_t)length;le->acl_capacity=le->acl_credits=count;
        le->setup=(le->hci->identity.supported_commands[25]&0x04u)?SETUP_FEATURES:SETUP_EVENTS;
        return 1;
    }
    case OP_LE_READ_LOCAL_FEATURES:{
        const uint8_t *commands=le->hci->identity.supported_commands;
        if(!status&&event==EV_COMMAND_COMPLETE&&n==12){
            le->local_features=(uint8_t)transport_features(p+6);
            le->ll_param_request=(p[6]>>1)&1u;
            le->peripheral_feature_exchange=(p[6]>>3)&1u;
            le->phy_events=(p[7]&0x09u)!=0; /* LE 2M and LE Coded, feature bits 8 and 11. */
            if(commands[35]&0x40u)le->usable_features=le->local_features&SS_BLE_PHY_2M;
        }
        le->setup=(le->local_features&SS_BLE_DATA_LENGTH)&&(commands[35]&0x08u)?SETUP_LENGTH:SETUP_EVENTS;
        return 1;
    }
    case OP_LE_READ_MAX_DATA_LENGTH:{
        if(!status&&event==EV_COMMAND_COMPLETE&&n==12){
            const struct ss_ble_data_length maximum=data_length(p+6);
            if(valid_length(&maximum)){
                le->maximum_length=maximum;
                if(le->hci->identity.supported_commands[33]&0x40u)le->usable_features|=SS_BLE_DATA_LENGTH;
            }
        }
        le->setup=SETUP_EVENTS;
        return 1;
    }
    case OP_LE_SET_EVENT_MASK:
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
        if(!l){
            if(status==0x02)le->reject=REJECT_NONE; /* the handle already closed */
            else if(status)return refused(le,event,status);
            return 1;
        }
        if(status&&l->state==BT_LE_DISCONNECTING){l->status=(uint8_t)status;closed(le,le->op_link);}
        return 1;
    case OP_LE_CONNECTION_UPDATE:
        /* Core Vol 4 Part E 7.8.18 specifies Command Status. Section 4.5.1
         * allows either envelope for Unknown HCI Command. */
        if(!l||(event!=EV_COMMAND_STATUS&&status!=0x01))return refused(le,event,status);
        if(expire_update(le,le->op_link,le->hci->transport.now))return 1;
        if(l->update==BT_LE_UPDATE_COMMAND){
            l->update_command_status=(uint8_t)status;
            if(l->peripheral&&l->state==BT_LE_CONNECTED&&(status==0x01||status==0x1a))update_l2cap(l);
            else if(status)update_done(l,status);
            else l->update=BT_LE_UPDATE_WAIT;
            return 1;
        }
        if(l->update==BT_LE_UPDATE_PEER_COMMAND)
            l->update=status?BT_LE_UPDATE_IDLE:BT_LE_UPDATE_PEER_WAIT;
        if(status&&!l->status)l->status=(uint8_t)status;
        return 1;
    case OP_LE_PARAM_REPLY:{
        /* Core Vol 4 Part E 7.8.31 and 4.5.1: Command Complete with the matching connection handle. */
        if(l&&l->state!=BT_LE_CONNECTED)return 1;   /* the link ended first */
        const int unknown=status==0x01&&(event==EV_COMMAND_STATUS||n==4);
        if(!l||(!unknown&&(event!=EV_COMMAND_COMPLETE||n!=6||le16(p+6)!=l->handle)))return refused(le,event,status);
        if(expire_update(le,le->op_link,le->hci->transport.now))return 1;
        if(l->update==BT_LE_UPDATE_PEER_COMMAND)
            l->update=status?BT_LE_UPDATE_IDLE:BT_LE_UPDATE_PEER_WAIT;
        if(status&&!l->status)l->status=(uint8_t)status;
        return 1;
    }
    case OP_LE_PARAM_NEGATIVE_REPLY:
        /* A refusal leaves the parameters as they are; a success ends in LE Connection Update Complete. */
        if(status&&l&&!l->status)l->status=(uint8_t)status;
        return 1;
    case OP_LE_READ_REMOTE_FEATURES:
        if(l&&l->state==BT_LE_CONNECTED&&l->transport_step==TRANSPORT_WAIT_FEATURES&&status)
            peer_features(le,l,status,0);
        return 1;
    case OP_LE_SET_PHY:
        if(l&&l->state==BT_LE_CONNECTED&&l->transport_step==TRANSPORT_WAIT_PHY&&status)
            phy_status(l,status);
        return 1;
    case OP_LE_SET_DATA_LENGTH:
        if(l&&l->state==BT_LE_CONNECTED&&l->transport_step==TRANSPORT_WAIT_LENGTH){
            /* Acceptance does not itself establish an effective change. */
            l->transport.length_status=event==EV_COMMAND_COMPLETE&&n==6&&le16(p+6)==l->handle?
                (uint16_t)status:0x1fu;
            l->transport_step=TRANSPORT_IDLE;
            l->transport_changed=1;
        }
        return 1;
    default:return fault(le);
    }
}
static int connection_complete(struct bt_le *le,const uint8_t *p,unsigned n)
{
    if(n!=19)return fault(le);
    const unsigned status=p[3];
    const int incoming=!status&&p[6]==1;
    const unsigned i=incoming?le->accepting:le->connecting;
    if(i==NO_LINK){
        if(!incoming)return -1;
        /* A connection can complete as advertising is disabled. Without a reserved link,
         * disconnect its handle as Zephyr does on an unmatched peripheral completion. */
        if(le->reject)return fault(le);
        le->reject_handle=le16(p+4)&0xfffu;
        le->reject=REJECT_SEND;
        return 1;
    }
    struct bt_le_link *l=at(le,i);
    if(status){l->status=(uint8_t)status;closed(le,i);return 1;}
    if(incoming){
        if(l->state!=BT_LE_FREE||p[7]>1)return fault(le);
        link_reset(l);
        l->peripheral=1;l->peer_type=p[7];copy(l->peer,p+8,6);
        bt_le_accept_cancel(le);
    }else{
        if(p[6]!=0||p[7]!=l->peer_type||!same(p+8,l->peer,6))return fault(le);
        le->connecting=NO_LINK;
    }
    l->handle=le16(p+4)&0xfffu;
    l->current=(struct bt_le_params){le16(p+14),le16(p+14),le16(p+16),le16(p+18)};
    l->connected=l->current;
    const int cancelled=l->state==BT_LE_CANCELLING;
    l->state=BT_LE_CONNECTED;l->want=0;
    if(cancelled)bt_le_disconnect(le,i);
    else transport_start(le,l);
    return 1;
}
static int transport_record(struct bt_le *le,const uint8_t *p,unsigned n)
{
    const unsigned code=p[2];
    if(!((code==LE_REMOTE_FEATURES_COMPLETE&&n==12)||(code==LE_DATA_LENGTH_CHANGE&&n==11)||
         (code==LE_PHY_UPDATE_COMPLETE&&n==6)))return -1;
    const unsigned i=find(le,le16(p+(code==LE_DATA_LENGTH_CHANGE?3:4))&0xfffu);
    if(i==NO_LINK)return -1;
    struct bt_le_link *l=at(le,i);
    if(code==LE_REMOTE_FEATURES_COMPLETE){
        if(l->state!=BT_LE_CONNECTED)return 1;
        if(l->transport_step==TRANSPORT_WAIT_FEATURES||l->transport_step==TRANSPORT_FEATURES)
            peer_features(le,l,p[3],p[3]?0:transport_features(p+6));
    }else if(code==LE_DATA_LENGTH_CHANGE){
        const struct ss_ble_data_length length=data_length(p+5);
        if(valid_length(&length)){
            if(l->transport.length.tx_octets!=length.tx_octets||l->transport.length.rx_octets!=length.rx_octets)
                ++l->timing_generation;
            l->transport.length=length;l->transport_changed=1;
        }
    }else{
        unsigned status=p[3];
        if(!status){
            if(p[6]<1||p[6]>3||p[7]<1||p[7]>3)status=0x1fu;
            else{
                if(l->transport.tx_phy!=p[6]||l->transport.rx_phy!=p[7])++l->timing_generation;
                l->transport.tx_phy=p[6];l->transport.rx_phy=p[7];l->transport_changed=1;
            }
        }
        if(l->transport_step==TRANSPORT_WAIT_PHY)phy_status(l,status);
    }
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
        if(i==NO_LINK){
            if(le->hci->acl_owner)return -1; /* a Classic link's */
            ++le->unknown;return 1;
        }
        if(at(le,i)->state==BT_LE_DISCONNECTING)return 1; /* the link is going */
        return acl(le,i,rec);
    }
    if(rec->type!=4||rec->length<2)return -1;
    const unsigned event=p[0],n=p[1];
    if(n+2u!=rec->length)return -1;
    if(le->awaiting&&rec->tag==le->tag&&((event==EV_COMMAND_COMPLETE&&n>=4&&le16(p+3)==le->op)||
                                         (event==EV_COMMAND_STATUS&&n==4&&le16(p+4)==le->op)))
        return acknowledgement(le,p,event,n);
    if(event==EV_COMPLETED_PACKETS&&n>=1)return completed(le,p,n);
    if(event==EV_DISCONNECTION_COMPLETE&&n==4){
        const unsigned handle=le16(p+3)&0xfffu;
        if(le->reject&&handle==le->reject_handle){
            if(p[2])return fault(le);
            le->reject=REJECT_NONE;
            return 1;
        }
        const unsigned i=find(le,handle);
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
            (void)expire_update(le,i,le->hci->transport.now);
            if(!p[3]){
                const uint16_t interval=le16(p+6),latency=le16(p+8);
                if(l->current.interval_min!=interval||l->current.latency!=latency)++l->timing_generation;
                l->current=(struct bt_le_params){interval,interval,latency,le16(p+10)};
                l->params_changed=1;}
            if(l->update==BT_LE_UPDATE_WAIT){
                if(l->peripheral&&l->state==BT_LE_CONNECTED&&p[3]==0x1a)update_l2cap(l);
                else update_done(l,p[3]);
            }
            if(l->update==BT_LE_UPDATE_L2CAP_WAIT&&l->update_status==UPDATE_HCI_PENDING&&
               (l->update_command_status!=0xffu||
                (!p[3]&&l->current.interval_min>=l->reply_params.interval_min&&
                 l->current.interval_min<=l->reply_params.interval_max&&l->current.latency<=l->reply_params.latency))){
                update_done(l,p[3]);
                if(l->update_command_status==0xffu)l->update=BT_LE_UPDATE_L2CAP_WAIT;
            }
            if(l->update==BT_LE_UPDATE_PEER_WAIT)l->update=BT_LE_UPDATE_IDLE;
            return 1;
        }
        if(p[2]==LE_REMOTE_PARAM_REQUEST&&n==11){
            const unsigned i=find(le,le16(p+3)&0xfffu);
            if(i==NO_LINK)return -1;
            struct bt_le_link *l=at(le,i);
            /* The link layer runs one procedure at a time, so a second request of its own cannot arrive before the
             * answer. The peripheral's L2CAP request that the application has not answered is refused for this one. */
            if(l->request==BT_LE_REQUEST_LL)return fault(le);
            if(l->request==BT_LE_REQUEST_L2CAP)(void)bt_le_param_reply(le,i,0,0);
            l->request=BT_LE_REQUEST_LL;
            l->request_params=(struct bt_le_params){le16(p+5),le16(p+7),le16(p+9),le16(p+11)};
            return 1;
        }
        return transport_record(le,p,n);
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
    case SETUP_FEATURES:return issue(le,OP_LE_READ_LOCAL_FEATURES,NO_LINK,p,0,now);
    case SETUP_LENGTH:return issue(le,OP_LE_READ_MAX_DATA_LENGTH,NO_LINK,p,0,now);
    case SETUP_EVENTS:
        p[0]=LE_EVENTS;
        if(le->security){p[0]|=0x80u;p[1]=1u;} /* P-256 and DHKey complete, bits 7 and 8 */
        if(le->local_features&SS_BLE_DATA_LENGTH)p[0]|=0x40u; /* Data Length Change, bit 6 */
        if(le->phy_events)p[1]|=0x08u; /* PHY Update Complete, bit 11 */
        return issue(le,OP_LE_SET_EVENT_MASK,NO_LINK,p,8,now);
    default:return 1;
    }
}
static int transport_command(struct bt_le *le,unsigned i,uint64_t now)
{
    struct bt_le_link *l=at(le,i);
    uint8_t p[7]={0};
    unsigned op,wait,n;
    put16(p,l->handle);
    switch(l->transport_step){
    case TRANSPORT_FEATURES:
        op=OP_LE_READ_REMOTE_FEATURES;wait=TRANSPORT_WAIT_FEATURES;n=2;break;
    case TRANSPORT_PHY:
        op=OP_LE_SET_PHY;wait=TRANSPORT_WAIT_PHY;n=7;
        p[3]=p[4]=LE_PHY_2M_MASK;break;
    case TRANSPORT_LENGTH:
        op=OP_LE_SET_DATA_LENGTH;wait=TRANSPORT_WAIT_LENGTH;n=6;
        put16(p+2,le->maximum_length.tx_octets);put16(p+4,le->maximum_length.tx_us);break;
    default:return 0;
    }
    const int r=issue(le,(uint16_t)op,i,p,n,now);
    if(r==1){l->transport_step=(uint8_t)wait;l->transport_by=now+LE_PROCEDURE_US;}
    return r;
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
    if(r==1){
        l->want=0;
        if((op==OP_LE_CONNECTION_UPDATE||op==OP_LE_PARAM_REPLY)&&l->update!=BT_LE_UPDATE_L2CAP_WAIT){
            if(l->update==BT_LE_UPDATE_QUEUED)l->update=BT_LE_UPDATE_COMMAND;
            else{
                l->update=BT_LE_UPDATE_PEER_COMMAND;
                /* The LL Connection Parameters Request has the Core response timer. The direct LL Connection
                 * Update, including after an accepted L2CAP request, is exempt (Vol 6 Part B 5.2). */
                l->procedure_by=op==OP_LE_PARAM_REPLY?now+LE_PROCEDURE_US:UINT64_MAX;
            }
        }
    }
    return r;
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
    if(f->bytes==l->smp)l->smp_used=0;
    else if(f->bytes>=l->small)l->small_used&=~(1u<<(unsigned)((f->bytes-l->small)/BT_LE_SMALL_FRAME));
    else l->large_used&=~(1u<<(unsigned)((f->bytes-l->large)/(4u+le->att_mtu)));
    ++l->tx_tail;++l->frames_out;
}
int bt_le_owns(const struct bt_le *le,unsigned handle){return find(le,handle)!=NO_LINK;}
void bt_le_sent(struct bt_le *le)
{
    const struct bt_h4 *t=&le->hci->transport;
    if(le->sending&&t->tx_offset==t->tx_length){if(le->sending==1)frame_sent(le,le->sending_link);le->sending=0;}
}
int bt_le_advance(struct bt_le *le,uint64_t now)
{
    if(!le||le->state==BT_LE_OFF||le->state==BT_LE_FAULT)return -1;
    const struct bt_h4 *t=&le->hci->transport;
    bt_le_sent(le);
    for(unsigned i=0;i<le->count;++i){
        struct bt_le_link *l=at(le,i);
        if(l->state==BT_LE_CONNECTING&&now>=l->procedure_by)bt_le_disconnect(le,i);
        if(l->state==BT_LE_CONNECTED){
            if(expire_update(le,i,now))continue;
            answer(le,i);
            if(l->update==BT_LE_UPDATE_L2CAP_QUEUED){
                /* If LL parameter request is unsupported, Vol 3 Part A 4.20 provides the peripheral's fallback. */
                if(l->procedure_by-now<LE_SIGNAL_RTX_MIN_US)update_done(l,SS_BLE_PARAM_UPDATE_TIMEOUT);
                else{
                    const uint8_t id=l->update_id==UINT8_MAX?1:(uint8_t)(l->update_id+1);
                    uint8_t request[12]={SIG_PARAMETER_UPDATE_REQUEST,id,8,0};
                    params_put(request+4,&l->reply_params);
                    const int sent=bt_le_send(le,i,BT_LE_CID_SIGNAL,0,request,sizeof(request));
                    if(sent==1){
                        l->update=BT_LE_UPDATE_L2CAP_WAIT;l->update_id=id;
                        if(l->procedure_by-now>LE_SIGNAL_RTX_MAX_US)l->procedure_by=now+LE_SIGNAL_RTX_MAX_US;
                    }
                    if(sent<0)return fault(le);
                }
            }
            if(now>=l->transport_by){
                if(l->transport_step==TRANSPORT_WAIT_FEATURES)peer_features(le,l,SS_BLE_TRANSPORT_TIMEOUT,0);
                if(l->transport_step==TRANSPORT_WAIT_PHY)phy_status(l,SS_BLE_TRANSPORT_TIMEOUT);
            }
        }
    }
    if(le->state==BT_LE_FAULT)return -1;
    if(le->reject==REJECT_WAIT&&now>=le->reject_by)return fault(le);
    if(!le->awaiting){
        if(le->state==BT_LE_SETUP){if(setup_command(le,now)<0)return -1;}
        else if(le->reject==REJECT_SEND){
            uint8_t p[3]={0,0,0x13};
            put16(p,le->reject_handle);
            const int sent=issue(le,OP_DISCONNECT,NO_LINK,p,sizeof(p),now);
            if(sent<0)return -1;
            if(sent){le->reject=REJECT_WAIT;le->reject_by=now+le->command_timeout_us;}
        }
        else for(unsigned k=0;k<le->count&&!le->awaiting;++k)
            if(at(le,k)->want&&link_command(le,k,now)<0)return -1;
        if(le->state==BT_LE_IDLE&&le->reject==REJECT_NONE)
            for(unsigned i=0;i<le->count&&!le->awaiting;++i)
                if(at(le,i)->state==BT_LE_CONNECTED&&transport_command(le,i,now)<0)return -1;
    }
    /* One packet at a time, the links in turn. */
    if(!le->sending&&t->tx_offset==t->tx_length){
        if(le->acl_credits){
            for(unsigned k=0;k<le->count;++k){
                const unsigned i=(le->next_tx+k)%le->count;
                const struct bt_le_link *l=at(le,i);
                if(l->state!=BT_LE_CONNECTED||l->tx_head==l->tx_tail)continue;
                if(send_packet(le,i,now)<0)return -1;
                le->next_tx=i+1;
                break;
            }
        }
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
        else if(!le->credit_stalled){
            for(unsigned k=0;k<le->count;++k){
                const struct bt_le_link *l=at(le,k);
                if(l->state==BT_LE_CONNECTED&&l->tx_head!=l->tx_tail){
                    ++le->credit_stalls;le->credit_stalled=1;break;
                }
            }
        }
#endif
    }
    return 1;
}
const uint8_t *bt_le_receive(const struct bt_le *le,unsigned i,size_t *n)
{
    if(!le||i>=le->count||!n)return 0;
    const struct bt_le_link *l=at(le,i);
    if(l->state!=BT_LE_CONNECTED||!l->rx_open||le16(l->rx+2)!=BT_LE_CID_ATT)return 0;
    *n=rx_length(l->rx);
    return l->rx+4;
}
void bt_le_receive_release(struct bt_le *le,unsigned i)
{
    size_t n;
    if(bt_le_receive(le,i,&n)){consume(at(le,i),0);answer(le,i);}
}
unsigned bt_le_receive_security(const struct bt_le *le,unsigned i)
{
    return le16(at(le,i)->rx)>>14;
}
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
uint64_t bt_le_receive_ticks(const struct bt_le *le,unsigned i)
{
    const struct bt_le_link *l=at(le,i);
    uint64_t ticks;
    copy((uint8_t *)&ticks,l->rx+4u+rx_length(l->rx),sizeof(ticks));
    return ticks;
}
#endif
static unsigned smp_offset(const struct bt_le_link *l)
{
    for(unsigned offset=0;offset<l->rx_open;offset+=4u+rx_length(l->rx+offset)+BT_LE_RX_TIMESTAMP_BYTES)
        if(le16(l->rx+offset+2u)==BT_LE_CID_SMP)return offset;
    return l->rx_open;
}
const uint8_t *bt_le_receive_smp(const struct bt_le *le,unsigned i,size_t *n,unsigned *security)
{
    const struct bt_le_link *l=at(le,i);
    if(l->state!=BT_LE_CONNECTED)return 0;
    const unsigned offset=smp_offset(l);
    if(offset==l->rx_open)return 0;
    *n=rx_length(l->rx+offset);
    *security=le16(l->rx+offset)>>14;
    return l->rx+offset+4u;
}
void bt_le_receive_smp_release(struct bt_le *le,unsigned i)
{
    struct bt_le_link *l=at(le,i);
    const unsigned offset=smp_offset(l);
    if(offset<l->rx_open){consume(l,offset);answer(le,i);}
}
uint64_t bt_le_next_deadline(const struct bt_le *le,uint64_t until)
{
    if(!le)return until;
    if(le->reject==REJECT_WAIT&&le->reject_by<until)until=le->reject_by;
    for(unsigned i=0;i<le->count;++i){
        const struct bt_le_link *l=at(le,i);
        if(l->state==BT_LE_CONNECTING&&l->procedure_by<until)until=l->procedure_by;
        if(l->state==BT_LE_CONNECTED&&timed_update(l)&&l->procedure_by<until)until=l->procedure_by;
        if(l->state==BT_LE_CONNECTED&&l->transport_by<until&&
           (l->transport_step==TRANSPORT_WAIT_FEATURES||l->transport_step==TRANSPORT_WAIT_PHY))
            until=l->transport_by;
    }
    return until;
}
