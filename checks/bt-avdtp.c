/* SPDX-License-Identifier: Apache-2.0 */
/* AVDTP sink over the actual UART/H4/HCI/ACL/L2CAP workers and local SDP
 * server. AVDTP and A2DP message bytes are encoded independently here from
 * AVDTP1.3 and A2DP1.3; SBC frames come from the pinned BlueZ libsbc. */
#define main previous_l2cap_model
#include "bt-classic-fixture.h"
#include "avdtp-l2cap-fixture.h"
#undef main
#include "bt_avdtp.h"
#include "bt_sdp_server.h"
#include "sdp-ref.h"
#include "sbc/sbc.h"
#include <math.h>
struct local {
    struct simulation lower;
    struct bt_sdp_server server;
    struct bt_avdtp sink;
    unsigned next,ident,packets,frames,gap;
    int allow,drop;
};
/* Peer signaling identifiers rotate through1..255 before any reuse. */
static unsigned ident(struct local *d){d->ident=d->ident%255+1;return d->ident;}
static int local_policy(void *p,uint64_t link,uint16_t psm,unsigned incoming)
{struct local *d=p;(void)incoming;assert(link==d->lower.link);return d->allow?(psm==1||psm==BT_AVDTP_PSM): -1;}
static int route(void *p,uint64_t link,uint16_t psm,unsigned incoming)
{struct local *d=p;return psm==1?bt_sdp_server_admit(&d->server,link,psm,incoming):bt_avdtp_admit(&d->sink,link,psm,incoming);}
static const uint8_t capabilities[]={0xff,0xff,2,53};
static int receive_audio(void *context,const uint8_t *p,size_t bytes,unsigned frames,unsigned gap)
{
    struct local *d=context;
    assert(bytes && p[0]==0x9c && frames);
    if(d->drop)return 0;
    ++d->packets;
    d->frames+=frames;
    d->gap=gap;
    return 1;
}
static int apoll_result(struct local *d)
{
    d->lower.f.room=1024;++d->lower.f.now;
    if(bt_sdp_server_step(&d->server,64,UINT64_MAX)!=1){fprintf(stderr,"lower state=%u error=%u acl=%u hci=%u h4=%u rn=%zu ri=%zu sink=%u stream=%u outputs=%u\n",
        d->lower.q.state,d->lower.q.error,d->lower.a.state,d->lower.f.hci.state,d->lower.f.hci.transport.state,d->lower.f.rn,d->lower.f.ri,d->sink.error,d->sink.stream,d->lower.outputs);assert(0);}
    wire(&d->lower);d->lower.f.room=1024;++d->lower.f.now;
    int r=bt_avdtp_step(&d->sink,64,UINT64_MAX);wire(&d->lower);return r;
}
static void apoll(struct local *d){int r=apoll_result(d);if(r<0)fprintf(stderr,"AVDTP error %u\n",d->sink.error);assert(r>=0);}
static unsigned out(struct local *d)
{
    for(unsigned i=0;i<400 && d->next==d->lower.outputs;++i)apoll(d);
    assert(d->next<d->lower.outputs);unsigned o=d->next++;
    for(unsigned i=0;i<5;++i)apoll(d);return o;
}
static void quiet(struct local *d){for(unsigned i=0;i<40;++i)apoll(d);assert(d->next==d->lower.outputs);}
static void start_role(struct local *d,unsigned source)
{
    memset(d,0,sizeof(*d));ready(&d->lower.f,&d->lower.a);
    d->lower.link=begin_connect(&d->lower.f,&d->lower.a,1);
    connected(&d->lower.f,&d->lower.a,d->lower.link,0x23);
    d->lower.wire_cursor=d->lower.f.tn;d->lower.automatic_credits=1;d->allow=1;
    const struct bt_sdp_ag_profile p={0x10001,0,0x109,0,7,0,0x10002,1};
    if(source==1) {
        static struct bt_sdp_server_session sdp[FIXTURE_L2CAP_CHANNELS];
        const struct bt_sdp_audio_profile profile={.sink_handle=0x10001,.source_handle=0x10002,
            .target_handle=0x10003,.controller_handle=0x10004};
        assert(bt_sdp_server_init_audio(&d->server,&d->lower.q,&profile,1000,5000,local_policy,d,sdp,
                                        FIXTURE_L2CAP_CHANNELS)==1);
    } else assert(fixture_sdp_init(&d->server,&d->lower.q,&p,1000,5000,local_policy,d)==1);
    if(source==1) {
        const uint8_t caps[]={0x2f,0xff,2,53};
        assert(bt_avdtp_init_source(&d->sink,&d->lower.q,caps,100000,local_policy,d)==1);
    } else if(source==2)
        assert(bt_avdtp_init_receiver(&d->sink,&d->lower.q,capabilities,100000,local_policy,receive_audio,d)==1);
    else assert(fixture_avdtp_init(&d->sink,&d->lower.q,capabilities,100000,local_policy,d)==1);
    assert(fixture_l2cap_init(&d->lower.q,&d->lower.a,BT_L2CAP_MTU,1000000,60000000,route,d)==1);
}
static void start(struct local *d){start_role(d,0);}
/* Peer-initiated channel; returns the local CID or 0 after a refusal. */
static unsigned connect_channel(struct local *d,unsigned psm,unsigned remote,unsigned expected_result)
{
    const struct l2cap_conn_req req={(uint16_t)psm,(uint16_t)remote};signal_in(&d->lower,L2CAP_CONN_REQ,ident(d),&req,4);
    const struct l2cap_cmd_hdr *c=command_out(&d->lower,out(d),L2CAP_CONN_RSP);
    struct l2cap_conn_rsp rsp;memcpy(&rsp,c+1,sizeof(rsp));
    assert(rsp.scid==remote && rsp.result==expected_result);if(expected_result)return 0;
    c=command_out(&d->lower,out(d),L2CAP_CONF_REQ);
    const uint8_t accepted[]={(uint8_t)rsp.dcid,(uint8_t)(rsp.dcid>>8),0,0,0,0};signal_in(&d->lower,L2CAP_CONF_RSP,c->ident,accepted,6);
    const uint8_t mtu[]={(uint8_t)rsp.dcid,(uint8_t)(rsp.dcid>>8),0,0,1,2,0,4};signal_in(&d->lower,L2CAP_CONF_REQ,ident(d),mtu,8);
    command_out(&d->lower,out(d),L2CAP_CONF_RSP);return rsp.dcid;
}
static void disconnect_channel(struct local *d,unsigned local,unsigned remote)
{
    const uint8_t req[]={(uint8_t)local,(uint8_t)(local>>8),(uint8_t)remote,(uint8_t)(remote>>8)};
    signal_in(&d->lower,L2CAP_DISCONN_REQ,ident(d),req,4);command_out(&d->lower,out(d),L2CAP_DISCONN_RSP);
    for(unsigned i=0;i<10;++i)apoll(d);
}
struct peer {unsigned signal,remote,media,media_remote,label;};
static void command(struct local *d,struct peer *p,unsigned signal,const uint8_t *body,unsigned n)
{
    uint8_t m[64]={(uint8_t)(p->label<<4),(uint8_t)signal};assert(n<=62);if(n)memcpy(m+2,body,n);
    incoming_pdu(&d->lower,p->signal,m,n+2,0);
}
/* The reply's header is label, single packet and message type. */
static void expect(struct local *d,struct peer *p,unsigned type,unsigned signal,const uint8_t *body,unsigned n)
{
    unsigned o=out(d);struct l2cap_hdr h;memcpy(&h,d->lower.output[o],4);const uint8_t *r=d->lower.output[o]+4;
    if(h.len!=n+2 || r[0]!=(p->label<<4|type) || r[1]!=signal || (n && memcmp(r+2,body,n))){
        fprintf(stderr,"reply:");for(unsigned i=0;i<h.len;++i)fprintf(stderr," %02x",r[i]);fprintf(stderr,"\n");}
    assert(h.cid==p->remote && h.len==n+2 && r[0]==(p->label<<4|type) && r[1]==signal && (!n || !memcmp(r+2,body,n)));
    p->label=(p->label+1)&15;
}
static void exchange(struct local *d,struct peer *p,unsigned signal,const uint8_t *body,unsigned n,
    unsigned type,const uint8_t *reply,unsigned rn)
{command(d,p,signal,body,n);expect(d,p,type,signal,reply,rn);}
enum {GENERAL=1,ACCEPT,REJECT};
static void configure(struct local *d,struct peer *p,const uint8_t c[4])
{
    const uint8_t set[]={4,8,1,0,7,6,0,0,c[0],c[1],c[2],c[3]};exchange(d,p,3,set,sizeof(set),ACCEPT,0,0);
    const uint8_t seid[]={4};exchange(d,p,6,seid,1,ACCEPT,0,0);assert(d->sink.stream==BT_AVDTP_OPEN);
    p->media=connect_channel(d,BT_AVDTP_PSM,p->media_remote,0);
    exchange(d,p,7,seid,1,ACCEPT,0,0);assert(d->sink.stream==BT_AVDTP_STREAMING);
}
static void abort_stream(struct local *d,struct peer *p)
{
    const uint8_t seid[]={4};exchange(d,p,10,seid,1,ACCEPT,0,0);assert(d->sink.stream==BT_AVDTP_ABORTING);
    disconnect_channel(d,p->media,p->media_remote);assert(d->sink.stream==BT_AVDTP_IDLE && !d->sink.media);
}
static unsigned media_packet(uint8_t *packet,unsigned sequence,uint32_t timestamp,const uint8_t *frames,unsigned count,unsigned n)
{
    const uint8_t rtp[]={0x80,0x60,(uint8_t)(sequence>>8),(uint8_t)sequence,(uint8_t)(timestamp>>24),(uint8_t)(timestamp>>16),
        (uint8_t)(timestamp>>8),(uint8_t)timestamp,1,2,3,4,(uint8_t)count};
    memcpy(packet,rtp,13);memcpy(packet+13,frames,n);return n+13;
}
/* Encode a stereo or mono sine with the configured parameters. */
static unsigned encode(const uint8_t c[4],unsigned bitpool,unsigned frames,uint8_t *output,size_t capacity,int16_t *pcm,size_t *samples)
{
    sbc_t sbc;assert(sbc_init_a2dp(&sbc,0,c,4)==0);sbc.bitpool=(uint8_t)bitpool;sbc.endian=SBC_LE;
    size_t code=sbc_get_codesize(&sbc),used=0;unsigned channels=sbc.mode==SBC_MODE_MONO?1:2;
    *samples=0;
    for(unsigned f=0;f<frames;++f){int16_t block[512];assert(code<=sizeof(block));
        for(size_t i=0;i<code/2;++i){size_t t=(*samples+i)/channels;block[i]=(int16_t)(8000*sin(2*M_PI*440.0*(double)t/44100.0));}
        memcpy(pcm+*samples,block,code);*samples+=code/2;
        ssize_t written=0;assert(sbc_encode(&sbc,block,code,output+used,capacity-used,&written)==(ssize_t)code);
        assert(written==(ssize_t)sbc_get_frame_length(&sbc));used+=(size_t)written;}
    sbc_finish(&sbc);return (unsigned)used;
}
static void open_signaling(struct local *d,struct peer *p)
{
    *p=(struct peer){.remote=0x70,.media_remote=0x71};
    p->signal=connect_channel(d,BT_AVDTP_PSM,p->remote,0);
    assert(d->sink.signal && d->sink.link==d->lower.link);
}
static void signaling_and_media(void)
{
    static struct local d;start(&d);struct peer p;unsigned n;
    /* The A2DP sink record is found through the composed SDP server first. */
    const unsigned sdp=connect_channel(&d,1,0x60,0);
    const uint8_t query[]={SDP_SVC_SEARCH_ATTR_REQ,0,1,0,13,SDP_SEQ8,3,SDP_UUID16,0x11,0x0b,0,64,SDP_SEQ8,3,SDP_UINT16,0,1,0};
    incoming_pdu(&d.lower,sdp,query,sizeof(query),0);n=out(&d);
    const uint8_t found[]={0x35,10,0x35,8,9,0,1,0x35,3,0x19,0x11,0x0b};
    assert(d.lower.output[n][4]==SDP_SVC_SEARCH_ATTR_RSP && !memcmp(d.lower.output[n]+11,found,sizeof(found)));
    open_signaling(&d,&p);
    const uint8_t endpoint[]={4,8},busy[]={6,8},seid[]={4};
    exchange(&d,&p,1,0,0,ACCEPT,endpoint,2);
    const uint8_t caps[]={1,0,7,6,0,0,0xff,0xff,2,53};
    exchange(&d,&p,2,seid,1,ACCEPT,caps,sizeof(caps));exchange(&d,&p,12,seid,1,ACCEPT,caps,sizeof(caps));
    const uint8_t wrong[]={8};const uint8_t bad_seid[]={0x12};exchange(&d,&p,2,wrong,1,REJECT,bad_seid,1);
    const uint8_t bad_length[]={0x11};exchange(&d,&p,1,seid,1,REJECT,bad_length,1);
    /* Configuration refusals name the offending category and A2DP error. */
    const struct {uint8_t set[16];unsigned n;uint8_t reply[2];} refused[]={
        {{4,8,1,0,7,6,0,0,0x31,0x15,2,53},12,{7,0xc3}},{{4,8,1,0,7,6,0,0,0x23,0x15,2,53},12,{7,0xc5}},
        {{4,8,1,0,7,6,0,0,0x21,0x35,2,53},12,{7,0xdd}},{{4,8,1,0,7,6,0,0,0x21,0x1d,2,53},12,{7,0xc7}},
        {{4,8,1,0,7,6,0,0,0x21,0x17,2,53},12,{7,0xc9}},{{4,8,1,0,7,6,0,0,0x21,0x15,1,53},12,{7,0xcb}},
        {{4,8,1,0,7,6,0,0,0x21,0x15,2,251},12,{7,0xcd}},{{4,8,1,0,7,6,0,0,0x21,0x15,2,54},12,{7,0xce}},
        {{4,8,1,0,7,6,0,0,0x21,0x15,20,10},12,{7,0xcd}},{{4,8,1,0,7,6,0,2,0x21,0x15,2,53},12,{7,0xc2}},
        {{4,8,7,6,0,0,0x21,0x15,2,53},10,{1,0x1a}},
        {{4,8,1,0},4,{7,0x1a}},{{4,8,1,0,7,6,0,0,0x21,0x15,2,53,8,0},14,{8,0x29}},
        {{4,8,1,0,7,6,0,0,0x21,0x15,2,53,4,2,2,0},16,{4,0x29}},{{4,8,1,1,0,7,6,0,0,0x21,0x15,2,53},13,{1,0x23}},
        {{4,8,9,0},4,{9,0x17}},{{4,8,1,0,1,0},6,{1,0x18}},{{4,8,1,0,7,9,0},7,{7,0x18}},
        {{8,8,1,0,7,6,0,0,0x21,0x15,2,53},12,{0,0x12}},{{4,0,1,0,7,6,0,0,0x21,0x15,2,53},12,{0,0x18}},{{4},1,{0,0x11}}};
    for(unsigned i=0;i<sizeof(refused)/sizeof(refused[0]);++i){
        exchange(&d,&p,3,refused[i].set,refused[i].n,REJECT,refused[i].reply,2);assert(d.sink.stream==BT_AVDTP_IDLE);}
    const uint8_t not_in_use[]={0x14};exchange(&d,&p,4,seid,1,REJECT,not_in_use,1);
    const uint8_t state[]={0x31},start_state[]={4,0x31};
    exchange(&d,&p,6,seid,1,REJECT,state,1);
    const uint8_t joint[]={0x21,0x15,2,53},set[]={4,8,1,0,7,6,0,0,0x21,0x15,2,53};
    exchange(&d,&p,3,set,sizeof(set),ACCEPT,0,0);assert(d.sink.stream==BT_AVDTP_CONFIGURED && d.sink.int_seid==2);
    const uint8_t in_use[]={0,0x13};exchange(&d,&p,3,set,sizeof(set),REJECT,in_use,2);
    exchange(&d,&p,1,0,0,ACCEPT,busy,2);
    const uint8_t configured[]={1,0,7,6,0,0,0x21,0x15,2,53};exchange(&d,&p,4,seid,1,ACCEPT,configured,sizeof(configured));
    exchange(&d,&p,7,seid,1,REJECT,start_state,2);
    /* No transport channel exists before OPEN is accepted. */
    connect_channel(&d,BT_AVDTP_PSM,0x71,2);
    exchange(&d,&p,6,seid,1,ACCEPT,0,0);exchange(&d,&p,7,seid,1,REJECT,start_state,2);
    const uint8_t reconfigure[]={4,7,6,0,0,0x21,0x15,2,53},unsupported[]={7,0x29};
    exchange(&d,&p,5,reconfigure,sizeof(reconfigure),REJECT,unsupported,2);
    p.media=connect_channel(&d,BT_AVDTP_PSM,0x71,0);assert(d.sink.media);
    connect_channel(&d,BT_AVDTP_PSM,0x72,2);
    exchange(&d,&p,7,seid,1,ACCEPT,0,0);assert(d.sink.stream==BT_AVDTP_STREAMING);
    exchange(&d,&p,13,0,0,GENERAL,0,0);
    /* An ABORT for another endpoint receives no response and changes nothing. */
    command(&d,&p,10,wrong,1);quiet(&d);assert(d.sink.stream==BT_AVDTP_STREAMING);
    /* Media: copied SBC frames, RTP sequence gaps and decoded audio. */
    static uint8_t frames[8192],packet[1100];static int16_t pcm[65536],decoded[65536];size_t samples;
    unsigned bytes=encode(joint,35,28,frames,sizeof(frames),pcm,&samples),frame=bytes/28;assert(frame==83);
    unsigned sequence[]={100,101,103,104};
    for(unsigned k=0;k<4;++k){unsigned m=media_packet(packet,sequence[k],128*7*k,frames+frame*7*k,7,frame*7);
        incoming_pdu(&d.lower,p.media,packet,m,0);for(unsigned i=0;i<6;++i)apoll(&d);}
    sbc_t sbc;assert(sbc_init_a2dp(&sbc,0,d.sink.configuration,4)==0);size_t total=0;
    for(unsigned k=0;k<4;++k){const struct bt_avdtp_media *m=bt_avdtp_media(&d.sink);
        assert(m && m->sequence==sequence[k] && m->frames==7 && m->length==frame*7 && m->timestamp==128*7*k);
        assert(m->gap==(k==2) && !memcmp(m->bytes,frames+frame*7*k,frame*7));
        for(unsigned at=0;at<m->length;){size_t written=0;
            ssize_t used=sbc_decode(&sbc,m->bytes+at,m->length-at,decoded+total,sizeof(decoded)-2*total,&written);
            assert(used==(ssize_t)frame && written==512);at+=(unsigned)used;total+=written/2;}
        assert(bt_avdtp_release_media(&d.sink,m->serial)==1 && bt_avdtp_release_media(&d.sink,m->serial)==-1);}
    sbc_finish(&sbc);assert(total==samples && d.sink.gaps==1 && !bt_avdtp_media(&d.sink));
    /* The decoded sine matches the input after the codec delay. */
    double signal=0,noise=0;unsigned delay=0;double best=1e30;
    for(unsigned shift=0;shift<600;shift+=2){double e=0;for(size_t i=4000;i<8000;++i){double v=decoded[i+shift]-pcm[i];e+=v*v;}
        if(e<best){best=e;delay=shift;}}
    for(size_t i=4000;i<samples-delay-1000;++i){signal+=(double)pcm[i]*pcm[i];double v=decoded[i+delay]-pcm[i];noise+=v*v;}
    assert(10*log10(signal/noise)>25);
    /* Invalid media is counted and never published. */
    unsigned m=media_packet(packet,105,0,frames,7,frame*7);packet[13]=0x9d;
    incoming_pdu(&d.lower,p.media,packet,m,0);for(unsigned i=0;i<6;++i)apoll(&d);
    m=media_packet(packet,105,0,frames,7,frame*7);packet[12]|=0x80;
    incoming_pdu(&d.lower,p.media,packet,m,0);for(unsigned i=0;i<6;++i)apoll(&d);
    m=media_packet(packet,105,0,frames,6,frame*7);
    incoming_pdu(&d.lower,p.media,packet,m,0);for(unsigned i=0;i<6;++i)apoll(&d);
    static uint8_t excessive[512];unsigned high=encode(joint,60,1,excessive,sizeof(excessive),pcm,&samples);
    media_packet(packet,105,0,excessive,1,high);
    incoming_pdu(&d.lower,p.media,packet,13+high,0);for(unsigned i=0;i<6;++i)apoll(&d);
    assert(d.sink.invalid==4 && !bt_avdtp_media(&d.sink));
    /* Four slots hold copies; a fifth packet is dropped and reported as a gap. */
    for(unsigned k=0;k<6;++k){m=media_packet(packet,(unsigned)(105+k),0,frames,1,frame);
        incoming_pdu(&d.lower,p.media,packet,m,0);for(unsigned i=0;i<6;++i)apoll(&d);
        if(k==4){assert(d.sink.dropped==1);for(unsigned j=0;j<4;++j){const struct bt_avdtp_media *x=bt_avdtp_media(&d.sink);
            assert(x->sequence==105+j && !x->gap);assert(bt_avdtp_release_media(&d.sink,x->serial)==1);}}}
    assert(bt_avdtp_media(&d.sink)->sequence==110 && bt_avdtp_media(&d.sink)->gap==1);
    bt_avdtp_release_media(&d.sink,bt_avdtp_media(&d.sink)->serial);
    /* Suspended streams discard media without publication. */
    exchange(&d,&p,9,seid,1,ACCEPT,0,0);assert(d.sink.stream==BT_AVDTP_OPEN);
    incoming_pdu(&d.lower,p.media,packet,m,0);for(unsigned i=0;i<6;++i)apoll(&d);assert(!bt_avdtp_media(&d.sink));
    exchange(&d,&p,9,seid,1,REJECT,start_state,2);exchange(&d,&p,7,seid,1,ACCEPT,0,0);
    const uint8_t two[]={4,8};const uint8_t two_reply[]={8,0x12};exchange(&d,&p,9,two,2,REJECT,two_reply,2);
    /* CLOSE: the source then closes the transport channel. */
    exchange(&d,&p,8,seid,1,ACCEPT,0,0);assert(d.sink.stream==BT_AVDTP_CLOSING);
    disconnect_channel(&d,p.media,0x71);assert(d.sink.stream==BT_AVDTP_IDLE && !d.sink.media);
    exchange(&d,&p,1,0,0,ACCEPT,endpoint,2);
    /* Every channel mode, block length and subband count frames correctly. */
    const uint8_t freq[]={0x80,0x40,0x20,0x10},mode[]={8,4,2,1},block[]={0x80,0x40,0x20,0x10},band[]={8,4},alloc[]={2,1};
    unsigned configs=0;p.media_remote=0x80;
    for(unsigned f=0;f<4;++f)for(unsigned c=0;c<4;++c)for(unsigned b=0;b<4;++b)for(unsigned s=0;s<2;++s){
        const uint8_t chosen[]={(uint8_t)(freq[f]|mode[c]),(uint8_t)(block[b]|band[s]|alloc[(f+c+b+s)&1]),2,53};
        configure(&d,&p,chosen);unsigned pool=2+(f*32+c*8+b*2+s)%52;
        bytes=encode(chosen,pool,3,frames,sizeof(frames),pcm,&samples);
        m=media_packet(packet,7,0,frames,3,bytes);incoming_pdu(&d.lower,p.media,packet,m,0);for(unsigned i=0;i<6;++i)apoll(&d);
        const struct bt_avdtp_media *x=bt_avdtp_media(&d.sink);assert(x && x->length==bytes && x->frames==3);
        bt_avdtp_release_media(&d.sink,x->serial);abort_stream(&d,&p);++p.media_remote;++configs;}
    assert(configs==128 && d.sink.invalid==4);
    /* A peer that closes signaling returns the sink to accepting a new peer. */
    exchange(&d,&p,3,set,sizeof(set),ACCEPT,0,0);
    disconnect_channel(&d,p.signal,p.remote);assert(!d.sink.signal && !d.sink.link && d.sink.stream==BT_AVDTP_IDLE);
    open_signaling(&d,&p);exchange(&d,&p,1,0,0,ACCEPT,endpoint,2);
    puts("AVDTP sink discovery, configuration refusals, open/start/suspend/close/abort, copied SBC media, gaps and 128 frame layouts pass");
}
static void local_close(void)
{
    static struct local d;start(&d);struct peer p;open_signaling(&d,&p);
    const uint8_t joint[]={0x21,0x15,2,53};configure(&d,&p,joint);
    assert(bt_avdtp_close(&d.sink,d.lower.f.now+50000)==1 && bt_avdtp_close(&d.sink,d.lower.f.now+50000)==-1);
    /* Media closes first, then signaling; both are released after replies. */
    const struct l2cap_cmd_hdr *c=command_out(&d.lower,out(&d),L2CAP_DISCONN_REQ);
    uint8_t reply[4];memcpy(reply,c+1,4);assert(reply[0]==0x71);
    quiet(&d);assert(d.lower.q.channels[0].state==BT_L2CAP_OPEN);
    signal_in(&d.lower,L2CAP_DISCONN_RSP,c->ident,reply,4);
    c=command_out(&d.lower,out(&d),L2CAP_DISCONN_REQ);memcpy(reply,c+1,4);assert(reply[0]==0x70);
    signal_in(&d.lower,L2CAP_DISCONN_RSP,c->ident,reply,4);
    int r=1;for(unsigned i=0;i<20 && r;++i)r=apoll_result(&d);
    assert(!r && !d.sink.signal && !d.sink.media);
    for(unsigned i=0;i<FIXTURE_L2CAP_CHANNELS;++i)assert(d.lower.q.channels[i].state==BT_L2CAP_UNUSED);
    const struct l2cap_conn_req req={BT_AVDTP_PSM,0x90};signal_in(&d.lower,L2CAP_CONN_REQ,ident(&d),&req,4);
    c=command_out(&d.lower,out(&d),L2CAP_CONN_RSP);struct l2cap_conn_rsp rsp;memcpy(&rsp,c+1,sizeof(rsp));assert(rsp.result==2);
    puts("AVDTP local close releases media before signaling and refuses new streams");
}
static void refusals(void)
{
    static struct local d;start(&d);struct peer p;
    const uint8_t missing[]={0xef,0xff,2,53},range[]={0xff,0xff,40,30},pool[]={0xff,0xff,1,53},blocks[]={0xff,0x7f,2,53};
    struct bt_avdtp other={0};struct bt_l2cap lower={0};
    assert(fixture_avdtp_init(&other,&lower,missing,1000,local_policy,&d)==-1 && fixture_avdtp_init(&other,&lower,range,1000,local_policy,&d)==-1);
    assert(fixture_avdtp_init(&other,&lower,pool,1000,local_policy,&d)==-1 && fixture_avdtp_init(&other,&lower,blocks,1000,local_policy,&d)==-1);
    assert(fixture_avdtp_init(&other,&lower,capabilities,0,local_policy,&d)==-1 && fixture_avdtp_init(&other,&lower,capabilities,60000001,local_policy,&d)==-1);
    assert(bt_avdtp_admit(&d.sink,d.lower.link,BT_AVDTP_PSM,0)==-1);
    d.allow=0;connect_channel(&d,BT_AVDTP_PSM,0x70,3);assert(!d.sink.signal);d.allow=1;
    open_signaling(&d,&p);
    /* A fragmented start packet is refused and the fault is retained. */
    const uint8_t start_packet[]={(uint8_t)(1<<4|1<<2),2,3,0x01};incoming_pdu(&d.lower,p.signal,start_packet,4,0);
    int r=1;for(unsigned i=0;i<20 && r>=0;++i)r=apoll_result(&d);
    assert(r==-1 && d.sink.error==BT_AVDTP_PROTOCOL && bt_avdtp_step(&d.sink,64,UINT64_MAX)==-1);
    /* The fault refuses further sinks but still delegates other services. */
    assert(bt_avdtp_admit(&d.sink,d.lower.link,BT_AVDTP_PSM,1)==-1 && bt_avdtp_admit(&d.sink,d.lower.link,1,1)==1);
    /* Revoked security while streaming stops commands, replies and media at
     * the next step and retains both channels and their receive records. */
    start(&d);open_signaling(&d,&p);const uint8_t joint[]={0x21,0x15,2,53};configure(&d,&p,joint);
    static uint8_t frames[1024],packet[1100];static int16_t pcm[4096];size_t samples;
    unsigned bytes=encode(joint,35,1,frames,sizeof(frames),pcm,&samples),m=media_packet(packet,1,0,frames,1,bytes);
    incoming_pdu(&d.lower,p.media,packet,m,0);for(unsigned i=0;i<6;++i)apoll(&d);
    const struct bt_avdtp_media *x=bt_avdtp_media(&d.sink);assert(x);bt_avdtp_release_media(&d.sink,x->serial);
    quiet(&d);d.allow=0;
    const uint8_t seid[]={4};command(&d,&p,9,seid,1);incoming_pdu(&d.lower,p.media,packet,m,0);
    r=1;for(unsigned i=0;i<20 && r>=0;++i)r=apoll_result(&d);
    assert(r==-1 && d.sink.error==BT_AVDTP_SECURITY && d.sink.stream==BT_AVDTP_STREAMING && !bt_avdtp_media(&d.sink));
    assert(d.next==d.lower.outputs && d.sink.signal && d.sink.media && !d.sink.response_length && !d.sink.tx_serial);
    unsigned held=0;for(unsigned i=0;i<BT_L2CAP_PDUS;++i)held+=d.lower.q.rx[i].state==BT_L2CAP_RECEIVED;assert(held==2);
    assert(bt_avdtp_close(&d.sink,d.lower.f.now+50000)==-1);
    /* An unretired response expires at its deadline. */
    start(&d);open_signaling(&d,&p);d.lower.automatic_credits=0;command(&d,&p,1,0,0);
    for(unsigned i=0;i<40 && !d.sink.tx_serial;++i)apoll(&d);assert(d.sink.tx_serial);
    d.lower.f.now=d.sink.deadline;r=apoll_result(&d);assert(r==-1 && d.sink.error==BT_AVDTP_EXPIRED);
    puts("AVDTP refuses invalid capabilities, outgoing and denied channels, fragmented signaling, revoked security and expired responses");
}
static unsigned accept_outgoing(struct local *d,unsigned remote,unsigned mtu)
{
    const struct l2cap_cmd_hdr *connect=command_out(&d->lower,out(d),L2CAP_CONN_REQ);
    struct l2cap_conn_req request;
    memcpy(&request,connect+1,sizeof(request));
    assert(request.psm==0x19);
    const unsigned local=request.scid;
    const struct l2cap_conn_rsp accepted={(uint16_t)remote,(uint16_t)local,0,0};
    signal_in(&d->lower,L2CAP_CONN_RSP,connect->ident,&accepted,sizeof(accepted));
    const struct l2cap_cmd_hdr *conf=command_out(&d->lower,out(d),L2CAP_CONF_REQ);
    const uint8_t response[]={(uint8_t)local,(uint8_t)(local>>8),0,0,0,0};
    signal_in(&d->lower,L2CAP_CONF_RSP,conf->ident,response,sizeof(response));
    const uint8_t options[]={(uint8_t)local,(uint8_t)(local>>8),0,0,1,2,(uint8_t)mtu,(uint8_t)(mtu>>8)};
    signal_in(&d->lower,L2CAP_CONF_REQ,ident(d),options,sizeof(options));
    command_out(&d->lower,out(d),L2CAP_CONF_RSP);
    return local;
}

static void source_output(struct local *d,unsigned remote,const uint8_t *bytes,unsigned n)
{
    const unsigned index=out(d);
    struct l2cap_hdr header;
    memcpy(&header,d->lower.output[index],sizeof(header));
    assert(header.cid==remote && header.len==n);
    assert(!memcmp(d->lower.output[index]+sizeof(header),bytes,n));
}

static void complete_source_channel(struct local *d,unsigned cid,unsigned remote)
{
    const struct l2cap_cmd_hdr *close=command_out(&d->lower,out(d),L2CAP_DISCONN_REQ);
    const uint8_t answer[]={(uint8_t)remote,(uint8_t)(remote>>8),(uint8_t)cid,(uint8_t)(cid>>8)};
    assert(!memcmp(close+1,answer,sizeof(answer)));
    signal_in(&d->lower,L2CAP_DISCONN_RSP,close->ident,answer,sizeof(answer));
}

static void source_stream(unsigned exact,unsigned lost)
{
    static struct local d;
    start_role(&d,1);
    const struct bt_avdtp_rtp rtp={.ssrc=0x42878a61,.sequence=UINT16_MAX,.timestamp=UINT32_MAX-127};
    const uint8_t endpoint[]={0x21,0x15,2,53};
    const uint8_t invalid_frequency[]={0x31,0x15,2,53};
    const uint8_t invalid_pool[]={0x28,0x19,2,65}; /* Mono with four subbands. */
    assert(!bt_avdtp_sbc_endpoint_valid(d.sink.capabilities,invalid_frequency));
    assert(!bt_avdtp_sbc_endpoint_valid(capabilities,invalid_pool));
    assert(bt_avdtp_connect(&d.sink,d.lower.link,&rtp,invalid_frequency,100000)==-1);
    assert(bt_avdtp_connect(&d.sink,d.lower.link,&rtp,exact?endpoint:NULL,100000)==1);
    const unsigned signal_remote=0x72,media_remote=0x73,mtu=256;
    const unsigned signaling=accept_outgoing(&d,signal_remote,mtu);
    const uint8_t discover[]={0,1};
    source_output(&d,signal_remote,discover,sizeof(discover));
    /* A source endpoint and an occupied sink are skipped. Skip the first
     * free sink if it offers AAC only, or if its generic SBC capabilities
     * overlap the fixed endpoint configuration without matching it. */
    const uint8_t endpoints[]={2,1,4,0,10,8,12,8,16,8};
    incoming_pdu(&d.lower,signaling,endpoints,sizeof(endpoints),0);
    const uint8_t first_caps[]={0x10,2,12};
    source_output(&d,signal_remote,first_caps,sizeof(first_caps));
    const uint8_t wrong_caps[]={0x22,2,1,0,7,6,0,0,0x3f,0xff,2,53};
    incoming_pdu(&d.lower,signaling,wrong_caps,sizeof(wrong_caps),0);
    quiet(&d);
    const uint8_t aac[]={0x12,2,1,0,7,6,0,2,0,0,0,0};
    const uint8_t generic[]={0x12,2,1,0,7,6,0,0,0x3f,0xff,2,53};
    incoming_pdu(&d.lower,signaling,exact?generic:aac,sizeof(generic),0);
    const uint8_t next_caps[]={0x20,2,16};
    source_output(&d,signal_remote,next_caps,sizeof(next_caps));
    const uint8_t sbc_caps[]={0x22,2,1,0,7,6,0,0,0x3f,0xff,3,35};
    const uint8_t fixed_caps[]={0x22,2,1,0,7,6,0,0,endpoint[0],endpoint[1],endpoint[2],endpoint[3]};
    incoming_pdu(&d.lower,signaling,exact?fixed_caps:sbc_caps,sizeof(sbc_caps),0);
    const uint8_t set[]={0x30,3,16,4,1,0,7,6,0,0,0x21,0x15,exact?2:3,exact?53:35};
    source_output(&d,signal_remote,set,sizeof(set));
    const uint8_t set_ok[]={0x32,3};
    incoming_pdu(&d.lower,signaling,set_ok,sizeof(set_ok),0);
    const uint8_t open[]={0x40,6,16};
    source_output(&d,signal_remote,open,sizeof(open));
    const uint8_t open_ok[]={0x42,6};
    incoming_pdu(&d.lower,signaling,open_ok,sizeof(open_ok),0);
    const unsigned media=accept_outgoing(&d,media_remote,mtu);
    const uint8_t start[]={0x50,7,16};
    source_output(&d,signal_remote,start,sizeof(start));
    const uint8_t start_ok[]={0x52,7};
    incoming_pdu(&d.lower,signaling,start_ok,sizeof(start_ok),0);
    quiet(&d);
    assert(d.sink.stream==BT_AVDTP_STREAMING && bt_avdtp_media_mtu(&d.sink)==mtu);
    uint8_t frame_bytes[256],packet[1024],expected[1024];
    int16_t pcm[512],decoded[512];
    size_t samples;
    const unsigned n=encode(d.sink.configuration,35,1,frame_bytes,sizeof(frame_bytes),pcm,&samples);
    assert(samples==256 && n==83);
    memcpy(packet+13,frame_bytes,n);
    assert(bt_avdtp_send(&d.sink,packet,mtu+1,90000)==-1);
    packet[13]=0;
    assert(bt_avdtp_send(&d.sink,packet,13+n,90000)==-1);
    packet[13]=0x9c;
    assert(bt_avdtp_send(&d.sink,packet,13+n,90000)==1);
    assert(bt_avdtp_send(&d.sink,packet,13+n,90000)==1);
    const uint8_t first_header[]={0x80,0x60,0xff,0xff,0xff,0xff,0xff,0x80,0x42,0x87,0x8a,0x61,1};
    memcpy(expected,first_header,sizeof(first_header));
    memcpy(expected+13,frame_bytes,n);
    source_output(&d,media_remote,expected,13+n);
    const uint8_t second_header[]={0x80,0x60,0,0,0,0,0,0,0x42,0x87,0x8a,0x61,1};
    memcpy(expected,second_header,sizeof(second_header));
    source_output(&d,media_remote,expected,13+n);
    const uint8_t *wire_frame=d.lower.output[d.next-1]+4+13;
    sbc_t decoder;
    size_t written=0;
    assert(!sbc_init_a2dp(&decoder,0,d.sink.configuration,4));
    assert(sbc_decode(&decoder,wire_frame,n,decoded,sizeof(decoded),&written)==(ssize_t)n && written==512);
    sbc_finish(&decoder);
    if(lost){        /* the link ends while a packet is under way: no command can close the stream any more */
        assert(bt_avdtp_send(&d.sink,packet,13+n,90000)==1);
        const uint8_t ended[]={0,0x23,0,0x08};
        event(&d.lower.f,HCI_EV_DISCONN_COMPLETE,ended,sizeof(ended));
        for(unsigned i=0;i<8;++i)assert(bt_l2cap_step(&d.lower.q,64,90000)==1);
        d.allow=0;       /* as bt_security_authorized() answers for a link that has ended */
        assert(bt_avdtp_close(&d.sink,90000)==1);
        /* The controller still reads a packet of the signalling channel, which cannot be released before it is done. */
        struct bt_l2cap_pdu *tx=0;
        for(unsigned i=0;i<BT_L2CAP_PDUS && !tx;++i)if(d.lower.q.tx[i].state==BT_L2CAP_FREE)tx=&d.lower.q.tx[i];
        assert(tx);tx->state=BT_L2CAP_TRANSMITTING;tx->channel=d.sink.signal;tx->serial=UINT64_MAX;
        for(unsigned i=0;i<4;++i)assert(bt_avdtp_pump(&d.sink)==1 && d.sink.signal);
        *tx=(struct bt_l2cap_pdu){0};
        int r=1;for(unsigned i=0;i<20 && r;++i)r=apoll_result(&d);
        assert(!r && !d.sink.signal && !d.sink.media && !d.sink.error);
        puts("AVDTP source released its channels after the link ended");
        return;
    }
    assert(bt_avdtp_close(&d.sink,90000)==1);
    const uint8_t close[]={0x60,8,16};
    source_output(&d,signal_remote,close,sizeof(close));
    const uint8_t close_ok[]={0x62,8};
    incoming_pdu(&d.lower,signaling,close_ok,sizeof(close_ok),0);
    complete_source_channel(&d,media,media_remote);
    complete_source_channel(&d,signaling,signal_remote);
    for(unsigned i=0;i<20 && d.sink.signal;++i)apoll(&d);
    assert(!d.sink.signal && !d.sink.media && apoll_result(&d)==0);
    puts(exact ? "AVDTP source skipped an earlier compatible SBC endpoint and selected the exact endpoint" :
                 "AVDTP source negotiated SBC, sent two decodable RTP packets and closed both channels");
}

static void audio_records(void)
{
    static struct local d;
    start_role(&d,1);
    const unsigned sdp=connect_channel(&d,1,0x60,0);
    /* A full attribute query for all four public audio records requires a
     * length wider than eight bits. */
    const uint8_t query[]={SDP_SVC_SEARCH_ATTR_REQ,0,1,0,15,SDP_SEQ8,3,SDP_UUID16,0x10,0x02,
        4,0,SDP_SEQ8,5,0x0a,0,0,0xff,0xff,0};
    incoming_pdu(&d.lower,sdp,query,sizeof(query),0);
    const unsigned i=out(&d);
    const uint8_t *p=d.lower.output[i]+4;
    const unsigned n=(unsigned)p[5]<<8|p[6];
    assert(p[0]==SDP_SVC_SEARCH_ATTR_RSP && p[7]==0x36 && n==270 &&
           ((unsigned)p[8]<<8|p[9])==267 && !p[n+7]);
    unsigned ids=0;
    for(unsigned at=10;at+2<n+7;at+=2+p[at+1]) {
        const uint8_t *rec=p+at;
        assert(rec[0]==0x35 && rec[2]==SDP_UINT16 && rec[5]==0x0a && rec[7]==1 &&
               rec[9]>=1 && rec[9]<=4);
        ids|=1u<<rec[9];
    }
    assert(ids==30);
}

static void direct_audio_delivery(void)
{
    static struct local d;
    start_role(&d,2);
    struct peer peer;
    open_signaling(&d,&peer);
    const uint8_t config[]={0x21,0x15,2,35};
    configure(&d,&peer,config);
    uint8_t frame_bytes[256],packet[512];
    int16_t pcm[512];
    size_t samples;
    const unsigned n=encode(config,35,1,frame_bytes,sizeof(frame_bytes),pcm,&samples);
    for(unsigned i=0;i<3;++i) {
        unsigned bytes=media_packet(packet,i,128*i,frame_bytes,1,n);
        d.drop=i==1;
        incoming_pdu(&d.lower,peer.media,packet,bytes,0);
        for(unsigned j=0;j<10;++j)apoll(&d);
    }
    assert(d.packets==2 && d.frames==2 && d.gap==1 && d.sink.dropped==1 && !bt_avdtp_media(&d.sink));
}
static void write_audio_fixture(const char *path)
{
    /* 48 kHz, joint stereo, 16 blocks, eight subbands, loudness. */
    const uint8_t configuration[]={0x11,0x15,2,53};
    uint8_t compressed[BT_L2CAP_MTU];
    int16_t pcm[4*256];
    size_t samples;
    unsigned bytes=encode(configuration,35,4,compressed,sizeof(compressed),pcm,&samples);
    assert(samples==sizeof(pcm)/sizeof(pcm[0]));
    FILE *file=fopen(path,"wb");
    assert(file && fwrite(configuration,1,sizeof(configuration),file)==sizeof(configuration));
    assert(fwrite(compressed,1,bytes,file)==bytes && !fclose(file));
}
int main(int argc,char **argv)
{
    if(argc==2) {
        write_audio_fixture(argv[1]);
        return 0;
    }
    assert(argc==1);
    source_stream(0,0);
    source_stream(1,0);
    source_stream(0,1);
    audio_records();
    direct_audio_delivery();
    signaling_and_media();local_close();refusals();
    puts("AVDTP SBC sink passes over actual UART/HCI/ACL/L2CAP with the local SDP sink record");return 0;
}
