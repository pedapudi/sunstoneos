/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2013 Jens Kuske <jenskuske@gmail.com>
 * Copyright (c) 2018 Bootlin */
/* Bounded operation adapted from Linux Cedrus70dd4ee72eb2d5793c62e71c14e3aba78e5a4e56
 * cedrus_h264.c (Jens Kuske/Bootlin), and checked against pinned A733 instructions.
 * Source/license identities are recorded in drivers/video/h264-sources.json. */
#include "a733_video_h264.h"
#include "a733_range.h"
#include <string.h>
/* Syntax adaptation from H6-CedarC h264_nalu.c, revision recorded in
 * drivers/video/h264-sources.json (GNU Lesser General Public License version2).
 * Copyright (c) 2007-2020 Allwinnertech Co., Ltd.
 * This software is licensed under the terms of the GNU Lesser General Public
 * License version2, as published by the Free Software Foundation, and may be
 * copied, distributed, and modified under those terms. CedarC is distributed
 * in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even
 * the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU Lesser General Public License for more details.
 * Register packing follows GPL Cedrus cedrus_set_params and A733 trace. */
struct bits { const uint8_t *p; size_t n, bit; int bad; };
static uint32_t get(struct bits *b,unsigned n)
{
    uint32_t v=0;
    if(n>32||b->bit>b->n*8||n>b->n*8-b->bit){b->bad=1;return 0;}
    while(n--){v=(v<<1)|((b->p[b->bit/8]>>(7-b->bit%8))&1);++b->bit;}
    return v;
}
static uint32_t ue(struct bits *b)
{
    unsigned n=0;
    while(!b->bad&&!get(b,1))if(++n>30){b->bad=1;return 0;}
    if(b->bad)return 0;
    return ((UINT32_C(1)<<n)-1)+get(b,n);
}
static int32_t se(struct bits *b)
{uint32_t v=ue(b);return (v&1)?(int32_t)(v/2+1):-(int32_t)(v/2);}
static int trailing(struct bits *b)
{
    if(get(b,1)!=1)return 0;
    while(b->bit%8)if(get(b,1))return 0;
    return !b->bad&&b->bit==b->n*8;
}
static int vui(struct bits *b)
{
    if(get(b,1)){
        uint32_t aspect=get(b,8);
        if(aspect==255){if(!get(b,16)||!get(b,16))return 0;}
        else if(aspect>16)return 0;
    }
    if(get(b,1))get(b,1);
    if(get(b,1)){get(b,3);get(b,1);if(get(b,1)){get(b,8);get(b,8);get(b,8);}}
    if(get(b,1)){if(ue(b)>5||ue(b)>5)return 0;}
    if(get(b,1)){if(!get(b,32)||!get(b,32))return 0;get(b,1);}
    /* The service has no HRD timing consumer. */
    if(get(b,1)||get(b,1))return 0;
    get(b,1);
    if(get(b,1)){
        get(b,1);
        if(ue(b)>16||ue(b)>16||ue(b)>16||ue(b)>16||ue(b)>1||ue(b)>1)return 0;
    }
    return !b->bad;
}
/* Unescape and validate each complete NAL before reading syntax. The buffer is
 * bounded by the padded input allocation; never append or scan past its end. */
static int rbsp(const uint8_t *p,size_t n,uint8_t *out,size_t capacity,size_t *count)
{
    size_t used=0;unsigned zeros=0;
    for(size_t i=0;i<n;++i){
        uint8_t v=p[i];
        if(zeros==2){
            if(v==3){if(i+1==n||p[i+1]>3)return 0;zeros=0;continue;}
            if(v<3)return 0;
        }
        if(used<capacity)out[used]=v;
        ++used;zeros=v==0?zeros+1:0;
    }
    *count=used<capacity?used:capacity;return used!=0;
}
static size_t startcode(const uint8_t *p,size_t n,size_t at)
{
    if(n-at>=4&&!p[at]&&!p[at+1]&&!p[at+2]&&p[at+3]==1)return 4;
    if(n-at>=3&&!p[at]&&!p[at+1]&&p[at+2]==1)return 3;
    return 0;
}
/* The A733 uses internal deblock and prediction SRAM through 1920.
 * Keep coded rows for prediction. Only the CPU output removes the crop.
 * CedarC H264MallocFrmBuffer rounds each field of MV pairs to 1 KiB.
 * Cedrus needs 18 pages plus 128 bytes per row of picture scratch. */
static uint32_t page(uint32_t n){return (n+4095)&~4095u;}
static int layout(struct a733_h264_job *job,uint32_t sizes[A733_H264_BUFFERS])
{
    const struct a733_h264_config *c=&job->config;
    if(!c->width||c->width>1920||!c->height||c->height>1088||((c->width|c->height)&15))return 0;
    job->stride=(c->width+31)&~31u;
    uint32_t y=job->stride*c->height;
    /* Reserve a power-of-two VLD slot for one uncompressed YU12 frame.
     * Keep its page-rounded extent stable across subsequent calls. */
    uint32_t input=4096;
    while(input<y+y/2)input*=2;
    job->mv_field=((c->width/16)*((c->height+31)/32)*32+1023)&~1023u;
    sizes[A733_H264_INPUT]=input;
    sizes[A733_H264_Y]=2*page(y);
    sizes[A733_H264_C]=2*page(y/2);
    /* Keep the Cedrus scratch minimum and the trailing page used at Full HD. */
    uint32_t scratch=18*4096+128*c->height;
    sizes[A733_H264_PICTURE_INFO]=page(scratch<130*1024?130*1024:scratch)+4096;
    sizes[A733_H264_MV]=2*page(2*job->mv_field);
    sizes[A733_H264_NEIGHBOR]=0xc000;
    return 1;
}
static int sps(struct bits *b,struct a733_h264_config *c)
{
    c->profile=get(b,8);
    if((c->profile!=66&&c->profile!=100)||(get(b,8)&3))return 0;
    c->level=get(b,8);if(!c->level||c->level>51)return 0;
    c->sid=ue(b);if(c->sid>31)return 0;
    /* High profile as produced by VE1: 8-bit 4:2:0, no bypass or scaling lists. */
    if(c->profile==100&&(ue(b)!=1||ue(b)||ue(b)||get(b,1)||get(b,1)))return 0;
    c->frame_bits=ue(b)+4;if(c->frame_bits>16)return 0;
    uint32_t poc=ue(b);
    if(!poc){c->poc_bits=ue(b)+4;if(c->poc_bits>16)return 0;}
    else if(poc!=2)return 0;
    c->refs=ue(b);if(c->refs>1||get(b,1))return 0;
    uint32_t w=ue(b),h=ue(b);
    if(w>=120||h>=68||get(b,1)!=1)return 0;
    c->width=(w+1)*16;c->height=(h+1)*16;
    c->sps=0xc0000|(get(b,1)<<16)|(w<<8)|h;
    uint32_t right=0,bottom=0;
    if(get(b,1)){
        c->crop_left=ue(b)*2;right=ue(b)*2;c->crop_top=ue(b)*2;bottom=ue(b)*2;
        if(c->crop_left>=c->width||right>=c->width-c->crop_left||
           c->crop_top>=c->height||bottom>=c->height-c->crop_top)return 0;
    }
    c->visible_width=c->width-c->crop_left-right;
    c->visible_height=c->height-c->crop_top-bottom;
    if(get(b,1)&&!vui(b))return 0;
    return trailing(b);
}
static int pps(struct bits *b,struct a733_h264_config *c)
{
    c->pid=ue(b);
    /* CAVLC, no slice groups, one default reference, no weighting. */
    if(c->pid>255||ue(b)!=c->sid||get(b,2)||ue(b)||ue(b)||ue(b)||get(b,3))return 0;
    c->init_qp=se(b);int32_t qs=se(b);c->chroma=se(b);
    if(c->init_qp < -26||c->init_qp>25||qs < -26||qs>25||c->chroma < -12||c->chroma>12)return 0;
    c->deblock=get(b,1);c->pps=get(b,1)<<1;
    if(get(b,1))return 0;
    if(c->profile==100){
        c->pps|=get(b,1); /* AVC_PPS bit 0 enables the 8x8 transform. */
        if(get(b,1)||se(b)!=c->chroma)return 0;
    }
    return trailing(b);
}
static int slice(struct bits *b,const struct a733_h264_config *c,
                 const struct a733_h264_picture *prev,struct a733_h264_picture *p)
{
    if(ue(b))return 0;
    uint32_t type=ue(b);
    if((p->idr?(type!=2&&type!=7):(type!=0&&type!=5))||ue(b)!=c->pid)return 0;
    p->frame_num=get(b,c->frame_bits);
    if(p->idr){
        if(p->frame_num||ue(b)>65535)return 0;
        p->poc=0;
    }else{
        /* With no gaps and one short-term reference, frame_num wraps
         * independently of the reference slot and the picture order count. */
        if(!prev||!c->refs||p->frame_num!=((prev->frame_num+1)&((1u<<c->frame_bits)-1)))return 0;
        p->slot=prev->slot^1;
        p->poc=prev->poc+2;
    }
    if(c->poc_bits&&get(b,c->poc_bits)!=(p->poc&((1u<<c->poc_bits)-1)))return 0;
    uint32_t override=0;
    if(!p->idr){
        override=get(b,1);if(override&&ue(b))return 0;
        if(get(b,1)||get(b,1))return 0; /* no list modification or adaptive marking */
    }else{get(b,1);if(get(b,1))return 0;}
    int32_t q=26+c->init_qp+se(b);
    if(q<0||q>51)return 0;
    uint32_t disable=0;int32_t alpha=0,beta=0;
    if(c->deblock){
        disable=ue(b);if(disable>2)return 0;
        if(disable!=1){alpha=se(b);beta=se(b);if(alpha < -6||alpha>6||beta < -6||beta>6)return 0;}
    }
    if(b->bad||b->bit>=b->n*8)return 0;
    p->header_bits=(uint32_t)b->bit+8;
    p->shs=0x1020|(p->idr?0x200:0);
    p->shs2=(override<<12)|(disable<<8)|(((uint32_t)alpha&15)<<4)|((uint32_t)beta&15);
    uint32_t chroma=(uint32_t)c->chroma&63;
    p->qp=0x1000000|(chroma<<16)|(chroma<<8)|(uint32_t)q;
    return 1;
}
int a733_h264_parse(struct a733_h264_job *job,const uint8_t *p,size_t n,
                    const struct a733_h264_run *previous,uint32_t sizes[A733_H264_BUFFERS])
{
    if(!job||!p||!n||n>UINT32_MAX||!sizes)return 0;
    *job=(struct a733_h264_job){.input=p,.input_bytes=n};
    const struct a733_h264_picture *prev=NULL;
    if(previous&&previous->state==A733_H264_COPIED){
        prev=&previous->job.pictures[previous->picture_index];
        job->config=previous->job.config;
        job->previous_poc=prev->poc;
    }
    struct a733_h264_config config={0};
    uint8_t unescaped[4096];
    unsigned stage=0;
    for(size_t at=0;at<n;){
        size_t prefix=startcode(p,n,at);if(!prefix)return 0;
        size_t begin=at+prefix,end=begin;
        while(end<n&&!startcode(p,n,end))++end;
        size_t finish=end;while(finish>begin&&!p[finish-1])--finish;
        if(finish-begin<2||(p[begin]&0x80))return 0;
        unsigned type=p[begin]&31,ref=(p[begin]>>5)&3;
        size_t bytes;
        if(finish-begin>((type==1||type==5)?A733_H264_MAX_SLICE:sizeof(unescaped))||
           !rbsp(p+begin+1,finish-begin-1,unescaped,sizeof(unescaped),&bytes))return 0;
        struct bits b={unescaped,bytes,0,0};
        if(type==6){if(ref)return 0;}
        else if(type==9&&!stage){get(&b,3);if(ref||!trailing(&b))return 0;}
        else if(type==7&&!stage){
            config=(struct a733_h264_config){0};
            if(!ref||!sps(&b,&config))return 0;
            stage=1;
        }else if(type==8&&stage==1){
            if(!ref||!pps(&b,&config))return 0;
            stage=2;
        }else if((type==5||type==1)&&stage!=1){
            if(job->count>=A733_H264_PICTURES||!ref)return 0;
            if(!job->count){
                job->continuation=type==1;
                if(type==5&&stage==2)job->config=config;
                else if(!prev)return 0;
                if(!layout(job,sizes))return 0;
            }
            if(stage==2&&memcmp(&job->config,&config,sizeof(config)))return 0;
            if(finish-begin>sizes[A733_H264_INPUT])return 0;
            struct a733_h264_picture *pic=&job->pictures[job->count++];
            pic->idr=type==5;pic->slice_offset=begin;pic->slice_bytes=finish-begin;
            if(!slice(&b,&job->config,prev,pic))return 0;
            prev=pic;stage=0;
        }else return 0;
        at=end;
    }
    return !stage&&job->count;
}
static int fail(struct a733_h264_run *r){r->state=A733_H264_FAULT;return -1;}
static int live(struct a733_h264_run *r)
{
    uint64_t now;
    if(r->ops.now_us(r->context,&now)!=1||!a733_deadline_admit(now,&r->last_now,r->deadline))return fail(r);
    return 1;
}
static int read_reg(struct a733_h264_run *r,uint32_t off,uint32_t *out)
{return live(r)==1&&r->ops.read(r->context,r->token,off,out,r->deadline)==1&&live(r)==1?1:fail(r);}
static int write_reg(struct a733_h264_run *r,uint32_t off,uint32_t value)
{return live(r)==1&&r->ops.write(r->context,r->token,off,value,r->deadline)==1&&live(r)==1?1:fail(r);}
int a733_h264_begin(struct a733_h264_run *r,const struct a733_h264_ops *o,void *v,
                    const struct a733_h264_job *j,uint64_t d)
{
    if(!r||r->state!=A733_H264_NEW||!o||!j||!j->input||!d||!o->now_us||
       !j->count||j->count>A733_H264_PICTURES||!o->acquire||!o->prepare||!o->read||!o->write||!o->copied)return 0;
    *r=(struct a733_h264_run){.ops=*o,.job=*j,.context=v,.deadline=d};
    uint32_t capacity[A733_H264_BUFFERS];
    if(!layout(&r->job,capacity))return 0;
    for(unsigned i=0;i<j->count;++i){
        const struct a733_h264_picture *p=&j->pictures[i];
        if(p->slot>1||!p->slice_bytes||p->slice_bytes>capacity[A733_H264_INPUT]||
           p->slice_offset>j->input_bytes||p->slice_bytes>j->input_bytes-p->slice_offset)return 0;
    }
    for(unsigned i=0;i<A733_H264_BUFFERS;++i){
        const struct a733_h264_span *s=&j->buffers[i];
        if(!s->iova||(s->iova&4095)||s->bytes!=capacity[i]||
           s->iova>UINT64_C(0x100000000)-s->bytes||
           (i==A733_H264_NEIGHBOR&&(s->iova&16383)))return 0;
        for(unsigned k=0;k<i;++k)if(s->iova<j->buffers[k].iova+j->buffers[k].bytes&&
            j->buffers[k].iova<s->iova+s->bytes)return 0;
    }
    r->state=A733_H264_ACQUIRE;
    return 1;
}
int a733_h264_next(struct a733_h264_run *r)
{
    if(!r||r->state!=A733_H264_COPIED||r->picture_index+1>=r->job.count||live(r)!=1)return 0;
    ++r->picture_index;
    r->index=r->flushed=r->flush_bits=0;
    r->state=A733_H264_CHECK;
    return 1;
}
/* Program provenance: SPS/PPS/SHS/QP/VLD and frameSRAM match the preserved
 * libawh264 instruction trace. Initial full frame-list clearing, primary-only
 * buffers and offset0/INIT/FLUSH come from Cedrus. SDROT_CTRL0 disables scaling;
 * no secondary-output addresses or scaling triggers are programmed.
 */
static int program(struct a733_h264_run *r)
{
    const struct a733_h264_job *j=&r->job;
    const struct a733_h264_span *s=j->buffers;
    const struct a733_h264_picture *p=&j->pictures[r->picture_index];
    uint32_t off,value,n=r->index,slot=p->slot;
    uint32_t input=(uint32_t)s[A733_H264_INPUT].iova;
    static const uint32_t offsets[]={0xec,0xc4,0xc8,0x250,0x254,0x240,0x22c,0x260,
        0x24c,0x200,0x204,0x208,0x20c,0x21c,0x220,0x234,0x238,0x23c,0x230,0x2e0};
    uint32_t values[]={r->format,j->stride*j->config.height/4,((j->stride/2)<<16)|j->stride,
        (uint32_t)s[A733_H264_PICTURE_INFO].iova,
        (uint32_t)s[A733_H264_NEIGHBOR].iova,0,0,0,slot,
        j->config.sps,j->config.pps,p->shs,p->shs2,
        p->qp,0x407,0,p->slice_bytes*8,input+(uint32_t)s[A733_H264_INPUT].bytes-1,
        (input&0x0ffffff0)|(input>>28)|0x70000000,0x400};
    unsigned count=sizeof(offsets)/sizeof(offsets[0]);
    if(n<count){off=offsets[n];value=values[n];}
    else if((n-=count)<18*8){
        /* Cedrus framebuffer SRAM layout. Each picture keeps independent DMA
         * extents for the entire stream, including both MV fields. */
        unsigned frame=n/8,field=n%8;off=0x2e4;value=0;
        if(frame==slot||(!p->idr&&frame==(slot^1))){
            if(field<2)value=frame==slot?p->poc:(r->picture_index?j->pictures[r->picture_index-1].poc:j->previous_poc);
            if(field>=3&&field<=6){
                unsigned i=field==3?A733_H264_Y:field==4?A733_H264_C:A733_H264_MV;
                value=(uint32_t)(s[i].iova+frame*(s[i].bytes/2))+(field==6?j->mv_field:0);
            }
        }
    }else{
        n-=18*8;
        /* List0 holds only the preceding progressive reference. */
        if(n>8)return 0;
        off=n?0x2e4:0x2e0;value=n?((!p->idr&&n==1)?(slot^1)*2:0):0x640;
    }
    if(write_reg(r,off,value)!=1)return -1;
    ++r->index;return 1;
}
int a733_h264_poll(struct a733_h264_run *r)
{
    if(!r||r->state==A733_H264_NEW)return -1;
    if(r->state==A733_H264_FAULT)return -1;
    if(r->state==A733_H264_COPIED)return 1;
    if(live(r)!=1)return -1;
    int result;uint32_t value;
    switch(r->state){
    case A733_H264_ACQUIRE:{
        uint64_t previous=r->token;
        result=r->ops.acquire(r->context,&r->job,r->deadline,&r->token);
        if(!r->token||(previous&&previous!=r->token)||(result!=0&&result!=1)||live(r)!=1)return fail(r);
        if(result)r->state=A733_H264_IDENTIFY;
        break;}
    case A733_H264_IDENTIFY:
        if(read_reg(r,r->index==0?0xf0:r->index==1?0xe0:0xe4,&value)!=1)return -1;
        if(!r->index&&value&&value!=0x16670040)return fail(r);
        if(r->index==1)r->identity_high=value&0xfffff;
        if(++r->index==3){
            r->version=((uint64_t)r->identity_high<<32)|(value&0xfffff);
            if(r->version!=UINT64_C(0x3332100021321)&&r->version!=UINT64_C(0x3331000021320)&&
               r->version!=UINT64_C(0x3052000012011))return fail(r);
            r->state=A733_H264_PREPARE;r->index=0;
        }break;
    case A733_H264_PREPARE:
        result=r->ops.prepare(r->context,r->token,&r->job,r->deadline);
        if((result!=0&&result!=1)||live(r)!=1)return fail(r);
        if(result)r->state=A733_H264_CHECK;
        break;
    case A733_H264_CHECK:{
        static const uint32_t offsets[]={0,0x1c,0xb0,0xec,0x228,0x5c,0x804};
        if(read_reg(r,offsets[r->index],&value)!=1)return -1;
        if((r->index==0&&(value&0x2c00101f)!=1)||
           (r->index==1&&(value&0x100))||(r->index==2&&(value&0x80000000))||
           (r->index==4&&(value&(A733_H264_BUSY_MASK|15)))||
           (r->index==5&&(value&0x10))||(r->index==6&&(value&0x11)))return fail(r);
        if(r->index==3)r->format=(value&~0x77u)|0x20;
        if(++r->index==7){r->index=0;r->state=A733_H264_PROGRAM;}break;}
    case A733_H264_PROGRAM:
        result=program(r);if(result<0)return -1;
        if(!result)r->state=A733_H264_INIT;
        break;
    case A733_H264_INIT:
        if(write_reg(r,0x224,7)!=1)return -1;
        r->state=A733_H264_FLUSH;break;
    case A733_H264_FLUSH:
        r->flush_bits=r->job.pictures[r->picture_index].header_bits-r->flushed;
        if(r->flush_bits>32)r->flush_bits=32;
        if(write_reg(r,0x224,(r->flush_bits<<8)|3)!=1)return -1;
        r->state=A733_H264_HEADER_WAIT;break;
    case A733_H264_HEADER_WAIT:
        if(read_reg(r,0x228,&value)!=1)return -1;
        if(value&0xe)return fail(r);
        if(!(value&0x100)){
            r->flushed+=r->flush_bits;
            r->state=r->flushed==r->job.pictures[r->picture_index].header_bits?A733_H264_TRIGGER:A733_H264_FLUSH;
        }
        break;
    case A733_H264_TRIGGER:
        if(write_reg(r,0x224,8)!=1)return -1;
        r->state=A733_H264_WAIT;break;
    case A733_H264_WAIT:
        if(read_reg(r,0x228,&r->status)!=1)return -1;
        if(r->status&0xe)return fail(r);
        if((r->status&1)&&!(r->status&A733_H264_BUSY_MASK))r->state=A733_H264_MB_COUNT;
        break;
    case A733_H264_MB_COUNT:
        if(read_reg(r,0x22c,&value)!=1)return -1;
        if(value!=(r->job.config.width/16)*(r->job.config.height/16))return fail(r);
        r->state=A733_H264_DISABLE;break;
    case A733_H264_DISABLE:
        if(write_reg(r,0x220,0x400)!=1)return -1;
        r->state=A733_H264_ACK;break;
    case A733_H264_ACK:
        if(write_reg(r,0x228,r->status&7)!=1)return -1;
        r->state=A733_H264_COPY;break;
    case A733_H264_COPY:
        result=r->ops.copied(r->context,r->token,r->deadline);
        if((result!=0&&result!=1)||live(r)!=1)return fail(r);
        if(result){r->state=A733_H264_COPIED;return 1;}
        break;
    default:return fail(r);
    }
    return 0;
}
