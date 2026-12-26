/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_BT_RFCOMM_FIXTURE_H
#define SUNSTONE_BT_RFCOMM_FIXTURE_H

#include "bt-sdp-fixture.h"
#include "bt_rfcomm.h"
#include "rfcomm-ref.h"

struct serial_fixture {
    struct discovery d;
    struct bt_rfcomm_registry registry;
    struct bt_rfcomm client;
    unsigned allowed, calls;
};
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
static inline void l2close(struct serial_fixture *f)
{
    struct simulation *s=&f->d.lower;unsigned out=rout(f);
    const struct l2cap_cmd_hdr *req=command_out(s,out,L2CAP_DISCONN_REQ);
    struct l2cap_disconn_req pair={0x61,0x41};assert(!memcmp(req+1,&pair,4));
    signal_in(s,L2CAP_DISCONN_RSP,req->ident,&pair,4);
    for(unsigned i=0;i<30 && f->client.phase!=BT_RFCOMM_CLOSED;++i)rpoll(f);
}

static inline void server_l2(struct serial_fixture *f,unsigned mtu)
{
    struct simulation *s=&f->d.lower;struct l2cap_conn_req request={3,0x61};
    signal_in(s,L2CAP_CONN_REQ,50,&request,4);unsigned out=rout(f);
    const struct l2cap_cmd_hdr *reply=command_out(s,out,L2CAP_CONN_RSP);
    struct l2cap_conn_rsp expected={0x41,0x61,0,0};assert(!memcmp(reply+1,&expected,8));
    assert(f->client.channel==2 && f->client.admission==2 && f->client.phase==BT_RFCOMM_OPENING);
    out=rout(f);const struct l2cap_cmd_hdr *config=command_out(s,out,L2CAP_CONF_REQ);
    const uint8_t ok[]={0x41,0,0,0,0,0};signal_in(s,L2CAP_CONF_RSP,config->ident,ok,6);rpoll(f);
    uint8_t peer[]={0x41,0,0,0,1,2,(uint8_t)mtu,(uint8_t)(mtu>>8)};signal_in(s,L2CAP_CONF_REQ,51,peer,8);
    command_out(s,rout(f),L2CAP_CONF_RSP);assert(f->client.phase==BT_RFCOMM_NEGOTIATING);
}
static inline void server_mcc(struct serial_fixture *f,unsigned type,unsigned command,const uint8_t *p,unsigned n)
{uint8_t bytes[BT_RFCOMM_MTU];unsigned length=reference_mcc(bytes,type,command,p,n);rin(f,0,RFCOMM_UIH,1,bytes,length,-1);}
static inline void server_expect(struct serial_fixture *f,unsigned type,unsigned command,const uint8_t *p,unsigned n)
{uint8_t bytes[BT_RFCOMM_MTU];unsigned length=reference_mcc(bytes,type,command,p,n);expected_frame(f,rout(f),0,RFCOMM_UIH,0,bytes,length,-1);}

#endif
