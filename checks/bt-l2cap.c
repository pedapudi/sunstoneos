#include "bt-l2cap-fixture.h"

static void data_and_close(void)
{
    struct simulation s;setup(&s);uint64_t identity=open_channel(&s);uint16_t cid=s.q.channels[0].local_cid;
    uint8_t payload[80];for(unsigned i=0;i<sizeof(payload);++i)payload[i]=(uint8_t)(i+1);
    uint64_t serial;assert(bt_l2cap_send(&s.q,identity,payload,sizeof(payload),5000,&serial)==1);
    unsigned frame_before=s.complete_frames,out=output(&s);struct l2cap_hdr hdr={80,0x60};
    assert(s.output_length[out]==84 && !memcmp(s.output[out],&hdr,4) && !memcmp(s.output[out]+4,payload,80));
    assert(s.complete_frames-frame_before==3 && bt_l2cap_result(&s.q)->serial==serial);
    assert(bt_l2cap_release_result(&s.q,serial)==1 && s.a.credits==2);
    /* An unrelated security event stays owned while fragmented ACL progresses. */
    const uint8_t auth[]={0,0x23,0};event(&s.f,6,auth,sizeof(auth));poll(&s);
    incoming_pdu(&s,cid,payload,50,1);poll(&s);
    const struct bt_l2cap_pdu *received=bt_l2cap_receive(&s.q);
    assert(received && received->cid==cid && received->link==s.link && received->length==54 && !memcmp(received->bytes+4,payload,50));
    assert(bt_l2cap_other(&s.q) && bt_l2cap_release_other(&s.q,bt_l2cap_other(&s.q)->serial)==1);
    assert(bt_l2cap_release_receive(&s.q,received->serial)==1);
    assert(bt_l2cap_close(&s.q,identity,UINT64_MAX)==1);
    assert(s.q.channels[0].deadline==UINT64_MAX);out=output(&s);
    /* A running timer wakes the owner and a stopped one does not. */
    uint64_t *const wake=&s.q.acl->hci->transport.wake;
    *wake=0;poll(&s);assert(s.q.channels[0].timer==BT_L2CAP_RTX && *wake==s.q.channels[0].timer_deadline);
    s.q.channels[0].timer=BT_L2CAP_TIMER_NONE;
    *wake=0;poll(&s);assert(*wake==s.q.channels[0].deadline);
    const struct l2cap_cmd_hdr *disc=command_out(&s,out,L2CAP_DISCONN_REQ);
    struct l2cap_disconn_req pair={0x60,cid};assert(!memcmp((const uint8_t *)disc+4,&pair,4));
    signal_in(&s,L2CAP_DISCONN_RSP,disc->ident,&pair,4);poll(&s);
    assert(s.q.channels[0].state==BT_L2CAP_CLOSED && bt_l2cap_send(&s.q,identity,payload,1,6000,&serial)==-1);
}
static void incoming_and_duplicate(void)
{
    struct simulation s;setup(&s);
    struct l2cap_conn_req req={L2CAP_PSM_RFCOMM,0x61};signal_in(&s,L2CAP_CONN_REQ,20,&req,4);
    unsigned out=output(&s);const struct l2cap_cmd_hdr *r=command_out(&s,out,L2CAP_CONN_RSP);
    struct l2cap_conn_rsp expected={0x40,0x61,0,0};assert(!memcmp((const uint8_t *)r+4,&expected,8));
    /* Local configuration can already follow the reply in the wire log. */
    if(s.outputs<2)output(&s);const struct l2cap_cmd_hdr *conf=command_out(&s,1,L2CAP_CONF_REQ);
    const uint8_t accept[]={0x40,0,0,0,0,0};signal_in(&s,L2CAP_CONF_RSP,conf->ident,accept,6);poll(&s);
    unsigned before=s.outputs;signal_in(&s,L2CAP_CONN_REQ,20,&req,4);out=output(&s);
    assert(out==before && s.output_length[out]==s.output_length[0] && !memcmp(s.output[out],s.output[0],s.output_length[0]));
    assert(s.q.channels[1].state==BT_L2CAP_UNUSED);
    /* Complete configuration TLVs span requests with distinct IDs. */
    const uint8_t part[]={0x40,0,1,0,1,2,100,0};signal_in(&s,L2CAP_CONF_REQ,21,part,sizeof(part));
    out=output(&s);r=command_out(&s,out,L2CAP_CONF_RSP);assert(((const uint8_t *)r)[6]==1 && s.q.channels[0].state==BT_L2CAP_CONFIGURING);
    const uint8_t end[]={0x40,0,0,0};signal_in(&s,L2CAP_CONF_REQ,22,end,sizeof(end));output(&s);
    assert(s.q.channels[0].state==BT_L2CAP_OPEN && s.q.channels[0].remote_mtu==100);
    struct l2cap_disconn_req pair={0x40,0x61};signal_in(&s,L2CAP_DISCONN_REQ,23,&pair,4);
    out=output(&s);r=command_out(&s,out,L2CAP_DISCONN_RSP);assert(!memcmp((const uint8_t *)r+4,&pair,4));
    assert(s.q.channels[0].state==BT_L2CAP_CLOSED);
    signal_in(&s,L2CAP_DISCONN_REQ,23,&pair,4);output(&s);
    /* A fresh identifier cannot rebind a quarantined peer endpoint. */
    signal_in(&s,L2CAP_CONN_REQ,24,&req,4);out=output(&s);r=command_out(&s,out,L2CAP_CONN_RSP);
    assert(((const uint8_t *)r)[8]==7 && s.q.channels[1].state==BT_L2CAP_UNUSED);
}
static void early_response_and_fault(void)
{
    struct simulation s;setup(&s);uint64_t identity;
    assert(s.q.fault_stage==BT_L2CAP_FAULT_NONE && !s.q.fault_header);
    assert(bt_l2cap_open(&s.q,s.link,1,5000,&identity)==1);
    uint16_t cid=s.q.channels[0].local_cid;
    struct l2cap_conn_rsp rsp={0x60,cid,0,0};signal_in(&s,L2CAP_CONN_RSP,1,&rsp,8);poll(&s);
    assert(s.q.channels[0].state==BT_L2CAP_CONNECTING);output(&s);
    signal_in(&s,L2CAP_CONN_RSP,1,&rsp,8);output(&s);
    assert(s.q.channels[0].state==BT_L2CAP_CONFIGURING);
    /* A continuation for another handle never appends to this link's buffer. */
    uint8_t partial=0;incoming_fragment(&s,2,&partial,1);poll(&s);
    const uint8_t stray[]={2,0x24,0x10,1,0,0};bytes(&s.f,stray,sizeof(stray));poll(&s);
    assert(!s.q.error && s.q.rx[s.q.links[0].assembling].length==1 && !bt_acl_receive(&s.a));
}
static void unknown_options_and_bounds(void)
{
    struct simulation s;setup(&s);uint64_t identity=open_channel(&s);
    /* Unknown mandatory TLV returns an exact copy; hints need no rejection. */
    const uint8_t unknown[]={0x40,0,0,0,0x20,2,0xab,0xcd};signal_in(&s,L2CAP_CONF_REQ,41,unknown,sizeof(unknown));
    unsigned out=output(&s);const struct l2cap_cmd_hdr *r=command_out(&s,out,L2CAP_CONF_RSP);
    const uint8_t expected[]={0x60,0,0,0,3,0,0x20,2,0xab,0xcd};
    assert(r->len==sizeof(expected) && !memcmp((const uint8_t *)r+4,expected,sizeof(expected)));
    uint64_t serial=99;uint8_t too_long[81]={0};assert(bt_l2cap_send(&s.q,identity,too_long,81,5000,&serial)==-1 && serial==99);
    /* Invalid second signaling command causes no first-command mutation. */
    const uint8_t malformed[]={8,42,0,0,2,43,4,0,1};incoming_pdu(&s,1,malformed,sizeof(malformed),0);
    unsigned requests=0;
    for(unsigned i=0;i<s.a.link_count;++i)
        for(unsigned j=0;j<BT_L2CAP_RECENT_REQUESTS;++j)requests+=!!s.q.links[i].requests[j].length;
    /* It ends that link: its channels are quarantined, what it sends is dropped, and L2CAP serves on. */
    poll(&s);assert(s.q.state==BT_L2CAP_ACTIVE && bt_l2cap_link_broken(&s.q,s.link) && !bt_l2cap_link_broken(&s.q,s.link+1));
    assert(s.q.channels[0].state==BT_L2CAP_QUARANTINED);
    const uint8_t echo[]={8,44,0,0};unsigned before=s.outputs;incoming_pdu(&s,1,echo,sizeof(echo),0);
    for(unsigned i=0;i<4;++i)poll(&s);
    assert(s.outputs==before && s.q.links[0].assembling==BT_L2CAP_PDUS && !bt_l2cap_receive(&s.q));
    for(unsigned i=0;i<BT_L2CAP_PDUS;++i)assert(s.q.rx[i].state==BT_L2CAP_FREE);
    unsigned after=0;
    for(unsigned i=0;i<s.a.link_count;++i)
        for(unsigned j=0;j<BT_L2CAP_RECENT_REQUESTS;++j)after+=!!s.q.links[i].requests[j].length;
    assert(after==requests);
}
/* The headset leaves while a signalling command is still with the controller: that link ends, L2CAP serves on. */
static void link_lost_during_signalling(void)
{
    struct simulation s;setup(&s);uint64_t identity=0;
    assert(bt_l2cap_open(&s.q,s.link,1,UINT64_MAX,&identity)==1);
    for(unsigned i=0;i<3;++i){s.f.room=1024;++s.f.now;assert(bt_l2cap_step(&s.q,64,UINT64_MAX)==1);}
    unsigned sent=0;for(unsigned i=0;i<BT_ACL_TX_SLOTS;++i)sent+=!!s.q.fragments[i].acl_serial;
    assert(sent==1);                           /* no credit has come back */
    const uint8_t done[]={0,0x23,0,0x13};event(&s.f,HCI_EV_DISCONN_COMPLETE,done,sizeof(done));
    for(unsigned i=0;i<6;++i){s.f.room=1024;++s.f.now;assert(bt_l2cap_step(&s.q,64,UINT64_MAX)==1);}
    assert(s.q.state==BT_L2CAP_ACTIVE && s.a.links[0].state==BT_ACL_CLOSED && s.q.channels[0].state==BT_L2CAP_CLOSED);
}
/* A message the peer never finishes ends its link when its time is over, and the next connection starts afresh. */
static void unfinished_message(void)
{
    struct simulation s;setup(&s);uint64_t identity=open_channel(&s);uint16_t cid=s.q.channels[0].local_cid;
    const uint8_t begun[]={20,0,(uint8_t)cid,(uint8_t)(cid>>8),1,2};incoming_fragment(&s,2,begun,sizeof(begun));poll(&s);
    const unsigned at=s.q.links[0].assembling;assert(at!=BT_L2CAP_PDUS && !bt_l2cap_link_broken(&s.q,s.link));
    s.f.now=s.q.rx[at].deadline;poll(&s);
    assert(s.q.state==BT_L2CAP_ACTIVE && bt_l2cap_link_broken(&s.q,s.link) && s.q.channels[0].state==BT_L2CAP_QUARANTINED);
    const uint8_t done[]={0,0x23,0,0x13};event(&s.f,HCI_EV_DISCONN_COMPLETE,done,sizeof(done));poll(&s);
    assert(s.q.channels[0].state==BT_L2CAP_CLOSED && bt_l2cap_release_channel(&s.q,identity)==1);
    assert(bt_l2cap_retire_link(&s.q,s.link)==1 && !s.q.links[0].broken);
}
/* The link layer reads the disconnection before the message that arrived ahead of it is taken here. */
static void message_and_disconnection(void)
{
    for(unsigned whole=0;whole<2;++whole) {
        struct simulation s;setup(&s);uint64_t identity=open_channel(&s);uint16_t cid=s.q.channels[0].local_cid;
        const uint8_t message[]={2,0,(uint8_t)cid,(uint8_t)(cid>>8),1,2};
        const uint8_t done[]={0,0x23,0,0x13};
        if(!whole){incoming_fragment(&s,2,message,5);poll(&s);assert(s.q.links[0].assembling!=BT_L2CAP_PDUS);}
        else incoming_fragment(&s,2,message,6);
        event(&s.f,HCI_EV_DISCONN_COMPLETE,done,sizeof(done));
        /* Both records are in before the one pass. */
        step(&s.f,64);poll(&s);poll(&s);
        assert(s.q.state==BT_L2CAP_ACTIVE && s.q.channels[0].state==BT_L2CAP_CLOSED && s.q.links[0].assembling==BT_L2CAP_PDUS);
        const struct bt_l2cap_pdu *r=bt_l2cap_receive(&s.q);if(r)assert(bt_l2cap_release_receive(&s.q,r->serial)==1);
        assert(bt_l2cap_release_channel(&s.q,identity)==1 && bt_l2cap_retire_link(&s.q,s.link)==1);
    }
}
static void timeout_context(void)
{
    struct simulation s;setup(&s);
    assert(bt_l2cap_step(&s.q,64,s.f.hci.transport.now)==-1 && s.q.error==BT_L2CAP_TIMEOUT);
    assert(s.q.fault_stage==BT_L2CAP_FAULT_DEADLINE && !s.q.fault_header);
}
/* Peer data may precede Disconnection Complete after a local Disconnect.
 * It is discarded with any partial PDU; the channel is confirmed at close. */
static void local_disconnect_data(void)
{
    struct simulation s;setup(&s);uint64_t identity=open_channel(&s);uint16_t cid=s.q.channels[0].local_cid;
    uint8_t all[24]={20,0,(uint8_t)cid,(uint8_t)(cid>>8)};for(unsigned i=4;i<sizeof(all);++i)all[i]=(uint8_t)i;
    incoming_fragment(&s,2,all,6);poll(&s);assert(s.q.links[0].assembling!=BT_L2CAP_PDUS);
    assert(bt_acl_disconnect(&s.a,s.link,50000)==1);
    /* The Disconnect command is not ACL data, so skip it in the wire log. */
    for(unsigned i=0;i<3;++i){s.f.room=1024;++s.f.now;assert(bt_l2cap_step(&s.q,64,UINT64_MAX)==1);}
    assert(s.a.links[0].state==BT_ACL_DISCONNECT_STATUS && s.f.tx[s.wire_cursor]==HCI_COMMAND_PKT);s.wire_cursor=s.f.tn;
    incoming_fragment(&s,1,all+6,sizeof(all)-6);poll(&s);
    assert(s.q.links[0].assembling==BT_L2CAP_PDUS && s.q.channels[0].state==BT_L2CAP_QUARANTINED);
    cs(&s.f,HCI_OP_DISCONNECT,1,0);poll(&s);assert(s.a.links[0].state==BT_ACL_DISCONNECTING);
    incoming_fragment(&s,2,all,sizeof(all));poll(&s);
    const uint8_t done[]={0,0x23,0,0x16};event(&s.f,HCI_EV_DISCONN_COMPLETE,done,sizeof(done));poll(&s);
    assert(s.q.state==BT_L2CAP_ACTIVE && s.a.links[0].state==BT_ACL_CLOSED && !bt_l2cap_receive(&s.q));
    assert(s.q.channels[0].state==BT_L2CAP_CLOSED && s.q.channels[0].completion==BT_L2CAP_CONFIRMED);
    for(unsigned i=0;i<s.f.hci.transport.count;++i)assert(s.f.hci.transport.records[i].owner==BT_H4_FREE);
    /* The ended link retires only once its channel is released; the peer's
     * next connection then takes the slot with fresh signaling state. */
    assert(bt_l2cap_retire_link(&s.q,s.link)==0);
    assert(bt_l2cap_release_channel(&s.q,identity)==1);
    assert(bt_l2cap_retire_link(&s.q,s.link+1)==-1);
    assert(bt_l2cap_retire_link(&s.q,s.link)==1 && s.a.links[0].state==BT_ACL_UNUSED);
    assert(s.q.links[0].next_id==1 && s.q.links[0].assembling==BT_L2CAP_PDUS &&
        !s.q.links[0].next_request && !s.q.links[0].requests[0].length);
    assert(bt_l2cap_retire_link(&s.q,s.link)==-1);
    struct bt_acl_peer peer={{1,2,3,4,5,6},1,0,0x8123};uint64_t next=0;
    assert(bt_acl_connect(&s.a,&peer,5000,&next)==1 && next>s.link && s.a.links[0].generation==next);
    assert(bt_l2cap_retire_link(&s.q,next)==-1); /* A link still connecting is not retired. */
}
static void declared_channel_capacity(void)
{
    enum { CHANNELS = 5 };
    struct simulation s={0};
    struct bt_l2cap_link links[FIXTURE_ACL_LINKS];
    struct bt_l2cap_channel channels[CHANNELS];
    ready(&s.f,&s.a);
    s.link=begin_connect(&s.f,&s.a,1);connected(&s.f,&s.a,s.link,0x23);
    assert(bt_l2cap_init(&s.q,&s.a,672,1000000,60000000,authorize,&s,
                         links,channels,BT_L2CAP_DYNAMIC_CIDS+1)==-1 && s.q.state==BT_L2CAP_OFF);
    assert(bt_l2cap_init(&s.q,&s.a,672,1000000,60000000,authorize,&s,links,channels,CHANNELS)==1);
    for(unsigned i=0;i<CHANNELS;++i){
        uint64_t identity=0;
        assert(bt_l2cap_open(&s.q,s.link,1,UINT64_MAX,&identity)==1 && identity==i+1);
        assert(channels[i].local_cid==0x40+i && channels[i].state==BT_L2CAP_CONNECTING);
    }
    uint64_t identity=0;
    assert(bt_l2cap_open(&s.q,s.link,1,UINT64_MAX,&identity)==BT_L2CAP_EXHAUSTED && !identity);
}
int main(void)
{
    data_and_close();incoming_and_duplicate();early_response_and_fault();unknown_options_and_bounds();local_disconnect_data();link_lost_during_signalling();unfinished_message();message_and_disconnection();declared_channel_capacity();
    timeout_context();
    puts("Native UART/HCI/ACL/L2CAP: channel negotiation both directions, source-defined bytes, fragments/credits, duplicate/late signaling, peer data during local disconnect, ended-link retirement and reuse, and retained faults passed.");
    return 0;
}
