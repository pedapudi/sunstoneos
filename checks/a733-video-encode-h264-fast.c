/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The H.264 executor's fast start of a predicted picture against its full sequence, for checks/video-encode-h264-fast.py.
 * Arguments: width height stride format, the two input addresses, the eight allocation addresses (as checks/a733-video-encode-h264.c)
 * and the ring offsets of the third and fourth picture (the library's). Runs an IDR picture and three predicted pictures twice
 * against a register file that behaves as the device does at the registers the executor reads (the status word at 0xb1c and the bit
 * count at 0xb90): once with the executor's optional batch write absent (the full sequence for every picture) and once with it
 * present. Prints as JSON whether the two register files are equal after every picture, the writes of the last picture of each run
 * and the words the fast start writes for the third and fourth picture. */
#include "a733_video_h264_encode.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static uint32_t reg[1024];
static struct {uint32_t o,v;} log[400];static unsigned n;
static int now(void *c,uint64_t *t){static uint64_t x;(void)c;*t=++x;return 1;}
static int acquire(void *c,const struct a733_h264_encode_job *j,uint64_t d,uint64_t *t){(void)c;(void)j;(void)d;*t=7;return 1;}
static int prepare(void *c,uint64_t t,const struct a733_h264_encode_job *j,uint64_t d){(void)c;(void)t;(void)j;(void)d;return 1;}
static int prime(void *c,uint64_t t,unsigned o,size_t cur,uint64_t d){(void)c;(void)t;(void)o;(void)cur;(void)d;return 1;}
static int rd(void *c,uint64_t t,uint32_t o,uint32_t *v,uint64_t d){(void)c;(void)t;(void)d;*v=reg[o/4];return 1;}
static void put(uint32_t o,uint32_t v)
{
    if(n<400){log[n].o=o;log[n].v=v;++n;}
    if(o==0xb1c)reg[o/4]&=~(v&15u); /* a written status nibble clears */
    else reg[o/4]=v;
    if(o==0xb18&&v==8){reg[0xb1c/4]|=1;reg[0xb90/4]=(reg[0xb88/4]/8+3000)*8;} /* the trigger: done, 3000 bytes */
}
static int wr(void *c,uint64_t t,uint32_t o,uint32_t v,uint64_t d){(void)c;(void)t;(void)d;put(o,v);return 1;}
static int many(void *c,uint64_t t,const uint32_t (*p)[2],unsigned k,uint64_t d){(void)c;(void)t;(void)d;for(unsigned i=0;i<k;++i)put(p[i][0],p[i][1]);return 1;}
static int copied(void *c,uint64_t t,unsigned o,size_t a,size_t b,uint64_t d){(void)c;(void)t;(void)o;(void)a;(void)b;(void)d;return 1;}
static struct a733_h264_encode_job job;
static uint64_t picture(unsigned k){return k&1?(uint64_t)job.buffers[A733_H264_ENCODE_INPUT1].iova:(uint64_t)job.buffers[A733_H264_ENCODE_INPUT0].iova;}
/* Runs four pictures; after each, snapshot[k] = register file, and for the last the log. */
static unsigned run(int fast,uint32_t snapshot[4][1024],unsigned *last_start)
{
    memset(reg,0,sizeof reg);n=0;reg[0xb1c/4]=0x200;reg[0x800/4]=0;
    const struct a733_h264_encode_ops ops={now,acquire,prepare,prime,rd,wr,copied,fast?many:0};
    struct a733_h264_encode_run run;memset(&run,0,sizeof run);
    if(!a733_h264_encode_begin(&run,&ops,NULL,&job,1000000))return 0;
    for(unsigned k=0;k<4;++k){
        if(k){*last_start=n;if(!a733_h264_encode_next(&run,picture(k)))return 0;}
        for(unsigned i=0;i<5000&&run.state!=A733_H264_ENCODE_COPIED&&run.state!=A733_H264_ENCODE_FAULT;++i){
            if(run.state==A733_H264_ENCODE_WAIT&&!(reg[0xb1c/4]&15))continue;
            (void)a733_h264_encode_poll(&run);
        }
        if(run.state!=A733_H264_ENCODE_COPIED)return 0;
        /* The service's acknowledgment of the completion. */
        put(0xb1c,reg[0xb1c/4]&15u);
        memcpy(snapshot[k],reg,sizeof reg);
    }
    return 1;
}
int main(int argc,char **argv)
{
    if(argc!=17)return 2;
    uint64_t a[16];for(int i=0;i<argc-1;++i)a[i]=strtoull(argv[i+1],NULL,0);
    struct a733_h264_encode_sizes z;
    if(!a733_h264_encode_sizes((uint32_t)a[0],(uint32_t)a[1],(uint32_t)a[2],(uint32_t)a[3],&z)){puts("{\"refused\":true}");return 0;}
    static uint8_t px[2];
    job=(struct a733_h264_encode_job){.input={px,px+1},.picture_bytes=2097152u,.frames=4,.width=(uint32_t)a[0],.height=(uint32_t)a[1],.stride=(uint32_t)a[2],.format=(uint32_t)a[3]};
    const uint32_t need[A733_H264_ENCODE_BUFFERS]={z.input,z.input,4194304u,z.recon,z.recon,z.aux,z.aux,z.line,z.line,z.misc};
    for(unsigned i=0;i<A733_H264_ENCODE_BUFFERS;++i)job.buffers[i]=(struct a733_h264_encode_span){a[4+i],need[i]};
    static uint32_t full[4][1024],fast[4][1024];
    unsigned s_full=0,s_fast=0;
    if(!run(0,full,&s_full)){puts("{\"error\":\"full sequence did not complete\"}");return 0;}
    const unsigned full_writes=n-s_full;
    if(!run(1,fast,&s_fast)){puts("{\"error\":\"fast sequence did not complete\"}");return 0;}
    printf("{\"refused\":false,\"equal\":[");
    for(unsigned k=0;k<4;++k)printf("%s%d",k?",":"",!memcmp(full[k],fast[k],sizeof full[k]));
    printf("],\"full_writes\":%u,\"fast_writes\":[",full_writes);
    for(unsigned i=s_fast;i<n;++i)printf("%s[%u,%u]",i>s_fast?",":"",log[i].o,log[i].v);
    printf("],\"pairs\":[");
    for(unsigned k=2;k<4;++k){
        uint32_t pairs[A733_H264_ENCODE_FAST_PAIRS][2];
        job.buffers[A733_H264_ENCODE_INPUT0+(k&1)].iova=picture(k);
        a733_h264_encode_fast_pairs(&job,k,(size_t)a[14+k-2],pairs);
        printf("%s[",k>2?",":"");
        for(unsigned i=0;i<A733_H264_ENCODE_FAST_PAIRS;++i)printf("%s[%u,%u]",i?",":"",pairs[i][0],pairs[i][1]);
        printf("]");
    }
    puts("]}");
    return 0;
}
