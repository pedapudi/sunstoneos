#include "bt-classic-fixture.h"
#include "bt_acl.h"
#include "bt-ref.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
unsigned ss_account_core0_generation(void) { return 0; }
uint64_t bt_measure_ticks(void) { return 0; }
#endif

struct fixture {
    struct a733_uart uart;
    struct bt_hci hci;
    struct bt_h4_record slots[3];
    uint8_t storage[3][1024], rx[4096], tx[4096];
    size_t rn, ri, tn;
    uint32_t regs[64];
    uint64_t now;
    unsigned room, accesses, error, uncertain;
    int current, immediate_reset_reply;
};
static int read32(void *p, uintptr_t address, uint32_t *v)
{
    struct fixture *f=p;unsigned o=(unsigned)(address-0x02501000u);++f->accesses;
    assert(!(o&3) && o<=0xa4);
    if(o==0) {assert(!(f->regs[3]&128) && f->ri<f->rn);*v=f->rx[f->ri++];}
    else if(o==0x14) {*v=0x60u|(f->ri<f->rn ? 1u : 0u)|f->error;f->error=0;}
    else if(o==0x7c) *v=4u|(f->room ? 2u : 0u)|(f->ri<f->rn ? 9u : 0u);
    else if(o==0xa4) *v=3;
    else *v=f->regs[o/4];
    return 1;
}
static int write32(void *p, uintptr_t address, uint32_t v)
{
    struct fixture *f=p;unsigned o=(unsigned)(address-0x02501000u);++f->accesses;
    assert(!(o&3) && (o<=0x10 || o==0xa4));
    if(o==0 && !(f->regs[3]&128)) {
        assert(f->room && f->tn<sizeof(f->tx));--f->room;f->tx[f->tn++]=(uint8_t)v;
        if(f->uncertain) return -1;
        if(f->immediate_reset_reply && f->tn==4) {
            const uint8_t response[]={4,14,4,1,3,12,0};
            assert(f->ri==f->rn);f->ri=0;f->rn=sizeof(response);
            memcpy(f->rx,response,sizeof(response));
        }
    } else if((o!=0 && o!=4) || !(f->regs[3]&128)) f->regs[o/4]=v;
    return 1;
}
static int now(void *p,uint64_t *v) {*v=((struct fixture *)p)->now;return 1;}
static int current(void *p,uint64_t firmware,uint64_t uart)
{ return ((struct fixture *)p)->current && firmware==4 && uart==9; }
static void init(struct fixture *f)
{
    memset(f,0,sizeof(*f));f->now=1;f->room=1024;f->current=1;
    struct a733_uart_format fmt={1,8,2,0,1,24000000,1500000,0};
    const struct a733_uart_ops ops={read32,write32,now};
    assert(a733_uart_begin(&f->uart,&ops,f,&fmt,10000)==A733_UART_CONFIGURING);
    assert(a733_uart_poll(&f->uart)==A733_UART_READY);
    for(unsigned i=0;i<3;++i)f->slots[i].storage=(struct bt_h4_storage){f->storage[i],sizeof(f->storage[i])};
    struct bt_h4_binding b={&f->uart,4,9,100,1500000,current,f};
    assert(bt_hci_init(&f->hci,&b,f->slots,3,10000,500)==1);
}
static void bytes(struct fixture *f,const void *p,size_t n)
{
    if(f->ri==f->rn)f->ri=f->rn=0;
    assert(f->rn+n<=sizeof(f->rx));memcpy(f->rx+f->rn,p,n);f->rn+=n;
}
static void event(struct fixture *f,unsigned code,const void *p,unsigned n)
{
    uint8_t type=HCI_EVENT_PKT;
    struct hci_event_hdr header={(uint8_t)code,(uint8_t)n};
    bytes(f,&type,1);bytes(f,&header,sizeof(header));if(n)bytes(f,p,n);
}
static void cc(struct fixture *f,unsigned opcode,unsigned credits,unsigned retlen,unsigned status)
{
    uint8_t params[70]={0};
    struct hci_ev_cmd_complete c={(uint8_t)credits,(uint16_t)opcode};
    memcpy(params,&c,sizeof(c));
    if(retlen) {
        params[sizeof(c)]=(uint8_t)status;
        for(unsigned i=1;i<retlen;++i)params[sizeof(c)+i]=(uint8_t)(0x30+i);
    }
    if(opcode==HCI_OP_READ_LOCAL_COMMANDS && retlen==65) params[4]=0x30;
    if(opcode==HCI_OP_READ_LOCAL_FEATURES && retlen==9) params[8]=0;
    if(opcode==HCI_OP_READ_BUFFER_SIZE && retlen==8) {
        const uint8_t capacity[]={32,0,0,2,0,0,0};memcpy(params+4,capacity,7);
    }
    event(f,HCI_EV_CMD_COMPLETE,params,sizeof(c)+retlen);
}
static void cs(struct fixture *f,unsigned opcode,unsigned credits,unsigned status)
{
    struct hci_ev_cmd_status s={(uint8_t)status,(uint8_t)credits,(uint16_t)opcode};
    event(f,HCI_EV_CMD_STATUS,&s,sizeof(s));
}
static void step(struct fixture *f,unsigned budget)
{assert(bt_hci_step(&f->hci,budget,10000)==1);}
static void send(struct fixture *f,unsigned opcode)
{
    if(f->hci.command==BT_HCI_IDLE)step(f,64);
    size_t before=f->tn;
    assert(f->hci.command==BT_HCI_SENDING);
    step(f,64);
    assert(f->hci.command==BT_HCI_WAITING && f->tn==before+4);
    uint8_t ref[4]={HCI_COMMAND_PKT,(uint8_t)opcode,(uint8_t)(opcode>>8),0};
    assert(!memcmp(ref,f->tx+before,4));
}
static void initialize_all(struct fixture *f)
{
    const unsigned op[]={HCI_OP_RESET,HCI_OP_READ_LOCAL_VERSION,HCI_OP_READ_LOCAL_COMMANDS,
        HCI_OP_READ_LOCAL_FEATURES,HCI_OP_READ_BUFFER_SIZE,HCI_OP_READ_BD_ADDR};
    const unsigned sizes[]={1,sizeof(struct hci_rp_read_local_version),
        sizeof(struct hci_rp_read_local_commands),sizeof(struct hci_rp_read_local_features),
        sizeof(struct hci_rp_read_buffer_size),sizeof(struct hci_rp_read_bd_addr)};
    for(unsigned i=0;i<6;++i) {
        send(f,op[i]);cc(f,op[i],1,sizes[i],0);
        for(unsigned j=0;j<4 && f->hci.stage==i;++j)step(f,64);
        assert(f->hci.stage==i+1);
    }
    assert(f->hci.state==BT_HCI_IDENTIFIED && f->hci.identity.valid==63);
    assert(f->hci.identity.supported_commands[63]==0x70 && f->hci.identity.address[5]==0x36);
}
static void astep(struct bt_acl *a) {assert(bt_acl_step(a,64,10000)==1);}
static void ready(struct fixture *f,struct bt_acl *a)
{ init(f);initialize_all(f);memset(a,0,sizeof(*a));assert(fixture_acl_init(a,&f->hci)==1); }
static uint64_t begin_connect_with_types(struct fixture *f,struct bt_acl *a,unsigned address,uint16_t types)
{
    struct bt_acl_peer peer={{(uint8_t)address,2,3,4,5,6},1,0,0x8123};uint64_t generation=0;
    assert(bt_acl_connect(a,&peer,5000,&generation)==1);astep(a);
    size_t before=f->tn;astep(a);assert(f->hci.command==BT_HCI_WAITING);
    struct hci_cp_create_conn ref={{.b={(uint8_t)address,2,3,4,5,6}},types,1,0,0x8123,0};
    const uint8_t header[]={HCI_COMMAND_PKT,5,4,sizeof(ref)};
    assert(f->tn==before+sizeof(header)+sizeof(ref));
    assert(!memcmp(f->tx+before,header,sizeof(header)) && !memcmp(f->tx+before+4,&ref,sizeof(ref)));
    assert(a->links[generation-1].state==BT_ACL_CONNECT_STATUS);
    return generation;
}
static uint64_t begin_connect(struct fixture *f,struct bt_acl *a,unsigned address)
{ return begin_connect_with_types(f,a,address,0x3f1e); }

static void packet_types(void)
{
    /* Core E 7.1.5 wire masks for BR minimum, BR multislot, EDR 2 Mb/s
     * with three slots, all ACL types and inconsistent EDR capabilities. */
    static const struct { uint8_t features[8]; uint16_t types; } cases[]={
        {{0},0x331e},
        {{0x03},0xff1e},
        {{0,0,0,0x02,0x80},0x321c},
        {{0x03,0,0,0x06,0x80,0x01},0xcc18},
        {{0,0,0,0x04,0x80,0x01},0x331e},
    };
    struct fixture f;
    struct bt_acl a;
    for(size_t i=0;i<sizeof(cases)/sizeof(cases[0]);++i){
        ready(&f,&a);
        memcpy(f.hci.identity.features,cases[i].features,sizeof(cases[i].features));
        begin_connect_with_types(&f,&a,1,cases[i].types);
    }
}
static void connected(struct fixture *f,struct bt_acl *a,uint64_t generation,unsigned h)
{
    cs(f,HCI_OP_CREATE_CONN,1,0);astep(a);
    assert(a->links[generation-1].state==BT_ACL_CONNECTING);
    struct hci_ev_conn_complete e={0,(uint16_t)h,{{0}},1,0};
    memcpy(e.bdaddr.b,a->links[generation-1].peer.address,6);
    event(f,HCI_EV_CONN_COMPLETE,&e,sizeof(e));astep(a);
    assert(a->links[generation-1].state==BT_ACL_CONNECTED);
}
static uint64_t queue(struct bt_acl *a,uint64_t generation,const uint8_t *p,size_t n)
{
    uint64_t serial=0;assert(bt_acl_submit(a,generation,2,p,n,5000,&serial)==1);return serial;
}
static void sent(struct fixture *f,struct bt_acl *a,const uint8_t *payload,size_t n,unsigned h)
{
    astep(a);assert(a->active_tx<BT_ACL_TX_SLOTS);
    size_t before=f->tn;astep(a);assert(f->tn==before+5);
    assert(a->packets[a->active_tx].state==BT_ACL_PARTIAL);astep(a);
    assert(a->active_tx==BT_ACL_TX_SLOTS && f->tn==before+n+5);
    struct hci_acl_hdr header={(uint16_t)(h|0x2000),(uint16_t)n};
    assert(f->tx[before]==HCI_ACLDATA_PKT && !memcmp(f->tx+before+1,&header,4));
    assert(!memcmp(f->tx+before+5,payload,n));
}
static void completed(struct fixture *f,const struct hci_comp_pkts_info *pairs,unsigned n)
{
    uint8_t p[1+4*FIXTURE_ACL_LINKS];p[0]=(uint8_t)n;memcpy(p+1,pairs,n*sizeof(*pairs));
    event(f,HCI_EV_NUM_COMP_PKTS,p,1+n*sizeof(*pairs));
}
static void disconnect_event(struct fixture *f,unsigned h)
{
    struct hci_ev_disconn_complete d={0,(uint16_t)h,0x13};
    event(f,HCI_EV_DISCONN_COMPLETE,&d,sizeof(d));
}
static void scheduling(void)
{
    struct fixture f;struct bt_acl a;ready(&f,&a);
    uint64_t l1=begin_connect(&f,&a,1);connected(&f,&a,l1,0x23);
    uint64_t l2=begin_connect(&f,&a,7);connected(&f,&a,l2,0x24);
    const uint8_t one[]={1,2,3},two[]={4,5,6},three[]={7,8,9};
    uint64_t t1=queue(&a,l1,one,sizeof(one));sent(&f,&a,one,sizeof(one),0x23);
    uint64_t t2=queue(&a,l2,two,sizeof(two));sent(&f,&a,two,sizeof(two),0x24);
    assert(a.credits==0);uint64_t t3=queue(&a,l1,three,sizeof(three));
    size_t tn=f.tn;astep(&a);assert(f.tn==tn && a.active_tx==BT_ACL_TX_SLOTS);
    /* RX data keeps its backing while a later multi-handle credit event runs. */
    const uint8_t rx[]={2,0x23,0x20,2,0,0xaa,0xbb};bytes(&f,rx,sizeof(rx));astep(&a);
    const struct bt_h4_record *r=bt_acl_receive(&a);assert(r && r->type==2 && !memcmp(r->storage.bytes,rx+1,6));
    uint64_t rs=r->serial;
    struct hci_comp_pkts_info credits[]={{0x24,1},{0x23,1}};completed(&f,credits,2);astep(&a);
    assert(a.credits==1 && a.active_tx<BT_ACL_TX_SLOTS);
    assert(bt_acl_result(&a)->serial==t1 && bt_acl_release(&a,t1)==1);
    assert(bt_acl_result(&a)->serial==t2 && bt_acl_release(&a,t2)==1);
    assert(bt_acl_receive(&a)->serial==rs && bt_acl_receive_release(&a,rs)==1);
    astep(&a);astep(&a);assert(a.active_tx==BT_ACL_TX_SLOTS);
    assert(bt_acl_disconnect(&a,l1,6000)==1);astep(&a);tn=f.tn;astep(&a);
    struct hci_cp_disconnect ref={0x23,0x13};
    assert(f.tn==tn+7 && f.tx[tn]==1 && f.tx[tn+1]==6 && f.tx[tn+2]==4 && f.tx[tn+3]==3);
    assert(!memcmp(f.tx+tn+4,&ref,sizeof(ref)));
    cs(&f,HCI_OP_DISCONNECT,1,0);astep(&a);assert(a.links[l1-1].state==BT_ACL_DISCONNECTING);
    assert(a.credits==1 && !bt_acl_result(&a));disconnect_event(&f,0x23);astep(&a);
    assert(a.credits==2 && a.links[l1-1].state==BT_ACL_CLOSED);
    assert(bt_acl_result(&a)->serial==t3 && bt_acl_result(&a)->state==BT_ACL_FLUSHED &&
           bt_acl_result(&a)->uncertain && bt_acl_release(&a,t3)==1);
    /* Reusing a retired handle never redirects later completions. */
    uint64_t l3=begin_connect(&f,&a,8);cs(&f,HCI_OP_CREATE_CONN,1,0);astep(&a);
    struct hci_ev_conn_complete reused={0,0x23,{{8,2,3,4,5,6}},1,0};
    event(&f,HCI_EV_CONN_COMPLETE,&reused,sizeof(reused));
    assert(bt_acl_step(&a,64,10000)==-1 && a.links[l3-1].state==BT_ACL_CONNECTING && a.credits==2);
    assert(bt_acl_receive(&a) && bt_acl_receive_release(&a,bt_acl_receive(&a)->serial)==-1);
}
static void atomic_counts(void)
{
    struct fixture f;struct bt_acl a;ready(&f,&a);
    uint64_t l1=begin_connect(&f,&a,1);connected(&f,&a,l1,0x23);
    uint64_t l2=begin_connect(&f,&a,7);connected(&f,&a,l2,0x24);
    const uint8_t one[]={1},two[]={2};queue(&a,l1,one,1);sent(&f,&a,one,1,0x23);
    queue(&a,l2,two,1);sent(&f,&a,two,1,0x24);
    struct bt_acl_packet before[BT_ACL_TX_SLOTS];memcpy(before,a.packets,sizeof(before));
    struct hci_comp_pkts_info bad[]={{0x23,1},{0x24,2}};completed(&f,bad,2);
    assert(bt_acl_step(&a,64,10000)==-1 && !a.credits && !memcmp(before,a.packets,sizeof(before)));
    assert(bt_acl_receive(&a) && bt_acl_release(&a,1)==-1);
}
static void retained_failures(void)
{
    struct fixture f;struct bt_acl a;const uint8_t data[]={1,2,3};ready(&f,&a);
    uint64_t l=begin_connect(&f,&a,1);connected(&f,&a,l,0x23);queue(&a,l,data,3);
    astep(&a);astep(&a);assert(a.packets[0].state==BT_ACL_PARTIAL && f.hci.transport.tx_offset==5);
    /* The link ends while a packet is on its way through the UART: the packet is finished, then retired. */
    disconnect_event(&f,0x23);astep(&a);
    assert(a.packets[0].state==BT_ACL_PARTIAL && a.credits==1 && a.links[0].state==BT_ACL_CLOSED);
    astep(&a);astep(&a);
    assert(f.hci.transport.tx_offset==f.hci.transport.tx_length && a.active_tx==BT_ACL_TX_SLOTS && a.credits==2);
    assert(bt_acl_result(&a)->state==BT_ACL_FLUSHED && bt_acl_result(&a)->uncertain && bt_acl_release(&a,1)==1);
    /* Both sides disconnect at once: the peer's event comes before the status of our command. */
    for(unsigned refused=0;refused<2;++refused) {
        ready(&f,&a);l=begin_connect(&f,&a,1);connected(&f,&a,l,0x23);
        assert(bt_acl_disconnect(&a,l,6000)==1);astep(&a);astep(&a);assert(a.links[0].state==BT_ACL_DISCONNECT_STATUS);
        disconnect_event(&f,0x23);astep(&a);assert(a.links[0].state==BT_ACL_DISCONNECT_STATUS);
        cs(&f,HCI_OP_DISCONNECT,1,refused ? 2 : 0);astep(&a);
        assert(a.links[0].state==BT_ACL_CLOSED && a.links[0].reason==0x13 && a.state==BT_ACL_ACTIVE);
    }
    ready(&f,&a);l=begin_connect(&f,&a,1);connected(&f,&a,l,0x23);queue(&a,l,data,3);sent(&f,&a,data,3,0x23);
    const uint8_t h[]={0x23,0};event(&f,0x11,h,sizeof(h));astep(&a);
    assert(a.links[0].flush_seen && a.packets[0].uncertain && a.credits==1);
    uint64_t untouched=99;assert(bt_acl_submit(&a,l,2,data,3,5000,&untouched)==-1 && untouched==99);
    struct hci_comp_pkts_info c={0x23,1};completed(&f,&c,1);astep(&a);
    assert(a.credits==2 && bt_acl_result(&a)->uncertain && bt_acl_release(&a,1)==1);
    disconnect_event(&f,0x23);astep(&a);assert(a.links[0].state==BT_ACL_CLOSED);
    ready(&f,&a);l=begin_connect(&f,&a,1);connected(&f,&a,l,0x23);queue(&a,l,data,3);sent(&f,&a,data,3,0x23);
    f.now=5000;assert(bt_acl_step(&a,64,10000)==-1 && a.packets[0].state==BT_ACL_SENT && a.credits==1);
}
static void closed_handle_count(void)
{
    struct fixture f;struct bt_acl a;ready(&f,&a);
    uint64_t l=begin_connect(&f,&a,1);connected(&f,&a,l,0x23);
    const uint8_t payload[]={1};queue(&a,l,payload,1);sent(&f,&a,payload,1,0x23);
    disconnect_event(&f,0x23);astep(&a);
    assert(a.credits==2 && a.packets[0].state==BT_ACL_FLUSHED);
    /* A late report for the ended link changes nothing: its credit came back when it ended. Other links go on. */
    uint64_t other=begin_connect(&f,&a,2);connected(&f,&a,other,0x24);
    const uint8_t next[]={2};queue(&a,other,next,1);sent(&f,&a,next,1,0x24);assert(a.credits==1);
    struct hci_comp_pkts_info late[]={{0x23,1},{0x24,1}};completed(&f,late,2);astep(&a);
    assert(a.credits==2 && a.packets[0].state==BT_ACL_FLUSHED && a.packets[1].state==BT_ACL_CREDIT_RETIRED);
    /* Late NOCP or Flush Occurred for a retired or lost handle leaves ACL active. */
    assert(bt_acl_release(&a,1)==1 && bt_acl_release(&a,2)==1 && bt_acl_retire(&a,l)==1);
    struct hci_comp_pkts_info retired={0x23,1};completed(&f,&retired,1);astep(&a);
    const uint8_t late_flush[]={0x23,0};event(&f,0x11,late_flush,sizeof(late_flush));astep(&a);
    assert(a.state==BT_ACL_ACTIVE && a.credits==2);
    queue(&a,other,next,1);sent(&f,&a,next,1,0x24);assert(a.credits==1);
    assert(bt_acl_disconnect(&a,other,6000)==1);astep(&a);astep(&a);assert(a.links[other-1].state==BT_ACL_DISCONNECT_STATUS);
    disconnect_event(&f,0x24);astep(&a);assert(a.links[other-1].lost && a.credits==2);
    struct hci_comp_pkts_info lost_nocp={0x24,1};completed(&f,&lost_nocp,1);astep(&a);
    assert(a.state==BT_ACL_ACTIVE && a.credits==2);
    cs(&f,HCI_OP_DISCONNECT,1,0);astep(&a);
    assert(a.links[other-1].state==BT_ACL_CLOSED && a.state==BT_ACL_ACTIVE);
    /* bt_acl_cancel cancels an outgoing page without closing admission on the controller. */
    ready(&f,&a);uint64_t p1=begin_connect(&f,&a,3);cs(&f,HCI_OP_CREATE_CONN,1,0);astep(&a);
    assert(bt_acl_cancel(&a,p1,9000)==1 && a.links[0].state==BT_ACL_CANCEL_QUEUED && !a.admission_closed);
    astep(&a);astep(&a);assert(a.links[0].state==BT_ACL_CANCEL_STATUS);
    uint8_t cancel_cc[10]={1,0x08,0x04,0,3,2,3,4,5,6};
    event(&f,0x0e,cancel_cc,sizeof(cancel_cc));astep(&a);assert(a.links[0].state==BT_ACL_CANCELLING);
    struct hci_ev_conn_complete cancelled={0x02,0,{{3,2,3,4,5,6}},1,0};
    event(&f,HCI_EV_CONN_COMPLETE,&cancelled,sizeof(cancelled));astep(&a);
    assert(a.links[0].state==BT_ACL_CLOSED && a.state==BT_ACL_ACTIVE && !a.admission_closed);
}
static void command_ownership(void)
{
    struct fixture f;struct bt_acl a;ready(&f,&a);
    uint64_t l=begin_connect(&f,&a,1);
    /* A different command's status supplies neither link acceptance nor credit.
     * No worker owns it, so the link worker frees its receive slot. */
    cs(&f,HCI_OP_DISCONNECT,9,0);astep(&a);
    assert(!f.hci.credits && a.links[0].state==BT_ACL_CONNECT_STATUS && !bt_acl_receive(&a));
    cs(&f,HCI_OP_CREATE_CONN,1,0x0c);astep(&a);
    assert(a.links[0].state==BT_ACL_CLOSED && a.links[0].status==0x0c && !bt_acl_receive(&a));
    /* That peer may retake only this slot; checks/bt-acl-incoming.c covers it. */
    l=begin_connect(&f,&a,2);cc(&f,HCI_OP_CREATE_CONN,1,1,1);astep(&a);
    assert(a.links[l-1].state==BT_ACL_CLOSED && a.links[l-1].status==1);
    l=begin_connect(&f,&a,3);connected(&f,&a,l,0x33);
    assert(bt_acl_disconnect(&a,l,6000)==1);astep(&a);astep(&a);
    cs(&f,HCI_OP_DISCONNECT,1,0x0c);astep(&a);
    assert(a.links[l-1].state==BT_ACL_CONNECTED);
    disconnect_event(&f,0x33);astep(&a);
    /* A peer that once held a handle stays retained after disconnect. */
    struct bt_acl_peer closed={{3,2,3,4,5,6},1,0,0};uint64_t unchanged=99;
    assert(bt_acl_connect(&a,&closed,5000,&unchanged)==-1 && unchanged==99);
    l=begin_connect(&f,&a,4);cs(&f,HCI_OP_CREATE_CONN,1,0x0c);astep(&a);
    struct bt_acl_peer peer={{5,2,3,4,5,6},1,0,0};uint64_t output=123;
    assert(bt_acl_connect(&a,&peer,5000,&output)==0 && output==123 && l==4);
}
/* Events no owner consumes free their receive slot after exact validation.
 * Other unknown events stay owned, and a malformed known one faults. */
static void unowned_events(void)
{
    struct fixture f;struct bt_acl a;ready(&f,&a);
    uint64_t l=begin_connect(&f,&a,1);connected(&f,&a,l,0x23);
    const uint8_t slots[]={0x23,0,5},lsto[]={0x23,0,0x80,0x0c},role[]={0,1,2,3,4,5,6,1},
        mode[]={0,0x23,0,2,0x20,0},psrm[]={1,2,3,4,5,6,1},vendor[]={0x42},
        features[]={0,0x23,0,1,2,3,4,5,6,7,8},failed[]={0x04,0x24,0,9,2,3,4,5,6,1,0},
        request[]={9,2,3,4,5,6,4,4,0x24,1},sync[]={0x10,0,0,9,2,3,4,5,6,2,0,0,0,0,0,0,2};
    const struct {unsigned code;const uint8_t *p;unsigned n;} released[]={{0x1b,slots,3},{0x38,lsto,4},
        {0x12,role,8},{0x14,mode,6},{0x20,psrm,7},{0xff,vendor,1},{0xff,vendor,0},{0x0b,features,11},
        {HCI_EV_CONN_COMPLETE,failed,11},{0x04,request,10},{0x2c,sync,17}};
    for(unsigned i=0;i<sizeof(released)/sizeof(released[0]);++i){
        event(&f,released[i].code,released[i].p,released[i].n);astep(&a);
        assert(!bt_acl_receive(&a) && a.links[0].state==BT_ACL_CONNECTED && a.next_link==2);
    }
    const uint8_t overflow[]={1};event(&f,0x1a,overflow,1);astep(&a);
    const struct bt_h4_record *r=bt_acl_receive(&a);
    assert(r && r->storage.bytes[0]==0x1a && bt_acl_receive_release(&a,r->serial)==1);
    event(&f,0x38,lsto,3);assert(bt_acl_step(&a,64,10000)==-1 && a.links[0].state==BT_ACL_CONNECTED);
}
static void declared_link_capacity(void)
{
    enum { LINKS = 5 };
    struct fixture f;
    struct bt_acl a={0};
    struct bt_acl_link links[LINKS];
    init(&f);initialize_all(&f);
    assert(bt_acl_init(&a,&f.hci,links,BT_CLASSIC_HANDLES+1)==-1 && !f.hci.acl_owner);
    assert(bt_acl_init(&a,&f.hci,links,LINKS)==1);
    for(unsigned i=0;i<LINKS;++i){
        uint64_t generation=begin_connect(&f,&a,i+1);
        connected(&f,&a,generation,0x23+i);
    }
    struct bt_acl_peer peer={{LINKS+1,2,3,4,5,6},1,0,0x8123};
    uint64_t generation=0;
    assert(bt_acl_connect(&a,&peer,5000,&generation)==0 && !generation);
    for(unsigned i=0;i<LINKS;++i)assert(links[i].state==BT_ACL_CONNECTED && links[i].handle==0x23+i);
}
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
static void cc_raw(struct fixture *f,unsigned opcode,const uint8_t *ret,unsigned retlen)
{
    uint8_t params[70]={0};
    struct hci_ev_cmd_complete c={1,(uint16_t)opcode};
    memcpy(params,&c,sizeof(c));
    memcpy(params+sizeof(c),ret,retlen);
    event(f,HCI_EV_CMD_COMPLETE,params,sizeof(c)+retlen);
}
static void diag_step(struct fixture *f,struct bt_acl *a)
{
    f->room=4096;
    assert(bt_acl_step(a,64,f->now+5000000u)==1);
}
static void measure_diagnostics(void)
{
    struct fixture f;struct bt_acl a;
    init(&f);initialize_all(&f);
    /* Set BR/EDR 3-DH5 local features and all diagnostic supported command bits. */
    const uint8_t local_feat[8]={0x03,0,0,0x06,0x80,0x01,0,0};
    memcpy(f.hci.identity.features,local_feat,8);
    memset(f.hci.identity.supported_commands,0,64);
    f.hci.identity.supported_commands[0]=0x30u;
    f.hci.identity.supported_commands[2]=0x60u;  /* 0x041b, 0x041c */
    f.hci.identity.supported_commands[4]=0x80u;  /* 0x0809 */
    f.hci.identity.supported_commands[10]=0x04u; /* 0x0c2d */
    f.hci.identity.supported_commands[15]=0x34u; /* 0x1401, 0x1403, 0x1405 */
    f.hci.identity.buffer_size[0]=0;f.hci.identity.buffer_size[1]=1; /* mtu=256 */
    f.hci.identity.buffer_size[3]=4;f.hci.identity.buffer_size[4]=0; /* slots=4 */
    memset(&a,0,sizeof(a));assert(fixture_acl_init(&a,&f.hci)==1);
    assert(a.diag.requested_packet_types==0xcc18u);
    assert(!memcmp(a.diag.local_features,local_feat,8));
    assert(a.diag.status_link_quality==0xffu && a.diag.status_remote_ext0==0xffu);

    uint64_t l=begin_connect_with_types(&f,&a,1,0xcc18u);
    connected(&f,&a,l,0x23);

    /* Unsolicited link events during connection lifetime. */
    const uint8_t ms5[]={0x23,0,5}, ms3[]={0x23,0,3};
    const uint8_t pkt_ev[]={0,0x23,0,0x18,0xcc};
    const uint8_t role_ev[]={0,1,2,3,4,5,6,1};
    const uint8_t mode_ev[]={0,0x23,0,2,0x40,0};
    const uint8_t rfeat_ev[]={0,0x23,0,0x03,0,0,0x06,0x80,0x01,0,0};
    event(&f,0x1b,ms5,sizeof(ms5));diag_step(&f,&a);
    event(&f,0x1b,ms3,sizeof(ms3));diag_step(&f,&a);
    event(&f,0x1d,pkt_ev,sizeof(pkt_ev));diag_step(&f,&a);
    event(&f,0x12,role_ev,sizeof(role_ev));diag_step(&f,&a);
    event(&f,0x14,mode_ev,sizeof(mode_ev));diag_step(&f,&a);
    event(&f,0x0b,rfeat_ev,sizeof(rfeat_ev));diag_step(&f,&a);
    assert(a.diag.max_slots_events==2 && a.diag.max_slots_min==3 && a.diag.max_slots_last==3);
    assert(a.diag.pkt_type_events==1 && a.diag.pkt_type_status==0 && a.diag.pkt_type_last==0xcc18u);
    assert(a.diag.role_change_events==1 && a.diag.role_last==1);
    assert(a.diag.mode_change_events==1 && a.diag.mode_last==2 && a.diag.mode_interval==0x0040u);
    assert(a.diag.status_remote_features==0 && !memcmp(a.diag.remote_features,rfeat_ev+3,8));

    /* NOCP cadence & latency histograms scoped to active stream and >=64 B packets. */
    bt_acl_diag_stream(&a,1);
    uint8_t small_pkt[12]={1}, big_pkt[100]={2}, big_pkt2[100]={3};
    uint64_t s0=0,s1=0,s2=0,s3=0;
    f.now=10000;
    assert(bt_acl_submit(&a,l,2,small_pkt,sizeof(small_pkt),f.now+1000000u,&s0)==1);
    diag_step(&f,&a);diag_step(&f,&a);diag_step(&f,&a);
    struct hci_comp_pkts_info c1={0x23,1};
    f.now=15000;completed(&f,&c1,1);diag_step(&f,&a);
    assert(bt_acl_release(&a,s0)==1);
    assert(a.diag.nocp_events==0 && a.diag.tx_samples==0);

    /* Packet 1: submit at 20000, sent at 23000, NOCP at 29000 -> sub=9000 (bin1), snt=6000 (bin1). */
    f.now=20000;diag_step(&f,&a);assert(bt_acl_submit(&a,l,2,big_pkt,sizeof(big_pkt),f.now+1000000u,&s1)==1);
    diag_step(&f,&a);f.now=23000;while(a.active_tx<BT_ACL_TX_SLOTS)diag_step(&f,&a);
    f.now=29000;completed(&f,&c1,1);diag_step(&f,&a);assert(bt_acl_release(&a,s1)==1);
    /* Packets 2 & 3 batched in one NOCP at 35500 -> gap=6500 (bin2: 4.5-7ms), max_batch=2. */
    f.now=29500;diag_step(&f,&a);assert(bt_acl_submit(&a,l,2,big_pkt,sizeof(big_pkt),f.now+1000000u,&s2)==1);
    diag_step(&f,&a);f.now=30500;while(a.active_tx<BT_ACL_TX_SLOTS)diag_step(&f,&a);
    f.now=31000;diag_step(&f,&a);assert(bt_acl_submit(&a,l,2,big_pkt2,sizeof(big_pkt2),f.now+1000000u,&s3)==1);
    diag_step(&f,&a);f.now=32000;while(a.active_tx<BT_ACL_TX_SLOTS)diag_step(&f,&a);
    struct hci_comp_pkts_info c2={0x23,2};
    f.now=35500;completed(&f,&c2,1);diag_step(&f,&a);
    assert(bt_acl_release(&a,s2)==1 && bt_acl_release(&a,s3)==1);
    bt_acl_diag_stream(&a,0);
    assert(a.diag.nocp_events==2 && a.diag.nocp_packets==3 && a.diag.nocp_max_batch==2);
    assert(a.diag.nocp_gap_count==1 && a.diag.nocp_gap_min_us==6500 && a.diag.nocp_gap_max_us==6500);
    assert(a.diag.nocp_gap_hist[2]==1);
    assert(a.diag.tx_samples==3 && a.diag.submit_to_nocp_min_us==4500 && a.diag.submit_to_nocp_max_us==9000);
    assert(a.diag.submit_to_nocp_hist[0]==1 && a.diag.submit_to_nocp_hist[1]==2);
    assert(a.diag.sent_to_nocp_min_us==3500 && a.diag.sent_to_nocp_max_us==6000);
    assert(a.diag.sent_to_nocp_hist[0]==1 && a.diag.sent_to_nocp_hist[1]==2);

    /* Active query sequence: steps 0..5 Complete, step 6 skipped (0x0b already seen), steps 7..8 Ext Features. */
    const uint64_t diag_deadline=f.now+2000000u;
    const struct { uint16_t op; uint8_t ret[5]; unsigned len; } replies[]={
        {0x1403,{0,0x23,0,240},4},          /* link quality = 240 */
        {0x1401,{0,0x23,0,3,0},5},          /* failed contact = 3 */
        {0x1405,{0,0x23,0,(uint8_t)-4},4},  /* rssi = -4 */
        {0x0c2d,{0,0x23,0,4},4},            /* tx power cur = +4 dBm */
        {0x0c2d,{0,0x23,0,8},4},            /* tx power max = +8 dBm */
        {0x0809,{0,0x23,0,0},4},            /* role = 0 (central) */
    };
    for(unsigned i=0;i<6;++i){
        assert(bt_acl_diag_poll(&a,l,diag_deadline)==0 && a.diag.active_cmd && a.diag.cmd_opcode==replies[i].op);
        diag_step(&f,&a);
        cc_raw(&f,replies[i].op,replies[i].ret,replies[i].len);
        diag_step(&f,&a);
        assert(!a.diag.active_cmd && a.diag.step==i+1);
    }
    /* Step 6 (0x041b) is skipped because unsolicited 0x0b already succeeded -> next command is 0x041c page 0. */
    assert(bt_acl_diag_poll(&a,l,diag_deadline)==0 && a.diag.active_cmd && a.diag.cmd_opcode==0x041cu && a.diag.step==7);
    diag_step(&f,&a);
    cs(&f,0x041cu,1,0);diag_step(&f,&a);
    assert(!a.diag.active_cmd && a.diag.waiting_event==0x23);
    const uint8_t ext0[]={0,0x23,0,0,1,0x03,0,0,0x06,0x80,0x01,0,0};
    event(&f,0x23,ext0,sizeof(ext0));diag_step(&f,&a);
    assert(!a.diag.waiting_event && a.diag.step==8 && a.diag.status_remote_ext0==0 && a.diag.remote_ext_max_page==1);
    /* Step 8 (0x041c page 1) -> test soft timeout without faulting HCI/ACL! */
    assert(bt_acl_diag_poll(&a,l,diag_deadline)==0 && a.diag.active_cmd && a.diag.cmd_opcode==0x041cu && a.diag.step==8);
    diag_step(&f,&a);
    cs(&f,0x041cu,1,0);diag_step(&f,&a);
    assert(a.diag.waiting_event==0x23);
    f.now=a.diag.event_deadline;diag_step(&f,&a);
    assert(bt_acl_diag_poll(&a,l,diag_deadline)==1 && a.diag.done);
    assert(a.diag.status_remote_ext1==0xfeu && a.state==BT_ACL_ACTIVE && f.hci.state==BT_HCI_IDENTIFIED);
    assert(a.diag.status_link_quality==0 && a.diag.link_quality==240);
    assert(a.diag.status_failed_contact==0 && a.diag.failed_contact_counter==3);
    assert(a.diag.status_rssi==0 && a.diag.rssi==-4);
    assert(a.diag.status_tx_power_cur==0 && a.diag.tx_power_current==4);
    assert(a.diag.status_tx_power_max==0 && a.diag.tx_power_max==8);
    assert(a.diag.status_role==0 && a.diag.role==0);
    assert(!memcmp(a.diag.remote_ext_features0,ext0+5,8));
    disconnect_event(&f,0x23);diag_step(&f,&a);
    assert(bt_acl_retire(&a,l)==1 && !a.diag.done && !a.diag.tx_samples);
    assert(a.diag.status_remote_ext0==0xffu && !memcmp(a.diag.local_features,local_feat,8));

    /* Unsupported commands skip cleanly with 0xff and nonzero status is non-fatal. */
    init(&f);initialize_all(&f);
    memset(f.hci.identity.supported_commands,0,64);
    f.hci.identity.supported_commands[0]=0x30u;
    f.hci.identity.supported_commands[15]=0x10u; /* only Link Quality supported */
    memset(&a,0,sizeof(a));assert(fixture_acl_init(&a,&f.hci)==1);
    l=begin_connect(&f,&a,2);connected(&f,&a,l,0x25);
    f.now=10000;diag_step(&f,&a);
    assert(bt_acl_diag_poll(&a,l,f.now+1000000u)==0 && a.diag.cmd_opcode==0x1403u);
    diag_step(&f,&a);
    const uint8_t err_ret[]={0x11,0x25,0,0};
    cc_raw(&f,0x1403u,err_ret,sizeof(err_ret));diag_step(&f,&a);
    assert(bt_acl_diag_poll(&a,l,f.now+1000000u)==1 && a.diag.done);
    assert(a.diag.status_link_quality==0x11u && a.diag.status_rssi==0xffu && a.diag.status_role==0xffu);
    assert(a.state==BT_ACL_ACTIVE && f.hci.state==BT_HCI_IDENTIFIED);
}
#endif
int main(void)
{
    scheduling();atomic_counts();retained_failures();closed_handle_count();command_ownership();unowned_events();declared_link_capacity();packet_types();
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    measure_diagnostics();
#endif
    puts("Source-layout ACL/link commands, bounded UART composition, exact credits, retained disconnect/flush/fault, unowned-event release and lifetime limits passed.");
    return 0;
}
