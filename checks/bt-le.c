/* The LE link (drivers/bluetooth/bt_le.c) over the UART-composed H4 transport and HCI worker of checks/bt-hci.c, whose
 * fixture and wire helpers it reuses; the HCI cases are compiled but not called here. */
#define main bt_hci_cases_main
#include "bt-hci.c"
#undef main
#include "bt_le.h"
#include "bt_unique.h"

/* Number Of Completed Packets (Core 5.4 Vol 4 Part E 7.7.19). */
#define EV_COMPLETED_PACKETS 0x13u

/* ACL data from the controller: the 12-bit handle with its flags, then the payload. */
static void acl_in(struct fixture *f,unsigned handle_flags,const void *p,unsigned n)
{
    const uint8_t header[5]={HCI_ACLDATA_PKT,(uint8_t)handle_flags,(uint8_t)(handle_flags>>8),(uint8_t)n,(uint8_t)(n>>8)};
    bytes(f,header,5);bytes(f,p,n);
}
/* Every retained record to the link, which must take each one. */
static void route(struct fixture *f,struct bt_le *le)
{
    step(f,64);step(f,64);
    for(const struct bt_h4_record *r;(r=bt_hci_next(&f->hci));){
        assert(bt_le_record(le,r)==1);assert(bt_hci_release(&f->hci,r->serial)==1);step(f,64);
    }
}
/* The link's next transmission: advance, then the bytes that reach the UART. */
static size_t sent(struct fixture *f,struct bt_le *le)
{
    const size_t before=f->tn;
    assert(bt_le_advance(le,f->now)==1);step(f,64);step(f,64);
    assert(bt_le_advance(le,f->now)==1);
    return before;
}
static void le_link(void)
{
    struct fixture f;init(&f);initialize_all(&f);
    struct bt_le le;
    assert(bt_le_init(&le,&f.hci,500)==1 && f.hci.acl_owner==&le && le.state==BT_LE_SETUP);
    const uint8_t address[6]={1,2,3,4,5,0xc6};
    assert(bt_le_connect(&le,1,address,9000)==0);
    /* LE Read Buffer Size: 27-byte packets, 3 of them. */
    size_t at=sent(&f,&le);
    assert(f.tn==at+4 && f.tx[at]==HCI_COMMAND_PKT && f.tx[at+1]==0x02 && f.tx[at+2]==0x20 && !f.tx[at+3]);
    const uint8_t buffers[7]={1,0x02,0x20,0,27,0,3};event(&f,HCI_EV_CMD_COMPLETE,buffers,7);route(&f,&le);
    assert(le.state==BT_LE_IDLE && le.acl_length==27 && le.acl_capacity==3);
    /* LE Create Connection with Linux's parameters and the peer's address. */
    assert(bt_le_connect(&le,1,address,9000)==1);
    at=sent(&f,&le);
    assert(f.tn==at+29 && f.tx[at+1]==0x0d && f.tx[at+2]==0x20 && f.tx[at+3]==25);
    const uint8_t *p=f.tx+at+4;
    assert(p[0]==0x60 && p[2]==0x60 && !p[4] && p[5]==1 && !memcmp(p+6,address,6) && !p[12]);
    assert(p[13]==0x18 && p[15]==0x28 && !p[17] && p[19]==0x2a);
    cs(&f,0x200d,1,0);route(&f,&le);assert(le.state==BT_LE_CONNECTING && !le.awaiting);
    uint8_t complete[19]={1,0,0x40,0,0,1};memcpy(complete+6,address,6);complete[12]=0x28;complete[16]=0x2a;
    event(&f,0x3e,complete,19);route(&f,&le);
    assert(le.state==BT_LE_CONNECTED && le.handle==0x40 && le.interval==0x28 && le.supervision==0x2a && le.acl_credits==3);
    /* An ATT request reaches the upper layer; its response leaves as one LE-U start packet (PB 0b00). */
    const uint8_t mtu[7]={3,0,4,0,0x02,0x00,0x02};acl_in(&f,0x2040,mtu,7);route(&f,&le);
    size_t n=0;const uint8_t *att=bt_le_receive(&le,&n);
    assert(att && n==3 && att[0]==0x02);bt_le_receive_release(&le);
    const uint8_t answer[3]={0x03,23,0};assert(bt_le_send(&le,BT_LE_CID_ATT,answer,3)==1);
    at=sent(&f,&le);
    const uint8_t frame[12]={HCI_ACLDATA_PKT,0x40,0x00,7,0,3,0,4,0,0x03,23,0};
    assert(f.tn==at+12 && !memcmp(f.tx+at,frame,12) && le.acl_credits==2 && le.frames_out==1);
    const uint8_t done[5]={1,0x40,0,1,0};event(&f,EV_COMPLETED_PACKETS,done,5);route(&f,&le);assert(le.acl_credits==3);
    /* LE Connection Update Complete replaces the parameters and is counted; Connection Complete's values stay. */
    const uint8_t updated[10]={0x03,0,0x40,0,0x28,0,0,0,0x2c,0x01};event(&f,0x3e,updated,10);route(&f,&le);
    assert(le.supervision==300 && le.updates==1 && le.connected_supervision==0x2a && le.connected_interval==0x28);
    const uint8_t rejected[10]={0x03,0x1a,0x40,0,0x18,0,0,0,0x64,0};event(&f,0x3e,rejected,10);route(&f,&le);
    assert(le.supervision==300 && le.interval==0x28 && le.updates==1);
    /* A parameter update request is refused and a Security Request answered with Pairing Not Supported. */
    const uint8_t update[16]={12,0,5,0,0x12,7,8,0,0x18,0,0x28,0,0,0,0x2a,0};acl_in(&f,0x2040,update,16);route(&f,&le);
    at=sent(&f,&le);
    const uint8_t refused[15]={HCI_ACLDATA_PKT,0x40,0,10,0,6,0,5,0,0x13,7,2,0,1,0};
    assert(f.tn==at+15 && !memcmp(f.tx+at,refused,15) && le.signal_replies==1);
    const uint8_t security[6]={2,0,6,0,0x0b,0x01};acl_in(&f,0x2040,security,6);route(&f,&le);
    at=sent(&f,&le);
    const uint8_t failed[11]={HCI_ACLDATA_PKT,0x40,0,6,0,2,0,6,0,0x05,0x05};
    assert(f.tn==at+11 && !memcmp(f.tx+at,failed,11) && le.smp_replies==1);
    /* A frame in two fragments is reassembled; one longer than the MTU allows is dropped. */
    const uint8_t first[6]={5,0,4,0,0x0a,0x01},rest[3]={0x00,0xaa,0xbb};
    acl_in(&f,0x2040,first,6);acl_in(&f,0x1040,rest,3);route(&f,&le);
    att=bt_le_receive(&le,&n);assert(att && n==5 && att[0]==0x0a && att[4]==0xbb);bt_le_receive_release(&le);
    const uint8_t large[8]={30,0,4,0,1,2,3,4};acl_in(&f,0x2040,large,8);route(&f,&le);
    assert(!bt_le_receive(&le,&n) && le.dropped==1);
    /* Disconnect with reason 0x13; Disconnection Complete closes the link and returns its credits. */
    assert(bt_le_disconnect(&le)==1);
    at=sent(&f,&le);
    assert(f.tn==at+7 && f.tx[at+1]==0x06 && f.tx[at+2]==0x04 && f.tx[at+4]==0x40 && f.tx[at+6]==0x13);
    cs(&f,0x0406,1,0);route(&f,&le);
    const uint8_t gone[4]={0,0x40,0,0x16};event(&f,HCI_EV_DISCONN_COMPLETE,gone,4);route(&f,&le);
    assert(le.state==BT_LE_CLOSED && le.reason==0x16 && le.acl_credits==3);
    /* An attempt past its deadline is cancelled; the failed completion closes it with its status. */
    assert(bt_le_connect(&le,0,address,f.now+10)==1);sent(&f,&le);cs(&f,0x200d,1,0);route(&f,&le);
    f.now+=20;at=sent(&f,&le);
    assert(le.state==BT_LE_CANCELLING && f.tn==at+4 && f.tx[at+1]==0x0e && f.tx[at+2]==0x20);
    const uint8_t cancelled[4]={1,0x0e,0x20,0};event(&f,HCI_EV_CMD_COMPLETE,cancelled,4);route(&f,&le);
    uint8_t refused_link[19]={1,0x02};event(&f,0x3e,refused_link,19);route(&f,&le);
    assert(le.state==BT_LE_CLOSED && le.status==0x02);
    puts("LE link: buffers, connection, ATT delivery and LE-U framing, credits, signalling and SMP replies, "
         "reassembly, disconnection and cancellation.");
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
int main(void)
{
    le_link();
    unique();
    return 0;
}
