#include "bt_gatt.h"

/* ATT opcodes (Core 5.4 Vol 3 Part F 3.4) and GATT attribute types (Vol 3 Part G 3). */
#define ERROR_RSP 0x01u
#define EXCHANGE_MTU_REQ 0x02u
#define FIND_INFORMATION_REQ 0x04u
#define FIND_BY_TYPE_VALUE_REQ 0x06u
#define READ_BY_TYPE_REQ 0x08u
#define READ_REQ 0x0au
#define READ_BLOB_REQ 0x0cu
#define READ_BY_GROUP_TYPE_REQ 0x10u
#define WRITE_REQ 0x12u
#define WRITE_CMD 0x52u
#define PRIMARY_SERVICE 0x2800u
#define CHARACTERISTIC 0x2803u
/* Error codes that end a procedure normally: Attribute Not Found ends a discovery or read by UUID (Vol 3 Part G 4.4 to
 * 4.7, 4.8.2); Attribute Not Long and Invalid Offset end a long read whose value filled the previous response exactly
 * (4.8.3). */
#define ATTRIBUTE_NOT_FOUND 0x0au
#define ATTRIBUTE_NOT_LONG 0x0bu
#define INVALID_OFFSET 0x07u

static void copy(uint8_t *to,const uint8_t *from,size_t n){for(size_t i=0;i<n;++i)to[i]=from[i];}
static unsigned le16(const uint8_t *p){return (unsigned)(p[0]|p[1]<<8);}
static void put16(uint8_t *p,unsigned v){p[0]=(uint8_t)v;p[1]=(uint8_t)(v>>8);}
static void set_uuid(struct ss_ble_event *e,const uint8_t *p,unsigned length)
{
    e->uuid_length=(uint8_t)length;
    for(unsigned i=0;i<16;++i)e->uuid[i]=0;
    copy(e->uuid,p,length);
}

void bt_gatt_init(struct bt_gatt *g,unsigned own_mtu)
{
    g->state=BT_GATT_IDLE;g->mtu=23;g->own_mtu=own_mtu;g->exchanging=0;
    if(own_mtu>23){
        g->request[0]=EXCHANGE_MTU_REQ;put16(g->request+1,own_mtu);g->request_length=3;
        g->exchanging=1;g->state=BT_GATT_SEND;
    }
}
void bt_gatt_peer_mtu(struct bt_gatt *g,unsigned client_mtu)
{
    const unsigned m=client_mtu<g->own_mtu?client_mtu:g->own_mtu;
    g->mtu=m<23?23:m;
}
/* The request that continues or starts the operation from handle g->next. */
static void build(struct bt_gatt *g)
{
    const struct ss_ble_gatt_op *o=&g->op;
    uint8_t *r=g->request;
    unsigned n=0;
    switch(o->kind){
    case SS_BLE_DISCOVER_SERVICES:
        put16(r+1,g->next);put16(r+3,o->end);put16(r+5,PRIMARY_SERVICE);
        if(o->uuid_length){r[0]=FIND_BY_TYPE_VALUE_REQ;copy(r+7,o->uuid,o->uuid_length);n=7+o->uuid_length;}
        else{r[0]=READ_BY_GROUP_TYPE_REQ;n=7;}
        break;
    case SS_BLE_DISCOVER_CHARACTERISTICS:
        r[0]=READ_BY_TYPE_REQ;put16(r+1,g->next);put16(r+3,o->end);put16(r+5,CHARACTERISTIC);n=7;break;
    case SS_BLE_DISCOVER_DESCRIPTORS:r[0]=FIND_INFORMATION_REQ;put16(r+1,g->next);put16(r+3,o->end);n=5;break;
    case SS_BLE_READ:
        if(!g->value_length){r[0]=READ_REQ;put16(r+1,o->handle);n=3;}
        else{r[0]=READ_BLOB_REQ;put16(r+1,o->handle);put16(r+3,g->value_length);n=5;}
        break;
    case SS_BLE_READ_BY_UUID:
        r[0]=READ_BY_TYPE_REQ;put16(r+1,g->next);put16(r+3,o->end);copy(r+5,o->uuid,o->uuid_length);
        n=5+o->uuid_length;break;
    default: /* writes */
        r[0]=o->kind==SS_BLE_WRITE?WRITE_REQ:WRITE_CMD;put16(r+1,o->handle);copy(r+3,g->data,o->length);
        n=3+o->length;break;
    }
    g->request_length=n;g->state=BT_GATT_SEND;
}
int bt_gatt_check(const struct ss_ble_gatt_op *o,unsigned mtu)
{
    if(!o||o->kind<SS_BLE_DISCOVER_SERVICES||o->kind>SS_BLE_WRITE_COMMAND)return 0;
    const int ranged=o->kind==SS_BLE_DISCOVER_SERVICES||o->kind==SS_BLE_DISCOVER_CHARACTERISTICS||
        o->kind==SS_BLE_DISCOVER_DESCRIPTORS||o->kind==SS_BLE_READ_BY_UUID;
    const int write=o->kind==SS_BLE_WRITE||o->kind==SS_BLE_WRITE_COMMAND;
    if(ranged&&(!o->start||o->start>o->end))return 0;
    if((o->kind==SS_BLE_READ||write)&&!o->handle)return 0;
    if(o->uuid_length&&o->uuid_length!=2&&o->uuid_length!=16)return 0;
    if(o->kind==SS_BLE_READ_BY_UUID&&!o->uuid_length)return 0;
    if(o->kind!=SS_BLE_DISCOVER_SERVICES&&o->kind!=SS_BLE_READ_BY_UUID&&o->uuid_length)return 0;
    if(write)return (o->data||!o->length)&&o->length+3u<=mtu;
    return !o->length;
}
int bt_gatt_start(struct bt_gatt *g,const struct ss_ble_gatt_op *o)
{
    if(!g||!bt_gatt_check(o,g->mtu))return -1;
    if(g->state!=BT_GATT_IDLE)return 0;
    g->op=*o;g->op.data=0;
    if(o->kind==SS_BLE_WRITE||o->kind==SS_BLE_WRITE_COMMAND)copy(g->data,o->data,o->length);
    g->next=o->start;g->value_length=0;g->status=0;
    build(g);
    return 1;
}
const uint8_t *bt_gatt_request(const struct bt_gatt *g,size_t *n)
{
    if(g->state!=BT_GATT_SEND)return 0;
    *n=g->request_length;
    return g->request;
}
void bt_gatt_sent(struct bt_gatt *g)
{
    if(g->state!=BT_GATT_SEND)return;
    if(!g->exchanging&&g->op.kind==SS_BLE_WRITE_COMMAND){g->status=0;g->state=BT_GATT_DONE;}
    else g->state=BT_GATT_WAIT;
}
int bt_gatt_waiting(const struct bt_gatt *g){return g->state==BT_GATT_WAIT;}
static int finish(struct bt_gatt *g,unsigned status){g->status=status;g->state=BT_GATT_DONE;return 0;}
/* After a response's entries: the next request from `last` + 1, or the end of the range. */
static int advance(struct bt_gatt *g,unsigned last)
{
    if(last<g->next)return finish(g,SS_BLE_GATT_MALFORMED); /* a response that does not advance */
    if(last>=g->op.end||last==0xffffu)return finish(g,0);
    g->next=last+1u;build(g);
    return 0;
}
/* The first look at a response: its opcode answers the request, and its fixed part has the right length. Entries start
 * at g->parse. 1 to parse entries, 0 consumed, -1 not a response to the request. */
static int accept(struct bt_gatt *g,const uint8_t *p,size_t n)
{
    const unsigned request=g->request[0];
    if(!n)return -1;
    if(p[0]==ERROR_RSP){
        if(n!=5||p[1]!=request)return -1;
        const unsigned code=p[4];
        if(g->exchanging){g->exchanging=0;g->state=BT_GATT_IDLE;return 0;} /* the server keeps ATT_MTU 23 */
        const unsigned k=g->op.kind;
        if(code==ATTRIBUTE_NOT_FOUND&&k!=SS_BLE_READ&&k!=SS_BLE_WRITE)return finish(g,0);
        if(k==SS_BLE_READ&&g->value_length&&(code==ATTRIBUTE_NOT_LONG||code==INVALID_OFFSET))
            {g->state=BT_GATT_VALUE;return 0;}
        return finish(g,code);
    }
    if(p[0]!=request+1u)return -1;
    if(g->exchanging){
        if(n!=3)return -1;
        bt_gatt_peer_mtu(g,le16(p+1));g->exchanging=0;g->state=BT_GATT_IDLE;
        return 0;
    }
    switch(request){
    case READ_BY_GROUP_TYPE_REQ:case READ_BY_TYPE_REQ:{
        /* Length, then entries of that length: services 6 or 20, characteristics 7 or 21, values at least 2. */
        if(n<2||!p[1]||n<2u+p[1]||(n-2)%p[1])return finish(g,SS_BLE_GATT_MALFORMED);
        const unsigned size=p[1];
        if(request==READ_BY_GROUP_TYPE_REQ&&size!=6&&size!=20)return finish(g,SS_BLE_GATT_MALFORMED);
        if(g->op.kind==SS_BLE_DISCOVER_CHARACTERISTICS&&size!=7&&size!=21)return finish(g,SS_BLE_GATT_MALFORMED);
        if(g->op.kind==SS_BLE_READ_BY_UUID&&size<2)return finish(g,SS_BLE_GATT_MALFORMED);
        g->parse=2;break;
    }
    case FIND_BY_TYPE_VALUE_REQ:
        if(n<5||(n-1)%4)return finish(g,SS_BLE_GATT_MALFORMED);
        g->parse=1;break;
    case FIND_INFORMATION_REQ:
        if(n<6||(p[1]!=1&&p[1]!=2)||(n-2)%(p[1]==1?4u:18u))return finish(g,SS_BLE_GATT_MALFORMED);
        g->parse=2;break;
    case READ_REQ:case READ_BLOB_REQ:{
        /* A response that fills the PDU may continue (Vol 3 Part G 4.8.3); the value is at most 512 bytes. */
        const unsigned part=(unsigned)n-1u;
        if(g->value_length+part>SS_BLE_VALUE_MAX)return finish(g,SS_BLE_GATT_MALFORMED);
        copy(g->value+g->value_length,p+1,part);g->value_length+=part;
        if(part==g->mtu-1u&&g->value_length<SS_BLE_VALUE_MAX)build(g);
        else g->state=BT_GATT_VALUE;
        return 0;
    }
    case WRITE_REQ:
        if(n!=1)return finish(g,SS_BLE_GATT_MALFORMED);
        return finish(g,0);
    default:return -1;
    }
    g->state=BT_GATT_PARSE;
    return 1;
}
/* The entry at g->parse as an event; at the end, the next request or the end of the operation. */
static int entry(struct bt_gatt *g,const uint8_t *p,size_t n,struct ss_ble_event *e)
{
    const unsigned request=g->request[0],at=g->parse;
    if(at>=n){
        /* The last entry's handle: a group's end handle, or the entry's own handle. */
        unsigned last=0;
        if(request==READ_BY_GROUP_TYPE_REQ)last=le16(p+n-p[1]+2);
        else if(request==FIND_BY_TYPE_VALUE_REQ)last=le16(p+n-2);
        else if(request==READ_BY_TYPE_REQ)last=le16(p+n-p[1]);
        else last=le16(p+n-(p[1]==1?4u:18u));
        return advance(g,last);
    }
    switch(request){
    case READ_BY_GROUP_TYPE_REQ:{
        const unsigned size=p[1];
        e->type=SS_BLE_EVENT_GATT_SERVICE;e->handle=(uint16_t)le16(p+at);e->end_handle=(uint16_t)le16(p+at+2);
        set_uuid(e,p+at+4,size-4);g->parse=at+size;break;
    }
    case FIND_BY_TYPE_VALUE_REQ:
        e->type=SS_BLE_EVENT_GATT_SERVICE;e->handle=(uint16_t)le16(p+at);e->end_handle=(uint16_t)le16(p+at+2);
        set_uuid(e,g->op.uuid,g->op.uuid_length);g->parse=at+4;break;
    case READ_BY_TYPE_REQ:{
        const unsigned size=p[1];
        e->handle=(uint16_t)le16(p+at);
        if(g->op.kind==SS_BLE_DISCOVER_CHARACTERISTICS){
            e->type=SS_BLE_EVENT_GATT_CHARACTERISTIC;e->properties=p[at+2];e->value_handle=(uint16_t)le16(p+at+3);
            set_uuid(e,p+at+5,size-5);
        }else{
            e->type=SS_BLE_EVENT_GATT_VALUE;e->length=(uint16_t)(size-2);copy(e->data,p+at+2,size-2);
            set_uuid(e,g->op.uuid,g->op.uuid_length);
        }
        g->parse=at+size;break;
    }
    default:{ /* Find Information */
        const unsigned size=p[1]==1?4u:18u;
        e->type=SS_BLE_EVENT_GATT_DESCRIPTOR;e->handle=(uint16_t)le16(p+at);set_uuid(e,p+at+2,size-2);
        g->parse=at+size;break;
    }
    }
    /* Entries must lie within start..end and rise (Vol 3 Part G 4.4 to 4.7). */
    if(e->handle<g->next||e->handle>g->op.end){g->parse=(unsigned)n;finish(g,SS_BLE_GATT_MALFORMED);return 0;}
    return 1;
}
int bt_gatt_response(struct bt_gatt *g,const uint8_t *p,size_t n,struct ss_ble_event *e)
{
    if(!p){
        if(g->state==BT_GATT_VALUE){
            e->type=SS_BLE_EVENT_GATT_VALUE;e->handle=g->op.handle;e->length=(uint16_t)g->value_length;
            copy(e->data,g->value,g->value_length);g->state=BT_GATT_DONE;
            return 1;
        }
        if(g->state==BT_GATT_DONE){e->type=SS_BLE_EVENT_GATT_DONE;e->status=(uint16_t)g->status;g->state=BT_GATT_IDLE;return 1;}
        return 0;
    }
    if(g->state==BT_GATT_WAIT){
        const int r=accept(g,p,n);
        if(r<=0)return r;
    }
    if(g->state!=BT_GATT_PARSE)return -1;
    return entry(g,p,n,e);
}
