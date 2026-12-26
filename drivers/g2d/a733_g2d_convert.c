/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright(c) 2020 - 2023 Allwinner Technology Co.,Ltd. All rights reserved. */
/*
 * Copyright (c) 2007-2019 Allwinnertech Co., Ltd.
 * Author: zhengxiaobin <zhengxiaobin@allwinnertech.com>
 *
 * This software is licensed under the terms of the GNU General Public
 * License version 2, as published by the Free Software Foundation, and
 * may be copied, distributed, and modified under those terms.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 */
/* Bounded FreeRTOS RCQ adaptation; source pins: drivers/g2d/sources.json. */
/* The RCQ command page of one YUV-to-RGB conversion with scaling (include/a733_g2d_convert.h states the job and its
 * refusals; docs/g2d-os.md#camera-frame-conversion). checks/g2d-convert-words.py compares every register word with a
 * transcription of the vendor functions and the generated tables. Integer only. */
#include "a733_g2d.h"
#include "a733_g2d_scaler.h"
#include "a733_g2d_convert.h"
#include "a733_g2d_csc_tables.h"
#include "g2d_mixer_type.h"
#include <string.h>

/* The tables come from tools/g2d-csc-tables.py, which derives them from the BT.601 and BT.709 matrices. */
const int32_t *a733_g2d_csc_table(uint32_t c){return c-1u<4u?a733_g2d_csc_tables[c-1u]:NULL;}
struct head { uint32_t low,len,dirty,offset; };
_Static_assert(sizeof(struct head)==16,"RCQ descriptor");
static void block(uint8_t *memory,uint32_t rcq,unsigned h,unsigned at,unsigned size,unsigned offset)
{
    ((struct head *)(void *)memory)[h]=(struct head){rcq+at,size,1,offset};
}
/* All plane addresses use the low 32 bits. Check the entire crop before
 * narrowing its origin, including the last chroma sample of odd crops. */
static uint64_t origin(uint32_t base,uint32_t stride,uint32_t x,uint32_t y,uint32_t w,uint32_t h,uint32_t bytes)
{
    if(((uint64_t)x+w)*bytes>stride)return UINT64_MAX;
    const uint64_t first=base+(uint64_t)stride*y+(uint64_t)x*bytes;
    if(first>UINT32_MAX||first+(uint64_t)stride*(h-1)+w*bytes>UINT64_C(0x100000000))return UINT64_MAX;
    return first;
}
int a733_g2d_convert_commands(void *memory,size_t capacity,const struct a733_g2d_convert *c,uint32_t rcq_iova)
{
    if(!memory||!c||(uintptr_t)memory%32||capacity!=4096||(rcq_iova&4095))return 0;
    const uint32_t w=c->w,h=c->h,ow=c->ow,oh=c->oh;
    const int32_t *table=a733_g2d_csc_table(c->csc);
    const int planar=c->format==A733_G2D_YUV420_PLANAR;
    const int yuv420=planar||c->format==A733_G2D_NV12;
    const int packed=c->format-A733_G2D_YUV422_PACKED_FIRST<=A733_G2D_YUV422_PACKED_LAST-A733_G2D_YUV422_PACKED_FIRST;
    if((!packed&&!yuv420&&c->format!=A733_G2D_YUV422_SP_A&&c->format!=A733_G2D_YUV422_SP_B)||c->out_format>7||!table||
       !a733_g2d_mixer_valid(w,h,ow,oh)||(c->sx&1)||
       (packed&&((w&1)||w>A733_G2D_VSU_MAX_INPUT||c->chroma||c->chroma_stride))||
       ((c->luma|c->chroma|c->cr|c->output|c->luma_stride|c->chroma_stride|c->output_stride)&3))return 0;
    if((yuv420&&(c->sy&1))||(!planar&&c->cr))return 0;
    /* g2d_vlayer_set (g2d_ovl_v.c 276-324) halves both coordinates for 4:2:0.
     * Explicit addresses go directly to the layer. The single-buffer adapter
     * in g2d.c 334-337 swaps offsets and does not describe our YU12 layout. */
    const uint64_t luma=origin(c->luma,c->luma_stride,c->sx,c->sy,w,h,packed?2:1);
    const uint32_t cx=c->sx/2,cy=yuv420?c->sy/2:c->sy,crop_w=(w+1)/2,crop_h=yuv420?(h+1)/2:h;
    const uint64_t chroma=packed?0:origin(c->chroma,c->chroma_stride,cx,cy,crop_w,crop_h,planar?1:2);
    const uint64_t cr=planar?origin(c->cr,c->chroma_stride,cx,cy,crop_w,crop_h,1):0;
    const uint64_t out=origin(c->output,c->output_stride,c->dx,c->dy,ow,oh,4);
    if((luma|chroma|cr|out)>>32)return 0;
    /* g2d_ovl_v_calc_coarse, the semi-planar and planar cases (g2d_ovl_v.c 97-158): a source eight times wider or four
     * times taller than the output is decimated before the scaler, and the scaler reads at most 2048 columns. The
     * packed case (88-95) decimates nothing. */
    uint32_t midw=w,midh=h,hd0=0,hd1=0,vd=0;
    if(packed){/* w is at most 2048 */}
    else if(w>=ow<<3){
        midw=ow<<3;if(midw>A733_G2D_VSU_MAX_INPUT)midw=A733_G2D_VSU_MAX_INPUT;
        hd0=midw<<16|w;hd1=midw<<15|((w+1)>>1);
    }else if(midw>A733_G2D_VSU_MAX_INPUT){
        midw=A733_G2D_VSU_MAX_INPUT;hd0=midw<<16|w;hd1=midw<<15|((w+1)>>1);
    }
    if(!packed&&h>=oh<<2){midh=oh<<2;vd=midh<<16|h;}
    /* The step has 19 fractional bits and four integer bits. */
    const uint32_t hstep=(uint32_t)(((uint64_t)midw<<19)/ow);
    const uint32_t vstep=(uint32_t)(((uint64_t)midh<<19)/oh);
    if((hstep|vstep)>=(1u<<23))return 0;
    memset(memory,0,capacity);uint8_t *p=memory;
    struct g2d_mixer_ovl_v_reg *v=(void *)(p+128);
    struct g2d_mixer_bld_reg *b=(void *)(p+384);
    struct g2d_mixer_write_back_reg *wb=(void *)(p+832);
    struct g2d_mixer_video_scaler_reg *vs=(void *)(p+1024);
    _Static_assert(1024+sizeof(*vs)<=4096,"VSU fits the command page");
    _Static_assert(384+sizeof(*b)<=832&&128+sizeof(*v)<=192,"blocks do not overlap");
    const uint32_t size=(ow-1)|((oh-1)<<16);
    /* g2d_vlayer_set: format, alpha mode 0 (pixel alpha), plane alpha 0xff, the layer enabled; no fill colour. */
    v->ovl_attr.dwval=UINT32_C(0xff000001)|(c->format<<8);
    v->ovl_mem.dwval=v->ovl_winsize.dwval=(w-1)|((h-1)<<16);
    v->ovl_mem_pitch0=c->luma_stride;v->ovl_mem_pitch1=c->chroma_stride;
    v->ovl_mem_low_addr0=(uint32_t)luma;v->ovl_mem_low_addr1=(uint32_t)chroma;
    if(planar){v->ovl_mem_pitch2=c->chroma_stride;v->ovl_mem_low_addr2=(uint32_t)cr;}
    v->hor_down_sample0.dwval=hd0;v->hor_down_sample1.dwval=hd1;
    v->ver_down_sample0.dwval=vd;v->ver_down_sample1.dwval=yuv420&&vd?(midh<<15)|((h+1)>>1):vd;
    /* g2d_vsu_para_set, the 4:2:2 semi-planar case (g2d_scal.c 270-312, 361-383, 453-475): the scaler on with the
     * coefficient access and the YUV filter type, the luma steps at full rate, the chroma at half width with the
     * horizontal step register at half the luma's, Lanczos banks for both horizontal filters and the vertical one,
     * and every phase 0. The packed case (339-360) differs in filter_type 0 (287-290) and the linear vertical bank. */
    const uint32_t cw=(midw+1)>>1;
    vs->vs_ctrl.dwval=packed?0x101:0x10101;vs->out_size.dwval=size;vs->glb_alpha.dwval=255;
    vs->y_ch_size.dwval=(midw-1)|((midh-1)<<16);
    vs->y_hor_step.dwval=hstep<<1;vs->y_ver_step.dwval=vstep<<1;
    /* For 4:2:0 g2d_scal.c 384-404 halves the vertical chroma step too.
     * Lines 453-463 write 0xfffc0000 despite the different phase in the comment. */
    const uint32_t ch=yuv420?(midh+1)/2:midh;
    vs->c_ch_size.dwval=(cw-1)|((ch-1)<<16);
    vs->c_hor_step.dwval=hstep;vs->c_ver_step.dwval=yuv420?vstep:vstep<<1;
    if(yuv420)vs->c_hor_phase.dwval=vs->c_ver_phase.dwval=UINT32_C(0xfffc0000);
    memcpy(vs->vs_y_ch_hor_filter_coef,a733_g2d_filter(hstep),32*4);
    memcpy(vs->vs_c_ch_hor_filter_coef,a733_g2d_filter(hstep>>1),32*4);
    memcpy(vs->vs_y_ch_ver_filter_coef,packed?a733_g2d_linear:a733_g2d_filter(vstep),32*4);
    /* The blender: source-over, ROP 0xf0 and pipe 0 with its fill colour over the output rectangle, as g2d_bsp_bitblt
     * sets them (g2d_mixer.c 332-339), and the output size (bld_out_setting, straight alpha). The colour conversion
     * follows g2d_bsp_bld's order (g2d_mixer.c 216-220 and 287): csc0 converts at pipe 0's input
     * (bld_csc_reg_set(0, ...), g2d_bld.c 261-264, at blender + 0x110) and the blender works in RGB (bld_cs_set with
     * an RGB format: out_color 0). When the blender works in YUV and csc2 converts its output, as g2d_bsp_bitblt sets
     * it, luma below 16 reaches csc2 as 16 (docs/g2d-os.md#second-conversion-stage). The fill colours are
     * bld_csc_reg_set's (g2d_bld.c 257-258). */
    b->bld_en_ctrl.dwval=0x101;b->bld_fill_color[0]=b->bld_fill_color[1]=0x00108080;
    b->mem_size[0].dwval=size;b->out_size.dwval=size;
    b->bld_ctrl.dwval=0x03010301;b->rop_ctrl.dwval=0xf0;b->ch3_index0.dwval=0x41000;
    b->out_color.dwval=0;b->cs_ctrl.dwval=1;
    memcpy(&b->csc0_coeff0_reg0,table,12*4);
    /* g2d_wb_set (g2d_wb.c 100-170): the output format, size, pitch and first pixel. */
    wb->wb_attr.dwval=c->out_format;wb->data_size.dwval=size;wb->pitch0=c->output_stride;wb->laddr0=(uint32_t)out;
    block(p,rcq_iova,0,128,sizeof(*v),G2D_V0);
    block(p,rcq_iova,1,192,4,G2D_UI0);block(p,rcq_iova,2,224,4,G2D_UI1);block(p,rcq_iova,3,256,4,G2D_UI2);
    block(p,rcq_iova,4,1024,sizeof(*vs),G2D_VSU);
    block(p,rcq_iova,5,384,sizeof(*b),G2D_BLD);block(p,rcq_iova,6,832,sizeof(*wb),G2D_WB);
    /* The eighth header is the even-count zero-dirty terminator. */
    return 1;
}
