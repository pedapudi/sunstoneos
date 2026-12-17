/* SPDX-License-Identifier: Apache-2.0 */
/* Existing lower fixtures supply setup helpers; their test mains are not run. */
#include "bt-classic-fixture.h"
#include "sdp-fixture.h"
#include "bt_rfcomm.h"
#include "rfcomm-ref.h"
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
/* This model's protocol timers use its simulated UART clock. The shared
 * CPU instrumentation has no independent physical clock in this test. */
unsigned ss_account_core0_generation(void) { return 0; }
uint64_t bt_measure_ticks(void) { return 0; }
#endif
struct serial_fixture {
    struct discovery d;
    struct bt_rfcomm_registry registry;
    struct bt_rfcomm client;
    unsigned allowed, calls;
};
static int service_authority(void *p,uint64_t link,uint16_t uuid,uint8_t server)
{
    struct serial_fixture *f=p;++f->calls;
    assert(link==1 && uuid==HANDSFREE_SVCLASS_ID && server==7);return f->allowed ? 1 : -1;
}
static void rpoll(struct serial_fixture *f)
{
    f->d.lower.f.room=1024;++f->d.lower.f.now;
    int result=bt_rfcomm_step(&f->client,64,UINT64_MAX);
    if(result<0)fprintf(stderr,"RFCOMM fault phase=%u error=%u waiting=%u lower=%u\n",f->client.phase,f->client.error,f->client.waiting,f->d.lower.q.error);
    assert(result>=0);wire(&f->d.lower);
}
static unsigned rout(struct serial_fixture *f)
{
    for(unsigned i=0;i<300 && f->d.next_output==f->d.lower.outputs;++i)rpoll(f);
    assert(f->d.next_output<f->d.lower.outputs);unsigned out=f->d.next_output++;
    for(unsigned i=0;i<4;++i)rpoll(f);return out;
}
static uint8_t reference_fcs(const uint8_t *p,unsigned n)
{unsigned f=255;for(unsigned i=0;i<n;++i)f=rfcomm_crc_table[f^p[i]];return (uint8_t)(255-f);}
static unsigned reference_frame(uint8_t *p,unsigned dlci,unsigned ctrl,unsigned cr,const uint8_t *data,unsigned n,int credit)
{
    p[0]=(uint8_t)((dlci<<2)|(cr<<1)|1);p[1]=(uint8_t)ctrl;p[2]=(uint8_t)((n<<1)|(n<128));unsigned at=3;
    if(n>=128)p[at++]=(uint8_t)(n>>7);unsigned covered=(ctrl&0xef)==RFCOMM_UIH ? 2 : at;
    if(credit>=0)p[at++]=(uint8_t)credit;if(n)memcpy(p+at,data,n);at+=n;p[at++]=reference_fcs(p,covered);return at;
}
static unsigned reference_mcc(uint8_t *p,unsigned type,unsigned cr,const uint8_t *data,unsigned n)
{p[0]=(uint8_t)((type<<2)|(cr<<1)|1);p[1]=(uint8_t)((n<<1)|(n<128));unsigned at=2;if(n>=128)p[at++]=(uint8_t)(n>>7);memcpy(p+at,data,n);return at+n;}
static void expected_frame(struct serial_fixture *f,unsigned out,unsigned dlci,unsigned ctrl,unsigned cr,const uint8_t *data,unsigned n,int credit)
{
    uint8_t reference[BT_RFCOMM_MTU+10];unsigned bytes=reference_frame(reference,dlci,ctrl,cr,data,n,credit);
    struct l2cap_hdr h={(uint16_t)bytes,0x61};const uint8_t *p=f->d.lower.output[out];
    assert(f->d.lower.output_length[out]==bytes+4 && !memcmp(p,&h,4) && !memcmp(p+4,reference,bytes));
}
static void rbytes(struct serial_fixture *f,const uint8_t *p,unsigned n,int good)
{
    uint8_t all[BT_L2CAP_MTU+4];struct l2cap_hdr h={(uint16_t)n,0x41};memcpy(all,&h,4);memcpy(all+4,p,n);
    for(unsigned at=0;at<n+4;) {
        unsigned count=n+4-at;if(count>23)count=23;
        incoming_fragment(&f->d.lower,at ? 1 : 2,all+at,count);
        if(good || at+count<n+4)rpoll(f);
        else {++f->d.lower.f.now;f->d.lower.f.room=1024;assert(bt_rfcomm_step(&f->client,64,UINT64_MAX)==-1);wire(&f->d.lower);}
        at+=count;
    }
    if(good)for(unsigned i=0;i<3;++i)rpoll(f);
}
static void rin(struct serial_fixture *f,unsigned dlci,unsigned ctrl,unsigned cr,const uint8_t *p,unsigned n,int credit)
{uint8_t bytes[BT_RFCOMM_MTU+6];unsigned length=reference_frame(bytes,dlci,ctrl,cr,p,n,credit);rbytes(f,bytes,length,1);}
static void minput(struct serial_fixture *f,unsigned type,unsigned command,const uint8_t *p,unsigned n)
{uint8_t bytes[BT_RFCOMM_MTU];unsigned length=reference_mcc(bytes,type,command,p,n);rin(f,0,RFCOMM_UIH,0,bytes,length,-1);}
static void rexpect_mcc(struct serial_fixture *f,unsigned type,unsigned command,const uint8_t *p,unsigned n)
{uint8_t bytes[BT_RFCOMM_MTU];unsigned length=reference_mcc(bytes,type,command,p,n);expected_frame(f,rout(f),0,RFCOMM_UIH,1,bytes,length,-1);}
static void discovery_setup(struct serial_fixture *f)
{
    memset(f,0,sizeof(*f));f->allowed=1;struct simulation *s=&f->d.lower;
    ready(&s->f,&s->a);s->link=begin_connect(&s->f,&s->a,1);connected(&s->f,&s->a,s->link,0x23);
    s->wire_cursor=s->f.tn;s->automatic_credits=1;
    assert(fixture_rfcomm_init(&f->registry,&s->q,authorize,service_authority,f)==1);
    assert(fixture_l2cap_init(&s->q,&s->a,672,1000000,60000000,bt_rfcomm_admit,&f->registry)==1);
    assert(bt_rfcomm_admit(&f->registry,1,1,1)==1 && bt_rfcomm_admit(&f->registry,1,5,0)==-1);
    assert(bt_sdp_begin(&f->d.client,&s->q,1,HANDSFREE_SVCLASS_ID,100000000)==1);
    unsigned out=doutput(&f->d);const struct l2cap_cmd_hdr *req=command_out(s,out,L2CAP_CONN_REQ);
    struct l2cap_conn_rsp accepted={0x60,0x40,0,0};signal_in(s,L2CAP_CONN_RSP,req->ident,&accepted,8);
    out=doutput(&f->d);req=command_out(s,out,L2CAP_CONF_REQ);
    const uint8_t default_mtu[]={0x60,0,0,0,1,2,0xa0,2};
    assert(!memcmp(req+1,default_mtu,sizeof(default_mtu)));
    const uint8_t ok[]={0x40,0,0,0,0,0},peer[]={0x40,0,0,0,1,2,0xa0,2};
    signal_in(s,L2CAP_CONF_RSP,req->ident,ok,6);dpoll(&f->d);signal_in(s,L2CAP_CONF_REQ,40,peer,8);
    command_out(s,doutput(&f->d),L2CAP_CONF_RSP);srequest(&f->d,1,0,0);
    struct encoded e=service();srsp(&f->d,1,e.bytes,e.n,0,0);assert(f->d.client.status==BT_SDP_COMPLETE);
    peer_close(&f->d);assert(f->d.client.phase==BT_SDP_CLOSED);
}
static void rsetup_receive(struct serial_fixture *f,uint16_t requested,unsigned remote,uint16_t receive_mtu,
                           struct bt_rfcomm_rx_slot *receive,unsigned count)
{
    discovery_setup(f);struct simulation *s=&f->d.lower;
    f->allowed=0;assert(bt_rfcomm_begin(&f->client,&f->registry,&f->d.client,0,0,160,100000000)==-1);
    assert(!f->client.channel && !f->registry.session[0]);f->allowed=1;
    assert(bt_rfcomm_begin(&f->client,&f->registry,&f->d.client,0,1,160,100000000)==-1);
    assert(bt_rfcomm_begin_with_receive(&f->client,&f->registry,&f->d.client,
                                      0,0,requested,receive_mtu,receive,count,100000000)==1);
    uint64_t second=0;assert(bt_l2cap_open(&s->q,1,3,100000000,&second)==-1 && !second);
    struct bt_rfcomm other={0};assert(bt_rfcomm_begin(&other,&f->registry,&f->d.client,0,0,160,100000000)==-1);
    assert(bt_rfcomm_admit(&f->registry,1,1,1)==1 && bt_rfcomm_admit(&f->registry,1,3,1)==0);
    unsigned out=rout(f);const struct l2cap_cmd_hdr *req=command_out(s,out,L2CAP_CONN_REQ);
    struct l2cap_conn_req reference={L2CAP_PSM_RFCOMM,0x41};assert(!memcmp(req+1,&reference,4));
    struct l2cap_conn_rsp accepted={0x61,0x41,0,0};signal_in(s,L2CAP_CONN_RSP,req->ident,&accepted,8);
    out=rout(f);req=command_out(s,out,L2CAP_CONF_REQ);
    const uint16_t expected_mtu=receive_mtu ? receive_mtu : 672;
    const uint8_t config[]={0x61,0,0,0,1,2,(uint8_t)expected_mtu,(uint8_t)(expected_mtu>>8)};
    assert(!memcmp(req+1,config,sizeof(config)));
    const uint8_t ok[]={0x41,0,0,0,0,0},peer[]={0x41,0,0,0,1,2,(uint8_t)remote,(uint8_t)(remote>>8)};
    signal_in(s,L2CAP_CONF_RSP,req->ident,ok,6);rpoll(f);signal_in(s,L2CAP_CONF_REQ,41,peer,8);
    command_out(s,rout(f),L2CAP_CONF_RSP);
    expected_frame(f,rout(f),0,RFCOMM_SABM|0x10,1,0,0,-1);
}
static void rsetup_mtu(struct serial_fixture *f,uint16_t requested,unsigned remote,uint16_t receive_mtu)
{
    rsetup_receive(f,requested,remote,receive_mtu,NULL,0);
}
static void rsetup(struct serial_fixture *f)
{
    rsetup_mtu(f,160,672,0);
}
static void negotiate_receive(struct serial_fixture *f,unsigned credits,unsigned n1,uint8_t initial)
{
    rin(f,0,RFCOMM_UA|0x10,1,0,0,-1);
    const uint8_t pn[]={14,0xf0,7,0,(uint8_t)n1,(uint8_t)(n1>>8),0,initial};rexpect_mcc(f,RFCOMM_PN,1,pn,8);
    assert(f->client.rx_credits==initial && !f->client.reserved_credits);
    uint8_t answer[]={14,0xef,7,99,(uint8_t)n1,(uint8_t)(n1>>8),88,(uint8_t)credits};
    minput(f,RFCOMM_PN,0,answer,8);
    expected_frame(f,rout(f),14,RFCOMM_SABM|0x10,1,0,0,-1);
    rin(f,14,RFCOMM_UA|0x10,1,0,0,-1);
    const uint8_t msc[]={59,0x8d};rexpect_mcc(f,RFCOMM_MSC,1,msc,2);
    minput(f,RFCOMM_MSC,0,msc,2);assert(f->client.phase==BT_RFCOMM_NEGOTIATING);
    minput(f,RFCOMM_MSC,1,msc,2);rexpect_mcc(f,RFCOMM_MSC,0,msc,2);rpoll(f);
    assert(f->client.phase==BT_RFCOMM_OPEN && f->client.tx_credits==credits);
}
static void negotiate_mtu(struct serial_fixture *f,unsigned credits,unsigned n1)
{
    negotiate_receive(f,credits,n1,4);
    assert(f->client.rx_credits==4);
}
static void negotiate(struct serial_fixture *f,unsigned credits)
{
    negotiate_mtu(f,credits,160);
}
static void maximum_frames(void)
{
    struct serial_fixture f;
    const unsigned remote_mtu[]={132,133,672,1021};
    const unsigned expected_n1[]={127,128,667,1012};
    uint8_t data[1012];
    for(unsigned i=0;i<sizeof(data);++i)data[i]=(uint8_t)i;
    for(unsigned i=0;i<sizeof(remote_mtu)/sizeof(*remote_mtu);++i) {
        const unsigned n1=expected_n1[i];
        rsetup_mtu(&f,1019,remote_mtu[i],1017);negotiate_mtu(&f,1,n1);
        assert(f.client.mtu==n1);
        rin(&f,14,RFCOMM_UIH,0,data,n1,-1);
        const struct bt_rfcomm_buffer *r=bt_rfcomm_receive(&f.client);
        assert(r && r->length==n1 && !memcmp(r->bytes,data,n1));
        assert(bt_rfcomm_release_receive(&f.client,r->serial)==1);
        expected_frame(&f,rout(&f),14,RFCOMM_UIH|0x10,1,0,0,1);
        rin(&f,14,RFCOMM_UIH|0x10,0,data,n1-1,1);
        r=bt_rfcomm_receive(&f.client);
        assert(r && r->length==n1-1 && !memcmp(r->bytes,data,n1-1));
        /* The credit octet is not part of the frame size: a full frame may carry one. */
        if(n1+6<=1017) {
            assert(bt_rfcomm_release_receive(&f.client,r->serial)==1);
            expected_frame(&f,rout(&f),14,RFCOMM_UIH|0x10,1,0,0,1);
            rin(&f,14,RFCOMM_UIH|0x10,0,data,n1,1);
            r=bt_rfcomm_receive(&f.client);
            assert(r && r->length==n1 && !memcmp(r->bytes,data,n1));
        }
    }
}
static void l2close(struct serial_fixture *f)
{
    struct simulation *s=&f->d.lower;unsigned out=rout(f);
    const struct l2cap_cmd_hdr *req=command_out(s,out,L2CAP_DISCONN_REQ);
    struct l2cap_disconn_req pair={0x61,0x41};assert(!memcmp(req+1,&pair,4));
    signal_in(s,L2CAP_DISCONN_RSP,req->ident,&pair,4);
    for(unsigned i=0;i<30 && f->client.phase!=BT_RFCOMM_CLOSED;++i)rpoll(f);
}
static void declared_receive_window(void)
{
    struct serial_fixture f;
    struct bt_rfcomm_rx_slot receive[8]={0};
    rsetup_receive(&f,1019,1021,1017,receive,8);
    negotiate_receive(&f,1,1012,7);
    expected_frame(&f,rout(&f),14,RFCOMM_UIH|0x10,1,0,0,1);
    assert(f.client.rx_credits==8 && !f.client.reserved_credits);

    /* A full application ring retains these frames. Every credit it spent
     * already has a slot, and no additional grant can be published. */
    const unsigned before=f.d.lower.outputs;
    for(uint8_t byte=0;byte<8;++byte)rin(&f,14,RFCOMM_UIH,0,&byte,1,-1);
    assert(!f.client.rx_credits && !f.client.reserved_credits && f.d.lower.outputs==before);
    const struct bt_rfcomm_buffer *first=bt_rfcomm_receive(&f.client);
    assert(first && first->length==1 && first->bytes[0]==0);
    assert(bt_rfcomm_release_receive(&f.client,first->serial)==1);
    expected_frame(&f,rout(&f),14,RFCOMM_UIH|0x10,1,0,0,1);
    const uint8_t last=8;rin(&f,14,RFCOMM_UIH,0,&last,1,-1);
    assert(!f.client.rx_credits && !f.client.reserved_credits);

    assert(bt_rfcomm_close(&f.client,100000000)==1);
    expected_frame(&f,rout(&f),14,RFCOMM_DISC|0x10,1,0,0,-1);
    rin(&f,14,RFCOMM_UA|0x10,1,0,0,-1);l2close(&f);
    for(uint8_t byte=1;byte<=last;++byte) {
        assert(bt_rfcomm_release(&f.client)==0);
        first=bt_rfcomm_receive(&f.client);
        assert(first && first->length==1 && first->bytes[0]==byte);
        assert(bt_rfcomm_release_receive(&f.client,first->serial)==1);
    }
    const uint64_t old_generation=f.client.channel;
    assert(bt_rfcomm_release(&f.client)==1 && !f.client.receive && !f.registry.session[0]);
    const uint64_t identity=f.d.lower.q.next_channel;
    f.d.lower.q.next_channel=UINT64_MAX;
    receive[0].credit_after=123;
    assert(bt_rfcomm_begin_with_receive(&f.client,&f.registry,&f.d.client,0,0,1019,1017,
                                        receive,8,100000000)==BT_L2CAP_EXHAUSTED);
    assert(!f.client.receive && !f.registry.session[0] && receive[0].credit_after==123);
    f.d.lower.q.next_channel=identity;
    assert(bt_rfcomm_begin_with_receive(&f.client,&f.registry,&f.d.client,0,0,1019,1017,
                                        receive,8,100000000)==1);
    assert(f.client.channel!=old_generation && f.client.receive==receive && f.client.receive_count==8 &&
           !receive[0].credit_after && !f.client.rx_credits && !bt_rfcomm_receive(&f.client));
}
static void wide_credit_grants(void)
{
    struct serial_fixture f;
    /* More free slots than PN and one UIH grant can encode together. */
    static struct bt_rfcomm_rx_slot receive[7+UINT8_MAX+1];
    const unsigned count=sizeof(receive)/sizeof(*receive);
    rsetup_receive(&f,1019,1021,1017,receive,count);
    negotiate_receive(&f,1,1012,7);
    expected_frame(&f,rout(&f),14,RFCOMM_UIH|0x10,1,0,0,UINT8_MAX);
    expected_frame(&f,rout(&f),14,RFCOMM_UIH|0x10,1,0,0,1);
    assert(f.client.rx_credits==count && !f.client.reserved_credits);
}
static void coalesced_receive_window(void)
{
    struct serial_fixture f;
    struct bt_rfcomm_rx_slot receive[32]={0};
    rsetup_receive(&f,1019,1021,1017,receive,32);
    negotiate_receive(&f,1,1012,7);
    expected_frame(&f,rout(&f),14,RFCOMM_UIH|0x10,1,0,0,25);
    assert(f.client.rx_credits==32 && !f.client.reserved_credits && f.client.rx_window_opened);

    /* Releasing 1..7 frames while the peer retains >16 credits defers the UIH grant. */
    const unsigned before=f.d.lower.outputs;
    for(uint8_t byte=0;byte<7;++byte) {
        rin(&f,14,RFCOMM_UIH,0,&byte,1,-1);
        const struct bt_rfcomm_buffer *r=bt_rfcomm_receive(&f.client);
        assert(r && r->bytes[0]==byte);
        assert(bt_rfcomm_release_receive(&f.client,r->serial)==1);
        rpoll(&f);
    }
    assert(f.d.lower.outputs==before && f.client.rx_credits==25 && !f.client.reserved_credits);

    /* The eighth released frame reaches the 32/4 = 8 batch threshold and emits one grant of 8. */
    const uint8_t eighth=7;
    rin(&f,14,RFCOMM_UIH,0,&eighth,1,-1);
    const struct bt_rfcomm_buffer *r=bt_rfcomm_receive(&f.client);
    assert(r && r->bytes[0]==eighth);
    assert(bt_rfcomm_release_receive(&f.client,r->serial)==1);
    expected_frame(&f,rout(&f),14,RFCOMM_UIH|0x10,1,0,0,8);
    assert(f.client.rx_credits==32 && !f.client.reserved_credits);

    /* If the application falls behind until in-flight <= 16, one release grants immediately. */
    for(uint8_t byte=0;byte<16;++byte)rin(&f,14,RFCOMM_UIH,0,&byte,1,-1);
    assert(f.client.rx_credits==16 && !f.client.reserved_credits);
    r=bt_rfcomm_receive(&f.client);assert(r && r->bytes[0]==0);
    assert(bt_rfcomm_release_receive(&f.client,r->serial)==1);
    expected_frame(&f,rout(&f),14,RFCOMM_UIH|0x10,1,0,0,1);
    assert(f.client.rx_credits==17 && !f.client.reserved_credits);
}
static void declared_transmit_window(void)
{
    /* A declared transmit window larger than BT_RFCOMM_DATA (4) keeps more than
     * 4 frames simultaneously in flight across RFCOMM, L2CAP and ACL, and the
     * controller's reported ACL buffer count caps it (tested at 6 and 9, where
     * 9 also exceeds the default BT_L2CAP_PDUS = 8). */
    static struct bt_l2cap_link links[FIXTURE_ACL_LINKS];
    static struct bt_l2cap_channel channels[FIXTURE_L2CAP_CHANNELS];
    static struct bt_rfcomm *sessions[FIXTURE_ACL_LINKS];
    static struct bt_l2cap_pdu l2tx[16];
    static struct bt_rfcomm_rx_slot receive[12];
    static struct bt_rfcomm_buffer transmit[12];
    const unsigned controller_caps[]={6,9};
    for(unsigned c=0;c<2;++c) {
        const unsigned cap=controller_caps[c];
        const unsigned l2_count=cap+BT_RFCOMM_CONTROL;
        struct serial_fixture f;
        memset(&f,0,sizeof(f));f.allowed=1;struct simulation *s=&f.d.lower;
        ready(&s->f,&s->a);
        s->a.capacity=cap;s->a.credits=cap;s->a.mtu=1021;
        s->link=begin_connect(&s->f,&s->a,1);connected(&s->f,&s->a,s->link,0x23);
        s->wire_cursor=s->f.tn;s->automatic_credits=1;
        assert(bt_rfcomm_registry_init(&f.registry,&s->q,authorize,service_authority,&f,
                                       sessions,FIXTURE_ACL_LINKS)==1);
        /* Reject undersized or mismatched L2CAP TX pool before normal init. */
        assert(bt_l2cap_init_with_tx(&s->q,&s->a,672,1000000,60000000,bt_rfcomm_admit,&f.registry,
                                     links,channels,FIXTURE_L2CAP_CHANNELS,l2tx,BT_L2CAP_PDUS-1)==-1);
        assert(bt_l2cap_init_with_tx(&s->q,&s->a,672,1000000,60000000,bt_rfcomm_admit,&f.registry,
                                     links,channels,FIXTURE_L2CAP_CHANNELS,l2tx,l2_count)==1);
        assert(bt_sdp_begin(&f.d.client,&s->q,1,HANDSFREE_SVCLASS_ID,100000000)==1);
        unsigned out=doutput(&f.d);const struct l2cap_cmd_hdr *req=command_out(s,out,L2CAP_CONN_REQ);
        struct l2cap_conn_rsp accepted={0x60,0x40,0,0};signal_in(s,L2CAP_CONN_RSP,req->ident,&accepted,8);
        out=doutput(&f.d);req=command_out(s,out,L2CAP_CONF_REQ);
        const uint8_t ok[]={0x40,0,0,0,0,0},peer[]={0x40,0,0,0,1,2,0xa0,2};
        signal_in(s,L2CAP_CONF_RSP,req->ident,ok,6);dpoll(&f.d);signal_in(s,L2CAP_CONF_REQ,40,peer,8);
        command_out(s,doutput(&f.d),L2CAP_CONF_RSP);srequest(&f.d,1,0,0);
        struct encoded e=service();srsp(&f.d,1,e.bytes,e.n,0,0);assert(f.d.client.status==BT_SDP_COMPLETE);
        peer_close(&f.d);assert(f.d.client.phase==BT_SDP_CLOSED);

        /* Reject mismatched or overlapping transmit storage. */
        assert(bt_rfcomm_begin_with_buffers(&f.client,&f.registry,&f.d.client,0,0,1019,1017,
                                            receive,12,transmit,0,100000000)==-1);
        assert(bt_rfcomm_begin_with_buffers(&f.client,&f.registry,&f.d.client,0,0,1019,1017,
                                            receive,12,NULL,cap,100000000)==-1);
        assert(bt_rfcomm_begin_with_buffers(&f.client,&f.registry,&f.d.client,0,0,1019,1017,
                                            receive,12,(struct bt_rfcomm_buffer *)(void *)receive,1,100000000)==-1);

        /* Declared window = 12 (> 4), bounded by controller ACL buffer count (cap = 6 or 9). */
        const unsigned declared=12;
        const unsigned tx_window=declared<cap ? declared : cap;
        assert(tx_window>BT_RFCOMM_DATA && tx_window==cap);
        assert(bt_rfcomm_begin_with_buffers(&f.client,&f.registry,&f.d.client,0,0,1019,1017,
                                            receive,12,transmit,tx_window,100000000)==1);
        out=rout(&f);req=command_out(s,out,L2CAP_CONN_REQ);
        struct l2cap_conn_rsp rf_acc={0x61,0x41,0,0};signal_in(s,L2CAP_CONN_RSP,req->ident,&rf_acc,8);
        out=rout(&f);req=command_out(s,out,L2CAP_CONF_REQ);
        const uint8_t rf_ok[]={0x41,0,0,0,0,0},rf_peer[]={0x41,0,0,0,1,2,0xfd,3};
        signal_in(s,L2CAP_CONF_RSP,req->ident,rf_ok,6);rpoll(&f);signal_in(s,L2CAP_CONF_REQ,41,rf_peer,8);
        command_out(s,rout(&f),L2CAP_CONF_RSP);
        expected_frame(&f,rout(&f),0,RFCOMM_SABM|0x10,1,0,0,-1);
        negotiate_receive(&f,7,1012,7);
        expected_frame(&f,rout(&f),14,RFCOMM_UIH|0x10,1,0,0,5);
        /* Give peer enough RFCOMM credits so controller ACL buffers are the active cap. */
        rin(&f,14,RFCOMM_UIH|0x10,0,0,0,20);
        s->automatic_credits=0;

        uint8_t frame_data[1012];
        for(unsigned i=0;i<sizeof(frame_data);++i)frame_data[i]=(uint8_t)(i*7u+c);
        uint64_t serials[12]={0};
        for(unsigned i=0;i<tx_window;++i) {
            frame_data[0]=(uint8_t)i;
            assert(bt_rfcomm_send(&f.client,frame_data,sizeof(frame_data),100000000,&serials[i])==1);
        }
        /* Window is full at tx_window (capped by controller ACL capacity). */
        uint64_t extra=0;
        assert(bt_rfcomm_send(&f.client,frame_data,sizeof(frame_data),100000000,&extra)==0);
        /* Pump until all tx_window frames hit the wire simultaneously with zero NOCP yet. */
        for(unsigned i=0;i<tx_window;++i) {
            frame_data[0]=(uint8_t)i;
            expected_frame(&f,rout(&f),14,RFCOMM_UIH,1,frame_data,sizeof(frame_data),-1);
        }
        unsigned sent_acl=0;
        for(unsigned i=0;i<BT_ACL_TX_SLOTS;++i)sent_acl+=s->a.packets[i].state==BT_ACL_SENT;
        assert(sent_acl==cap && sent_acl>BT_RFCOMM_DATA && s->a.credits==0 && !bt_rfcomm_result(&f.client));

        /* One batched NOCP retiring 3 frames retires all 3 in ACL, L2CAP and RFCOMM in one step. */
        const uint8_t nocp3[]={1,0x23,0,3,0};
        event(&s->f,HCI_EV_NUM_COMP_PKTS,nocp3,sizeof(nocp3));
        rpoll(&f);
        assert(s->a.credits==3);
        for(unsigned i=0;i<3;++i) {
            const struct bt_rfcomm_buffer *done=bt_rfcomm_result(&f.client);
            assert(done && done->serial==serials[i] && done->state==BT_RFCOMM_RETIRED);
            assert(bt_rfcomm_release_result(&f.client,done->serial)==1);
        }
        assert(!bt_rfcomm_result(&f.client));

        /* Refill the 3 freed slots so cap frames are again simultaneously in flight. */
        for(unsigned i=0;i<3;++i) {
            frame_data[0]=(uint8_t)(tx_window+i);
            assert(bt_rfcomm_send(&f.client,frame_data,sizeof(frame_data),100000000,&serials[tx_window+i])==1);
        }
        for(unsigned i=0;i<3;++i) {
            frame_data[0]=(uint8_t)(tx_window+i);
            expected_frame(&f,rout(&f),14,RFCOMM_UIH,1,frame_data,sizeof(frame_data),-1);
        }
        sent_acl=0;
        for(unsigned i=0;i<BT_ACL_TX_SLOTS;++i)sent_acl+=s->a.packets[i].state==BT_ACL_SENT;
        assert(sent_acl==cap && s->a.credits==0);

        /* Retire all remaining cap frames in one NOCP and close cleanly. */
        const uint8_t nocp_rest[]={1,0x23,0,(uint8_t)cap,0};
        event(&s->f,HCI_EV_NUM_COMP_PKTS,nocp_rest,sizeof(nocp_rest));
        rpoll(&f);
        assert(s->a.credits==cap);
        for(unsigned i=3;i<tx_window+3;++i) {
            const struct bt_rfcomm_buffer *done=bt_rfcomm_result(&f.client);
            assert(done && done->serial==serials[i] && done->state==BT_RFCOMM_RETIRED);
            assert(bt_rfcomm_release_result(&f.client,done->serial)==1);
        }
        assert(!bt_rfcomm_result(&f.client));
        s->automatic_credits=1;
        assert(bt_rfcomm_close(&f.client,100000000)==1);
        expected_frame(&f,rout(&f),14,RFCOMM_DISC|0x10,1,0,0,-1);
        rin(&f,14,RFCOMM_UA|0x10,1,0,0,-1);l2close(&f);
        assert(bt_rfcomm_release(&f.client)==1 && !f.client.transmit && !f.registry.session[0]);
    }
}
static void data_credit_and_close(void)
{
    struct serial_fixture f;rsetup(&f);negotiate(&f,0);
    uint8_t data[130];for(unsigned i=0;i<sizeof(data);++i)data[i]=(uint8_t)(i^0xa5);
    uint64_t serial;assert(bt_rfcomm_send(&f.client,data,sizeof(data),100000000,&serial)==1);
    unsigned before=f.d.lower.outputs;for(unsigned i=0;i<5;++i)rpoll(&f);assert(f.d.lower.outputs==before);
    rin(&f,14,RFCOMM_UIH|0x10,0,0,0,1);expected_frame(&f,rout(&f),14,RFCOMM_UIH,1,data,sizeof(data),-1);
    const struct bt_rfcomm_buffer *r=bt_rfcomm_result(&f.client);assert(r && r->serial==serial && r->state==BT_RFCOMM_RETIRED);
    assert(bt_rfcomm_release_result(&f.client,serial)==1 && !f.client.tx_credits);
    /* No remote credit is required to replenish our receive capacity. */
    rin(&f,14,RFCOMM_UIH,0,data,sizeof(data),-1);r=bt_rfcomm_receive(&f.client);
    assert(r && r->length==sizeof(data) && !memcmp(r->bytes,data,sizeof(data)) && f.client.rx_credits==3);
    assert(bt_rfcomm_release_receive(&f.client,r->serial)==1);expected_frame(&f,rout(&f),14,RFCOMM_UIH|0x10,1,0,0,1);
    /* Remote serial credits never retire controller-owned copies. */
    rin(&f,14,RFCOMM_UIH|0x10,0,0,0,1);f.d.lower.automatic_credits=0;
    assert(bt_rfcomm_send(&f.client,data,3,100000000,&serial)==1);expected_frame(&f,rout(&f),14,RFCOMM_UIH,1,data,3,-1);
    assert(!bt_rfcomm_result(&f.client) && f.d.lower.a.credits==1);
    rin(&f,14,RFCOMM_UIH|0x10,0,0,0,2);assert(!bt_rfcomm_result(&f.client) && f.d.lower.a.credits==1);
    const uint8_t credit[]={1,0x23,0,1,0};event(&f.d.lower.f,HCI_EV_NUM_COMP_PKTS,credit,5);rpoll(&f);
    assert(bt_rfcomm_result(&f.client)->serial==serial);assert(bt_rfcomm_release_result(&f.client,serial)==1);
    f.d.lower.automatic_credits=1;
    const uint8_t rpn[]={59};minput(&f,RFCOMM_RPN,1,rpn,1);
    const uint8_t rpn_response[]={59,3,3,0,0x11,0x13,0x7f,0x3f};rexpect_mcc(&f,RFCOMM_RPN,0,rpn_response,8);
    const uint8_t test[]={1,2,3};minput(&f,RFCOMM_TEST,1,test,3);rexpect_mcc(&f,RFCOMM_TEST,0,test,3);
    /* A second DLC is refused without disturbing this open data channel. */
    rin(&f,16,RFCOMM_SABM|0x10,0,0,0,-1);expected_frame(&f,rout(&f),16,RFCOMM_DM|0x10,0,0,0,-1);
    assert(f.client.phase==BT_RFCOMM_OPEN);
    assert(bt_rfcomm_send(&f.client,data,1,100000000,&serial)==1);
    f.d.lower.automatic_credits=0;
    assert(bt_rfcomm_close(&f.client,100000000)==1);
    assert(bt_rfcomm_result(&f.client)->serial==serial && bt_rfcomm_result(&f.client)->state==BT_RFCOMM_CANCELLED);
    expected_frame(&f,rout(&f),14,RFCOMM_DISC|0x10,1,0,0,-1);
    rin(&f,14,RFCOMM_UIH,0,data,3,-1);assert(bt_rfcomm_receive(&f.client));
    rin(&f,14,RFCOMM_UA|0x10,1,0,0,-1);
    assert(!f.client.closing_lower && f.d.lower.a.credits==1);
    event(&f.d.lower.f,HCI_EV_NUM_COMP_PKTS,credit,5);f.d.lower.automatic_credits=1;rpoll(&f);
    l2close(&f);assert(f.client.phase==BT_RFCOMM_CLOSED && f.registry.session[0]==&f.client);
    assert(bt_rfcomm_release(&f.client)==0 && bt_rfcomm_release_result(&f.client,serial)==1);
    assert(bt_rfcomm_release(&f.client)==0 && bt_rfcomm_receive(&f.client)->length==3);
    assert(bt_rfcomm_release_receive(&f.client,bt_rfcomm_receive(&f.client)->serial)==1);
    assert(bt_rfcomm_release(&f.client)==1 && !f.registry.session[0] && bt_rfcomm_admit(&f.registry,1,1,1)==1);
}
static void peer_close_and_collision(void)
{
    struct serial_fixture f;rsetup(&f);negotiate(&f,2);
    struct l2cap_conn_req collision={3,0x62};signal_in(&f.d.lower,L2CAP_CONN_REQ,42,&collision,4);
    const struct l2cap_cmd_hdr *reply=command_out(&f.d.lower,rout(&f),L2CAP_CONN_RSP);
    const struct l2cap_conn_rsp *ref=(const void *)(reply+1);assert(ref->result && f.client.phase==BT_RFCOMM_OPEN);
    assert(bt_rfcomm_close(&f.client,f.d.lower.f.now+1000)==1);uint64_t close_bound=f.client.close_deadline;
    f.d.lower.automatic_credits=0;
    rin(&f,0,RFCOMM_DISC|0x10,0,0,0,-1);expected_frame(&f,rout(&f),0,RFCOMM_UA|0x10,0,0,0,-1);
    assert(f.client.close_deadline==close_bound);
    assert(!f.client.closing_lower && f.d.lower.a.credits==1);
    const uint8_t credit[]={1,0x23,0,1,0};event(&f.d.lower.f,HCI_EV_NUM_COMP_PKTS,credit,5);
    f.d.lower.automatic_credits=1;rpoll(&f);
    l2close(&f);assert(f.client.phase==BT_RFCOMM_CLOSED && bt_rfcomm_release(&f.client)==1);
}
static void timeout_security_and_invalid(void)
{
    struct serial_fixture f;rsetup(&f);assert(f.client.request_sent && f.client.timer);
    f.d.lower.f.now=f.client.timer;rpoll(&f);
    assert(f.client.error==BT_RFCOMM_EXPIRED && f.client.phase==BT_RFCOMM_CLOSING);
    l2close(&f);assert(f.client.phase==BT_RFCOMM_CLOSED);
    rsetup(&f);negotiate(&f,1);unsigned accesses=f.d.lower.f.accesses;f.allowed=0;
    assert(bt_rfcomm_step(&f.client,64,UINT64_MAX)==-1 && f.client.error==BT_RFCOMM_SECURITY);
    assert(f.d.lower.f.accesses==accesses && f.registry.session[0]==&f.client && bt_rfcomm_release(&f.client)==-1);
    rsetup(&f);negotiate(&f,1);
    uint8_t bytes[8];unsigned n=reference_frame(bytes,14,RFCOMM_UIH,0,0,0,-1);bytes[n-1]^=1;rbytes(&f,bytes,n,0);
    assert(f.client.error==BT_RFCOMM_PROTOCOL && f.client.held_rx && f.registry.session[0]==&f.client);
    assert(bt_rfcomm_close(&f.client,100000000)==1);l2close(&f);assert(f.client.phase==BT_RFCOMM_CLOSED);
}
static void delayed_observation(void)
{
    for(unsigned early=0;early<2;++early) {
    struct serial_fixture f;rsetup(&f);struct simulation *s=&f.d.lower;
    uint8_t ua[8];unsigned n=reference_frame(ua,0,RFCOMM_UA|0x10,1,0,0,-1);
    incoming_pdu(s,0x41,ua,n,0);rpoll(&f);assert(!f.client.request_sent);
    unsigned out=f.d.next_output;
    for(unsigned i=0;i<20 && s->outputs==out;++i)poll(s);
    assert(s->outputs==out+1);f.d.next_output++;
    uint8_t pn[8]={14,0xf0,7,0,160,0,0,4},m[16];
    unsigned mn=reference_mcc(m,RFCOMM_PN,1,pn,8);expected_frame(&f,out,0,RFCOMM_UIH,1,m,mn,-1);
    const struct bt_l2cap_pdu *p=0;
    for(unsigned i=0;i<BT_L2CAP_PDUS;++i)if(s->q.tx[i].channel==f.client.channel &&
        s->q.tx[i].state!=BT_L2CAP_FREE)p=&s->q.tx[i];
    assert(p && p->accepted==p->length && p->accepted_at && !f.client.request_sent);
    uint64_t accepted=p->accepted_at,watermark=p->accepted_after;
    s->f.now+=1000;
    if(!early){rpoll(&f);assert(f.client.timer==accepted+20000000 && f.client.request_after==watermark);}
    uint8_t answer[]={14,0xe0,7,0,160,0,0,1};mn=reference_mcc(m,RFCOMM_PN,0,answer,8);
    uint8_t bytes[32];n=reference_frame(bytes,0,RFCOMM_UIH,0,m,mn,-1);
    incoming_pdu(s,0x41,bytes,n,0);for(unsigned i=0;i<3;++i)poll(s);
    assert(s->f.hci.transport.next_serial-1>watermark);rpoll(&f);
    expected_frame(&f,rout(&f),14,RFCOMM_SABM|0x10,1,0,0,-1);
    }
}
static void drain_receive_credits(struct serial_fixture *f)
{
    rsetup(f);negotiate(f,1);const uint8_t byte=0x42;
    for(unsigned i=0;i<4;++i)rin(f,14,RFCOMM_UIH,0,&byte,1,-1);
    assert(!f->client.rx_credits && !f->client.reserved_credits);
    const struct bt_rfcomm_buffer *r=bt_rfcomm_receive(&f->client);assert(r);
    assert(bt_rfcomm_release_receive(&f->client,r->serial)==1);
    f->d.lower.f.room=0;++f->d.lower.f.now;
    assert(bt_rfcomm_step(&f->client,64,UINT64_MAX)==1);wire(&f->d.lower);
    assert(!f->client.rx_credits && f->client.reserved_credits==1);
}
static void grant_publication_and_close_bound(void)
{
    struct serial_fixture f;drain_receive_credits(&f);
    uint8_t p[8],byte=0x55;unsigned n=reference_frame(p,14,RFCOMM_UIH,0,&byte,1,-1);
    /* The next poll can transmit the grant after RX. Its acquisition fence
     * still forbids this earlier uncredited frame. */
    rbytes(&f,p,n,0);assert(f.client.error==BT_RFCOMM_PROTOCOL && f.client.held_rx);
    drain_receive_credits(&f);expected_frame(&f,rout(&f),14,RFCOMM_UIH|0x10,1,0,0,1);
    assert(f.client.rx_credits==1 && !f.client.reserved_credits);
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    const struct bt_rfcomm_receive_measurement *measurement=&f.client.receive_measurement;
    assert(measurement->frames==4 && measurement->grant_frames==1 && measurement->credits_granted==1);
    assert(measurement->empty_windows==0 && measurement->empty_restored_us>measurement->empty_since_us);
    const uint64_t empty_us=measurement->empty_restored_us-measurement->empty_since_us;
#endif
    rin(&f,14,RFCOMM_UIH,0,&byte,1,-1);assert(!f.client.rx_credits && f.client.phase==BT_RFCOMM_OPEN);
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    assert(measurement->frames==5 && measurement->empty_windows==1 &&
           measurement->empty_us==empty_us && measurement->empty_max_us==empty_us);
#endif
    assert(bt_rfcomm_close(&f.client,f.d.lower.f.now+2)==1);
    f.d.lower.f.room=0;++f.d.lower.f.now;assert(bt_rfcomm_step(&f.client,64,UINT64_MAX)==1);
    unsigned submitted=0;for(unsigned i=0;i<BT_RFCOMM_SLOTS;++i)submitted+=f.client.tx[i].state==BT_RFCOMM_SUBMITTED;
    assert(submitted);f.d.lower.f.now=f.client.close_deadline;f.d.lower.f.room=0;
    assert(bt_rfcomm_step(&f.client,64,UINT64_MAX)==-1 && f.client.error==BT_RFCOMM_EXPIRED);
    assert(f.registry.session[0]==&f.client && bt_rfcomm_release(&f.client)==-1);
}
static void parameter_refusal(void)
{
    struct serial_fixture f;rsetup(&f);rin(&f,0,RFCOMM_UA|0x10,1,0,0,-1);
    const uint8_t pn[]={14,0xf0,7,0,160,0,0,4};rexpect_mcc(&f,RFCOMM_PN,1,pn,8);
    uint8_t p[8];unsigned n=reference_frame(p,14,RFCOMM_DM|0x10,1,0,0,-1);rbytes(&f,p,n,0);
    assert(f.client.error==BT_RFCOMM_REFUSED && f.client.held_rx && f.registry.session[0]==&f.client);
    assert(bt_rfcomm_close(&f.client,f.d.lower.f.now+1000)==1 && !f.client.held_rx);
    l2close(&f);
    assert(f.client.error==BT_RFCOMM_REFUSED && f.client.phase==BT_RFCOMM_CLOSED);
    assert(bt_rfcomm_release(&f.client)==1 && !f.registry.session[0]);
}
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
static void transmit_credit_measurement(void)
{
    struct serial_fixture f;rsetup(&f);negotiate(&f,1);
    const struct bt_rfcomm_transmit_measurement *tm=&f.client.transmit_measurement;
    assert(tm->credits_init==1 && tm->credits_min==1 && tm->credits_last==1 && !tm->credit_stalls);
    uint8_t data[32]={0x33};
    uint64_t s1=0,s2=0;
    assert(bt_rfcomm_send(&f.client,data,sizeof(data),100000000,&s1)==1);
    expected_frame(&f,rout(&f),14,RFCOMM_UIH,1,data,sizeof(data),-1);
    assert(bt_rfcomm_release_result(&f.client,s1)==1);
    assert(tm->frames==1 && tm->credits_min==0 && tm->credits_last==0 && tm->credit_stalls==0);
    /* Queue a second frame with 0 TX credits: stall starts, advances by 5000 us, then refill arrives. */
    assert(bt_rfcomm_send(&f.client,data,sizeof(data),100000000,&s2)==1);
    rpoll(&f);
    assert(tm->credit_stalls==1 && tm->empty_since_us!=0 && tm->empty_us==0);
    const uint64_t stall_start=tm->empty_since_us;
    f.d.lower.f.now=stall_start+5000u;
    rin(&f,14,RFCOMM_UIH|0x10,0,0,0,2);
    expected_frame(&f,rout(&f),14,RFCOMM_UIH,1,data,sizeof(data),-1);
    assert(bt_rfcomm_release_result(&f.client,s2)==1);
    assert(tm->frames==2 && tm->credit_grants_in==1 && tm->credits_in==2);
    assert(tm->credit_stalls==1 && tm->empty_since_us==0);
    assert(tm->empty_us>=5000u && tm->empty_max_us==tm->empty_us);
    assert(tm->credits_min==0 && tm->credits_last==1);
    assert(bt_rfcomm_close(&f.client,100000000)==1);
    expected_frame(&f,rout(&f),14,RFCOMM_DISC|0x10,1,0,0,-1);
    rin(&f,14,RFCOMM_UA|0x10,1,0,0,-1);l2close(&f);
    assert(bt_rfcomm_release(&f.client)==1);
}
#endif
int main(void)
{
    assert(sizeof(struct rfcomm_pn)==8 && sizeof(struct rfcomm_rpn)==8 && sizeof(struct rfcomm_msc)==2);
    data_credit_and_close();peer_close_and_collision();timeout_security_and_invalid();
    delayed_observation();grant_publication_and_close_bound();parameter_refusal();maximum_frames();
    declared_receive_window();wide_credit_grants();coalesced_receive_window();declared_transmit_window();
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    transmit_credit_measurement();
#endif
    puts("RFCOMM source-byte framing/FCS, actual SDP/UART/HCI/ACL/L2CAP setup, independent credits, retained ownership, close, timers, security and malformed-frame checks passed.");return 0;
}
