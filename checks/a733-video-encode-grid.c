/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The encoder executor's programming for one picture, for checks/video-encode-grid.py: argv width height stride format quality.
 * Runs the actual executor against registers that are plain storage and prints, as JSON, every write in order and the file header
 * the CPU would place at the start of the file. */
#include "a733_video_jpeg_encode.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static uint32_t reg[1024];
static struct {uint32_t o,v;} log[400];static unsigned n;
static int now(void *c,uint64_t *t){static uint64_t x;(void)c;*t=++x;return 1;}
static int acquire(void *c,const struct a733_jpeg_encode_job *j,uint64_t d,uint64_t *t){(void)c;(void)j;(void)d;*t=7;return 1;}
static int prepare(void *c,uint64_t t,const struct a733_jpeg_encode_job *j,uint64_t d){(void)c;(void)t;(void)j;(void)d;return 1;}
static int rd(void *c,uint64_t t,uint32_t o,uint32_t *v,uint64_t d){(void)c;(void)t;(void)d;*v=reg[o/4];return 1;}
static int wr(void *c,uint64_t t,uint32_t o,uint32_t v,uint64_t d)
{(void)c;(void)t;(void)d;if(n<400){log[n].o=o;log[n].v=v;++n;}reg[o/4]=v;return 1;}
static int copied(void *c,uint64_t t,size_t b,uint64_t d){(void)c;(void)t;(void)b;(void)d;return 1;}
int main(int argc,char **argv)
{
    if(argc!=6)return 2;
    static uint8_t frame[1];
    struct a733_jpeg_encode_job j={.input=frame,.input_iova=0x10800000,.output_iova=0x20000000,.output_capacity=1048576,
        .width=(uint32_t)atoi(argv[1]),.height=(uint32_t)atoi(argv[2]),.stride=(uint32_t)atoi(argv[3]),
        .format=(uint32_t)atoi(argv[4]),.quality=(uint32_t)atoi(argv[5])};
    j.input_bytes=a733_jpeg_encode_input_bytes(j.width,j.height,j.stride,j.format,j.quality);
    j.input_capacity=(j.input_bytes+4095u)&~4095u;
    if(!j.input_bytes){puts("{\"refused\":true}");return 0;}
    struct a733_jpeg_encode_run run;memset(&run,0,sizeof(run));
    const struct a733_jpeg_encode_ops ops={now,acquire,prepare,rd,wr,copied,0,0};
    if(!a733_jpeg_encode_begin(&run,&ops,NULL,&j,1000000)){puts("{\"refused\":true}");return 0;}
    reg[0x800/4]=0;
    for(unsigned i=0;i<5000&&run.state!=A733_JPEG_ENCODE_WAIT&&run.state!=A733_JPEG_ENCODE_FAULT;++i){
        /* The enables read back what was written; nothing else is modeled before the trigger. */
        (void)a733_jpeg_encode_poll(&run);
    }
    uint8_t header[A733_JPEG_ENCODE_HEADER_BYTES];
    a733_jpeg_encode_header_build(header,j.width,j.height,j.quality);
    printf("{\"refused\":false,\"state\":%d,\"writes\":[",(int)run.state);
    for(unsigned i=0;i<n;++i)printf("%s[%u,%u]",i?",":"",log[i].o,log[i].v);
    printf("],\"header\":\"");
    for(unsigned i=0;i<A733_JPEG_ENCODE_HEADER_BYTES;++i)printf("%02x",header[i]);
    puts("\"}");
    return 0;
}
