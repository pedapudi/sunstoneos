/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The H.264 executor's programming for one picture size, for checks/video-encode-h264.py. Arguments: width height stride format,
 * the input address of each of the two pictures, the addresses of the eight library allocations (ring, two reconstruction, two
 * auxiliary, two line buffers, miscellaneous) and the ring offsets at which the IDR and the first P picture start. Prints as JSON
 * the buffer sizes, the 68 words of each of the two pictures, the stream headers and the level. */
#include "a733_video_h264_encode.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc,char **argv)
{
    if(argc!=17)return 2;
    uint64_t a[16];for(int i=0;i<argc-1;++i)a[i]=strtoull(argv[i+1],NULL,0);
    struct a733_h264_encode_sizes z;
    if(!a733_h264_encode_sizes((uint32_t)a[0],(uint32_t)a[1],(uint32_t)a[2],(uint32_t)a[3],&z)){puts("{\"refused\":true}");return 0;}
    static uint8_t picture[2];
    struct a733_h264_encode_job j={.input={picture,picture+1},.picture_bytes=2097152u,.frames=2,.width=(uint32_t)a[0],.height=(uint32_t)a[1],
        .stride=(uint32_t)a[2],.format=(uint32_t)a[3]};
    const uint32_t need[A733_H264_ENCODE_BUFFERS]={z.input,z.input,4194304u,z.recon,z.recon,z.aux,z.aux,z.line,z.line,z.misc};
    for(unsigned i=0;i<2;++i)j.buffers[i]=(struct a733_h264_encode_span){a[4+i],need[i]};
    for(unsigned i=2;i<A733_H264_ENCODE_BUFFERS;++i)j.buffers[i]=(struct a733_h264_encode_span){a[4+i],need[i]};
    printf("{\"refused\":false,\"sizes\":[%u,%u,%u,%u,%u,%u],\"level\":%u,\"pictures\":[",z.input,z.recon,z.recon_y,z.aux,z.line,z.misc,
        a733_h264_encode_level(j.width,j.height));
    for(unsigned k=0;k<2;++k){
        printf("%s[",k?",":"");
        for(unsigned i=0;i<A733_H264_ENCODE_PAIRS;++i){
            uint32_t o,v;a733_h264_encode_pair(&j,k,(size_t)a[14+k],i,&o,&v);printf("%s[%u,%u]",i?",":"",o,v);
        }
        printf("]");
    }
    static uint8_t misc[1<<16];
    a733_h264_encode_misc(j.height,misc,z.misc);
    uint8_t h[A733_H264_ENCODE_HEADERS_MAX];size_t n=a733_h264_encode_headers(j.width,j.height,h);
    printf("],\"misc\":\"");for(uint32_t i=0;i<z.misc;++i)printf("%02x",misc[i]);
    printf("\",\"headers\":\"");for(size_t i=0;i<n;++i)printf("%02x",h[i]);puts("\"}");
    return 0;
}
