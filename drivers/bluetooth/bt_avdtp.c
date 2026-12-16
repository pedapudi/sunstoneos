/* SPDX-License-Identifier: Apache-2.0 */
/* AVDTP source request handling adapted from Zephyr v4.2.1 avdtp.c.
 * Copyright (c) 2015-2016 Intel Corporation
 * Copyright (C) 2024 Xiaomi Corporation
 */
#include "sunstone_stack_callbacks.h"
#include "bt_avdtp.h"
#include "bt_classic_memory.h"
enum { DISCOVER=1, GET_CAPABILITIES, SET_CONFIGURATION, GET_CONFIGURATION, RECONFIGURE, OPEN,
    START, CLOSE, SUSPEND, ABORT, SECURITY_CONTROL, GET_ALL_CAPABILITIES };
enum { GENERAL_REJECT=1, ACCEPT, REJECT };
enum source_phase { SOURCE_IDLE, SOURCE_DISCOVER, SOURCE_CAPABILITIES, SOURCE_CONFIGURE,
    SOURCE_OPEN, SOURCE_MEDIA, SOURCE_START, SOURCE_STREAM, SOURCE_CLOSE, SOURCE_RELEASE };
enum { MAX_SEID = 0x3e };
/* AVDTP1.3 section 8.20.6 and A2DP1.3 section 5.1.3 error codes. */
enum { BAD_LENGTH=0x11, BAD_ACP_SEID=0x12, SEP_IN_USE=0x13, SEP_NOT_IN_USE=0x14,
    BAD_SERV_CATEGORY=0x17, BAD_PAYLOAD_FORMAT=0x18, INVALID_CAPABILITIES=0x1a,
    BAD_MEDIA_TRANSPORT_FORMAT=0x23, UNSUPPORTED_CONFIGURATION=0x29, BAD_STATE=0x31,
    NOT_SUPPORTED_CODEC_TYPE=0xc2, INVALID_SAMPLING_FREQUENCY=0xc3, NOT_SUPPORTED_SAMPLING_FREQUENCY=0xc4,
    INVALID_CHANNEL_MODE=0xc5, NOT_SUPPORTED_CHANNEL_MODE=0xc6, INVALID_SUBBANDS=0xc7,
    NOT_SUPPORTED_SUBBANDS=0xc8, INVALID_ALLOCATION_METHOD=0xc9, NOT_SUPPORTED_ALLOCATION_METHOD=0xca,
    INVALID_MINIMUM_BITPOOL=0xcb, NOT_SUPPORTED_MINIMUM_BITPOOL=0xcc, INVALID_MAXIMUM_BITPOOL=0xcd,
    NOT_SUPPORTED_MAXIMUM_BITPOOL=0xce, INVALID_BLOCK_LENGTH=0xdd };
static unsigned b16(const uint8_t *p){return ((unsigned)p[0]<<8)|p[1];}
static uint32_t b32(const uint8_t *p){return ((uint32_t)b16(p)<<16)|b16(p+2);}
static void p16(uint8_t *p,unsigned v){p[0]=(uint8_t)(v>>8);p[1]=(uint8_t)v;}
static void p32(uint8_t *p,uint32_t v){p16(p,v>>16);p16(p+2,v);}
static void cp(uint8_t *d,const uint8_t *s,size_t n){for(size_t i=0;i<n;++i)d[i]=s[i];}
static unsigned single(unsigned v){return v && !(v&(v-1));}
static int fail(struct bt_avdtp *q,enum bt_avdtp_error e){if(!q->error)q->error=e;return -1;}
/* Lower objects and receive storage are fixed once L2CAP is ACTIVE. */
static int disjoint(struct bt_avdtp *q)
{
    if(q->lower_checked)return 1;
    const struct bt_l2cap *l=q->l2cap;
    size_t bytes=q->slot_count*sizeof(*q->slots);
    if(!bt_l2cap_storage_disjoint(l,q,sizeof(*q))||!bt_acl_lower_disjoint(l->acl,q,sizeof(*q))||
       !bt_l2cap_storage_disjoint(l,q->slots,bytes)||!bt_acl_lower_disjoint(l->acl,q->slots,bytes))return 0;
    q->lower_checked=1;return 1;
}
static int init(struct bt_avdtp *q,struct bt_l2cap *l,const uint8_t caps[4],uint64_t response_us,
    int (*policy)(void *,uint64_t,uint16_t,unsigned),void *context,struct bt_avdtp_media *slots,unsigned count,
    int (*receive)(void *,const uint8_t *,size_t,unsigned,unsigned),unsigned source)
{
    if(!q || !l || !caps || !policy || q->initialized || l->state!=BT_L2CAP_OFF || !response_us || response_us>60000000 ||
       (!source && !receive && (!count || !bt_classic_span(slots,count,struct bt_avdtp_media))) ||
       !bt_range_disjoint_empty(q,sizeof(*q),slots,count*sizeof(*slots))||
       !bt_range_disjoint_empty(caps,4,slots,count*sizeof(*slots))||
       !bt_l2cap_storage_disjoint(l,slots,count*sizeof(*slots))||
       !bt_l2cap_storage_disjoint(l,q,sizeof(*q))||!bt_range_disjoint(q,sizeof(*q),caps,4)||
       (!source && ((caps[0]&0x3f)!=0x3f || caps[1]!=0xff)) ||
       !(caps[0]&0xf0) || !(caps[0]&15) || !(caps[1]&0xf0) || !(caps[1]&12) || !(caps[1]&3) ||
       caps[2]<2 || caps[3]>250 || caps[2]>caps[3])return -1;
    for(unsigned i=0;i<count;++i)slots[i]=(struct bt_avdtp_media){0};
    *q=(struct bt_avdtp){.l2cap=l,.slots=slots,.slot_count=count,.policy=policy,.context=context,.response_us=response_us,.next_serial=1,.initialized=1,.receive=receive,.source=(uint8_t)source};
    cp(q->capabilities,caps,4);return 1;
}
int bt_avdtp_init(struct bt_avdtp *q,struct bt_l2cap *l,const uint8_t caps[4],uint64_t response_us,
    int (*policy)(void *,uint64_t,uint16_t,unsigned),void *context,struct bt_avdtp_media *slots,unsigned count)
{
    return init(q,l,caps,response_us,policy,context,slots,count,SS_STACK_BIND(bt_avdtp.receive, NULL),0);
}
int bt_avdtp_init_receiver(struct bt_avdtp *q,struct bt_l2cap *l,const uint8_t caps[4],uint64_t response_us,
    int (*policy)(void *,uint64_t,uint16_t,unsigned),
    int (*receive)(void *,const uint8_t *,size_t,unsigned,unsigned),void *context)
{
    return init(q,l,caps,response_us,policy,context,NULL,0,receive,0);
}
int bt_avdtp_init_source(struct bt_avdtp *q,struct bt_l2cap *l,const uint8_t caps[4],uint64_t response_us,
    int (*policy)(void *,uint64_t,uint16_t,unsigned),void *context)
{
    return init(q,l,caps,response_us,policy,context,NULL,0,SS_STACK_BIND(bt_avdtp.receive, NULL),1);
}
int bt_avdtp_connect(struct bt_avdtp *q,uint64_t link,const struct bt_avdtp_rtp *rtp,
    const uint8_t endpoint[4],uint64_t deadline)
{
    if(!q || !q->initialized || !q->source || !rtp || q->closing || q->error ||
       (endpoint && !bt_avdtp_sbc_endpoint_valid(q->capabilities,endpoint)) ||
       q->l2cap->state!=BT_L2CAP_ACTIVE || !disjoint(q))return -1;
    if(q->signal)return 0;
    uint64_t id;
    int result=bt_l2cap_open(q->l2cap,link,BT_AVDTP_PSM,deadline,&id);
    if(result==1) {
        q->signal=id;
        q->link=link;
        q->rtp=*rtp;
        for(unsigned i=0;i<sizeof(q->source_sbc_endpoint);++i)
            q->source_sbc_endpoint[i]=endpoint?endpoint[i]:0;
        q->source_setup_by=deadline;
        q->source_phase=SOURCE_DISCOVER;
        q->incoming=0;
    }
    return result;
}
static struct bt_l2cap_channel *channel(const struct bt_avdtp *q,uint64_t identity)
{
    for(unsigned i=0;identity && i<q->l2cap->channel_count;++i)if(q->l2cap->channels[i].generation==identity &&
        q->l2cap->channels[i].state!=BT_L2CAP_UNUSED)return &q->l2cap->channels[i];
    return 0;
}
int bt_avdtp_admit(void *ctx,uint64_t link,uint16_t psm,unsigned incoming)
{
    struct bt_avdtp *q=ctx;
    if(!q || !q->initialized || q->l2cap->state!=BT_L2CAP_ACTIVE || !disjoint(q))return -1;
    /* A sink fault refuses only PSM0x19; other services keep their policy. */
    if(q->error && psm==BT_AVDTP_PSM)return -1;
    int allowed=SS_STACK_LOAD(bt_avdtp.policy, q->policy)(q->context,link,psm,incoming);
    if(psm!=BT_AVDTP_PSM)return allowed;
    if(allowed!=1)return allowed;
    if(!incoming)return q->source && !q->closing && (!q->signal || (q->link==link && q->source_phase==SOURCE_MEDIA && !q->media)) ? 1 : -1;
    /* This source starts its own signaling connection and supplies RTP state. */
    if(q->source)return 0;
    struct bt_l2cap *l=q->l2cap;unsigned live=0,free=0;
    for(unsigned i=0;i<l->acl->link_count;++i)if(l->acl->links[i].generation==link &&
       l->acl->links[i].state==BT_ACL_CONNECTED && !l->acl->links[i].flush_seen)live=1;
    if(!live)return -1;
    for(unsigned i=0;i<q->l2cap->channel_count;++i)if(l->channels[i].state==BT_L2CAP_UNUSED)free=1;
    if(!free || l->next_cid>0xffff || l->next_channel==UINT64_MAX || q->closing)return 0;
    if(!q->signal){q->link=link;q->signal=l->next_channel;q->stream=BT_AVDTP_IDLE;q->incoming=1;return 1;}
    const struct bt_l2cap_channel *s=channel(q,q->signal);
    /* The source opens the transport channel only after an accepted OPEN. */
    if(link==q->link && !q->media && q->stream==BT_AVDTP_OPEN && s && s->state==BT_L2CAP_OPEN){q->media=l->next_channel;return 1;}
    return 0;
}
static void reply(struct bt_avdtp *q,unsigned label,unsigned type,unsigned signal,const uint8_t *p,unsigned n)
{
    q->response[0]=(uint8_t)(label<<4|type);q->response[1]=(uint8_t)signal;cp(q->response+2,p,n);
    q->response_length=n+2;q->deadline=a733_deadline_after_saturating(q->l2cap->acl->hci->transport.now,q->response_us);
}
static void reject(struct bt_avdtp *q,unsigned label,unsigned signal,unsigned code)
{const uint8_t p[]={(uint8_t)code};reply(q,label,REJECT,signal,p,1);}
static void reject2(struct bt_avdtp *q,unsigned label,unsigned signal,unsigned first,unsigned code)
{const uint8_t p[]={(uint8_t)first,(uint8_t)code};reply(q,label,REJECT,signal,p,2);}
/* One bit of each SBC field, contained in the capabilities, and an ordered
 * bitpool range inside the advertised range. Returns an A2DP error code. */
static unsigned sbc(const uint8_t *k,const uint8_t *c)
{
    if(!single(c[0]>>4))return INVALID_SAMPLING_FREQUENCY;
    if(!(c[0]&k[0]&0xf0))return NOT_SUPPORTED_SAMPLING_FREQUENCY;
    if(!single(c[0]&15))return INVALID_CHANNEL_MODE;
    if(!(c[0]&k[0]&15))return NOT_SUPPORTED_CHANNEL_MODE;
    if(!single(c[1]>>4) || !(c[1]&k[1]&0xf0))return INVALID_BLOCK_LENGTH;
    if(!single((c[1]>>2)&3))return INVALID_SUBBANDS;
    if(!(c[1]&k[1]&12))return NOT_SUPPORTED_SUBBANDS;
    if(!single(c[1]&3))return INVALID_ALLOCATION_METHOD;
    if(!(c[1]&k[1]&3))return NOT_SUPPORTED_ALLOCATION_METHOD;
    if(c[2]<2 || c[2]>250)return INVALID_MINIMUM_BITPOOL;
    if(c[2]<k[2])return NOT_SUPPORTED_MINIMUM_BITPOOL;
    if(c[3]>250 || c[3]<c[2])return INVALID_MAXIMUM_BITPOOL;
    if(c[3]>k[3])return NOT_SUPPORTED_MAXIMUM_BITPOOL;
    return 0;
}
/* SBC frame packing limits bitpool by channel mode and subband count. */
static unsigned bitpool_limit(unsigned mode,unsigned subbands)
{
    return (mode&12?16u:32u)*(subbands==4?8u:4u);
}
int bt_avdtp_sbc_endpoint_valid(const uint8_t capabilities[4],const uint8_t endpoint[4])
{
    return capabilities && endpoint && !sbc(capabilities,endpoint) &&
        endpoint[3]<=bitpool_limit(endpoint[0]&15,endpoint[1]&12);
}
/* Requested service capabilities: exactly media transport and an SBC codec.
 * On failure *category names the first offending category. */
static unsigned configuration(const struct bt_avdtp *q,const uint8_t *p,unsigned n,unsigned *category,uint8_t out[4])
{
    unsigned seen=0;*category=0;
    for(unsigned at=0;at<n;) {
        if(n-at<2 || p[at+1]>n-at-2){*category=p[at];return BAD_PAYLOAD_FORMAT;}
        unsigned kind=p[at],length=p[at+1];const uint8_t *v=p+at+2;at+=2+length;*category=kind;
        if(!kind || kind>8)return BAD_SERV_CATEGORY;
        if(seen&(1u<<kind))return BAD_PAYLOAD_FORMAT;
        seen|=1u<<kind;
        if(kind==1){if(length)return BAD_MEDIA_TRANSPORT_FORMAT;continue;}
        if(kind!=7)return UNSUPPORTED_CONFIGURATION;
        if(length<2 || v[0]!=0)return UNSUPPORTED_CONFIGURATION;
        if(v[1]!=0)return NOT_SUPPORTED_CODEC_TYPE;
        if(length!=6)return BAD_PAYLOAD_FORMAT;
        unsigned error=sbc(q->capabilities,v+2);if(error)return error;
        cp(out,v+2,4);
    }
    if(!(seen&2)){*category=1;return INVALID_CAPABILITIES;}
    if(!(seen&128)){*category=7;return INVALID_CAPABILITIES;}
    return 0;
}
static void idle(struct bt_avdtp *q)
{q->stream=BT_AVDTP_IDLE;q->int_seid=0;q->sequence_valid=0;for(unsigned i=0;i<4;++i)q->configuration[i]=0;}
static void command(struct bt_avdtp *q,unsigned label,unsigned signal,const uint8_t *p,unsigned n)
{
    unsigned seid=n && (p[0]>>2)==BT_AVDTP_SEID,category=0,error;
    const struct bt_l2cap_channel *m=channel(q,q->media);
    uint8_t caps[]={1,0,7,6,0,0,0,0,0,0};
    if(signal==DISCOVER) {
        const uint8_t endpoint[]={(uint8_t)(BT_AVDTP_SEID<<2|(q->stream!=BT_AVDTP_IDLE?2:0)),q->source?0:8};
        if(n)reject(q,label,signal,BAD_LENGTH);else reply(q,label,ACCEPT,signal,endpoint,2);
    } else if(signal==GET_CAPABILITIES || signal==GET_ALL_CAPABILITIES) {
        if(n!=1)reject(q,label,signal,BAD_LENGTH);else if(!seid)reject(q,label,signal,BAD_ACP_SEID);
        else {cp(caps+6,q->capabilities,4);reply(q,label,ACCEPT,signal,caps,sizeof(caps));}
    } else if(signal==SET_CONFIGURATION) {
        uint8_t chosen[4];
        if(n<2)reject2(q,label,signal,0,BAD_LENGTH);else if(!seid)reject2(q,label,signal,0,BAD_ACP_SEID);
        else if(q->stream!=BT_AVDTP_IDLE)reject2(q,label,signal,0,SEP_IN_USE);
        else if(!(p[1]>>2) || (p[1]>>2)>MAX_SEID)reject2(q,label,signal,0,BAD_PAYLOAD_FORMAT);
        else if((error=configuration(q,p+2,n-2,&category,chosen)))reject2(q,label,signal,category,error);
        else {cp(q->configuration,chosen,4);q->int_seid=p[1]>>2;q->stream=BT_AVDTP_CONFIGURED;reply(q,label,ACCEPT,signal,0,0);}
    } else if(signal==GET_CONFIGURATION) {
        if(n!=1)reject(q,label,signal,BAD_LENGTH);else if(!seid)reject(q,label,signal,BAD_ACP_SEID);
        else if(q->stream==BT_AVDTP_IDLE)reject(q,label,signal,SEP_NOT_IN_USE);
        else {cp(caps+6,q->configuration,4);reply(q,label,ACCEPT,signal,caps,sizeof(caps));}
    } else if(signal==RECONFIGURE) {
        /* Reconfiguration of an open stream is not supported. */
        if(!n)reject2(q,label,signal,0,BAD_LENGTH);else if(!seid)reject2(q,label,signal,0,BAD_ACP_SEID);
        else if(q->stream==BT_AVDTP_IDLE)reject2(q,label,signal,0,SEP_NOT_IN_USE);
        else if(q->stream!=BT_AVDTP_OPEN)reject2(q,label,signal,0,BAD_STATE);
        else reject2(q,label,signal,7,UNSUPPORTED_CONFIGURATION);
    } else if(signal==OPEN || signal==CLOSE || signal==SECURITY_CONTROL) {
        if(signal==SECURITY_CONTROL ? !n : n!=1)reject(q,label,signal,BAD_LENGTH);
        else if(!seid)reject(q,label,signal,BAD_ACP_SEID);
        else if(signal==OPEN && q->stream==BT_AVDTP_CONFIGURED){q->stream=BT_AVDTP_OPEN;reply(q,label,ACCEPT,signal,0,0);}
        else if(signal==CLOSE && (q->stream==BT_AVDTP_OPEN || q->stream==BT_AVDTP_STREAMING)) {
            if(q->media)q->stream=BT_AVDTP_CLOSING;else idle(q);reply(q,label,ACCEPT,signal,0,0);
        } else reject(q,label,signal,q->stream==BT_AVDTP_IDLE && signal==SECURITY_CONTROL?SEP_NOT_IN_USE:BAD_STATE);
    } else if(signal==START || signal==SUSPEND) {
        /* The reject names the first endpoint that failed. */
        unsigned bad=n;for(unsigned i=n;i--;)if((p[i]>>2)!=BT_AVDTP_SEID)bad=i;
        unsigned from=signal==START?BT_AVDTP_OPEN:BT_AVDTP_STREAMING;
        if(!n)reject2(q,label,signal,0,BAD_LENGTH);
        else if(bad<n)reject2(q,label,signal,p[bad],BAD_ACP_SEID);
        else if(q->stream!=from || !m || m->state!=BT_L2CAP_OPEN)reject2(q,label,signal,p[0],BAD_STATE);
        else {q->stream=signal==START?BT_AVDTP_STREAMING:BT_AVDTP_OPEN;q->sequence_valid=0;reply(q,label,ACCEPT,signal,0,0);}
    } else if(signal==ABORT) {
        /* An ABORT for another endpoint receives no response. */
        if(n==1 && seid){if(q->media)q->stream=BT_AVDTP_ABORTING;else idle(q);reply(q,label,ACCEPT,signal,0,0);}
    } else reply(q,label,GENERAL_REJECT,signal,0,0);
}
static unsigned lowest_bit(unsigned mask)
{
    return mask & (0u - mask);
}

/* AVDTP capability TLVs may include extra services and non-SBC codecs.
 * Negotiate only the mandatory Media Transport and one SBC codec. */
static int choose_sbc(struct bt_avdtp *q,const uint8_t *p,unsigned n)
{
    const uint8_t *peer=NULL;
    unsigned transport=0;
    for(unsigned i=0;i<n;) {
        if(n-i<2 || p[i+1]>n-i-2)return 0;
        unsigned kind=p[i],length=p[i+1];
        const uint8_t *body=p+i+2;
        if(kind==1) {
            if(length || transport)return 0;
            transport=1;
        }
        if(kind==7 && length==6 && !body[0] && !body[1]) {
            if(peer)return 0;
            peer=body+2;
        }
        i+=2+length;
    }
    if(!transport || !peer)return 0;
    if(q->source_sbc_endpoint[0]) {
        for(unsigned i=0;i<sizeof(q->source_sbc_endpoint);++i)
            if(peer[i]!=q->source_sbc_endpoint[i])return 0;
        cp(q->configuration,peer,sizeof(q->configuration));
        return 1;
    }
    const unsigned first=peer[0]&q->capabilities[0],second=peer[1]&q->capabilities[1];
    const unsigned mode=lowest_bit(first&15),subbands=lowest_bit(second&12);
    unsigned max_pool=bitpool_limit(mode,subbands);
    if(peer[3]<max_pool)max_pool=peer[3];
    if(q->capabilities[3]<max_pool)max_pool=q->capabilities[3];
    const uint8_t c[]={
        (uint8_t)(lowest_bit(first&0xf0)|mode),
        (uint8_t)(lowest_bit(second&0xf0)|subbands|lowest_bit(second&3)),
        peer[2]>q->capabilities[2]?peer[2]:q->capabilities[2],
        (uint8_t)max_pool,
    };
    if(sbc(q->capabilities,c))return 0;
    cp(q->configuration,c,sizeof(c));
    return 1;
}

static void next_endpoint(struct bt_avdtp *q)
{
    if(!q->remote_endpoints) {
        (void)fail(q,BT_AVDTP_REMOTE);
        return;
    }
    const unsigned id=(unsigned)__builtin_ctzll(q->remote_endpoints);
    q->remote_endpoints&=~(UINT64_C(1)<<id);
    q->remote_seid=(uint8_t)id;
    q->source_phase=SOURCE_CAPABILITIES;
}

/* As in Zephyr, a control response must match both the AVDTP signal ID and
 * transaction label before it can clear the pending request. */
static void source_response(struct bt_avdtp *q,unsigned label,unsigned type,unsigned signal,const uint8_t *p,unsigned n)
{
    if(!q->request_by || q->label!=label || q->request!=signal)return;
    q->request_by=0;
    q->label=(q->label+1)&15;
    if(signal==GET_CAPABILITIES) {
        if(type==ACCEPT && choose_sbc(q,p,n))q->source_phase=SOURCE_CONFIGURE;
        else next_endpoint(q);
        return;
    }
    if(type!=ACCEPT) {
        if(signal==SET_CONFIGURATION)next_endpoint(q);
        else (void)fail(q,BT_AVDTP_REMOTE);
        return;
    }
    if(signal==DISCOVER) {
        if(n&1) {
            (void)fail(q,BT_AVDTP_PROTOCOL);
            return;
        }
        for(unsigned i=0;i<n;i+=2) {
            const unsigned seid=p[i]>>2;
            /* SEID and In Use in byte 0, media type and TSEP in byte 1. */
            if(seid && seid<=MAX_SEID && !(p[i]&2) && (p[i+1]&0xf8)==8)
                q->remote_endpoints|=UINT64_C(1)<<seid;
        }
        next_endpoint(q);
        return;
    }
    if(n) {
        (void)fail(q,BT_AVDTP_PROTOCOL);
        return;
    }
    switch(signal) {
    case SET_CONFIGURATION:
        q->stream=BT_AVDTP_CONFIGURED;
        q->int_seid=q->remote_seid;
        q->source_phase=SOURCE_OPEN;
        break;
    case OPEN:
        q->stream=BT_AVDTP_OPEN;
        q->source_phase=SOURCE_MEDIA;
        break;
    case START:
        q->stream=BT_AVDTP_STREAMING;
        q->source_phase=SOURCE_STREAM;
        q->source_setup_by=0;
        break;
    case CLOSE:
        q->stream=BT_AVDTP_CLOSING;
        q->source_phase=SOURCE_RELEASE;
        break;
    }
}

static int source_action(struct bt_avdtp *q)
{
    const struct bt_l2cap_channel *media=channel(q,q->media);
    uint8_t body[2+2+8];
    const uint8_t endpoint=(uint8_t)(q->remote_seid<<2);
    unsigned signal,length=1;
    body[0]=endpoint;
    switch(q->source_phase) {
    case SOURCE_DISCOVER:
        signal=DISCOVER;length=0;
        break;
    case SOURCE_CAPABILITIES:
        signal=GET_CAPABILITIES;
        break;
    case SOURCE_CONFIGURE: {
        signal=SET_CONFIGURATION;
        const uint8_t configuration[]={endpoint,BT_AVDTP_SEID<<2,1,0,7,6,0,0};
        cp(body,configuration,sizeof(configuration));
        cp(body+sizeof(configuration),q->configuration,4);
        length=sizeof(body);
        break;
    }
    case SOURCE_OPEN:
        signal=OPEN;
        break;
    case SOURCE_MEDIA:
        if(!media) {
            uint64_t id;
            int r=bt_l2cap_open(q->l2cap,q->link,BT_AVDTP_PSM,q->source_setup_by,&id);
            if(r<0)return fail(q,BT_AVDTP_LOWER);
            if(r==1)q->media=id;
            return 1;
        }
        if(media->state!=BT_L2CAP_OPEN)return 1;
        q->source_phase=SOURCE_START;
        signal=START;
        break;
    case SOURCE_CLOSE:
        signal=CLOSE;
        break;
    default:
        return 1;
    }
    reply(q,q->label,0,signal,body,length);
    q->request=(uint8_t)signal;
    q->request_by=q->deadline;
    const uint64_t limit=q->source_phase==SOURCE_CLOSE?q->close_deadline:q->source_setup_by;
    if(limit<q->request_by)q->request_by=limit;
    return 1;
}

static void signaling(struct bt_avdtp *q)
{
    const struct bt_l2cap_pdu *rx=0;
    for(unsigned i=0;i<BT_L2CAP_PDUS;++i){const struct bt_l2cap_pdu *p=&q->l2cap->rx[i];
        if(p->state==BT_L2CAP_RECEIVED && p->channel==q->signal && (!rx || p->serial<rx->serial))rx=p;}
    if(!rx)return;
    const uint8_t *p=rx->bytes+4;unsigned n=(unsigned)rx->length-4;
    /* These signaling transactions use single AVDTP packets. */
    if(n<2 || ((p[0]>>2)&3)){fail(q,BT_AVDTP_PROTOCOL);return;}
    if(!(p[0]&3) && !q->closing)command(q,p[0]>>4,p[1]&0x3f,p+2,n-2);
    else if((p[0]&3) && q->source)source_response(q,p[0]>>4,p[0]&3,p[1]&0x3f,p+2,n-2);
    if(bt_l2cap_release_receive(q->l2cap,rx->serial)!=1)fail(q,BT_AVDTP_LOWER);
}
/* SBC frame length from A2DP1.3 section 12.9 after matching every header
 * field to the configuration; zero for a mismatch. */
static unsigned frame(const struct bt_avdtp *q,const uint8_t *h,unsigned n)
{
    const uint8_t *c=q->configuration;
    if(n<4 || h[0]!=0x9c)return 0;
    unsigned f=h[1]>>6,b=(h[1]>>4)&3,mode=(h[1]>>2)&3,snr=(h[1]>>1)&1,s=h[1]&1,pool=h[2];
    if(!(c[0]&(0x80u>>f)) || !(c[1]&(0x80u>>b)) || !(c[0]&(8u>>mode)) || !(c[1]&(snr?2u:1u)) ||
       !(c[1]&(s?4u:8u)) || pool<c[2] || pool>c[3])return 0;
    unsigned blocks=4*(b+1),subbands=s?8:4,channels=mode?2:1;
    if(pool>(mode<2?16u:32u)*subbands)return 0;
    unsigned length=4+(4*subbands*channels)/8;
    if(mode<2)length+=(blocks*channels*pool+7)/8;
    else length+=((mode==3?subbands:0)+blocks*pool+7)/8;
    return length<=n?length:0;
}
static void media(struct bt_avdtp *q)
{
    const struct bt_l2cap_pdu *rx=0;
    for(unsigned i=0;q->media && i<BT_L2CAP_PDUS;++i){const struct bt_l2cap_pdu *p=&q->l2cap->rx[i];
        if(p->state==BT_L2CAP_RECEIVED && p->channel==q->media && (!rx || p->serial<rx->serial))rx=p;}
    if(!rx)return;
    if(q->source) {
        if(bt_l2cap_release_receive(q->l2cap,rx->serial)!=1)(void)fail(q,BT_AVDTP_LOWER);
        return;
    }
    const uint8_t *p=rx->bytes+4;unsigned n=(unsigned)rx->length-4,at=12,end=n,valid=0,frames=0;
    struct bt_avdtp_media *slot=0;uint16_t sequence=0;unsigned gap=0;
    for(unsigned i=0;i<q->slot_count;++i)if(!q->slots[i].published){slot=&q->slots[i];break;}
    if(q->stream==BT_AVDTP_STREAMING && !q->closing && n>=13 && (p[0]>>6)==2) {
        /* RTP: skip CSRCs and an extension, remove padding, then the media
         * payload header; fragmented SBC frames are not supported. */
        at+=4*(p[0]&15);sequence=(uint16_t)b16(p+2);
        if((p[0]&16) && at+4<=n)at+=4+4*b16(p+at+2);else if(p[0]&16)at=n;
        if((p[0]&32) && n && p[n-1] && p[n-1]<=n)end=n-p[n-1];else if(p[0]&32)end=0;
        gap=q->sequence_valid?(uint16_t)(sequence-q->sequence):0;
        if(at<end && !(p[at]&0x80) && (p[at]&15) && gap<0x8000) {
            frames=p[at++]&15;unsigned cursor=at;valid=1;
            for(unsigned i=0;i<frames && valid;++i){unsigned length=frame(q,p+cursor,end-cursor);
                if(!length)valid=0;cursor+=length;}
            if(cursor!=end || end-at>BT_AVDTP_PAYLOAD)valid=0;
        }
        if(!valid)++q->invalid;
        else if(q->receive) {
            const int published=SS_STACK_LOAD(bt_avdtp.receive, q->receive)(q->context,p+at,end-at,frames,gap);
            if(published<0){(void)fail(q,BT_AVDTP_LOWER);return;}
            if(!published){++q->dropped;valid=0;}
        } else if(!slot){++q->dropped;valid=0;}
    }
    if(valid) {
        if(slot) {
            *slot=(struct bt_avdtp_media){.serial=q->next_serial++,.pdu=rx->serial,.timestamp=b32(p+4),.sequence=sequence,
                .frames=frames,.length=end-at,.gap=gap,.published=1};
            cp(slot->bytes,p+at,end-at);
        }
        q->gaps+=gap;q->sequence=(uint16_t)(sequence+1);q->sequence_valid=1;
    }
    if(bt_l2cap_release_receive(q->l2cap,rx->serial)!=1)fail(q,BT_AVDTP_LOWER);
}
/* Confirmed closure releases a channel after its received PDUs. */
static int release(struct bt_avdtp *q,uint64_t identity)
{
    for(unsigned i=0;i<BT_L2CAP_PDUS;++i)if(q->l2cap->rx[i].state==BT_L2CAP_RECEIVED && q->l2cap->rx[i].channel==identity &&
        bt_l2cap_release_receive(q->l2cap,q->l2cap->rx[i].serial)!=1)return fail(q,BT_AVDTP_LOWER);
    int r=bt_l2cap_release_channel(q->l2cap,identity);return r<0?fail(q,BT_AVDTP_LOWER):r;
}
static int maintain(struct bt_avdtp *q)
{
    uint64_t now=q->l2cap->acl->hci->transport.now;
    struct bt_l2cap_channel *s=channel(q,q->signal),*m=channel(q,q->media);
    if((q->signal && (!s || s->link!=q->link || s->psm!=BT_AVDTP_PSM)) ||
       (q->media && (!m || m->link!=q->link || m->psm!=BT_AVDTP_PSM)))return fail(q,BT_AVDTP_IDENTITY);
    if((s && s->state==BT_L2CAP_QUARANTINED) || (m && m->state==BT_L2CAP_QUARANTINED))return fail(q,BT_AVDTP_LOWER);
    if(q->tx_serial) {
        const struct bt_l2cap_pdu *p=0;
        const struct bt_l2cap_pdu *tx=bt_l2cap_tx_pdus_const(q->l2cap);
        const unsigned tx_count=bt_l2cap_tx_count(q->l2cap);
        for(unsigned i=0;i<tx_count;++i)if(tx[i].state!=BT_L2CAP_FREE && tx[i].serial==q->tx_serial)p=&tx[i];
        if(!p || p->channel!=q->signal)return fail(q,BT_AVDTP_IDENTITY);
        /* A response on a confirmed closed channel ends without delivery. */
        if(p->state==BT_L2CAP_FAILED && !(s->state==BT_L2CAP_CLOSED && !p->leases))return fail(q,BT_AVDTP_LOWER);
        if(p->state==BT_L2CAP_COMPLETED || p->state==BT_L2CAP_FAILED) {
            if(bt_l2cap_release_result(q->l2cap,p->serial)!=1)return fail(q,BT_AVDTP_LOWER);q->tx_serial=0;}
    }
    if(s && s->state==BT_L2CAP_CLOSED) {
        q->response_length=0;
        q->source_setup_by=q->request_by=0;
    }
    if((q->tx_serial || q->response_length) && now>=q->deadline)return fail(q,BT_AVDTP_EXPIRED);
    if((q->request_by && now>=q->request_by) || (q->source_setup_by && now>=q->source_setup_by))
        return fail(q,BT_AVDTP_EXPIRED);
    if(q->source && m) {
        /* The L2CAP TX pool already retains each pipelined media packet. */
        const struct bt_l2cap_pdu *tx=bt_l2cap_tx_pdus_const(q->l2cap);
        const unsigned tx_count=bt_l2cap_tx_count(q->l2cap);
        for(unsigned i=0;i<tx_count;++i) {
            const struct bt_l2cap_pdu *p=&tx[i];
            if(p->channel!=q->media)continue;
            if(p->state==BT_L2CAP_FAILED && (m->state!=BT_L2CAP_CLOSED || p->leases))
                return fail(q,BT_AVDTP_LOWER);
            if(p->state==BT_L2CAP_COMPLETED || p->state==BT_L2CAP_FAILED) {
                const unsigned completed=p->state==BT_L2CAP_COMPLETED;
                if(bt_l2cap_release_result(q->l2cap,p->serial)!=1)return fail(q,BT_AVDTP_LOWER);
                q->media_retired+=completed;
            }
        }
    }
    if(m && m->state==BT_L2CAP_CLOSED) {
        int r=release(q,q->media);if(r<0)return -1;
        if(r==1){q->media=0;m=0;idle(q);}
    }
    /* Signaling closure by the peer, or local close, ends the stream. */
    const unsigned ending=(q->closing && (!q->source || q->source_phase==SOURCE_RELEASE)) ||
        (s && s->state==BT_L2CAP_CLOSED);
    if(ending && !q->close_deadline)q->close_deadline=a733_deadline_after_saturating(now,q->response_us);
    if(q->close_deadline && now>=q->close_deadline && (q->signal || q->media))return fail(q,BT_AVDTP_EXPIRED);
    if(ending && m && m->state==BT_L2CAP_OPEN && bt_l2cap_close(q->l2cap,q->media,q->close_deadline)<0)return fail(q,BT_AVDTP_LOWER);
    if(ending && !m && s && s->state==BT_L2CAP_OPEN && !q->tx_serial && bt_l2cap_close(q->l2cap,q->signal,q->close_deadline)<0)return fail(q,BT_AVDTP_LOWER);
    if(!m && s && s->state==BT_L2CAP_CLOSED && !q->tx_serial) {
        int r=release(q,q->signal);if(r<0)return -1;
        if(r==1){
            q->signal=q->link=q->remote_endpoints=0;
            q->source_phase=SOURCE_IDLE;
            idle(q);
            if(!q->closing)q->close_deadline=0;
        }
    }
    return 1;
}
int bt_avdtp_pump(struct bt_avdtp *q)
{
    if(!q || !q->initialized || q->error)return -1;
    if(q->l2cap->state!=BT_L2CAP_ACTIVE || !disjoint(q))return fail(q,BT_AVDTP_LOWER);
    if(maintain(q)!=1)return -1;
    /* Held channels recheck the actual link security before any command,
     * response or media publication. Local closure accepts neither. */
    if((q->signal || q->media) && (!q->closing || q->source_phase==SOURCE_CLOSE) &&
       SS_STACK_LOAD(bt_avdtp.policy, q->policy)(q->context,q->link,BT_AVDTP_PSM,q->incoming)!=1)return fail(q,BT_AVDTP_SECURITY);
    const struct bt_l2cap_channel *s=channel(q,q->signal);
    if(s && s->state==BT_L2CAP_OPEN && !q->tx_serial && !q->response_length) {
        signaling(q);
        if(!q->error && q->source && !q->response_length && !q->request_by && source_action(q)!=1)
            return -1;
    }
    if(!q->error && q->response_length && !q->tx_serial && s && s->state==BT_L2CAP_OPEN) {
        /* Accepted lower bytes keep the independent ERTX transport bound,
         * so the response deadline expires here before lower ownership. */
        uint64_t serial=0,transport=a733_deadline_after_saturating(q->l2cap->acl->hci->transport.now,q->l2cap->ertx_us);
        int r=bt_l2cap_send(q->l2cap,q->signal,q->response,q->response_length,transport,&serial);
        if(r<0)return fail(q,BT_AVDTP_LOWER);
        if(r==1){q->tx_serial=serial;q->response_length=0;}
    }
    if(!q->error)media(q);
    if(q->error)return -1;
    return q->closing && !q->signal && !q->media ? 0 : 1;
}
int bt_avdtp_step(struct bt_avdtp *q,unsigned budget,uint64_t bound)
{
    if(!q || !q->initialized || q->error)return -1;
    if(q->l2cap->state!=BT_L2CAP_ACTIVE || !disjoint(q) || bt_l2cap_step(q->l2cap,budget,bound)!=1)
        return fail(q,BT_AVDTP_LOWER);
    return bt_avdtp_pump(q);
}
uint64_t bt_avdtp_deadline(const struct bt_avdtp *q,uint64_t until)
{
    if(!q || q->error || !q->signal)return until;
    if(q->close_deadline && q->close_deadline<until)until=q->close_deadline;
    if(q->source_setup_by && q->source_setup_by<until)until=q->source_setup_by;
    if(q->request_by && q->request_by<until)until=q->request_by;
    if((q->response_length || q->tx_serial) && q->deadline<until)until=q->deadline;
    return until;
}
size_t bt_avdtp_media_mtu(const struct bt_avdtp *q)
{
    if(!q || !q->initialized || !q->source || q->stream!=BT_AVDTP_STREAMING || q->closing || q->error)return 0;
    const struct bt_l2cap_channel *c=channel(q,q->media);
    if(!c || c->state!=BT_L2CAP_OPEN || c->link!=q->link || c->psm!=BT_AVDTP_PSM)return 0;
    return c->remote_mtu<BT_L2CAP_MTU?c->remote_mtu:BT_L2CAP_MTU;
}
int bt_avdtp_send(struct bt_avdtp *q,uint8_t *packet,size_t bytes,uint64_t deadline)
{
    const size_t mtu=bt_avdtp_media_mtu(q);
    if(!mtu || bytes<=BT_AVDTP_SBC_HEADER || bytes>mtu || !packet || deadline<=q->l2cap->acl->hci->transport.now ||
       !bt_range_disjoint(q,sizeof(*q),packet,bytes) ||
       !bt_l2cap_storage_disjoint(q->l2cap,packet,bytes) ||
       !bt_acl_lower_disjoint(q->l2cap->acl,packet,bytes))return -1;
    if(SS_STACK_LOAD(bt_avdtp.policy, q->policy)(q->context,q->link,BT_AVDTP_PSM,q->incoming)!=1)return fail(q,BT_AVDTP_SECURITY);
    unsigned frames=0;
    uint32_t samples=0;
    for(unsigned i=BT_AVDTP_SBC_HEADER;i<bytes;) {
        const unsigned length=frame(q,packet+i,(unsigned)bytes-i);
        if(!length || ++frames>15)return -1;
        const uint8_t geometry=packet[i+1];
        samples+=4*(1+((geometry>>4)&3))*(geometry&1?8:4);
        i+=length;
    }
    packet[0]=0x80;
    packet[1]=0x60;
    p16(packet+2,q->rtp.sequence);
    p32(packet+4,q->rtp.timestamp);
    p32(packet+8,q->rtp.ssrc);
    packet[12]=(uint8_t)frames;
    uint64_t serial;
    const int result=bt_l2cap_send(q->l2cap,q->media,packet,bytes,deadline,&serial);
    if(result==1) {
        ++q->rtp.sequence;
        q->rtp.timestamp+=samples;
    }
    return result;
}
const struct bt_avdtp_media *bt_avdtp_media(const struct bt_avdtp *q)
{
    const struct bt_avdtp_media *m=0;
    for(unsigned i=0;q && q->initialized && i<q->slot_count;++i)if(q->slots[i].published && (!m || q->slots[i].serial<m->serial))m=&q->slots[i];
    return m;
}
int bt_avdtp_release_media(struct bt_avdtp *q,uint64_t serial)
{
    for(unsigned i=0;q && q->initialized && serial && i<q->slot_count;++i)
        if(q->slots[i].published && q->slots[i].serial==serial){q->slots[i].published=0;return 1;}
    return -1;
}
int bt_avdtp_close(struct bt_avdtp *q,uint64_t bound)
{
    if(!q || !q->initialized || q->error || q->closing || bound<=q->l2cap->acl->hci->transport.now)return -1;
    q->closing=1;
    q->close_deadline=bound;
    q->response_length=0;
    q->source_setup_by=q->request_by=0;
    /* A stream closes by its own command only while the signalling channel can carry it. */
    const struct bt_l2cap_channel *s=channel(q,q->signal);
    q->source_phase=q->source && s && s->state==BT_L2CAP_OPEN && (q->stream==BT_AVDTP_OPEN || q->stream==BT_AVDTP_STREAMING)
        ?SOURCE_CLOSE:SOURCE_RELEASE;
    return 1;
}
