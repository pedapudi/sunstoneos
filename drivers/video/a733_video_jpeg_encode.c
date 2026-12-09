/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "a733_video_jpeg_encode.h"
#include "a733_range.h"
#include <string.h>
/* Register values follow the pinned A733 JpegEncEncode/ENCPP instruction trace,
 * not the similarly named decoder block. All offsets are relative to ENC VE
 * resource0x01c10000: TOP800, ENCPP a00, JPEG b00. See sources.json. */
static int fail(struct a733_jpeg_encode_run *s)
{s->state=A733_JPEG_ENCODE_FAULT;return -1;}
static int tick(struct a733_jpeg_encode_run *s)
{uint64_t n;if(s->ops.now_us(s->context,&n)!=1||!a733_deadline_admit(n,&s->last_now,s->deadline))return fail(s);return 1;}
static int rd(struct a733_jpeg_encode_run *s,uint32_t o,uint32_t *v)
{return s->ops.read(s->context,s->token,o,v,s->deadline)==1&&tick(s)==1?1:fail(s);}
static int wr(struct a733_jpeg_encode_run *s,uint32_t o,uint32_t v)
{return s->ops.write(s->context,s->token,o,v,s->deadline)==1&&tick(s)==1?1:fail(s);}
static int many(struct a733_jpeg_encode_run *s,const uint32_t (*pairs)[2],unsigned n)
{return s->ops.write_many(s->context,s->token,pairs,n,s->deadline)==1&&tick(s)==1?1:fail(s);}
static int valid(const struct a733_jpeg_encode_job *j)
{
    if(!j||!j->input||j->input_bytes!=A733_JPEG_ENCODE_RAW_BYTES||
       j->input_capacity<A733_JPEG_ENCODE_RAW_BYTES||(j->input_capacity&4095)||j->output_capacity<A733_JPEG_ENCODE_MIN_CAPACITY||
       j->output_capacity>A733_JPEG_ENCODE_CAPACITY||(j->output_capacity&4095)||
       !j->input_iova||!j->output_iova||(j->input_iova&4095)||(j->output_iova&4095)||
       j->input_iova>UINT32_MAX-j->input_capacity||j->output_iova>UINT32_MAX-j->output_capacity)return 0;
    return j->input_iova+j->input_capacity<=j->output_iova||j->output_iova+j->output_capacity<=j->input_iova;
}
static void programmed_job(const struct a733_jpeg_encode_job *,unsigned,uint32_t *,uint32_t *);
static void programmed(const struct a733_jpeg_encode_run *s,unsigned i,uint32_t *o,uint32_t *v)
{programmed_job(&s->job,i,o,v);}
void a733_jpeg_encode_frame_pairs(const struct a733_jpeg_encode_job *j,uint32_t pairs[A733_JPEG_ENCODE_FRAME_PAIRS][2])
{
    /* The programming words that carry the job (checks/video-encode-stream.py derives this set from two jobs) and the output
     * bit position, which the part advances through a picture and so must start each one afresh (board run
     * 1796820439367476694-a5bd70ae's successor: with it left out, pictures 1 to 3 came out 27,480, 40,906 and 54,332 bytes). */
    static const uint16_t job_words[]={0xa78,0xa7c,0xa80,0xb80,0xb84,0xb88,0xb8c};
    unsigned n=0;
    for(unsigned i=0;i<24;++i) {
        uint32_t o,v;
        programmed_job(j,i,&o,&v);
        for(unsigned k=0;k<sizeof(job_words)/sizeof(*job_words);++k)if(o==job_words[k]){pairs[n][0]=o;pairs[n][1]=v;++n;}
    }
    pairs[n][0]=0xb18;pairs[n][1]=0x10008;
}
size_t a733_jpeg_encode_file_bytes(uint32_t bits,uint32_t capacity)
{
    if(bits<=A733_JPEG_ENCODE_HEADER_BYTES*8||bits>(capacity-2)*8||bits%8)return 0;
    return bits/8+2;
}
int a733_jpeg_encode_begin(struct a733_jpeg_encode_run *s,const struct a733_jpeg_encode_ops *o,
    void *v,const struct a733_jpeg_encode_job *j,uint64_t d)
{
    if(!s||s->state!=A733_JPEG_ENCODE_NEW||!o||!o->now_us||!o->acquire||!o->prepare||
       !o->read||!o->write||!o->copied||!valid(j)||!d)return 0;
    *s=(struct a733_jpeg_encode_run){.job=*j,.ops=*o,.context=v,.deadline=d,.state=A733_JPEG_ENCODE_ACQUIRE};
    return tick(s)==1;
}
static void programmed_job(const struct a733_jpeg_encode_job *job,unsigned i,uint32_t *o,uint32_t *v)
{
    static const uint32_t pairs[][2]={
      {0xa00,0x0050003c},{0xa04,0x00280000},{0xa08,0x00020001},{0xa14,0x28},
      {0xa2c,0x003c0050},{0xa30,0},{0xa34,0},{0xa38,0x10001000},
      {0xa70,0},{0xa74,0},{0xa78,0},{0xa7c,0},{0xa80,0},{0xa84,0},{0xa88,0},
      {0xb18,0x10000},{0xb14,0xf},{0xb88,A733_JPEG_ENCODE_HEADER_BYTES*8},
      {0xb80,0},{0xb84,0},{0xb8c,0},
      {0xb04,0xc0720080},{0xb08,0xc0000000},{0xbe0,0}};
    *o=pairs[i][0];*v=pairs[i][1];
    if(*o==0xa78)*v=(uint32_t)job->input_iova;
    if(*o==0xa7c)*v=(uint32_t)job->input_iova+307200;
    if(*o==0xa80)*v=(uint32_t)job->input_iova+384000;
    if(*o==0xb80)*v=(uint32_t)(job->output_iova>>8);
    if(*o==0xb8c)*v=job->output_capacity*8;
    if(*o==0xb84)*v=(uint32_t)((job->output_iova+job->output_capacity-1)>>8);
}
int a733_jpeg_encode_poll(struct a733_jpeg_encode_run *s)
{
    if(!s||s->state==A733_JPEG_ENCODE_NEW||s->state==A733_JPEG_ENCODE_FAULT)return -1;
    if(s->state==A733_JPEG_ENCODE_COPIED)return 1;
    if(tick(s)!=1)return -1;
    int r;uint32_t o,v;uint64_t old;
    switch(s->state){
    case A733_JPEG_ENCODE_ACQUIRE:
        old=s->token;r=s->ops.acquire(s->context,&s->job,s->deadline,&s->token);
        if(tick(s)!=1||r<0||(r!=0&&r!=1)||!s->token||(old&&old!=s->token))return fail(s);
        if(r==1)s->state=A733_JPEG_ENCODE_PREPARE;break;
    case A733_JPEG_ENCODE_PREPARE:
        r=s->ops.prepare(s->context,s->token,&s->job,s->deadline);
        if(tick(s)!=1||r<0||(r!=0&&r!=1))return fail(s);
        if(r==1)s->state=A733_JPEG_ENCODE_RESET_READ;break;
    case A733_JPEG_ENCODE_RESET_READ:
        if(rd(s,0x804,&s->value)!=1)return -1;s->state=A733_JPEG_ENCODE_RESET_HIGH;break;
    case A733_JPEG_ENCODE_RESET_HIGH:
        if(wr(s,0x804,s->value|0x1000000)!=1)return -1;s->state=A733_JPEG_ENCODE_RESET_REREAD;break;
    case A733_JPEG_ENCODE_RESET_REREAD:
        if(rd(s,0x804,&s->value)!=1)return -1;s->state=A733_JPEG_ENCODE_RESET_LOW;break;
    case A733_JPEG_ENCODE_RESET_LOW:
        if(wr(s,0x804,s->value&~0x1000000u)!=1)return -1;s->state=A733_JPEG_ENCODE_ENABLE_READ;break;
    case A733_JPEG_ENCODE_ENABLE_READ:
        if(rd(s,0x800,&s->value)!=1)return -1;s->state=A733_JPEG_ENCODE_ENABLE6;break;
    case A733_JPEG_ENCODE_ENABLE6:
        if(wr(s,0x800,s->value|0x40)!=1)return -1;s->state=A733_JPEG_ENCODE_ENABLE_REREAD;break;
    case A733_JPEG_ENCODE_ENABLE_REREAD:
        if(rd(s,0x800,&s->value)!=1)return -1;s->state=A733_JPEG_ENCODE_ENABLE7;break;
    case A733_JPEG_ENCODE_ENABLE7:
        if(wr(s,0x800,s->value|0x80)!=1)return -1;s->state=A733_JPEG_ENCODE_ENABLE_CHECK;break;
    case A733_JPEG_ENCODE_ENABLE_CHECK:
        if(rd(s,0x800,&v)!=1)return -1;if((v&0xc0)!=0xc0)return fail(s);s->state=A733_JPEG_ENCODE_PROGRAM;break;
    case A733_JPEG_ENCODE_PROGRAM:
        if(s->ops.write_many) {
            uint32_t pairs[24][2];
            for(unsigned i=0;i<24;++i)programmed(s,i,&pairs[i][0],&pairs[i][1]);
            if(many(s,pairs,24)!=1)return -1;
            s->index=0;s->state=A733_JPEG_ENCODE_QUANT;break;
        }
        programmed(s,s->index,&o,&v);if(wr(s,o,v)!=1)return -1;
        if(++s->index==24){s->index=0;s->state=A733_JPEG_ENCODE_QUANT;}break;
    case A733_JPEG_ENCODE_QUANT:
        if(s->ops.write_many) {
            uint32_t pairs[128][2];
            for(unsigned i=0;i<128;++i){pairs[i][0]=0xbe4;pairs[i][1]=a733_jpeg_encode_quant[i];}
            if(many(s,pairs,128)!=1)return -1;
            s->index=128;s->state=A733_JPEG_ENCODE_STALE;break;
        }
        if(wr(s,0xbe4,a733_jpeg_encode_quant[s->index])!=1)return -1;
        if(++s->index==128)s->state=A733_JPEG_ENCODE_STALE;break;
    case A733_JPEG_ENCODE_STALE:
        if(rd(s,0xb1c,&s->status)!=1)return -1;s->state=A733_JPEG_ENCODE_CLEAR;break;
    case A733_JPEG_ENCODE_CLEAR:
        if(wr(s,0xb1c,s->status&15)!=1)return -1;s->state=A733_JPEG_ENCODE_CLEAN;break;
    case A733_JPEG_ENCODE_CLEAN:
        if(rd(s,0xb1c,&v)!=1)return -1;if(v&15)return fail(s);s->state=A733_JPEG_ENCODE_TRIGGER;break;
    case A733_JPEG_ENCODE_TRIGGER:
        if(wr(s,0xb18,0x10008)!=1)return -1;s->state=A733_JPEG_ENCODE_WAIT;break;
    case A733_JPEG_ENCODE_WAIT:
        if(rd(s,0xb1c,&s->status)!=1)return -1;if(!(s->status&15))break;
        if((s->status&15)!=1)return fail(s);s->state=A733_JPEG_ENCODE_ACK;break;
    case A733_JPEG_ENCODE_ACK:
        if(wr(s,0xb1c,s->status&15)!=1)return -1;s->state=A733_JPEG_ENCODE_ACKED;break;
    case A733_JPEG_ENCODE_ACKED:
        if(rd(s,0xb1c,&v)!=1)return -1;if(v&15)return fail(s);s->state=A733_JPEG_ENCODE_COUNT;break;
    case A733_JPEG_ENCODE_COUNT:
        if(rd(s,0xb90,&v)!=1)return -1;
        s->jpeg_bytes=a733_jpeg_encode_file_bytes(v,s->job.output_capacity);
        if(!s->jpeg_bytes)return fail(s);
        s->bits=v;s->state=A733_JPEG_ENCODE_COPY;break;
    case A733_JPEG_ENCODE_COPY:
        r=s->ops.copied(s->context,s->token,s->jpeg_bytes,s->deadline);
        if(tick(s)!=1||r<0||(r!=0&&r!=1))return fail(s);
        if(r==1){s->state=A733_JPEG_ENCODE_COPIED;return 1;}break;
    default:return fail(s);
    }
    return 0;
}
