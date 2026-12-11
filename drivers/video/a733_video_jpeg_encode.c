/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "sunstone_stack_callbacks.h"
#include "a733_video_jpeg_encode.h"
#include "a733_range.h"
#include <string.h>
/* Register values follow the pinned A733 JpegEncEncode/ENCPP instruction trace,
 * not the similarly named decoder block. All offsets are relative to ENC VE
 * resource0x01c10000: TOP800, ENCPP a00, JPEG b00. See sources.json. */
static int fail(struct a733_jpeg_encode_run *s)
{s->state=A733_JPEG_ENCODE_FAULT;return -1;}
static int tick(struct a733_jpeg_encode_run *s)
{uint64_t n;if(SS_STACK_CALL(a733_jpeg_encode_ops.now_us, s->ops.now_us)(s->context,&n)!=1||!a733_deadline_admit(n,&s->last_now,s->deadline))return fail(s);return 1;}
static int rd(struct a733_jpeg_encode_run *s,uint32_t o,uint32_t *v)
{return SS_STACK_CALL(a733_jpeg_encode_ops.read, s->ops.read)(s->context,s->token,o,v,s->deadline)==1&&tick(s)==1?1:fail(s);}
static int wr(struct a733_jpeg_encode_run *s,uint32_t o,uint32_t v)
{return SS_STACK_CALL(a733_jpeg_encode_ops.write, s->ops.write)(s->context,s->token,o,v,s->deadline)==1&&tick(s)==1?1:fail(s);}
static int many(struct a733_jpeg_encode_run *s,const uint32_t (*pairs)[2],unsigned n)
{return SS_STACK_CALL(a733_jpeg_encode_ops.write_many, s->ops.write_many)(s->context,s->token,pairs,n,s->deadline)==1&&tick(s)==1?1:fail(s);}
uint32_t a733_jpeg_encode_format_code(uint32_t format)
{
    switch(format){case A733_JPEG_FORMAT_NV12:return 0x00;case A733_JPEG_FORMAT_NV21:return 0x20;
                   case A733_JPEG_FORMAT_I420:return 0xc0;case A733_JPEG_FORMAT_YV12:return 0xd0;default:return 0;}
}
uint32_t a733_jpeg_encode_picture_bytes(uint32_t width,uint32_t height,uint32_t stride,uint32_t format)
{
    if(!width||!height||width>A733_JPEG_ENCODE_MAX_SIDE||height>A733_JPEG_ENCODE_MAX_SIDE||stride<width||
       stride>A733_JPEG_ENCODE_MAX_SIDE||(uint64_t)width*height>A733_JPEG_ENCODE_MAX_PIXELS||format>A733_JPEG_FORMAT_YV12)return 0;
    const uint64_t luma=(uint64_t)stride*height,total=(luma*3+1)/2;
    return total>UINT32_MAX?0:(uint32_t)total;
}
uint32_t a733_jpeg_encode_input_bytes(uint32_t width,uint32_t height,uint32_t stride,uint32_t format,uint32_t quality)
{
    if(quality<A733_JPEG_ENCODE_QUALITY_MIN||quality>A733_JPEG_ENCODE_QUALITY_MAX)return 0;
    return a733_jpeg_encode_picture_bytes(width,height,stride,format);
}
int a733_jpeg_encode_output_valid(uint32_t capacity)
{
    /* Space for the header, at least one entropy byte and the end marker. */
    return capacity >= A733_JPEG_ENCODE_HEADER_BYTES + 3u &&
        capacity <= A733_JPEG_ENCODE_MAX_CAPACITY && !(capacity & 4095u);
}
static int valid(const struct a733_jpeg_encode_job *j)
{
    if(!j||!j->input||!a733_jpeg_encode_input_bytes(j->width,j->height,j->stride,j->format,j->quality)||
       j->input_bytes!=a733_jpeg_encode_input_bytes(j->width,j->height,j->stride,j->format,j->quality)||
       j->input_capacity<j->input_bytes||(j->input_capacity&4095)||!a733_jpeg_encode_output_valid(j->output_capacity)||
       !j->input_iova||!j->output_iova||(j->input_iova&4095)||(j->output_iova&4095)||
       j->input_iova>UINT32_MAX-j->input_capacity||j->output_iova>UINT32_MAX-j->output_capacity)return 0;
    return j->input_iova+j->input_capacity<=j->output_iova||j->output_iova+j->output_capacity<=j->input_iova;
}
static uint32_t a733_jpeg_scaled(unsigned chroma,unsigned natural,uint32_t quality);
static void programmed_job(const struct a733_jpeg_encode_job *,unsigned,uint32_t *,uint32_t *);
static void programmed(const struct a733_jpeg_encode_run *s,unsigned i,uint32_t *o,uint32_t *v)
{programmed_job(&s->job,i,o,v);}
unsigned a733_jpeg_encode_frame_pairs(const struct a733_jpeg_encode_job *prev,const struct a733_jpeg_encode_job *j,
    uint32_t pairs[A733_JPEG_ENCODE_FRAME_PAIRS_MAX][2])
{
    static const uint16_t job_words[]={0xa78,0xa7c,0xa80,0xb80,0xb84,0xb88,0xb8c};
    static const uint16_t geometry_words[]={0xa00,0xa04,0xa08,0xa14,0xa2c};
    const int geometry=!prev||prev->width!=j->width||prev->height!=j->height||prev->stride!=j->stride||prev->format!=j->format;
    const int quality=!prev||prev->quality!=j->quality;
    unsigned n=0;
    for(unsigned i=0;i<24;++i) {
        uint32_t o,v;
        programmed_job(j,i,&o,&v);
        int take=0;
        for(unsigned k=0;k<sizeof(job_words)/sizeof(*job_words);++k)take|=o==job_words[k];
        for(unsigned k=0;k<sizeof(geometry_words)/sizeof(*geometry_words);++k)take|=geometry&&o==geometry_words[k];
        take|=quality&&(o==0xb04||o==0xbe0);
        if(take){pairs[n][0]=o;pairs[n][1]=v;++n;}
    }
    if(quality){
        uint32_t words[128];
        a733_jpeg_encode_quant_build(words,j->quality);
        for(unsigned i=0;i<128;++i){pairs[n][0]=0xbe4;pairs[n][1]=words[i];++n;}
    }
    pairs[n][0]=0xb18;pairs[n][1]=0x10008;
    return n+1;
}
size_t a733_jpeg_encode_file_bytes(uint32_t bits,uint32_t capacity)
{
    const uint32_t file_bytes=bits/8u+2u;
    if(bits<=A733_JPEG_ENCODE_HEADER_BYTES*8u||file_bytes>capacity||bits%8u)return 0;
    return file_bytes;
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
      {0xa00,0},{0xa04,0},{0xa08,0x00020001},{0xa14,0},
      {0xa2c,0},{0xa30,0},{0xa34,0},{0xa38,0x10001000},
      {0xa70,0},{0xa74,0},{0xa78,0},{0xa7c,0},{0xa80,0},{0xa84,0},{0xa88,0},
      {0xb18,0x10000},{0xb14,0xf},{0xb88,A733_JPEG_ENCODE_HEADER_BYTES*8},
      {0xb80,0},{0xb84,0},{0xb8c,0},
      {0xb04,0},{0xb08,0xc0000000},{0xbe0,0}};
    *o=pairs[i][0];*v=pairs[i][1];
    if(*o==0xa78)*v=(uint32_t)job->input_iova;
    /* The size words count 8-pixel units (ENCPP+0x00 and +0x2c, width and height swapped) and 16-pixel columns (+0x04, +0x14); the
     * chroma planes follow the luma plane of stride * height bytes, the third a quarter of it beyond the second. These forms
     * reproduce the library's writes for every picture of the grid (checks/video-encode-grid.py). */
    const uint32_t w8=(job->width+7u)/8u,h8=(job->height+7u)/8u,w16=(job->width+15u)/16u;
    const uint32_t luma=job->stride*job->height;
    if(*o==0xa00)*v=w8<<16|h8;
    if(*o==0xa2c)*v=h8<<16|w8;
    if(*o==0xa04)*v=w16<<16;
    if(*o==0xa14)*v=w16;
    if(*o==0xa08)*v|=a733_jpeg_encode_format_code(job->format)<<24;
    if(*o==0xa7c)*v=(uint32_t)job->input_iova+luma;
    if(*o==0xa80)*v=(uint32_t)job->input_iova+luma+luma/4u;
    /* The DC reciprocals in units of 1/1024 (1024 / q rounded): chroma in the high half, luma in the low half, from the two
     * tables' first entries; the same high bits as the library writes. */
    if(*o==0xb04)*v=0xc0000000u|((1024u+a733_jpeg_scaled(1,0,job->quality)/2u)/a733_jpeg_scaled(1,0,job->quality))<<16|
        ((1024u+a733_jpeg_scaled(0,0,job->quality)/2u)/a733_jpeg_scaled(0,0,job->quality));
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
        old=s->token;r=SS_STACK_CALL(a733_jpeg_encode_ops.acquire, s->ops.acquire)(s->context,&s->job,s->deadline,&s->token);
        if(tick(s)!=1||r<0||(r!=0&&r!=1)||!s->token||(old&&old!=s->token))return fail(s);
        if(r==1)s->state=A733_JPEG_ENCODE_PREPARE;break;
    case A733_JPEG_ENCODE_PREPARE:
        r=SS_STACK_CALL(a733_jpeg_encode_ops.prepare, s->ops.prepare)(s->context,s->token,&s->job,s->deadline);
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
            uint32_t words[128];a733_jpeg_encode_quant_build(words,s->job.quality);
            for(unsigned i=0;i<128;++i){pairs[i][0]=0xbe4;pairs[i][1]=words[i];}
            if(many(s,pairs,128)!=1)return -1;
            s->index=128;s->state=A733_JPEG_ENCODE_STALE;break;
        }
        uint32_t words[128];a733_jpeg_encode_quant_build(words,s->job.quality);
        if(wr(s,0xbe4,words[s->index])!=1)return -1;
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
        r=SS_STACK_CALL(a733_jpeg_encode_ops.copied, s->ops.copied)(s->context,s->token,s->jpeg_bytes,s->deadline);
        if(tick(s)!=1||r<0||(r!=0&&r!=1))return fail(s);
        if(r==1){s->state=A733_JPEG_ENCODE_COPIED;return 1;}break;
    default:return fail(s);
    }
    return 0;
}

/* The standard quantiser tables of the JPEG specification (Annex K, tables K.1 and K.2), natural order, and their scaling by quality
 * as the Independent JPEG Group's library does it: a factor of 5000 / q below 50 and 200 - 2 q from there, each entry
 * (table * factor + 50) / 100 clamped to 1 .. 255. The A733 library does the same, with the quality raised to at least 10
 * (its traces for qualities 1 and 10 are the same). */
static const uint8_t std_luma[64]={
    16,11,10,16,24,40,51,61, 12,12,14,19,26,58,60,55, 14,13,16,24,40,57,69,56, 14,17,22,29,51,87,80,62,
    18,22,37,56,68,109,103,77, 24,35,55,64,81,104,113,92, 49,64,78,87,103,121,120,101, 72,92,95,98,112,100,103,99};
static const uint8_t std_chroma[64]={
    17,18,24,47,99,99,99,99, 18,21,26,66,99,99,99,99, 24,26,56,99,99,99,99,99, 47,66,99,99,99,99,99,99,
    99,99,99,99,99,99,99,99, 99,99,99,99,99,99,99,99, 99,99,99,99,99,99,99,99, 99,99,99,99,99,99,99,99};
static const uint8_t zigzag[64]={
    0,1,8,16,9,2,3,10,17,24,32,25,18,11,4,5,12,19,26,33,40,48,41,34,27,20,13,6,7,14,21,28,
    35,42,49,56,57,50,43,36,29,22,15,23,30,37,44,51,58,59,52,45,38,31,39,46,53,60,61,54,47,55,62,63};
static uint32_t a733_jpeg_scaled(unsigned chroma,unsigned natural,uint32_t quality)
{
    const uint32_t factor=quality<50?5000u/quality:200u-2u*quality;
    uint32_t v=((chroma?std_chroma:std_luma)[natural]*factor+50u)/100u;
    return v<1?1:v>255?255:v;
}
void a733_jpeg_encode_quant_build(uint32_t out[128],uint32_t quality)
{
    for(unsigned t=0;t<2;++t)for(unsigned i=0;i<64;++i){
        const uint32_t q=a733_jpeg_scaled(t,i,quality),recip=65536u/q+1u;
        out[t*64+i]=(q>>1)<<16|(recip>0xffffu?0xffffu:recip);
    }
}
void a733_jpeg_encode_header_build(uint8_t out[A733_JPEG_ENCODE_HEADER_BYTES],uint32_t width,uint32_t height,uint32_t quality)
{
    memcpy(out,a733_jpeg_encode_header,A733_JPEG_ENCODE_HEADER_BYTES);
    /* The two DQT segments hold their 64 entries in zigzag order at bytes 25 and 94, and the frame header the height and the
     * width, big-endian, at bytes 163 and 165 (the template is the library's header for a 640 by 480 picture). */
    for(unsigned t=0;t<2;++t)for(unsigned i=0;i<64;++i)out[(t?94:25)+i]=(uint8_t)a733_jpeg_scaled(t,zigzag[i],quality);
    out[163]=(uint8_t)(height>>8);out[164]=(uint8_t)height;out[165]=(uint8_t)(width>>8);out[166]=(uint8_t)width;
}
