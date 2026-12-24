/* SPDX-License-Identifier: GPL-2.0-or-later */
/* EDID and DisplayID interpretation follows the Linux DRM implementation.
 * Copyright (c) 2006 Luc Verhaegen (quirks list)
 * Copyright (c) 2007-2008 Intel Corporation
 * Copyright (c) 2010 Red Hat, Inc.
 * Required MIT notice is retained in docs/display-panel-MIT.txt.
 * No Linux runtime interfaces are used. */
#include "sunstone_display.h"
#include "a733_range.h"
#include <string.h>
struct cta_mode { uint8_t vic; struct sunstone_display_mode mode; };
#define PP (SUNSTONE_MODE_HSYNC_POSITIVE|SUNSTONE_MODE_VSYNC_POSITIVE)
/* Exact integer CTA rates only. Other VICs remain visible as skipped timings. */
static const struct cta_mode cta[] = {
 {1,{25175000,640,480,16,96,48,10,2,33,0}},
 {2,{27000000,720,480,16,62,60,9,6,30,0}},
 {3,{27000000,720,480,16,62,60,9,6,30,0}},
 {4,{74250000,1280,720,110,40,220,5,5,20,PP}},
 {16,{148500000,1920,1080,88,44,148,4,5,36,PP}},
 {17,{27000000,720,576,12,64,68,5,5,39,0}},
 {18,{27000000,720,576,12,64,68,5,5,39,0}},
 {19,{74250000,1280,720,440,40,220,5,5,20,PP}},
 {31,{148500000,1920,1080,528,44,148,4,5,36,PP}},
 {32,{74250000,1920,1080,638,44,148,4,5,36,PP}},
 {33,{74250000,1920,1080,528,44,148,4,5,36,PP}},
 {34,{74250000,1920,1080,88,44,148,4,5,36,PP}},
 {93,{297000000,3840,2160,1276,88,296,8,10,72,PP}},
 {94,{297000000,3840,2160,1056,88,296,8,10,72,PP}},
 {95,{297000000,3840,2160,176,88,296,8,10,72,PP}},
 {96,{594000000,3840,2160,1056,88,296,8,10,72,PP}},
 {97,{594000000,3840,2160,176,88,296,8,10,72,PP}},
};
unsigned sunstone_display_cta_vic(const struct sunstone_display_mode *m)
{
    for(size_t i=0;i<sizeof(cta)/sizeof(*cta);++i)
        if(sunstone_display_mode_equal(m,&cta[i].mode))return cta[i].vic;
    return 0;
}
static unsigned le16(const uint8_t *p){return p[0]|((unsigned)p[1]<<8);}
static int checksum(const uint8_t *p,size_t n)
{unsigned sum=0;for(size_t i=0;i<n;++i)sum+=p[i];return !(sum&255);}
struct edid_reader {
    struct sunstone_edid_info *info;
    sunstone_display_mode_visit visit;
    void *context;
};
static int add(struct edid_reader *out,struct sunstone_display_mode m)
{
    if(!sunstone_display_mode_valid(&m))return 0;
    ++out->info->mode_count;
    if(out->visit)out->visit(out->context,&m);
    return 1;
}
static int dtd(const uint8_t *p,struct edid_reader *out,unsigned preferred)
{
    if(!le16(p))return 1; /* Monitor descriptor or padding. */
    unsigned h=p[2]|((p[4]&0xf0)<<4),hb=p[3]|((p[4]&15)<<8);
    unsigned v=p[5]|((p[7]&0xf0)<<4),vb=p[6]|((p[7]&15)<<8);
    unsigned hf=p[8]|((p[11]&0xc0)<<2),hs=p[9]|((p[11]&0x30)<<4);
    unsigned vf=(p[10]>>4)|((p[11]&12)<<2),vs=(p[10]&15)|((p[11]&3)<<4);
    /* Analog/composite synchronization has no admitted digital transport. */
    if((p[17]&0x18)!=0x18){++out->info->skipped_timings;return 1;}
    if(hb<hf+hs||vb<vf+vs)return 0;
    struct sunstone_display_mode m={le16(p)*10000u,h,v,hf,hs,hb-hf-hs,vf,vs,vb-vf-vs,
        (p[17]&2?SUNSTONE_MODE_HSYNC_POSITIVE:0)|(p[17]&4?SUNSTONE_MODE_VSYNC_POSITIVE:0)|
        (p[17]&128?SUNSTONE_MODE_INTERLACED:0)|(preferred?SUNSTONE_MODE_PREFERRED:0)};
    return add(out,m);
}
static int parse_cta(const uint8_t *p,struct edid_reader *out)
{
    if(p[1]<3)return 0;
    if(p[3]&0x40)out->info->lpcm48_stereo=1; /* CTA Basic Audio */
    unsigned end=p[2];
    if(!end)return 1;
    if(end<4||end>127)return 0;
    for(unsigned i=4;i<end;){
        unsigned tag=p[i]>>5,n=p[i]&31;i++;
        if(n>end-i)return 0;
        if(tag==1&&n%3==0)for(unsigned j=0;j<n;j+=3){
            const uint8_t *sad=p+i+j;
            if((sad[0]>>3)==1&&(sad[0]&7)&&(sad[1]&4)&&(sad[2]&1))out->info->lpcm48_stereo=1;
        }
        if(tag==2)for(unsigned j=0;j<n;++j){
            unsigned vic=p[i+j]&127,found=0;
            for(size_t k=0;k<sizeof(cta)/sizeof(*cta);++k)if(cta[k].vic==vic){
                struct sunstone_display_mode m=cta[k].mode;
                if(p[i+j]&128)m.flags|=SUNSTONE_MODE_PREFERRED;
                if(!add(out,m))return 0;found=1;break;
            }
            if(!found)++out->info->skipped_timings;
        }
        if(tag==3&&n>=5&&p[i]==3&&p[i+1]==12&&p[i+2]==0){
            out->info->hdmi=1;
            /* A repeated vendor block cannot raise an earlier link limit. */
            const uint32_t limit=n>=7?(uint32_t)p[i+6]*5000000u:0;
            if(limit&&(!out->info->max_tmds_hz||limit<out->info->max_tmds_hz))
                out->info->max_tmds_hz=limit;
        }
        if(tag==7&&n>=2&&p[i]==0&&(p[i+1]&0x40))out->info->rgb_range_selectable=1;
        i+=n;
    }
    unsigned native=p[3]&15,index=0;
    for(unsigned i=end;i+18<=127;i+=18,++index)if(!dtd(p+i,out,index<native))return 0;
    return 1;
}
static int displayid_timing(const uint8_t *p,unsigned type7,struct edid_reader *out)
{
    uint64_t clock=((uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16))+1u;
    clock*=type7?1000u:10000u;
    unsigned h=le16(p+4)+1,hb=le16(p+6)+1,hf=(le16(p+8)&0x7fff)+1,hs=le16(p+10)+1;
    unsigned v=le16(p+12)+1,vb=le16(p+14)+1,vf=(le16(p+16)&0x7fff)+1,vs=le16(p+18)+1;
    if(clock>UINT32_MAX||h>65535||v>65535||hb<hf+hs||vb<vf+vs||
       hs>65535||vs>65535||hb-hf-hs>65535||vb-vf-vs>65535)return 0;
    struct sunstone_display_mode m={(uint32_t)clock,h,v,hf,hs,hb-hf-hs,vf,vs,vb-vf-vs,
        (p[9]&128?SUNSTONE_MODE_HSYNC_POSITIVE:0)|(p[17]&128?SUNSTONE_MODE_VSYNC_POSITIVE:0)|
        (p[3]&128?SUNSTONE_MODE_PREFERRED:0)|(p[3]&0x10?SUNSTONE_MODE_INTERLACED:0)};
    return add(out,m);
}
static int parse_displayid(const uint8_t *p,struct edid_reader *out)
{
    unsigned end=5u+p[2];
    if(end>126||!checksum(p+1,end))return 0;
    if(p[1]!=0x12&&p[1]!=0x13&&p[1]!=0x20){++out->info->unknown_extensions;return 1;}
    for(unsigned i=5;i<end;){
        unsigned nonzero=0;for(unsigned j=i;j<end;++j)nonzero|=p[j];
        if(!nonzero)return 1; /* Real DisplayID sections may include zero padding. */
        if(end-i<3)return 0;
        unsigned tag=p[i],n=p[i+2];i+=3;
        if(n>end-i)return 0;
        if(tag==3||tag==0x22){
            if(n%20)return 0;
            for(unsigned j=0;j<n;j+=20)if(!displayid_timing(p+i+j,tag==0x22,out))return 0;
        }else if(tag==4||tag==5||tag==6||tag==0x23||tag==0x24||tag==0x25||tag==0x26)
            ++out->info->skipped_timings;
        i+=n;
    }
    return 1;
}
int sunstone_display_edid_blocks(const uint8_t *e,unsigned *blocks)
{
    static const uint8_t signature[]={0,255,255,255,255,255,255,0};
    if(!e||!blocks||a733_ranges_overlap_or_wrap(e,SUNSTONE_EDID_BLOCK_BYTES,blocks,sizeof(*blocks)))
        return SUNSTONE_EDID_ARGUMENT;
    if(memcmp(e,signature,8)||e[18]!=1||(e[19]!=3&&e[19]!=4)||!(e[20]&128))
        return SUNSTONE_EDID_HEADER;
    if(!checksum(e,SUNSTONE_EDID_BLOCK_BYTES))return SUNSTONE_EDID_CHECKSUM;
    if(e[19]==3&&e[126]==UINT8_MAX)return SUNSTONE_EDID_LENGTH;
    *blocks=1u+e[126];
    return SUNSTONE_EDID_OK;
}
int sunstone_display_edid_block(const uint8_t *e,unsigned block,struct sunstone_edid_info *info,
                                sunstone_display_mode_visit visit,void *context)
{
    if(!e||!info||block>UINT8_MAX||
       a733_ranges_overlap_or_wrap(e,SUNSTONE_EDID_BLOCK_BYTES,info,sizeof(*info)))return SUNSTONE_EDID_ARGUMENT;
    struct edid_reader reader={info,visit,context};
    if(!block){
        unsigned blocks;
        int r=sunstone_display_edid_blocks(e,&blocks);
        if(r!=SUNSTONE_EDID_OK)return r;
        /* Standard and established timings require a timing formula or DMT table. */
        if(e[35]||e[36]||e[37])++info->skipped_timings;
        for(unsigned i=38;i<54;i+=2)if(e[i]!=1||e[i+1]!=1)++info->skipped_timings;
        for(unsigned i=54;i+18<=126;i+=18)
            if(!dtd(e+i,&reader,i==54&&(e[24]&2)))return SUNSTONE_EDID_TIMING;
    }else{
        if(!checksum(e,SUNSTONE_EDID_BLOCK_BYTES))return SUNSTONE_EDID_CHECKSUM;
        if(e[0]==2){if(!parse_cta(e,&reader))return SUNSTONE_EDID_BLOCK;}
        else if(e[0]==0x70){if(!parse_displayid(e,&reader))return SUNSTONE_EDID_BLOCK;}
        else ++info->unknown_extensions;
    }
    return SUNSTONE_EDID_OK;
}
int sunstone_display_edid_scan(const uint8_t *e,size_t bytes,struct sunstone_edid_info *out,
                               sunstone_display_mode_visit visit,void *context)
{
    if(!e||!out||a733_ranges_overlap_or_wrap(e,bytes,out,sizeof(*out)))return SUNSTONE_EDID_ARGUMENT;
    if(bytes<SUNSTONE_EDID_BLOCK_BYTES||bytes>SUNSTONE_DISPLAY_MAX_EDID||
       bytes%SUNSTONE_EDID_BLOCK_BYTES)return SUNSTONE_EDID_LENGTH;
    unsigned blocks;
    int r=sunstone_display_edid_blocks(e,&blocks);
    if(r!=SUNSTONE_EDID_OK)return r;
    if((size_t)blocks*SUNSTONE_EDID_BLOCK_BYTES!=bytes)return SUNSTONE_EDID_LENGTH;
    struct sunstone_edid_info info={0};
    for(unsigned i=0;i<blocks;++i){
        r=sunstone_display_edid_block(e+(size_t)i*SUNSTONE_EDID_BLOCK_BYTES,i,&info,visit,context);
        if(r!=SUNSTONE_EDID_OK)return r;
    }
    *out=info;return SUNSTONE_EDID_OK;
}
