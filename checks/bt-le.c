/* The LE links (drivers/bluetooth/bt_le.c) over the UART-composed H4 transport and HCI worker of checks/bt-hci.c, whose
 * fixture and wire helpers it reuses (the HCI cases are compiled but not called here); the GATT client
 * (drivers/bluetooth/bt_gatt.c) on its own; and the host's scan duplicate filter (drivers/bluetooth/bt_unique.c). */
#define main bt_hci_cases_main
#include "bt-hci.c"
#undef main
#include "bt_le.h"
#include "bt_gatt.h"
#include "bt_unique.h"

/* Number Of Completed Packets (Core 5.4 Vol 4 Part E 7.7.19). */
#define EV_COMPLETED_PACKETS 0x13u
/* Two links with an ATT_MTU of 247: the receive store keeps a share, a PDU being reassembled and the bounded reserve. */
#define MTU 247u
#define LINKS 2u
#define STRIDE ((sizeof(struct bt_le_link) + BT_LE_LINK_BUFFERS(LINKS, MTU) + 15u) & ~(size_t)15u)
static _Alignas(16) uint8_t storage[LINKS][STRIDE];

/* ACL data from the controller: the 12-bit handle with its flags, then the payload. */
static void acl_in(struct fixture *f,unsigned handle_flags,const void *p,unsigned n)
{
    const uint8_t header[5]={HCI_ACLDATA_PKT,(uint8_t)handle_flags,(uint8_t)(handle_flags>>8),(uint8_t)n,(uint8_t)(n>>8)};
    bytes(f,header,5);bytes(f,p,n);
}
/* Every retained record to the links, which must take each one. */
static void route(struct fixture *f,struct bt_le *le)
{
    step(f,64);step(f,64);
    for(const struct bt_h4_record *r;(r=bt_hci_next(&f->hci));){
        assert(bt_le_record(le,r)==1);assert(bt_hci_release(&f->hci,r->serial)==1);step(f,64);
    }
}
/* The next transmission: advance, then the bytes that reach the UART; returns where they start. */
static size_t sent(struct fixture *f,struct bt_le *le)
{
    const size_t before=f->tn;
    assert(bt_le_advance(le,f->now)==1);step(f,64);step(f,64);
    assert(bt_le_advance(le,f->now)==1);
    return before;
}
static void command_at(const struct fixture *f,size_t at,unsigned opcode,const void *params,unsigned n)
{
    const uint8_t head[4]={HCI_COMMAND_PKT,(uint8_t)opcode,(uint8_t)(opcode>>8),(uint8_t)n};
    assert(f->tn==at+4+n && !memcmp(f->tx+at,head,4) && (!n || !memcmp(f->tx+at+4,params,n)));
}
static void complete(struct fixture *f,unsigned opcode,const void *ret,unsigned n)
{
    uint8_t p[16]={1,(uint8_t)opcode,(uint8_t)(opcode>>8)};memcpy(p+3,ret,n);
    event(f,HCI_EV_CMD_COMPLETE,p,3+n);
}
/* Setup: LE Read Buffer Size (27-byte packets, 3 of them), Host Buffer Size, controller-to-host flow control on for
 * ACL, and the LE event mask with Remote Connection Parameter Request. */
static void setup(struct fixture *f,struct bt_le *le)
{
    init(f);initialize_all(f);
    assert(bt_le_init(le,&f->hci,500,storage,STRIDE,LINKS,MTU)==1 && f->hci.acl_owner==le && le->state==BT_LE_SETUP);
    size_t at=sent(f,le);command_at(f,at,0x2002,0,0);
    const uint8_t buffers[4]={0,27,0,3};complete(f,0x2002,buffers,4);route(f,le);
    /* share: one PDU of ATT_MTU + 4 = 251 bytes in 27-byte packets, 10 packets; 20 for the two links. */
    assert(le->acl_length==27 && le->acl_capacity==3 && le->host_length==27 && le->share==10 && le->reserve==6*251);
    at=sent(f,le);
    const uint8_t host[7]={27,0,0,20,0,0,0};command_at(f,at,0x0c33,host,7);
    const uint8_t ok=0;complete(f,0x0c33,&ok,1);route(f,le);
    at=sent(f,le);const uint8_t flow=1;command_at(f,at,0x0c31,&flow,1);complete(f,0x0c31,&ok,1);route(f,le);
    at=sent(f,le);const uint8_t mask[8]={0x3f};command_at(f,at,0x2001,mask,8);complete(f,0x2001,&ok,1);route(f,le);
    assert(le->state==BT_LE_IDLE);
}
/* A setup command the controller refuses ends the session with a fault that names the command and its status. */
static void setup_refused(void)
{
    static struct fixture f;static struct bt_le le;
    init(&f);initialize_all(&f);
    assert(bt_le_init(&le,&f.hci,500,storage,STRIDE,LINKS,MTU)==1);
    sent(&f,&le);
    const uint8_t buffers[4]={0,27,0,3};complete(&f,0x2002,buffers,4);route(&f,&le);
    sent(&f,&le);
    const uint8_t invalid=0x12;complete(&f,0x0c33,&invalid,1);step(&f,64);step(&f,64);
    const struct bt_h4_record *r=bt_hci_next(&f.hci);
    assert(r && bt_le_record(&le,r)==-2 && bt_hci_release(&f.hci,r->serial)==1);
    assert(le.state==BT_LE_FAULT && le.fault_detail==(0x0c33u<<16|0x0eu<<8|0x12u));
}
static const uint8_t peer[6]={1,2,3,4,5,0xc6};
/* Link i to the peer as handle, with Linux's parameters. */
static void connect(struct fixture *f,struct bt_le *le,unsigned i,unsigned handle)
{
    const struct bt_le_params q={0x18,0x28,0,0x2a};
    assert(bt_le_connect(le,i,1,peer,&q,f->now+100000)==1);
    size_t at=sent(f,le);
    assert(f->tn==at+29 && f->tx[at+1]==0x0d && f->tx[at+2]==0x20 && f->tx[at+3]==25);
    const uint8_t *p=f->tx+at+4;
    assert(p[0]==0x60 && p[2]==0x60 && !p[4] && p[5]==1 && !memcmp(p+6,peer,6) && !p[12]);
    assert(p[13]==0x18 && p[15]==0x28 && !p[17] && p[19]==0x2a);
    cs(f,0x200d,1,0);route(f,le);
    uint8_t done[19]={1,0,(uint8_t)handle,(uint8_t)(handle>>8),0,1};memcpy(done+6,peer,6);done[12]=0x28;done[16]=0x2a;
    event(f,0x3e,done,19);route(f,le);
    const struct bt_le_link *l=bt_le_link(le,i);
    assert(l->state==BT_LE_CONNECTED && l->handle==handle && l->current.interval_min==0x28 && l->current.supervision==0x2a);
}
/* Host Number Of Completed Packets returning count packets of handle, at at. */
static void returned_at(const struct fixture *f,size_t at,unsigned handle,unsigned count)
{
    const uint8_t p[5]={1,(uint8_t)handle,(uint8_t)(handle>>8),(uint8_t)count,(uint8_t)(count>>8)};
    command_at(f,at,0x0c35,p,5);
}
/* Whether the bytes since from contain p. */
static int contains(const struct fixture *f,size_t from,const void *p,size_t n)
{
    for(size_t at=from;at+n<=f->tn;++at)if(!memcmp(f->tx+at,p,n))return 1;
    return 0;
}
static void flow_control(void)
{
    struct fixture f;struct bt_le le;setup(&f,&le);connect(&f,&le,0,0x40);
    struct bt_le_link *l=bt_le_link(&le,0);
    /* A 247-byte ATT PDU in 27-byte fragments: each fragment is copied and returned while the store keeps room for the
     * share, so the PDU completes whatever its number of fragments. */
    uint8_t pdu[251]={247,0,4,0,0x0b};
    for(unsigned i=5;i<251;++i)pdu[i]=(uint8_t)i;
    acl_in(&f,0x2040,pdu,27);
    for(unsigned at=27;at<251;at+=27)acl_in(&f,0x1040,pdu+at,at+27<=251?27:251-at);
    route(&f,&le);
    size_t n=0;const uint8_t *att=bt_le_receive(&le,0,&n);
    assert(att && n==247 && att[0]==0x0b && att[246]==250 && l->frames_in==1 && !l->held && l->to_return==10);
    size_t at=sent(&f,&le);returned_at(&f,at,0x40,10);assert(!l->to_return && le.returned==10 && le.returns==1);
    bt_le_receive_release(&le,0);
    /* Notifications the upper layer does not take: returned while the store keeps room for the share beside the
     * reserve, then kept until the link holds its share, which stops the controller. */
    const uint8_t note[24]={20,0,4,0,0x1b,0x21,0};
    unsigned sent_packets=0;
    while(l->held<le.share){acl_in(&f,0x2040,note,24);route(&f,&le);++sent_packets;assert(sent_packets<100);}
    assert(!l->overflow && l->rx_used==sent_packets*24);
    assert((le.share-l->held+1)*27+le.reserve>l->rx_capacity-l->rx_used); /* no packet may go back yet */
    /* Beyond the share (possible while another link leaves packets free) a notification is dropped and returned, an
     * ATT response kept. */
    const unsigned early=l->to_return; /* returned before the store filled */
    acl_in(&f,0x2040,note,24);route(&f,&le);
    assert(l->overflow==1 && l->held==le.share && l->to_return==early+1);
    const uint8_t response[9]={5,0,4,0,0x0b,1,2,3,4};acl_in(&f,0x2040,response,9);route(&f,&le);
    assert(l->overflow==1 && l->frames_in==sent_packets+2 && l->held<=le.share+1 && l->to_return>=early+1);
    at=sent(&f,&le);returned_at(&f,at,0x40,f.tx[at+7]);
    /* Taking the PDUs returns the kept packets: every packet received has gone back. */
    while(bt_le_receive(&le,0,&n))bt_le_receive_release(&le,0);
    assert(!l->held && !l->rx_used);
    at=sent(&f,&le);returned_at(&f,at,0x40,f.tx[at+7]);
    assert(le.returned==10+sent_packets+2 && !l->to_return);
    /* A fragment that does not continue a PDU, and a PDU longer than the ATT_MTU allows, are dropped and returned. */
    acl_in(&f,0x1040,note,24);
    uint8_t large[27]={250,0,4,0};acl_in(&f,0x2040,large,27);route(&f,&le);
    assert(l->dropped==2 && l->to_return==2 && !l->held);
    puts("LE flow control: fragments reassembled with returns, the share kept under a slow reader, notifications "
         "beyond it dropped, responses kept, packets returned when taken.");
}
static void link_cases(void)
{
    struct fixture f;struct bt_le le;setup(&f,&le);connect(&f,&le,0,0x40);
    struct bt_le_link *l=bt_le_link(&le,0);
    /* A frame longer than the controller's packets leaves in fragments: PB 0b00, then 0b01, one credit each. */
    uint8_t payload[100];for(unsigned i=0;i<100;++i)payload[i]=(uint8_t)i;
    assert(bt_le_send(&le,0,BT_LE_CID_ATT,0,payload,100)==1 && bt_le_send(&le,0,BT_LE_CID_ATT,0,payload,1)==0);
    size_t at=sent(&f,&le);
    const uint8_t first[9]={HCI_ACLDATA_PKT,0x40,0x00,27,0,100,0,4,0};
    assert(f.tn==at+32 && !memcmp(f.tx+at,first,9) && !memcmp(f.tx+at+9,payload,23));
    at=sent(&f,&le);assert(f.tn==at+32 && f.tx[at+2]==0x10 && !memcmp(f.tx+at+5,payload+23,27));
    at=sent(&f,&le);assert(f.tn==at+32 && f.tx[at+2]==0x10);
    assert(le.acl_credits==0 && l->unacked==3);
    at=sent(&f,&le);assert(f.tn==at); /* no credit */
    const uint8_t back[5]={1,0x40,0,3,0};event(&f,EV_COMPLETED_PACKETS,back,5);route(&f,&le);
    assert(le.acl_credits==3 && !l->unacked);
    at=sent(&f,&le);assert(f.tn==at+28 && f.tx[at+2]==0x10 && f.tx[at+3]==23 && !memcmp(f.tx+at+5,payload+77,23));
    sent(&f,&le);assert(l->frames_out==1 && !l->large_used);
    /* The link layer's parameter request is accepted with the peer's values. */
    const uint8_t request[11]={0x06,0x40,0,0x10,0,0x20,0,0,0,0x2c,0x01};event(&f,0x3e,request,11);route(&f,&le);
    assert(l->request==BT_LE_REQUEST_LL && l->request_params.supervision==300);
    assert(bt_le_param_reply(&le,0,1,0)==1 && l->request==BT_LE_REQUEST_NONE);
    at=sent(&f,&le);
    const uint8_t reply[14]={0x40,0,0x10,0,0x20,0,0,0,0x2c,0x01,0,0,0,0};command_at(&f,at,0x2020,reply,14);
    const uint8_t replied[3]={0,0x40,0};complete(&f,0x2020,replied,3);route(&f,&le);
    const uint8_t updated[10]={0x03,0,0x40,0,0x20,0,0,0,0x2c,0x01};event(&f,0x3e,updated,10);route(&f,&le);
    assert(l->current.interval_min==0x20 && l->current.supervision==300 && l->updates==1 && l->params_changed &&
           l->connected.supervision==0x2a);
    /* A signalling update request: the response, then the central's LE Connection Update. */
    const uint8_t update[16]={12,0,5,0,0x12,7,8,0,0x18,0,0x28,0,0,0,0x2a,0};acl_in(&f,0x2040,update,16);route(&f,&le);
    assert(l->request==BT_LE_REQUEST_L2CAP && l->request_id==7);
    assert(bt_le_param_reply(&le,0,1,0)==1);
    at=sent(&f,&le);
    const uint8_t conn_update[14]={0x40,0,0x18,0,0x28,0,0,0,0x2a,0,0,0,0,0};
    assert(!memcmp(f.tx+at,(const uint8_t[]){HCI_COMMAND_PKT,0x13,0x20,14},4) && !memcmp(f.tx+at+4,conn_update,14));
    cs(&f,0x2013,1,0);route(&f,&le);sent(&f,&le);
    const uint8_t accepted[15]={HCI_ACLDATA_PKT,0x40,0,10,0,6,0,5,0,0x13,7,2,0,0,0};
    assert(contains(&f,at,accepted,15) && l->signal_replies==1);
    /* A Security Request is answered with Pairing Not Supported. */
    at=f.tn;
    const uint8_t security[6]={2,0,6,0,0x0b,0x01};acl_in(&f,0x2040,security,6);route(&f,&le);sent(&f,&le);sent(&f,&le);
    const uint8_t failed[11]={HCI_ACLDATA_PKT,0x40,0,6,0,2,0,6,0,0x05,0x05};
    assert(contains(&f,at,failed,11) && l->smp_replies==1 && l->tx_head==l->tx_tail);
    /* Disconnect with reason 0x13; Disconnection Complete closes the link and gives back its unacknowledged credits. */
    assert(bt_le_send(&le,0,BT_LE_CID_ATT,0,payload,10)==1);sent(&f,&le);
    assert(le.acl_credits<3 && l->unacked);
    assert(bt_le_disconnect(&le,0)==1);
    at=sent(&f,&le);
    const uint8_t disconnect[3]={0x40,0,0x13};command_at(&f,at,0x0406,disconnect,3);
    cs(&f,0x0406,1,0);route(&f,&le);
    const uint8_t gone[4]={0,0x40,0,0x16};event(&f,HCI_EV_DISCONN_COMPLETE,gone,4);route(&f,&le);
    assert(l->state==BT_LE_CLOSED && l->reason==0x16 && le.acl_credits==3 && !l->unacked);
    bt_le_link_free(&le,0);assert(l->state==BT_LE_FREE);
    /* An attempt past its deadline is cancelled; the failed completion closes it with its status. */
    const struct bt_le_params q={0x18,0x28,0,0x2a};
    assert(bt_le_connect(&le,1,0,peer,&q,f.now+10)==1 && bt_le_connect(&le,0,0,peer,&q,f.now+10)==0);
    sent(&f,&le);cs(&f,0x200d,1,0);route(&f,&le);
    f.now+=20;at=sent(&f,&le);
    assert(bt_le_link(&le,1)->state==BT_LE_CANCELLING);command_at(&f,at,0x200e,0,0);
    const uint8_t ok=0;complete(&f,0x200e,&ok,1);route(&f,&le);
    uint8_t refused[19]={1,0x02};event(&f,0x3e,refused,19);route(&f,&le);
    assert(bt_le_link(&le,1)->state==BT_LE_CLOSED && bt_le_link(&le,1)->status==0x02);
    puts("LE links: setup with flow control, connection, fragmented transmission and credits, both parameter "
         "requests, signalling and SMP replies, disconnection and cancellation.");
}

/* --- GATT client --------------------------------------------------------------------------------------------------- */
static void request_is(const struct bt_gatt *g,const void *p,size_t n)
{size_t m=0;const uint8_t *r=bt_gatt_request(g,&m);assert(r && m==n && !memcmp(r,p,n));}
/* Feed a response; collect events up to the PDU's consumption. */
static unsigned feed(struct bt_gatt *g,const void *p,size_t n,struct ss_ble_event *events)
{
    unsigned count=0;
    for(int r;(r=bt_gatt_response(g,p,n,&events[count]))==1;)++count;
    return count;
}
static uint16_t done(struct bt_gatt *g,struct ss_ble_event *e)
{assert(bt_gatt_response(g,0,0,e)==1 && e->type==SS_BLE_EVENT_GATT_DONE && g->state==BT_GATT_IDLE);return e->status;}
static void gatt(void)
{
    struct bt_gatt g;struct ss_ble_event e[8];
    /* Exchange MTU: ours 247, the server's 256, so 247. */
    bt_gatt_init(&g,247);
    const uint8_t mtu[3]={0x02,0xf7,0x00};request_is(&g,mtu,3);bt_gatt_sent(&g);assert(bt_gatt_waiting(&g));
    struct ss_ble_gatt_op op={.kind=SS_BLE_DISCOVER_SERVICES,.start=1,.end=0xffff};
    assert(bt_gatt_start(&g,&op)==0);
    const uint8_t mtu_rsp[3]={0x03,0x00,0x01};assert(feed(&g,mtu_rsp,3,e)==0 && g.mtu==247 && g.state==BT_GATT_IDLE);
    /* All primary services: two in the first response, then Attribute Not Found from handle 11. */
    assert(bt_gatt_start(&g,&op)==1);
    const uint8_t all[7]={0x10,1,0,0xff,0xff,0x00,0x28};request_is(&g,all,7);bt_gatt_sent(&g);
    const uint8_t services[14]={0x11,6,1,0,5,0,0x0f,0x18,6,0,10,0,0x0a,0x18};
    assert(feed(&g,services,14,e)==2 && e[0].type==SS_BLE_EVENT_GATT_SERVICE && e[0].handle==1 && e[0].end_handle==5 &&
           e[0].uuid_length==2 && e[0].uuid[0]==0x0f && e[1].handle==6 && e[1].end_handle==10);
    const uint8_t next[7]={0x10,11,0,0xff,0xff,0x00,0x28};request_is(&g,next,7);bt_gatt_sent(&g);
    const uint8_t none[5]={0x01,0x10,11,0,0x0a};assert(feed(&g,none,5,e)==0 && done(&g,e)==0);
    /* A response that names the wrong request is not this client's. */
    assert(bt_gatt_start(&g,&op)==1);bt_gatt_sent(&g);
    const uint8_t wrong[5]={0x01,0x08,1,0,0x0a};assert(bt_gatt_response(&g,wrong,5,e)==-1 && bt_gatt_waiting(&g));
    /* A response that does not advance ends the procedure as malformed. */
    const uint8_t stale[8]={0x11,6,0,0,5,0,0x0f,0x18};
    assert(feed(&g,stale,8,e)==0 && done(&g,e)==SS_BLE_GATT_MALFORMED);
    /* Characteristics in 6..10: one 128-bit, then the end of the range. */
    op=(struct ss_ble_gatt_op){.kind=SS_BLE_DISCOVER_CHARACTERISTICS,.start=6,.end=10};
    assert(bt_gatt_start(&g,&op)==1);
    const uint8_t chars[7]={0x08,6,0,10,0,0x03,0x28};request_is(&g,chars,7);bt_gatt_sent(&g);
    uint8_t long_char[23]={0x09,21,7,0,0x1a,8,0};for(unsigned i=0;i<16;++i)long_char[7+i]=(uint8_t)(0xa0+i);
    assert(feed(&g,long_char,23,e)==1 && e[0].type==SS_BLE_EVENT_GATT_CHARACTERISTIC && e[0].handle==7 &&
           e[0].value_handle==8 && e[0].properties==0x1a && e[0].uuid_length==16 && e[0].uuid[15]==0xaf);
    const uint8_t chars2[7]={0x08,8,0,10,0,0x03,0x28};request_is(&g,chars2,7);bt_gatt_sent(&g);
    const uint8_t end[5]={0x01,0x08,8,0,0x0a};assert(feed(&g,end,5,e)==0 && done(&g,e)==0);
    /* Descriptors in 9..10: the Client Characteristic Configuration at 9, and 10 ends the range. */
    op=(struct ss_ble_gatt_op){.kind=SS_BLE_DISCOVER_DESCRIPTORS,.start=9,.end=10};
    assert(bt_gatt_start(&g,&op)==1);bt_gatt_sent(&g);
    const uint8_t info[10]={0x05,1,9,0,0x02,0x29,10,0,0x01,0x29};
    assert(feed(&g,info,10,e)==2 && e[0].type==SS_BLE_EVENT_GATT_DESCRIPTOR && e[0].handle==9 && e[0].uuid[1]==0x29 &&
           done(&g,e)==0);
    /* A long read at ATT_MTU 23: a full first response, one Read Blob, then the value as one event. */
    struct bt_gatt s;bt_gatt_init(&s,23);assert(s.state==BT_GATT_IDLE);
    op=(struct ss_ble_gatt_op){.kind=SS_BLE_READ,.handle=8};
    assert(bt_gatt_start(&s,&op)==1);
    const uint8_t read[3]={0x0a,8,0};request_is(&s,read,3);bt_gatt_sent(&s);
    uint8_t part[23]={0x0b};for(unsigned i=1;i<23;++i)part[i]=(uint8_t)i;
    assert(feed(&s,part,23,e)==0);
    const uint8_t blob[5]={0x0c,8,0,22,0};request_is(&s,blob,5);bt_gatt_sent(&s);
    const uint8_t rest[4]={0x0d,23,24,25};assert(feed(&s,rest,4,e)==0 && s.state==BT_GATT_VALUE);
    assert(bt_gatt_response(&s,0,0,e)==1 && e->type==SS_BLE_EVENT_GATT_VALUE && e->length==25 && e->data[24]==25);
    assert(done(&s,e)==0);
    /* A write and its response; a write longer than ATT_MTU - 3 is refused; a Write Command ends once sent. */
    const uint8_t value[2]={0x01,0x00};
    op=(struct ss_ble_gatt_op){.kind=SS_BLE_WRITE,.handle=9,.length=2,.data=value};
    assert(bt_gatt_start(&s,&op)==1);
    const uint8_t write[5]={0x12,9,0,1,0};request_is(&s,write,5);bt_gatt_sent(&s);
    const uint8_t written[1]={0x13};assert(feed(&s,written,1,e)==0 && done(&s,e)==0);
    uint8_t big[21]={0};op=(struct ss_ble_gatt_op){.kind=SS_BLE_WRITE,.handle=9,.length=21,.data=big};
    assert(bt_gatt_start(&s,&op)==-1);
    op.kind=SS_BLE_WRITE_COMMAND;op.length=20;assert(bt_gatt_start(&s,&op)==1);
    assert(s.request[0]==0x52);bt_gatt_sent(&s);assert(!bt_gatt_waiting(&s) && done(&s,e)==0);
    /* An error other than the procedure's end is reported. */
    op=(struct ss_ble_gatt_op){.kind=SS_BLE_READ,.handle=3};assert(bt_gatt_start(&s,&op)==1);bt_gatt_sent(&s);
    const uint8_t denied[5]={0x01,0x0a,3,0,0x02};assert(feed(&s,denied,5,e)==0 && done(&s,e)==0x02);
    /* Read by UUID: values with their handles. */
    op=(struct ss_ble_gatt_op){.kind=SS_BLE_READ_BY_UUID,.start=1,.end=20,.uuid_length=2,.uuid={0x19,0x2a}};
    assert(bt_gatt_start(&s,&op)==1);
    const uint8_t by_uuid[7]={0x08,1,0,20,0,0x19,0x2a};request_is(&s,by_uuid,7);bt_gatt_sent(&s);
    const uint8_t values[6]={0x09,4,12,0,0x55,0x66};
    assert(feed(&s,values,6,e)==1 && e[0].type==SS_BLE_EVENT_GATT_VALUE && e[0].handle==12 && e[0].length==2 &&
           e[0].data[1]==0x66);
    bt_gatt_sent(&s);
    const uint8_t over[5]={0x01,0x08,13,0,0x0a};assert(feed(&s,over,5,e)==0 && done(&s,e)==0);
    /* The peer's own Exchange MTU sets the smaller of the two offers. */
    bt_gatt_peer_mtu(&g,100);assert(g.mtu==100);bt_gatt_peer_mtu(&g,10);assert(g.mtu==23);
    puts("GATT client: MTU exchange, service, characteristic and descriptor discovery across responses, long reads, "
         "writes, errors, foreign and malformed responses.");
}
/* The host's duplicate filter: each address and address type once, a full table reports -1 and records nothing. */
static void unique(void)
{
    uint64_t memory[17];struct bt_unique set;uint8_t a[6]={1,2,3,4,5,6};
    bt_unique_init(&set,(char *)memory+3,8*16+5);assert(set.capacity==16);
    for(unsigned i=0;i<16;++i){a[0]=(uint8_t)i;assert(bt_unique_add(&set,1,a)==1);}
    for(unsigned i=0;i<16;++i){a[0]=(uint8_t)i;assert(bt_unique_add(&set,1,a)==0);}
    a[0]=0;assert(bt_unique_add(&set,0,a)==-1);
    a[0]=99;assert(bt_unique_add(&set,1,a)==-1 && set.count==16);
    bt_unique_init(&set,memory,7);assert(!set.capacity && bt_unique_add(&set,0,a)==-1);
    puts("Duplicate filter: one report per address and address type, a full table records nothing.");
}
/* The receive store's bound: for every ATT_MTU and every host packet length, the share fits in BT_LE_SHARE_BYTES. */
static void store_bound(void)
{
    for(unsigned mtu=23;mtu<=BT_LE_ATT_MTU_MAX;++mtu)
        for(unsigned h=27;h<=BT_LE_PACKET_MAX;++h){
            const unsigned p=BT_LE_PDU_MAX(mtu),share=(p+4+h-1)/h;
            assert(share*h<=BT_LE_SHARE_BYTES(mtu));
        }
    puts("Receive store: the share fits for every ATT_MTU and host packet length.");
}
int main(void)
{
    store_bound();
    setup_refused();
    flow_control();
    link_cases();
    gatt();
    unique();
    return 0;
}
