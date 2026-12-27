/* SPDX-License-Identifier: GPL-2.0-only */
/* Adapted from the pinned A733 Linux camera implementation.
 * Copyright(c) 2020 - 2023 Allwinner Technology Co.,Ltd. All rights reserved.
 * Copyright (c) 2007-2021 Allwinnertech Co., Ltd.
 * Authors: Zheng ZeQun <zequnzheng@allwinnertech.com>
 * See isp0-sources.json for source identity and RAM/MMIO boundaries. */
#include "a733_isp0.h"
#include "isp0-replay.h"
#include "a733_camera_common.h"
#include "isp600_default.h"
#include "dma_address_width.h"
#include <string.h>
#define CCU UINT32_C(0x05800000)
#define TOP UINT32_C(0x05800800)
#define DMA UINT32_C(0x05830000)
#define ISP UINT32_C(0x05900000)
#define VIPP UINT32_C(0x05910000)
#define ISP_EVENTS 0x1fu /* Finish, start, parameter save/load and line start. */
#define VIPP_LOAD 0x100u /* Channel 0 parameter load. */
static uint32_t get(const uint8_t *p)
{return p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);}
static void put(uint8_t *p,uint32_t v)
{for(unsigned i=0;i<4;i++)p[i]=(uint8_t)(v>>(8*i));}
static void patch(uint8_t *p,unsigned off,uint32_t mask,uint32_t value)
{put(p+off,(get(p+off)&~mask)|(value&mask));}
int a733_isp0_parameters(struct a733_isp0 *isp,void *load,size_t ln,void *save_load,size_t sn,void *vipp,size_t vn)
{
 if(!isp||!isp->initialized||isp->index||isp->fault||!load||!save_load||!vipp||ln<A733_ISP0_LOAD_BYTES||sn<A733_ISP0_SAVE_LOAD_BYTES||vn<1024)return 0;
 uint8_t *p=load,*s=save_load,*v=vipp;
 memset(p,0,A733_ISP0_LOAD_BYTES);memset(s,0,A733_ISP0_SAVE_LOAD_BYTES);memset(v,0,1024);
 for(unsigned i=0;i<1024;i++)put(p+4*i,a733_isp600_default[i]);
 /* bsp_isp_map_load_dram_addr maps load registers at image+0x100.
  * bsp_isp_set_input_fmt also updates the separate save-load random seed. */
 patch(p,0x100,7,4);patch(s,0x30,0x70000000,4u<<28);
 patch(p,0x104,0x77,0x53); /* Last blank5, speed3. */
 patch(p,0x120,0x3fff3fff,isp->width|(isp->height<<16));
 patch(p,0x124,0x3fff3fff,isp->width|(isp->height<<16));
 patch(p,0x128,0x1fff1fff,0);
 /* sunxi_isp_set_load_ddr sets the channel's input_bit to the sample depth. */
 patch(p,0x198,0x1f0,isp->input_bits<<4);
 /* Source module0/module1 disable-all setters. No 3A, WB, lens, gamma,
  * CEM, temporal history or auxiliary image addressing is enabled. */
 put(p+0x130,0);put(p+0x134,0);
 a733_vipp_unity_parameters(v,isp->width,isp->height);
 isp->configured=1;
 return 1;
}
/* Check the owner's local gates and MBUS resets first (manual 16.1.8).
 * Only an exclusive cold owner can exclude outstanding predecessor traffic.
 * ISP_STATUS_IDLE and VIPP_STATUS_IDLE describe their internal state alone. */
static const struct {uintptr_t address;uint32_t mask,value;} entry[]={
 {CCU,0x80000003,3},{CCU+4,0x101,0x101},
 {CCU+8,0x00100311,0x11},{CCU+0xc,0x00310101,0x10101},
 {TOP,0x000ff00d,0},{TOP+4,0x00ff0011,0},
 {ISP,UINT32_MAX,0},
 {ISP+0x20,UINT32_MAX,0},{ISP+0x50,UINT32_MAX,0},{ISP+0x80,UINT32_MAX,0},{ISP+0xb0,UINT32_MAX,0},
 {ISP+0x28,UINT32_MAX,0},{ISP+0x58,UINT32_MAX,0},{ISP+0x88,UINT32_MAX,0},{ISP+0xb8,UINT32_MAX,0},
 {ISP+0x34,0xffff,0},
 {VIPP,0x53,0},{VIPP+0x20,UINT32_MAX,0},{VIPP+0x24,UINT32_MAX,0},{VIPP+0x38,0xffff,0},
 {VIPP+0x40,0x15,0},{VIPP+0x80,0x15,0},{VIPP+0xc0,0x15,0},{VIPP+0x100,0x15,0},
 {DMA,1,0},{DMA+0x100,UINT32_MAX,0},
 {DMA+8,0x3fff3fff,0},{DMA+0xc,0x07ff07ff,0},
 /* DMA140, manual 16.1.14. A cleared CAP_EN does not imply idle CAP_STA. */
#define DMA_IDLE(base) {DMA+base,0x183,0},{DMA+base+0x4c,1,0},{DMA+base+0x50,UINT32_MAX,0}
 DMA_IDLE(0x200),DMA_IDLE(0x400),DMA_IDLE(0x600),DMA_IDLE(0x800)
#undef DMA_IDLE
};
struct step {uintptr_t address;uint32_t mask,value;unsigned kind;};
/* kind0 checked masked update; kind1 W1C and verify zero;
 * kind3 VIPP para-ready update; kind4 mapped address. */
static const struct step prepare[]={
 {CCU+8,0x00011000,0x00011000,0}, /* ISP0 bridge channel 0 both ways. */
 {TOP,0x0011110d,0x00011009,0}, /* TOP, ISP bridge and channel0; SRAM awake. */
 {TOP+0x30,15,0,0},{TOP+0xa0,15,0,0}, /* ISP0 CH0 -> VIPP0. */
 {TOP+8,0x073f00ff,0x060c0008,0}, /* COMBO, ISPFE Bayer mode 12, delay 8. */
 {TOP+0x20,UINT32_MAX,0,0},
 {TOP+0x24,UINT32_MAX,A733_ISP0_INPUT,4},
 {TOP+0x28,0x1fff1fff,0,0},
 {ISP,7,5,0}, /* enabled, online, top capture. */
 {ISP+0x2c,UINT32_MAX,UINT32_MAX,1},
 {ISP+0x3c,UINT32_MAX,A733_ISP0_SAVE,4},
 {ISP+0x40,UINT32_MAX,A733_ISP0_SAVE_LOAD,4},
 /* sunxi_isp.c (ISP600) sets table flags, load address and READY before
  * capture_start. READY may self-clear before CAP and feedback are set. */
 {ISP+0x20,0x601fe703,0x8200,0},
 {ISP+0x24,UINT32_MAX,A733_ISP0_LOAD,4},
 {ISP+0x20,0x601fe703,0x8202,0},
 {ISP+0x20,0x601fe701,0x60008201,0}
};
#define PREPARE (sizeof(prepare)/sizeof(*prepare))
static struct step prepared(const struct a733_isp0 *s)
{
 unsigned i=s->index;
 if(i<PREPARE){
  struct step p=prepare[i];
  if(p.kind==4)p.value=(uint32_t)(s->spans[p.value].iova>>2);
  /* Both depths use Bayer mode 12 and two bytes per sample. Only
   * PTN_GEN_DATA_WIDTH changes (vin_video.c, manual 16.1.9.3). */
  if(p.address==TOP+8)p.value|=(s->input_bits==10?1u:2u)<<20;
  if(p.address==TOP+0x20)p.value=2u*s->plane_bytes;
  if(p.address==TOP+0x28)p.value=s->width|(s->height<<16);
  return p;
 }
 const struct a733_vipp_step *e=&a733_vipp_enable[i-PREPARE];
 if(e->kind==A733_VIPP_ADDRESS)return (struct step){VIPP+e->off,UINT32_MAX,(uint32_t)(s->spans[A733_ISP0_VIPP].iova>>2),0};
 return (struct step){VIPP+e->off,e->mask,e->value,e->kind==A733_VIPP_W1C?1u:e->kind==A733_VIPP_READY?3u:0u};
}
static int fail(struct a733_isp0 *s){s->fault=1;return -1;}
static int timely(struct a733_isp0 *s)
{return a733_camera_clock(s->ops.now,s->context,&s->last_now,s->deadline)?1:fail(s);}
static int read32(struct a733_isp0 *s,uintptr_t a,uint32_t *v)
{
 if(timely(s)!=1||s->ops.read(s->context,a,v)!=1)return fail(s);
 s->last_address=a;s->last_read=*v;
 return timely(s);
}
static int write32(struct a733_isp0 *s,uintptr_t a,uint32_t v)
{return timely(s)==1&&s->ops.write(s->context,a,v)==1&&timely(s)==1?1:fail(s);}
static struct a733_iommu_span span(uint32_t bytes,unsigned access)
{return (struct a733_iommu_span){.bytes=(bytes+4095u)&~4095u,.access=access};}
int a733_isp0_init(struct a733_isp0 *s,const struct a733_isp0_ops *ops,void *ctx,uint64_t deadline,
                   uint32_t width,uint32_t height,uint32_t input_bits)
{
 if(!s||s->initialized||!ops||!ops->now||!ops->read||!deadline)return 0;
 if(input_bits!=10&&input_bits!=12)return 0;
 /* A733 datasheet 3.7.1 limits online input to 3264 x 4224. NV16 uses the width
  * as a 16-byte aligned DMA stride. BGGR tiles are two rows high. */
 if(width<192||width>3264||(width&15)||height<128||height>4224||(height&1))return 0;
 const uint32_t plane=width*height,uv=(plane+63u)&~63u;
 *s=(struct a733_isp0){.ops=*ops,.context=ctx,.deadline=deadline,.initialized=1,
   .width=width,.height=height,.input_bits=input_bits,.plane_bytes=plane,.uv_offset=uv,.spans={
    [A733_ISP0_INPUT]=span(2u*plane+64u,A733_IOMMU_READ),
    [A733_ISP0_LOAD]=span(A733_ISP0_LOAD_BYTES,A733_IOMMU_READ),
    [A733_ISP0_SAVE]=span(A733_ISP0_SAVE_BYTES,A733_IOMMU_WRITE),
    [A733_ISP0_SAVE_LOAD]=span(A733_ISP0_SAVE_LOAD_BYTES,A733_IOMMU_READ|A733_IOMMU_WRITE),
    [A733_ISP0_VIPP]=span(1024,A733_IOMMU_READ),
    [A733_ISP0_NV16]=span(uv+plane,A733_IOMMU_WRITE)}};
 return 1;
}
int a733_isp0_entry(struct a733_isp0 *s)
{
 if(!s||!s->initialized||s->entry_ok||s->fault)return -1;
 for(;s->index<sizeof(entry)/sizeof(*entry);++s->index){
  uint32_t v;
  if(read32(s,entry[s->index].address,&v)!=1||
     (v&entry[s->index].mask)!=entry[s->index].value)return fail(s);
 }
 s->entry_ok=1;s->index=0;
 return 1;
}
int a733_isp0_poll(struct a733_isp0 *s)
{
 if(!s||!s->entry_ok||!s->configured||s->phase||s->fault)return -1;
 if(timely(s)!=1)return -1;
 if(s->armed)return 1;
 if(!s->index){
  if(!s->ops.write||!s->ops.attach||!s->ops.scan_group)return fail(s);
  for(unsigned i=0;i<A733_ISP0_BUFFERS;++i){
   const struct a733_iommu_span *b=&s->spans[i];
   if(!b->iova||(b->iova&4095)||b->iova>A733_IOMMU_IOVA_LIMIT-b->bytes)return fail(s);
  }
  s->attach_result=s->ops.attach(A733_ISP0_MASTERS,s->spans,A733_ISP0_BUFFERS);
  if(s->attach_result!=1)return fail(s);
 }
 const struct step step=prepared(s),*p=&step;uint32_t v;
 if(read32(s,p->address,&v)!=1)return -1;
 uint32_t value=p->kind==1?p->value:(v&~p->mask)|p->value;
 if(write32(s,p->address,value)!=1||read32(s,p->address,&v)!=1)return -1;
 /* PARA_READY can clear after loading; capture/bypass remain checked. */
 uint32_t mask=p->address==ISP+0x20?p->mask&~2u:p->kind==3?A733_VIPP_READY_VERIFY:p->mask;
 if(p->kind==1?v!=0:(v&mask)!=(value&mask))return fail(s);
 if(++s->index==PREPARE+A733_VIPP_ENABLE_STEPS)s->armed=1;
 return s->armed?1:0;
}
int a733_isp0_trigger(struct a733_isp0 *s)
{
 uint32_t v;if(!s||!s->armed||s->started||s->phase||s->fault)return -1;
 /* READY can start parameter DMA before the owner arms DMA0. Check both
  * parameter engines and their translations before starting the reader. */
 const uint64_t y=s->spans[A733_ISP0_NV16].iova;
 if(read32(s,DMA+0x200,&v)!=1||(v&0x183u)!=1||
    read32(s,DMA+0x220,&v)!=1||v!=(y>>2)||
    read32(s,DMA+0x228,&v)!=1||v!=((y+s->uv_offset)>>2)||
    read32(s,DMA+0x24c,&v)!=1||(v&1u)||read32(s,DMA+0x254,&v)!=1||v||
    read32(s,ISP+0x2c,&v)!=1||(v&~ISP_EVENTS)||
    read32(s,VIPP+0x30,&v)!=1||(v&~VIPP_LOAD)||
    read32(s,TOP+4,&v)!=1||(v&0x00ff0010)||
    s->ops.scan_group(A733_ISP0_MASTERS)!=1)return fail(s);
 /* Source generation_en writes cycle0, GEN1 then START1. START auto-clears. */
 if(write32(s,TOP+4,(v&~0x00ff0011u)|1)!=1||
    write32(s,TOP+4,(v&~0x00ff0011u)|0x11)!=1)return -1;
 s->started=1;return 1;
}
int a733_isp0_complete(struct a733_isp0 *s)
{
 if(!s||!s->started||s->phase||s->fault)return -1;
 uint32_t i,v,p;if(read32(s,ISP+0x2c,&i)!=1||read32(s,VIPP+0x30,&v)!=1||read32(s,TOP+4,&p)!=1)return -1;
 if((i&~ISP_EVENTS)||(v&~VIPP_LOAD)||(p&0x00ff0000)||!(p&1))return fail(s);
 /* dma140 channel 0: CD_PD, FD_PD, LC_PD and VS_PD are normal.
  * CD_PD and idle CAP_STA are separate checks (manual 16.1.14.35-37). */
 uint32_t dma,active;
 if(read32(s,DMA+0x254,&dma)!=1||(dma&~0xa3u)||read32(s,DMA+0x24c,&active)!=1)return fail(s);
 if((i&0xc)!=0xc||v!=VIPP_LOAD||(p&0x10)||!(dma&1u)||(active&1u))return 0;
 /* The DMA140 debug words start at zero on cold entry (16.1.14.3-4).
  * Unequal FIFO pointers or request/response counts may indicate queued
  * writes. Matching counts cannot prove retirement: the fields are only
  * 11 bits and the manual does not specify BRDY timing or wrap behavior. */
 uint32_t fifo,count;
 if(read32(s,DMA+8,&fifo)!=1||read32(s,DMA+0xc,&count)!=1)return -1;
 if(((fifo^(fifo>>16))&0x3fffu)||((count^(count>>16))&0x7ffu))return 0;
 if(s->ops.scan_group(A733_ISP0_MASTERS)!=1||timely(s)!=1)return fail(s);
 s->isp_status=i;s->vipp_status=v;s->pattern_status=p;return 1;
}
int a733_isp0_rearm(struct a733_isp0 *s)
{
 uint32_t v;
 if(!s||!s->initialized||s->fault||!s->started)return -1;
 if(!s->phase){
  if(!s->armed||a733_isp0_complete(s)!=1)return fail(s);
  s->armed=0;s->phase=1;return 0;
 }
 /* ISP600's PARA_LOAD handler refreshes update flags/load address and READY
  * before restarting TOP. VIPP reloads its unchanged unity parameters so each
  * capture has fresh load completion. No address or parameter RAM changes. */
 const struct step again[]={
  {ISP+0x2c,UINT32_MAX,s->isp_status,1},
  {VIPP+0x30,UINT32_MAX,s->vipp_status,1},
  {ISP+0x24,UINT32_MAX,(uint32_t)(s->spans[A733_ISP0_LOAD].iova>>2),0},
  {ISP+0x20,0x601fe703,0x60008203,0},
  {VIPP+0x40,0x15,5,3}
 };
 const struct step *p=&again[s->phase-1];
 if(read32(s,TOP+4,&v)!=1)return -1;
 if((v&0x00ff0011)!=1)return fail(s);
 if(read32(s,p->address,&v)!=1)return -1;
 /* Do not erase an error that arrived after the completion observation. */
 if(p->kind==1&&v!=p->value)return fail(s);
 uint32_t value=p->kind==1?p->value:(v&~p->mask)|p->value;
 if(write32(s,p->address,value)!=1||read32(s,p->address,&v)!=1)return -1;
 uint32_t mask=p->kind==3?A733_VIPP_READY_VERIFY:p->address==ISP+0x20?p->mask&~2u:p->mask;
 if(p->kind==1?v!=0:(v&mask)!=(value&mask))return fail(s);
 if(++s->phase<=sizeof(again)/sizeof(*again))return 0;
 s->phase=0;s->armed=1;s->started=0;
 s->isp_status=s->vipp_status=s->pattern_status=0;return 1;
}
