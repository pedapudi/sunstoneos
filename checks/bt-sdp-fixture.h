/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_BT_SDP_FIXTURE_H
#define SUNSTONE_BT_SDP_FIXTURE_H

#include "bt-l2cap-fixture.h"
#include "bt_sdp.h"
#include "sdp-ref.h"
struct discovery {struct simulation lower;struct bt_sdp client;unsigned next_output;};
static void dpoll(struct discovery *d)
{
    d->lower.f.room=1024;++d->lower.f.now;
    int result=bt_sdp_step(&d->client,64,UINT64_MAX);
    if(result<0)fprintf(stderr,"SDP failure phase=%u status=%u lower=%u at=%llu\n",d->client.phase,d->client.status,
        d->lower.q.error,(unsigned long long)d->lower.f.now);
    assert(result>=0);wire(&d->lower);
}
static unsigned doutput(struct discovery *d)
{
    for(unsigned i=0;i<200 && d->next_output==d->lower.outputs;++i)dpoll(d);
    assert(d->next_output<d->lower.outputs);unsigned result=d->next_output++;
    for(unsigned i=0;i<4;++i)dpoll(d);return result;
}
static inline const uint8_t *srequest(struct discovery *d,unsigned transaction,const uint8_t *token,unsigned token_length)
{
    unsigned out=doutput(d);const uint8_t *p=d->lower.output[out];
    struct l2cap_hdr l;memcpy(&l,p,4);assert(l.cid==0x60 && l.len==20+token_length);
    uint8_t reference[36]={SDP_SVC_SEARCH_ATTR_REQ,0,0,0,0,SDP_SEQ8,3,SDP_UUID16,0x11,0x1e,
        2,0x88,SDP_SEQ8,5,SDP_UINT32,0,0,0xff,0xff,0};
    reference[1]=(uint8_t)(transaction>>8);reference[2]=(uint8_t)transaction;
    reference[4]=(uint8_t)(15+token_length);reference[19]=(uint8_t)token_length;
    if(token_length)memcpy(reference+20,token,token_length);
    assert(sizeof(sdp_pdu_hdr_t)==5 && !memcmp(p+4,reference,20+token_length));
    assert(d->client.sent && d->client.transaction==transaction);return p+4;
}
static void drx(struct discovery *d,const uint8_t *p,unsigned n)
{
    uint8_t packet[BT_L2CAP_MTU+4];struct l2cap_hdr h={(uint16_t)n,0x40};
    assert(n<=BT_L2CAP_MTU);memcpy(packet,&h,4);memcpy(packet+4,p,n);
    /* Actual HCI ACL fragmentation and receive reassembly, with bounded polls. */
    for(unsigned at=0;at<n+4;) {
        unsigned length=n+4-at;if(length>23)length=23;
        incoming_fragment(&d->lower,at ? 1 : 2,packet+at,length);dpoll(d);at+=length;
    }
    for(unsigned i=0;i<3;++i)dpoll(d);
}
static inline void srsp(struct discovery *d,unsigned tid,const uint8_t *data,unsigned n,const uint8_t *token,unsigned tn)
{
    uint8_t p[BT_L2CAP_MTU]={SDP_SVC_SEARCH_ATTR_RSP,0,0,0,0,0,0};
    assert(n+tn+8<=sizeof(p));p[1]=(uint8_t)(tid>>8);p[2]=(uint8_t)tid;
    p[3]=(uint8_t)((n+tn+3)>>8);p[4]=(uint8_t)(n+tn+3);p[5]=(uint8_t)(n>>8);p[6]=(uint8_t)n;
    memcpy(p+7,data,n);p[7+n]=(uint8_t)tn;if(tn)memcpy(p+8+n,token,tn);drx(d,p,n+tn+8);
}
struct encoded {uint8_t bytes[512];unsigned n;};
static void append(struct encoded *e,const uint8_t *p,unsigned n)
{assert(e->n+n<=sizeof(e->bytes));memcpy(e->bytes+e->n,p,n);e->n+=n;}
static void octet(struct encoded *e,unsigned v) {uint8_t p=(uint8_t)v;append(e,&p,1);}
static void uint16_element(struct encoded *e,unsigned n)
{const uint8_t p[]={SDP_UINT16,(uint8_t)(n>>8),(uint8_t)n};append(e,p,3);}
static void uuid_element(struct encoded *e,unsigned n,unsigned size)
{
    if(size==2){const uint8_t p[]={SDP_UUID16,(uint8_t)(n>>8),(uint8_t)n};append(e,p,3);}
    else if(size==4){const uint8_t p[]={SDP_UUID32,0,0,(uint8_t)(n>>8),(uint8_t)n};append(e,p,5);}
    else {const uint8_t p[]={SDP_UUID128,0,0,(uint8_t)(n>>8),(uint8_t)n,0,0,0x10,0,0x80,0,0,0x80,0x5f,0x9b,0x34,0xfb};append(e,p,17);}
}
static unsigned container(struct encoded *e,unsigned tag)
{unsigned start=e->n;octet(e,tag);octet(e,0);return start;}
static void end_container(struct encoded *e,unsigned start)
{assert(e->n-start-2<=255);e->bytes[start+1]=(uint8_t)(e->n-start-2);}
static inline struct encoded service(void)
{
    struct encoded e={0};unsigned outer=container(&e,SDP_SEQ8),record=container(&e,SDP_SEQ8);
    uint16_element(&e,SDP_ATTR_RECORD_HANDLE);const uint8_t handle[]={SDP_UINT32,0,1,0,1};append(&e,handle,5);
    uint16_element(&e,SDP_ATTR_SVCLASS_ID_LIST);unsigned classes=container(&e,SDP_SEQ8);
    uuid_element(&e,HANDSFREE_SVCLASS_ID,16);end_container(&e,classes);
    uint16_element(&e,SDP_ATTR_PROTO_DESC_LIST);unsigned alternatives=container(&e,SDP_ALT8);
    for(unsigned i=0;i<2;++i) {
        unsigned stack=container(&e,SDP_SEQ8),l2=container(&e,SDP_SEQ8);uuid_element(&e,L2CAP_UUID,i ? 16 : 2);
        if(i)uint16_element(&e,0x1001);end_container(&e,l2);
        unsigned rf=container(&e,SDP_SEQ8);uuid_element(&e,RFCOMM_UUID,i ? 2 : 4);octet(&e,SDP_UINT8);octet(&e,i ? 9 : 7);
        end_container(&e,rf);end_container(&e,stack);
    }
    end_container(&e,alternatives);
    uint16_element(&e,SDP_ATTR_PFILE_DESC_LIST);unsigned profiles=container(&e,SDP_SEQ8),profile=container(&e,SDP_SEQ8);
    uuid_element(&e,HANDSFREE_SVCLASS_ID,2);uint16_element(&e,0x0109);end_container(&e,profile);end_container(&e,profiles);
    uint16_element(&e,0x0100);const uint8_t text[]={SDP_TEXT_STR16,0,3,'A',0,'B'};append(&e,text,6);
    uint16_element(&e,SDP_ATTR_SUPPORTED_FEATURES);uint16_element(&e,0x003f);
    end_container(&e,record);end_container(&e,outer);return e;
}
static inline void peer_close(struct discovery *d)
{
    assert(bt_sdp_close(&d->client,UINT64_MAX)==1);
    unsigned out=doutput(d);const struct l2cap_cmd_hdr *cmd=command_out(&d->lower,out,L2CAP_DISCONN_REQ);
    struct l2cap_disconn_req endpoints={0x60,0x40};signal_in(&d->lower,L2CAP_DISCONN_RSP,cmd->ident,&endpoints,4);
    for(unsigned i=0;i<20 && d->client.phase!=BT_SDP_CLOSED;++i)dpoll(d);
}

#endif
