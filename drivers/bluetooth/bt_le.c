#include "bt_le.h"

/* HCI opcodes and events (Core 5.4 Vol 4 Part E 7). */
#define OP_DISCONNECT 0x0406u
#define OP_LE_READ_BUFFER_SIZE 0x2002u
#define OP_LE_CREATE_CONNECTION 0x200du
#define OP_LE_CREATE_CONNECTION_CANCEL 0x200eu
#define EV_DISCONNECTION_COMPLETE 0x05u
#define EV_COMMAND_COMPLETE 0x0eu
#define EV_COMMAND_STATUS 0x0fu
#define EV_COMPLETED_PACKETS 0x13u
#define EV_LE_META 0x3eu
#define LE_CONNECTION_COMPLETE 0x01u
#define LE_CONNECTION_UPDATE_COMPLETE 0x03u
/* Linux's LE connection defaults (hci_alloc_dev, net/bluetooth/hci_core.c:2480-2485): scan interval and window
 * 0x0060 (60 ms, continuous while initiating), connection interval 0x0018 to 0x0028 (30 to 50 ms), latency 0 and
 * supervision timeout 0x002a (420 ms), which exceeds the (1 + latency) x 2 x 50 ms = 100 ms the specification requires
 * (Vol 4 Part E 7.8.12). */
#define SCAN_CONNECT 0x0060u
#define INTERVAL_MIN 0x0018u
#define INTERVAL_MAX 0x0028u
#define SUPERVISION 0x002au
/* L2CAP LE signalling codes (Vol 3 Part A 4) and the Security Manager's (Vol 3 Part H 3.3). */
#define SIG_COMMAND_REJECT 0x01u
#define SIG_PARAMETER_UPDATE_REQUEST 0x12u
#define SIG_PARAMETER_UPDATE_RESPONSE 0x13u
#define SMP_PAIRING_REQUEST 0x01u
#define SMP_PAIRING_FAILED 0x05u
#define SMP_SECURITY_REQUEST 0x0bu
#define SMP_PAIRING_NOT_SUPPORTED 0x05u

/* The drivers build freestanding, without the C library. */
static void copy(uint8_t *to,const uint8_t *from,size_t n){for(size_t i=0;i<n;++i)to[i]=from[i];}
static int same(const uint8_t *a,const uint8_t *b,size_t n){for(size_t i=0;i<n;++i)if(a[i]!=b[i])return 0;return 1;}
static uint16_t le16(const uint8_t *p){return (uint16_t)(p[0]|p[1]<<8);}
static void put16(uint8_t *p,unsigned v){p[0]=(uint8_t)v;p[1]=(uint8_t)(v>>8);}
static int fault(struct bt_le *le){le->state=BT_LE_FAULT;return -2;}
static unsigned queued(const struct bt_le *le){return le->tx_head-le->tx_tail;}

int bt_le_init(struct bt_le *le,struct bt_hci *h,uint64_t command_timeout_us)
{
    if(!le||!h||h->self!=h||h->state!=BT_HCI_IDENTIFIED||h->acl_owner||!command_timeout_us)return -1;
    *le=(struct bt_le){0};
    le->hci=h;le->command_timeout_us=command_timeout_us;
    h->acl_owner=le;
    le->want=OP_LE_READ_BUFFER_SIZE;le->state=BT_LE_SETUP;
    return 1;
}
int bt_le_connect(struct bt_le *le,uint8_t type,const uint8_t address[6],uint64_t deadline)
{
    if(!le||!address||type>1)return -1;
    if(le->state==BT_LE_SETUP)return 0;
    if(le->state!=BT_LE_IDLE&&le->state!=BT_LE_CLOSED)return -1;
    le->peer_type=type;copy(le->peer,address,6);le->connect_by=deadline;
    le->status=0;le->reason=0;le->handle=0;le->interval=le->latency=le->supervision=0;
    le->connected_interval=le->connected_latency=le->connected_supervision=le->updates=0;
    le->tx_head=le->tx_tail=0;le->sending=0;le->rx_length=le->rx_expected=le->rx_ready=le->rx_dropping=0;
    le->want=OP_LE_CREATE_CONNECTION;le->state=BT_LE_CONNECTING;
    return 1;
}
int bt_le_disconnect(struct bt_le *le)
{
    if(!le)return -1;
    if(le->state==BT_LE_CONNECTING){le->state=BT_LE_CANCELLING;if(!le->awaiting)le->want=OP_LE_CREATE_CONNECTION_CANCEL;return 1;}
    if(le->state==BT_LE_CANCELLING||le->state==BT_LE_DISCONNECTING||le->state==BT_LE_CLOSED)return 1;
    if(le->state!=BT_LE_CONNECTED)return -1;
    le->want=OP_DISCONNECT;le->state=BT_LE_DISCONNECTING;
    return 1;
}
int bt_le_send(struct bt_le *le,unsigned cid,const uint8_t *p,size_t n)
{
    if(!le||(!p&&n)||n>BT_LE_MTU||cid<BT_LE_CID_ATT||cid>BT_LE_CID_SMP)return -1;
    if(le->state!=BT_LE_CONNECTED)return -1;
    if(queued(le)>=BT_LE_TX)return 0;
    struct bt_le_frame *f=&le->tx[le->tx_head%BT_LE_TX];
    put16(f->bytes,(unsigned)n);put16(f->bytes+2,cid);
    if(n)copy(f->bytes+4,p,n);
    f->length=(uint8_t)(4+n);
    ++le->tx_head;
    return 1;
}

/* --- received frames ----------------------------------------------------------------------------------------------- */
/* A reply on a fixed channel the stack answers itself: 1 queued or nothing to answer, 0 no room yet. */
static int signal_frame(struct bt_le *le,const uint8_t *p,unsigned n)
{
    if(n<4)return 1;
    const unsigned code=p[0],id=p[1];
    /* Responses (even codes beyond the reject) to requests this host never sent, and a reject, need no answer. */
    if(code==SIG_COMMAND_REJECT||code==SIG_PARAMETER_UPDATE_RESPONSE||!id)return 1;
    uint8_t r[6];unsigned length;
    if(code==SIG_PARAMETER_UPDATE_REQUEST){r[0]=SIG_PARAMETER_UPDATE_RESPONSE;put16(r+4,1);length=2;}
    else{r[0]=SIG_COMMAND_REJECT;put16(r+4,0);length=2;} /* reason 0: command not understood */
    r[1]=(uint8_t)id;put16(r+2,length);
    const int q=bt_le_send(le,BT_LE_CID_SIGNAL,r,4+length);
    if(q==1)++le->signal_replies;
    return q;
}
static int smp_frame(struct bt_le *le,const uint8_t *p,unsigned n)
{
    if(!n||(p[0]!=SMP_PAIRING_REQUEST&&p[0]!=SMP_SECURITY_REQUEST))return 1;
    const uint8_t r[2]={SMP_PAIRING_FAILED,SMP_PAIRING_NOT_SUPPORTED};
    const int q=bt_le_send(le,BT_LE_CID_SMP,r,2);
    if(q==1)++le->smp_replies;
    return q;
}
/* The reassembled frame in rx: ATT waits for the upper layer; the others are answered here. */
static int frame(struct bt_le *le)
{
    const unsigned n=le16(le->rx),cid=le16(le->rx+2);
    if(cid==BT_LE_CID_ATT){le->rx_ready=1;return 1;}
    int r=1;
    if(cid==BT_LE_CID_SIGNAL)r=signal_frame(le,le->rx+4,n);
    else if(cid==BT_LE_CID_SMP)r=smp_frame(le,le->rx+4,n);
    else ++le->dropped; /* no connection-oriented channel is open */
    if(r==1)le->rx_length=le->rx_expected=0;
    return r;
}
/* One ACL packet of the link. Host-bound LE packets start a frame with PB 0b10 and continue it with 0b01. */
static int acl(struct bt_le *le,const struct bt_h4_record *rec)
{
    const uint8_t *p=rec->storage.bytes;
    if(rec->length<4||le16(p+2)+4u!=rec->length)return fault(le);
    const unsigned pb=(le16(p)>>12)&3u,n=le16(p+2);
    const uint8_t *data=p+4;
    /* A frame the upper layer holds, or one whose reply found no room yet, keeps the next packet waiting. */
    if(le->rx_ready||(le->rx_expected&&le->rx_length==le->rx_expected))return 0;
    if(pb==2){
        if(le->rx_length||le->rx_dropping)++le->dropped; /* an unfinished frame is abandoned */
        le->rx_length=0;le->rx_dropping=0;
        if(n<4){++le->dropped;return 1;}
        const unsigned total=le16(data)+4u;
        if(total>BT_LE_FRAME){++le->dropped;le->rx_dropping=1;le->rx_expected=total;le->rx_length=n;
            if(le->rx_length>=total){le->rx_dropping=0;le->rx_length=le->rx_expected=0;}
            return 1;}
        le->rx_expected=total;
    }else if(pb==1){
        if(!le->rx_expected){++le->dropped;return 1;}
        if(le->rx_dropping){le->rx_length+=n;if(le->rx_length>=le->rx_expected)le->rx_dropping=0,le->rx_length=le->rx_expected=0;return 1;}
    }else return fault(le);
    if(le->rx_length+n>le->rx_expected){++le->dropped;le->rx_length=le->rx_expected=0;return 1;}
    copy(le->rx+le->rx_length,data,n);le->rx_length+=n;
    if(le->rx_length<le->rx_expected)return 1;
    ++le->frames_in;
    const int r=frame(le);
    return r<0?fault(le):1; /* a reply without room is retried from rx by bt_le_advance */
}
/* Number Of Completed Packets: the link's credits come back. */
static int completed(struct bt_le *le,const uint8_t *p,unsigned n)
{
    const unsigned count=p[2];
    if(n!=1+4*count)return fault(le);
    for(unsigned i=0;i<count;++i){
        const unsigned handle=le16(p+3+4*i)&0xfffu,done=le16(p+5+4*i);
        if(handle!=le->handle||(le->state!=BT_LE_CONNECTED&&le->state!=BT_LE_DISCONNECTING))continue;
        if(done>le->acl_capacity-le->acl_credits)return fault(le);
        le->acl_credits+=done;
    }
    return 1;
}
static void closed(struct bt_le *le)
{
    le->state=BT_LE_CLOSED;le->want=0;
    /* The controller discards the link's unacknowledged packets, and their buffers are the host's again
     * (Vol 4 Part E 4.3). */
    le->acl_credits=le->acl_capacity;le->sending=0;le->tx_head=le->tx_tail=0;
}
static int acknowledgement(struct bt_le *le,const uint8_t *p,unsigned event,unsigned n)
{
    const unsigned status=event==EV_COMMAND_COMPLETE?p[5]:p[2];
    le->awaiting=0;
    switch(le->op){
    case OP_LE_READ_BUFFER_SIZE:{
        if(event!=EV_COMMAND_COMPLETE||n!=7||status){le->status=(uint8_t)status;return fault(le);}
        unsigned length=le16(p+6),count=p[8];
        if(!count){ /* shared with BR/EDR: Read Buffer Size's ACL length and count */
            const uint8_t *b=le->hci->identity.buffer_size;
            length=le16(b);count=le16(b+3);
        }
        if(length<BT_LE_FRAME||!count)return fault(le);
        le->acl_length=(uint16_t)length;le->acl_capacity=le->acl_credits=count;
        le->state=BT_LE_IDLE;
        return 1;
    }
    case OP_LE_CREATE_CONNECTION:
        if(status){le->status=(uint8_t)status;closed(le);}
        return 1;
    case OP_LE_CREATE_CONNECTION_CANCEL:
        /* Command Disallowed means the connection completed first; its completion event follows either way. */
        return 1;
    case OP_DISCONNECT:
        if(status){le->status=(uint8_t)status;closed(le);}
        return 1;
    default:return fault(le);
    }
}
static int connection_complete(struct bt_le *le,const uint8_t *p,unsigned n)
{
    if(n!=19)return fault(le);
    if(le->state!=BT_LE_CONNECTING&&le->state!=BT_LE_CANCELLING)return -1;
    const unsigned status=p[3];
    if(status){le->status=(uint8_t)status;closed(le);return 1;}
    /* The central role, with the advertiser this object asked for. */
    if(p[6]!=0||p[7]!=le->peer_type||!same(p+8,le->peer,6))return fault(le);
    le->handle=le16(p+4)&0xfffu;le->interval=le16(p+14);le->latency=le16(p+16);le->supervision=le16(p+18);
    le->connected_interval=le->interval;le->connected_latency=le->latency;le->connected_supervision=le->supervision;
    le->updates=0;
    le->acl_credits=le->acl_capacity;
    if(le->state==BT_LE_CANCELLING){le->state=BT_LE_CONNECTED;return bt_le_disconnect(le)==1?1:fault(le);}
    le->state=BT_LE_CONNECTED;
    return 1;
}
int bt_le_record(struct bt_le *le,const struct bt_h4_record *rec)
{
    if(!le||!rec||le->state==BT_LE_OFF)return -1;
    if(le->state==BT_LE_FAULT)return -2;
    const uint8_t *p=rec->storage.bytes;
    if(rec->type==2){
        if(rec->length<4||(le16(p)&0xfffu)!=le->handle||
           (le->state!=BT_LE_CONNECTED&&le->state!=BT_LE_DISCONNECTING))return -1;
        if(le->state==BT_LE_DISCONNECTING)return 1; /* the link is going; its data is not delivered */
        return acl(le,rec);
    }
    if(rec->type!=4||rec->length<2)return -1;
    const unsigned event=p[0],n=p[1];
    if(n+2u!=rec->length)return -1;
    if(le->awaiting&&rec->tag==le->tag&&((event==EV_COMMAND_COMPLETE&&n>=4&&le16(p+3)==le->op)||
                                         (event==EV_COMMAND_STATUS&&n==4&&le16(p+4)==le->op)))
        return acknowledgement(le,p,event,n);
    if(event==EV_COMPLETED_PACKETS&&n>=1){
        /* Taken only when every entry is the link's; any other handle is not this owner's to account. */
        const unsigned count=p[2];
        if(n!=1+4*count)return -1;
        for(unsigned i=0;i<count;++i)if((le16(p+3+4*i)&0xfffu)!=le->handle||!le->acl_capacity)return -1;
        return completed(le,p,n);
    }
    if(event==EV_DISCONNECTION_COMPLETE&&n==4){
        if((le16(p+3)&0xfffu)!=le->handle||(le->state!=BT_LE_CONNECTED&&le->state!=BT_LE_DISCONNECTING))return -1;
        if(p[2])return fault(le);
        le->reason=p[5];closed(le);
        return 1;
    }
    if(event==EV_LE_META&&n>=1){
        if(p[2]==LE_CONNECTION_COMPLETE)return connection_complete(le,p,n);
        if(p[2]==LE_CONNECTION_UPDATE_COMPLETE&&n==10&&(le16(p+4)&0xfffu)==le->handle&&le->state==BT_LE_CONNECTED){
            if(!p[3]){le->interval=le16(p+6);le->latency=le16(p+8);le->supervision=le16(p+10);++le->updates;}
            return 1;
        }
    }
    return -1;
}

/* --- transmission -------------------------------------------------------------------------------------------------- */
static int command(struct bt_le *le,uint64_t now)
{
    uint8_t p[25]={0};size_t n=0;
    switch(le->want){
    case OP_LE_READ_BUFFER_SIZE:case OP_LE_CREATE_CONNECTION_CANCEL:break;
    case OP_LE_CREATE_CONNECTION:
        put16(p,SCAN_CONNECT);put16(p+2,SCAN_CONNECT);
        p[4]=0;                         /* no filter accept list: the peer address below */
        p[5]=le->peer_type;copy(p+6,le->peer,6);
        p[12]=0;                        /* own address: the controller's public address */
        put16(p+13,INTERVAL_MIN);put16(p+15,INTERVAL_MAX);put16(p+17,0);put16(p+19,SUPERVISION);
        put16(p+21,0);put16(p+23,0);    /* connection event length: no preference */
        n=25;break;
    case OP_DISCONNECT:put16(p,le->handle);p[2]=0x13;n=3;break;
    default:return 1;
    }
    const int r=bt_hci_request(le->hci,le->want,p,n,now+le->command_timeout_us);
    if(r<0)return fault(le);
    if(r==1){le->awaiting=1;le->op=le->want;le->tag=le->hci->command_tag;le->want=0;}
    return 1;
}
int bt_le_advance(struct bt_le *le,uint64_t now)
{
    if(!le||le->state==BT_LE_OFF)return -1;
    if(le->state==BT_LE_FAULT)return -1;
    if(le->state==BT_LE_CONNECTING&&now>=le->connect_by&&!le->awaiting){le->state=BT_LE_CANCELLING;le->want=OP_LE_CREATE_CONNECTION_CANCEL;}
    if(le->state==BT_LE_CANCELLING&&!le->awaiting&&le->op==OP_LE_CREATE_CONNECTION&&!le->want)
        le->want=OP_LE_CREATE_CONNECTION_CANCEL;
    if(le->want&&!le->awaiting&&command(le,now)<0)return -1;
    const struct bt_h4 *t=&le->hci->transport;
    /* The frame H4 borrowed has gone once its last byte is accepted. */
    if(le->sending&&t->tx_offset==t->tx_length){le->sending=0;++le->tx_tail;++le->frames_out;}
    /* A reassembled signalling or Security Manager frame whose reply found no room. */
    if(!le->rx_ready&&le->rx_expected&&le->rx_length==le->rx_expected&&le->state==BT_LE_CONNECTED&&frame(le)<0)return -1;
    if(le->state==BT_LE_CONNECTED&&!le->sending&&queued(le)&&le->acl_credits&&t->tx_offset==t->tx_length){
        const struct bt_le_frame *f=&le->tx[le->tx_tail%BT_LE_TX];
        /* PB 0b00: the start of a non-automatically-flushable PDU, the only start a host may send on LE-U
         * (Vol 4 Part E 5.4.2). */
        const int r=bt_h4_acl(&le->hci->transport,(uint16_t)le->handle,f->bytes,f->length,now+le->command_timeout_us);
        if(r<0){(void)fault(le);return -1;}
        if(r==1){le->sending=1;--le->acl_credits;}
    }
    return 1;
}
const uint8_t *bt_le_receive(const struct bt_le *le,size_t *n)
{
    if(!le||!n||!le->rx_ready)return 0;
    *n=le16(le->rx);
    return le->rx+4;
}
void bt_le_receive_release(struct bt_le *le)
{
    if(le&&le->rx_ready){le->rx_ready=0;le->rx_length=le->rx_expected=0;}
}
uint64_t bt_le_next_deadline(const struct bt_le *le,uint64_t until)
{
    if(le&&le->state==BT_LE_CONNECTING&&le->connect_by<until)return le->connect_by;
    return until;
}
