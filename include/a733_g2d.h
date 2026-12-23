/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNSTONE_A733_G2D_H
#define SUNSTONE_A733_G2D_H
#include <stddef.h>
#include <stdint.h>
/* A733 User Manual 14.5 limits the programmed mixer rectangles. The
 * backing surfaces can be larger because V0 and write-back take origins. */
static inline int a733_g2d_mixer_valid(uint32_t w,uint32_t h,uint32_t ow,uint32_t oh)
{
    return w-1u<7680&&h-1u<7680&&ow-1u<2048&&oh-1u<2048&&
           w<=16*ow&&h<=16*oh&&ow<=32*w&&oh<=32*h;
}
/* Pinned sunxi-g2d.h codes for the eight 32-bit RGB orders, 0 through 7. */
#define A733_G2D_FORMAT_ARGB8888 0u
#define A733_G2D_FORMAT_BGRX8888 7u
#define A733_G2D_FILL 1u
#define A733_G2D_BLIT 2u
#define A733_G2D_SRCOVER_SOLID 3u
#define A733_G2D_SCALE2X 4u
#define A733_G2D_SCALE 5u
#define A733_G2D_SRCOVER_IMAGE 6u
/* One fill, source-copy, source-over-solid, 2x enlargement, general
 * scaling or image-over-image operation. ARGB8888 uses little-endian B,G,R,A
 * bytes. Only the selected destination rectangle is modified.
 * Source-over uses straight per-pixel source alpha and an opaque color background.
 * Scale2x uses even destination w/h and a source crop of w/2 by h/2.
 * General scaling reads an sw by sh crop at sx,sy for any other destination
 * size, enlarging or reducing. Copy and general scaling may convert between
 * the eight 32-bit RGB orders: format describes the source and output_format
 * the destination. Image-over-image blends a w by h foreground at sx,sy, with
 * per-pixel alpha times plane alpha, over a w by h background at bx,by of the
 * same upload, keeping the background's own per-pixel alpha. Every extension
 * word an operation does not use must be zero. width, height and stride
 * describe the output. Every operation except fill supplies a source. */
struct a733_g2d_operation {
    uint32_t sw,sh,bx,by,alpha,output_format;
    uint32_t source_width,source_height,source_stride;
    uint32_t width,height,stride,format,op,dx,dy,w,h,sx,sy,color;
};
/* Nonzero w by h at x,y lies within width by height. Subtraction avoids
 * overflow, and w-1 wraps to the maximum for zero, so one compare checks both. */
static inline int a733_g2d_inside(uint32_t x,uint32_t y,uint32_t w,uint32_t h,uint32_t width,uint32_t height)
{return x<width&&y<height&&w-1u<width-x&&h-1u<height-y;}
static inline int a733_g2d_geometry_valid(const volatile struct a733_g2d_operation *s)
{
    if(!s)return 0;
    uint32_t width=s->width,height=s->height,stride=s->stride,op=s->op,w=s->w,h=s->h;
    uint32_t color=s->color,sw=s->sw,sh=s->sh,alpha=s->alpha;
    /* Words an operation does not use must be zero; only copy and general
     * scaling convert formats. */
    uint32_t scale=sw|sh,background=s->bx|s->by|alpha,formats=s->format|s->output_format;
    if(width>stride/4||(stride&3)||formats>A733_G2D_FORMAT_BGRX8888||
       !a733_g2d_inside(s->dx,s->dy,w,h,width,height)||
       (op!=A733_G2D_SCALE&&scale)||(op!=A733_G2D_SRCOVER_IMAGE&&background)||
       (op!=A733_G2D_BLIT&&op!=A733_G2D_SCALE&&formats))return 0;
    if(op==A733_G2D_FILL)return !(s->sx|s->sy|s->source_width|s->source_height|s->source_stride)&&
        a733_g2d_mixer_valid(w,h,w,h);
    width=s->source_width;height=s->source_height;stride=s->source_stride;
    if(width>stride/4||(stride&3))return 0;
    if(op==A733_G2D_SCALE2X){if((w|h)&1)return 0;sw=w/2;sh=h/2;}
    /* An identical-size scale is a copy, which leaves the scaler disabled. */
    else if(op==A733_G2D_SCALE){if(sw==w&&sh==h)return 0;}
    else if(op==A733_G2D_SRCOVER_SOLID){if((color>>24)!=255)return 0;color=0;sw=w;sh=h;}
    else if(op==A733_G2D_BLIT||op==A733_G2D_SRCOVER_IMAGE){sw=w;sh=h;}
    else return 0;
    return !color&&a733_g2d_mixer_valid(sw,sh,w,h)&&(op!=A733_G2D_SRCOVER_IMAGE||(alpha&&alpha<=255&&
        a733_g2d_inside(s->bx,s->by,w,h,width,height)))&&
        a733_g2d_inside(s->sx,s->sy,sw,sh,width,height);
}
#define A733_G2D_BASE UINT32_C(0x05440000)
/* PERI0_300M divided by one: 300 MHz, the vendor rate (sun60iw2p1.dtsi:3383-3384,
 * assigned-clock-rates of the g2d node; g2d_parents[0] in ccu-sun60iw2.c). */
#define A733_G2D_MODULE UINT32_C(0x00000000)
#define A733_G2D_MODULE_HZ UINT32_C(300000000)
/* Supply the device addresses of the first pixels before the operation's
 * x and y offsets. The 4096-byte command page needs its own page-aligned,
 * uncached read-only IOMMU mapping. */
int a733_g2d_commands_at(void *,size_t,const struct a733_g2d_operation *,uint32_t source_iova,uint32_t output_iova,
    uint32_t rcq_iova);
#endif
