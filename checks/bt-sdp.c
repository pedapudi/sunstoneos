#include "bt-sdp-fixture.h"

static void dsetup(struct discovery *d,unsigned automatic,uint64_t interval)
{
    memset(d,0,sizeof(*d));setup(&d->lower);
    assert(bt_sdp_begin(&d->client,&d->lower.q,d->lower.link,HANDSFREE_SVCLASS_ID,d->lower.f.now+interval)==1);
    unsigned out=doutput(d);const struct l2cap_cmd_hdr *req=command_out(&d->lower,out,L2CAP_CONN_REQ);
    struct l2cap_conn_req reference={SDP_PSM,0x40};assert(!memcmp(req+1,&reference,4));
    struct l2cap_conn_rsp success={0x60,0x40,0,0};signal_in(&d->lower,L2CAP_CONN_RSP,req->ident,&success,8);
    out=doutput(d);req=command_out(&d->lower,out,L2CAP_CONF_REQ);
    const uint8_t accepted[]={0x40,0,0,0,0,0};signal_in(&d->lower,L2CAP_CONF_RSP,req->ident,accepted,6);dpoll(d);
    assert(d->client.phase==BT_SDP_OPENING && !d->client.tx_serial);
    const uint8_t peer[]={0x40,0,0,0,1,2,0xa0,2};signal_in(&d->lower,L2CAP_CONF_REQ,40,peer,8);
    d->lower.automatic_credits=(int)automatic;out=doutput(d);command_out(&d->lower,out,L2CAP_CONF_RSP);
}
static void continuation_and_lifetime(void)
{
    struct discovery d;dsetup(&d,1,10000000);srequest(&d,1,0,0);struct encoded e=service();
    uint8_t token[16];for(unsigned i=0;i<16;++i)token[i]=(uint8_t)(0xa0+i);
    d.lower.automatic_credits=0;srsp(&d,1,e.bytes,2,token,16);
    assert(d.client.status==BT_SDP_PENDING && d.client.length==2 && !bt_sdp_record(&d.client,0));
    srequest(&d,2,token,16);uint64_t tx=d.client.tx_serial;assert(tx && d.lower.a.credits==0);
    srsp(&d,1,e.bytes,2,token,16);assert(d.client.length==2);
    srsp(&d,2,e.bytes+2,e.n-2,0,0);
    const struct bt_sdp_record *r=bt_sdp_record(&d.client,0);
    assert(d.client.status==BT_SDP_COMPLETE && r && r->handle==0x10001 && r->matches_class && r->attributes==6 && r->endpoints==2);
    assert(r->endpoint[0].l2cap_psm==0 && r->endpoint[0].rfcomm_channel==7 &&
        r->endpoint[1].l2cap_psm==0x1001 && r->endpoint[1].rfcomm_channel==9);
    const struct bt_sdp_attribute *a=bt_sdp_attribute(&d.client,0,SDP_ATTR_SUPPORTED_FEATURES);
    const uint8_t feature[]={SDP_UINT16,0,0x3f};assert(a && a->length==3 && !memcmp(d.client.bytes+a->offset,feature,3));
    assert(d.client.tx_serial==tx && bt_sdp_release(&d.client)==-1);
    /* The continued request spans two 32-byte ACL packets. Retire its first
     * packet so the close request can use that credit; retain the second. */
    const uint8_t first_credit[]={1,0x23,0,1,0};event(&d.lower.f,HCI_EV_NUM_COMP_PKTS,first_credit,5);dpoll(&d);
    assert(d.client.tx_serial==tx && d.lower.a.credits==1);
    peer_close(&d);assert(d.client.phase==BT_SDP_CLOSING && d.client.tx_serial==tx);
    const uint8_t credit[]={1,0x23,0,2,0};event(&d.lower.f,HCI_EV_NUM_COMP_PKTS,credit,5);
    for(unsigned i=0;i<10 && d.client.phase!=BT_SDP_CLOSED;++i)dpoll(&d);
    assert(d.client.phase==BT_SDP_CLOSED && d.lower.a.credits==2 && bt_sdp_record(&d.client,0)==r);
    assert(bt_sdp_release(&d.client)==1 && !bt_sdp_record(&d.client,0));
}
static void expiry_and_late_response(void)
{
    struct discovery d;dsetup(&d,0,1000);srequest(&d,1,0,0);
    assert(d.client.tx_serial && d.lower.a.credits==0);d.lower.f.now=d.client.deadline;dpoll(&d);
    assert(d.client.status==BT_SDP_EXPIRED && d.client.phase==BT_SDP_RUNNING && d.client.tx_serial);
    struct encoded e=service();srsp(&d,1,e.bytes,e.n,0,0);
    assert(!d.client.records && !d.client.length && bt_sdp_release(&d.client)==-1);
}
static void malformed_and_remote_error(void)
{
    struct discovery d;dsetup(&d,1,10000000);srequest(&d,1,0,0);
    const uint8_t invalid[]={SDP_SEQ8,2,SDP_SEQ8,4};srsp(&d,1,invalid,4,0,0);
    assert(d.client.status==BT_SDP_INVALID && d.client.held_rx && !bt_sdp_record(&d.client,0));
    uint64_t held=d.client.held_rx;dpoll(&d);assert(d.client.held_rx==held);
    peer_close(&d);assert(d.client.phase==BT_SDP_CLOSED && !d.client.held_rx);
    dsetup(&d,1,10000000);srequest(&d,1,0,0);
    const uint8_t error[]={SDP_ERROR_RSP,0,1,0,2,0,5};drx(&d,error,sizeof(error));
    assert(d.client.status==BT_SDP_REMOTE_ERROR && d.client.remote_error==5 && !d.client.records);
}
static void bounded_continuation(void)
{
    struct discovery d;dsetup(&d,1,10000000);srequest(&d,1,0,0);
    const uint8_t bytes[]={SDP_SEQ8,0},token[]={0x55};
    for(unsigned i=1;i<=BT_SDP_SEGMENTS;++i) {
        srsp(&d,i,bytes,2,token,1);
        if(i<BT_SDP_SEGMENTS) {assert(d.client.status==BT_SDP_PENDING);srequest(&d,i+1,token,1);}
    }
    assert(d.client.status==BT_SDP_LIMIT && d.client.length==2*BT_SDP_SEGMENTS && d.client.held_rx && !d.client.records);
    dsetup(&d,1,10000000);srequest(&d,1,0,0);
    struct encoded e={0};unsigned starts[BT_SDP_DEPTH+1];
    for(unsigned i=0;i<BT_SDP_DEPTH+1;++i)starts[i]=container(&e,SDP_SEQ8);
    for(unsigned i=BT_SDP_DEPTH+1;i;--i)end_container(&e,starts[i-1]);srsp(&d,1,e.bytes,e.n,0,0);
    assert(d.client.status==BT_SDP_LIMIT && !d.client.records);
}
int main(void)
{
    continuation_and_lifetime();expiry_and_late_response();malformed_and_remote_error();bounded_continuation();
    puts("SDP actual UART/HCI/ACL/L2CAP: request bytes, opaque continuation, split elements, parsed advertisements, retained credits/close, expiry, malformed replies and finite bounds passed.");
    return 0;
}
