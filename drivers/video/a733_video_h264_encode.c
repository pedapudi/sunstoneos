/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "sunstone_stack_callbacks.h"
#include "a733_video_h264_encode.h"
#include "a733_range.h"
#include "a733_video_jpeg_encode.h"
/* Format data and fixed controls verified against pinned A733 H264InitSPS/PPS/EncSliceHeader and h264EncFrame; checks/video-encode-h264.py
 * compares everything below with the library's own run over a grid of sizes. No opaque library is linked; hardware alone generates
 * entropy/reconstruction. */
static uint32_t up(uint32_t x,uint32_t n){return (x+n-1u)/n*n;}
static uint32_t ceil_div(uint32_t x,uint32_t n){return (x+n-1u)/n;}
int a733_h264_encode_sizes(uint32_t width,uint32_t height,uint32_t stride,uint32_t format,struct a733_h264_encode_sizes *z)
{
 if(!z||width<A733_H264_ENCODE_MIN_WIDTH||height<A733_H264_ENCODE_MIN_HEIGHT||((width|height)&1u)||
    (uint64_t)ceil_div(width,16)*ceil_div(height,16)>A733_H264_ENCODE_MAX_MACROBLOCKS)return 0;
 /* The jpeg limits (sides to 8192, stride and format) apply to the planes read from the source. */
 uint32_t input=a733_jpeg_encode_picture_bytes(width,height,stride,format);
 if(!input)return 0;
 /* H264InitVer2: the reconstruction is a luma plane of 64-row groups and a chroma plane of 128-row groups, each row of the
  * 16-aligned width rounded up to 32; the library measures the luma rows from the 16-aligned height plus 71 (0x24b94). */
 const uint32_t w16=up(width,16),h16=up(height,16),pitch=up(w16,32);
 const uint32_t luma=((h16+71u)&~63u)*pitch,chroma=(((h16+127u)&~127u)*pitch)>>1;
 /* The auxiliary buffer (0x250c4 onwards): per 8 rows of the 16-aligned height plus 72, a row of two 32-aligned macroblock
  * columns plus 32 for every 48 columns. */
 const uint32_t mw=w16/16,mh=h16/16,aux=(2u*up(mw,32)+32u*ceil_div(mw,48))*((h16+72u)>>3);
 *z=(struct a733_h264_encode_sizes){.input=input,.recon=luma+chroma,.recon_y=luma,.aux=aux,.line=8u*w16,.misc=500u+12u*mh};
 return 1;
}
uint32_t a733_h264_encode_level(uint32_t width,uint32_t height)
{
 /* Level 3.1 up: the frame size limit and the macroblock rate limit at 30 pictures per second (H.264 table A-1). */
 static const struct {uint8_t level;uint16_t macroblocks;} levels[]={{31,3600},{40,8192},{42,8704},{50,19660},{51,32768},{52,36864}};
 const uint32_t mbs=ceil_div(width,16)*ceil_div(height,16);
 for(unsigned i=0;i<sizeof(levels)/sizeof(levels[0]);++i)if(mbs<=levels[i].macroblocks)return levels[i].level;
 return 0;
}
void a733_h264_encode_misc(uint32_t height,uint8_t *misc,uint32_t bytes)
{
 /* With every row weight equal the running total after row i is i+1. The library scales it by 38, 26, 45, 19, 51 and 13 over 32
  * (0x2b3a8) and stores the six words in the order 0, 2, 4, 1, 3, 5 (the byte stores from 0x2b494). */
 static const uint8_t scale[6]={38,26,45,19,51,13},order[6]={0,2,4,1,3,5};
 const uint32_t rows=ceil_div(up(height,16),16);
 for(uint32_t i=0;i<512&&i<bytes;++i)misc[i]=0;
 for(uint32_t r=0;r+1<rows&&512u+12u*(r+1)<=bytes;++r)
  for(unsigned k=0;k<6;++k){
   const uint32_t t=((r+1u)*scale[order[k]])>>5;
   misc[512u+12u*r+2u*k]=(uint8_t)t;misc[512u+12u*r+2u*k+1u]=(uint8_t)(t>>8);
  }
}
struct bits {uint8_t *out;size_t at;};
static void put_bit(struct bits *b,unsigned v){if(!(b->at&7u))b->out[b->at>>3]=0;if(v)b->out[b->at>>3]|=(uint8_t)(0x80u>>(b->at&7u));++b->at;}
static void put_ue(struct bits *b,uint32_t v)
{
 const uint64_t x=(uint64_t)v+1;unsigned n=0;while((x>>n)>1u)++n;
 for(unsigned i=0;i<n;++i)put_bit(b,0);
 for(unsigned i=n+1;i;--i)put_bit(b,(unsigned)(x>>(i-1))&1u);
}
size_t a733_h264_encode_headers(uint32_t width,uint32_t height,uint8_t out[A733_H264_ENCODE_HEADERS_MAX])
{
 struct a733_h264_encode_sizes z;
 if(!out||!a733_h264_encode_sizes(width,height,width,0,&z))return 0;
 /* High profile, no constraint flags, the level; then the sequence parameters: id 0, 4:2:0 at 8 bits with no bypass or scaling lists
  * (the High profile's extra fields), 12-bit frame number and picture order count (type 0), one reference, no gaps, the size in
  * macroblocks, frame coding, direct 8x8 inference on, the crop of the padding to whole macroblocks in units of two pixels,
  * no VUI, and the stop bit. The device always codes the 8x8 transform (the stream a Baseline header declares does not
  * decode: its macroblocks carry transform_size_8x8_flag), so the sets declare what it writes. */
 static const uint8_t head[]={0,0,0,1,0x67,0x64,0};
 for(unsigned i=0;i<sizeof(head);++i)out[i]=head[i];
 out[7]=(uint8_t)a733_h264_encode_level(width,height);
 struct bits b={out+8,0};
 const uint32_t mw=ceil_div(width,16),mh=ceil_div(height,16),right=(mw*16-width)/2,bottom=(mh*16-height)/2;
 put_ue(&b,0);put_ue(&b,1);put_ue(&b,0);put_ue(&b,0);put_bit(&b,0);put_bit(&b,0);
 put_ue(&b,8);put_ue(&b,0);put_ue(&b,8);put_ue(&b,1);put_bit(&b,0);put_ue(&b,mw-1);put_ue(&b,mh-1);
 put_bit(&b,1);put_bit(&b,1);
 if(right||bottom){put_bit(&b,1);put_ue(&b,0);put_ue(&b,right);put_ue(&b,0);put_ue(&b,bottom);}else put_bit(&b,0);
 put_bit(&b,0);put_bit(&b,1);while(b.at&7u)put_bit(&b,0);
 size_t n=8+(b.at>>3);
 /* The picture parameter set is the same for every size: set 0 of sequence set 0, CAVLC, no field order, one slice group, one
  * reference in each list, no weighted prediction, QP and QS 26 (the encoder's fixed quantiser), no chroma offset, deblocking
  * control present, no constrained intra prediction, no redundant pictures, the 8x8 transform on, no scaling lists and no offset
  * for the second chroma plane. */
 static const uint8_t pps[]={0,0,0,1,0x68,0xce,0x3c,0xb0};
 for(unsigned i=0;i<sizeof(pps);++i)out[n+i]=pps[i];
 return n+sizeof(pps);
}
size_t a733_h264_encode_prefix(unsigned ordinal,uint8_t prefix[10])
{
 static const uint8_t idr[]={0,0,0,1,0x65,0x88,0x80,4,0,0xf};
 if(!prefix||ordinal>=A733_H264_ENCODE_GOP_FRAMES)return 0;
 if(!ordinal){for(unsigned i=0;i<sizeof(idr);++i)prefix[i]=idr[i];return sizeof(idr);}
 /* P slice: first_mb 0, slice_type 5, PPS 0, 12-bit frame_num k, 12-bit POC
  * lsb 2k and no override, as the pinned library writes for picture k. */
 uint32_t bits=0x9a000000u|(uint32_t)ordinal<<13|(uint32_t)ordinal<<2;
 prefix[0]=prefix[1]=prefix[2]=0;prefix[3]=1;prefix[4]=0x41;
 for(unsigned i=0;i<4;++i)prefix[5+i]=(uint8_t)(bits>>(24-8*i));
 return 9;
}
size_t a733_h264_encode_cursor(const struct a733_h264_encode_job *job,size_t end)
{
 /* All preceding output has been copied. Wrap in software if the space after
  * its end cannot hold the next picture's declared capacity. */
 const uint64_t ring_bytes=job->buffers[A733_H264_ENCODE_RING].bytes;
 if(end>ring_bytes||ring_bytes>A733_H264_ENCODE_MAX_RING_BYTES||job->picture_bytes>ring_bytes)return 0;
 const size_t cursor=(end+63u)&~(size_t)63u;
 return cursor>ring_bytes-job->picture_bytes?0:cursor;
}
static int fail(struct a733_h264_encode_run *s){s->state=A733_H264_ENCODE_FAULT;return -1;}
static int tick(struct a733_h264_encode_run *s)
{uint64_t n;if(SS_STACK_CALL(a733_h264_encode_ops.now_us, s->ops.now_us)(s->context,&n)!=1||!a733_deadline_admit(n,&s->last_now,s->deadline))return fail(s);return 1;}
static int rd(struct a733_h264_encode_run *s,uint32_t o,uint32_t *v)
{return SS_STACK_CALL(a733_h264_encode_ops.read, s->ops.read)(s->context,s->token,o,v,s->deadline)==1&&tick(s)==1?1:fail(s);}
static int wr(struct a733_h264_encode_run *s,uint32_t o,uint32_t v)
{return SS_STACK_CALL(a733_h264_encode_ops.write, s->ops.write)(s->context,s->token,o,v,s->deadline)==1&&tick(s)==1?1:fail(s);}
static int valid(const struct a733_h264_encode_job *j)
{
 struct a733_h264_encode_sizes z;
 if(!j||!j->input[0]||!j->input[1]||!j->frames||
    j->frames>A733_H264_ENCODE_GOP_FRAMES||!a733_h264_encode_sizes(j->width,j->height,j->stride,j->format,&z))return 0;
 /* Each buffer holds at least what the library allocates; the page-aligned spans are disjoint and below 4 GiB. */
 const uint64_t ring_bytes=j->buffers[A733_H264_ENCODE_RING].bytes;
 if(!j->picture_bytes||j->picture_bytes>ring_bytes||ring_bytes>A733_H264_ENCODE_MAX_RING_BYTES||(ring_bytes&4095u))return 0;
 const uint64_t need[A733_H264_ENCODE_BUFFERS]={z.input,z.input,j->picture_bytes,z.recon,z.recon,z.aux,z.aux,
  z.line,z.line,z.misc};
 for(unsigned i=0;i<A733_H264_ENCODE_BUFFERS;++i){
  uint64_t a=j->buffers[i].iova,n=j->buffers[i].bytes;
  if(!a||(a&4095)||n<need[i]||n>UINT32_MAX||a>UINT32_MAX-n)return 0;
  /* The two source pictures lie inside the caller's input and may be one place; every other buffer is the executor's alone. */
  for(unsigned k=0;k<i;++k)if(!(i<=A733_H264_ENCODE_INPUT1&&k<=A733_H264_ENCODE_INPUT1)&&
      a<j->buffers[k].iova+j->buffers[k].bytes&&j->buffers[k].iova<a+n)return 0;
 }
 return 1;
}
int a733_h264_encode_begin(struct a733_h264_encode_run *s,const struct a733_h264_encode_ops *o,
    void *v,const struct a733_h264_encode_job *j,uint64_t d)
{
 if(!s||s->state!=A733_H264_ENCODE_NEW||!o||!o->now_us||!o->acquire||!o->prepare||!o->prime||
  !o->read||!o->write||!o->copied||!d||!valid(j))return 0;
 uint8_t sets[A733_H264_ENCODE_HEADERS_MAX];
 const unsigned headers=(unsigned)a733_h264_encode_headers(j->width,j->height,sets);
 /* The first picture needs its parameter sets, 10 bytes of slice prefix and entropy bytes. */
 if(j->picture_bytes<=headers+10u)return 0;
 *s=(struct a733_h264_encode_run){.ops=*o,.job=*j,.context=v,.deadline=d,.state=A733_H264_ENCODE_ACQUIRE,
  .headers=headers};return tick(s)==1;
}
void a733_h264_encode_pair(const struct a733_h264_encode_job *job,unsigned ordinal,size_t cursor,unsigned index,uint32_t *off,uint32_t *value)
{
 /* The words the library writes, in its order. The values of the picture size, buffer and position words are filled in below. */
 static const uint32_t pairs[][2]={
  {0xa00,0},
  {0xa04,0},
  {0xa08,0},
  {0xa14,0},
  {0xa2c,0},
  {0xa30,0x0},
  {0xa34,0x0},
  {0xa38,0x10001000},
  {0xa70,0x0},
  {0xa74,0x0},
  {0xa78,0},
  {0xa7c,0},
  {0xa80,0},
  {0xa84,0x0},
  {0xa88,0x0},
  {0xb04,0},
  {0xb08,0},
  {0xb0c,0x0},
  {0xb10,0x8011200},
  {0xb14,0x3},
  {0xb18,0x0},
  {0xb28,0x0},
  {0xb2c,0x10001900},
  {0xb30,0x0},
  {0xb34,0x0},
  {0xb38,0x0},
  {0xb74,0x0},
  {0xc14,0x0},
  {0xc10,0x0},
  {0xc1c,0x0},
  {0xc18,0x0},
  {0xc20,0x0},
  {0xb40,0x14},
  {0xb48,0},
  {0xb4c,0},
  {0xb70,0xff000000},
  {0xb98,0x0},
  {0xbcc,0x0},
  {0xbd0,0x0},
  {0xbd4,0x0},
  {0xbd8,0x0},
  {0xbdc,0x0},
  {0xbe8,0x0},
  {0xbec,0x0},
  {0xbf0,0x0},
  {0xbf4,0x0},
  {0xb94,0x5},
  {0xcc4,0x0},
  {0xcf8,0x0},
  {0xcfc,0x0},
  {0xb3c,0x0},
  {0xb60,0x0},
  {0xb9c,0},
  {0xba0,0},
  {0xba4,0},
  {0xba8,0x0},
  {0xbb0,0},
  {0xbb4,0},
  {0xbb8,0},
  {0xbbc,0},
  {0xbc0,0},
  {0xbc4,0},
  {0xbf8,0x0},
  {0xbfc,0x0},
  {0xb88,0},
  {0xb80,0},
  {0xb84,0},
  {0xb8c,0},
 };
 *off=pairs[index][0];*value=pairs[index][1];
 /* Pairs alternate by picture parity; the IDR also names pair 0 as reference. */
 const unsigned slot=ordinal&1,prior=ordinal?slot^1:0;
 const uint32_t w=job->width,h=job->height,w16=up(w,16),mw=w16/16;
 struct a733_h264_encode_sizes z;a733_h264_encode_sizes(w,h,job->stride,job->format,&z);
 const uint32_t input=(uint32_t)job->buffers[A733_H264_ENCODE_INPUT0+slot].iova,luma=job->stride*h;
 const uint32_t recon=(uint32_t)job->buffers[A733_H264_ENCODE_RECON0+slot].iova;
 const uint32_t ref=(uint32_t)job->buffers[A733_H264_ENCODE_RECON0+prior].iova;
 /* From a width of 208 the library sets one more bit in the picture control and programs two extra words on P pictures. */
 const int wide=ordinal&&w16>192u;
 switch(*off){
 case 0xa00:*value=ceil_div(w,8)<<16|ceil_div(h,8);break;
 case 0xa2c:*value=ceil_div(h,8)<<16|ceil_div(w,8);break;
 case 0xa04:*value=mw<<16;break;case 0xa14:*value=mw;break;
 case 0xa08:*value=(ordinal?1u:0x20001u)|a733_jpeg_encode_format_code(job->format)<<24;break;
 case 0xa78:*value=input;break;case 0xa7c:*value=input+luma;break;case 0xa80:*value=input+luma+luma/4u;break;
 case 0xb04:*value=ordinal?0x410:0;break;
 case 0xb08:*value=0x1au|ceil_div(mw,48)<<10|(wide?0x100u:0);break;
 case 0xb48:*value=wide?(3u*w16/80u)<<16|w16/160u:0;break;
 case 0xb4c:*value=wide?(w16/5u)<<16|13u*w16/80u:0;break;
 case 0xb9c:*value=(uint32_t)(job->buffers[A733_H264_ENCODE_MISC].iova>>8);break;
 case 0xba0:*value=ref>>8;break;case 0xba4:*value=(ref+z.recon_y)>>8;break;
 case 0xbb0:*value=recon>>8;break;case 0xbb4:*value=(recon+z.recon_y)>>8;break;
 case 0xbb8:*value=(uint32_t)(job->buffers[A733_H264_ENCODE_AUX0+prior].iova>>8);break;
 case 0xbbc:*value=(uint32_t)(job->buffers[A733_H264_ENCODE_AUX0+slot].iova>>8);break;
 case 0xbc0:*value=(uint32_t)(job->buffers[A733_H264_ENCODE_LINE0].iova>>8);break;
 case 0xbc4:*value=(uint32_t)(job->buffers[A733_H264_ENCODE_LINE1].iova>>8);break;
 case 0xb88:*value=(uint32_t)((cursor+(ordinal?9:10))*8);break;
 case 0xb80:*value=(uint32_t)(job->buffers[A733_H264_ENCODE_RING].iova>>8);break;
 case 0xb84:*value=(uint32_t)((job->buffers[A733_H264_ENCODE_RING].iova+job->buffers[A733_H264_ENCODE_RING].bytes-1)>>8);break;
 case 0xb8c:*value=(uint32_t)(job->buffers[A733_H264_ENCODE_RING].bytes*8u);break;
 default:break;
 }
}
void a733_h264_encode_fast_pairs(const struct a733_h264_encode_job *job,unsigned ordinal,size_t cursor,uint32_t pairs[A733_H264_ENCODE_FAST_PAIRS][2])
{
 /* Between two predicted pictures the library's registers differ in the first ten words only (checks/video-encode-h264-fast.py); the
  * ring's start, end and size words (0xb80, 0xb84, 0xb8c) are written again with them because the device advances the writer's registers
  * as it encodes, as the JPEG executor's per-picture words do (the first fast start, without them, left the slice data unplaced). */
 static const uint16_t words[A733_H264_ENCODE_FAST_PAIRS]={0xa78,0xa7c,0xa80,0xb88,0xba0,0xba4,0xbb0,0xbb4,0xbb8,0xbbc,0xb80,0xb84,0xb8c};
 unsigned n=0;
 for(unsigned i=0;i<A733_H264_ENCODE_PAIRS&&n<A733_H264_ENCODE_FAST_PAIRS;++i){
  uint32_t o,v;a733_h264_encode_pair(job,ordinal,cursor,i,&o,&v);
  for(unsigned k=0;k<A733_H264_ENCODE_FAST_PAIRS;++k)if(o==words[k]){pairs[n][0]=o;pairs[n][1]=v;++n;break;}
 }
}
int a733_h264_encode_next(struct a733_h264_encode_run *s,uint64_t input_iova)
{
 if(!s||s->state!=A733_H264_ENCODE_COPIED||s->ordinal+1>=s->job.frames)return 0;
 if(tick(s)!=1)return 0;
 /* The finished picture's range is already copied; its ring bytes may be reused. */
 s->cursor=a733_h264_encode_cursor(&s->job,s->end);++s->ordinal;s->index=0;
 s->job.buffers[A733_H264_ENCODE_INPUT0+(s->ordinal&1u)].iova=input_iova;
 /* A predicted picture after a predicted picture needs only the words that moved; the reset, enables and the unchanged words stand. */
 s->fast=s->ops.write_many&&s->ordinal>=2;s->state=A733_H264_ENCODE_PRIME;return 1;
}
int a733_h264_encode_poll(struct a733_h264_encode_run *s)
{
 if(!s||s->state==A733_H264_ENCODE_NEW||s->state==A733_H264_ENCODE_FAULT)return -1;
 if(s->state==A733_H264_ENCODE_COPIED)return 1;
 if(tick(s)!=1)return -1;
 int r;uint64_t old;uint32_t o,v;
 switch(s->state){
 case A733_H264_ENCODE_ACQUIRE:
  old=s->token;r=SS_STACK_CALL(a733_h264_encode_ops.acquire, s->ops.acquire)(s->context,&s->job,s->deadline,&s->token);
  if(tick(s)!=1||r<0||r>1||!s->token||(old&&old!=s->token))return fail(s);
  if(r==1)s->state=A733_H264_ENCODE_PREPARE;break;
 case A733_H264_ENCODE_PREPARE:
  r=SS_STACK_CALL(a733_h264_encode_ops.prepare, s->ops.prepare)(s->context,s->token,&s->job,s->deadline);if(tick(s)!=1||r<0||r>1)return fail(s);
  if(r==1)s->state=A733_H264_ENCODE_PRIME;break;
 case A733_H264_ENCODE_PRIME:
  r=SS_STACK_CALL(a733_h264_encode_ops.prime, s->ops.prime)(s->context,s->token,s->ordinal,s->cursor,s->deadline);if(tick(s)!=1||r<0||r>1)return fail(s);
  if(r==1)s->state=s->fast?A733_H264_ENCODE_FAST:A733_H264_ENCODE_RESET_READ;break;
 case A733_H264_ENCODE_FAST: {
  uint32_t pairs[A733_H264_ENCODE_FAST_PAIRS][2];
  a733_h264_encode_fast_pairs(&s->job,s->ordinal,s->cursor,pairs);
  r=SS_STACK_CALL(a733_h264_encode_ops.write_many, s->ops.write_many)(s->context,s->token,pairs,A733_H264_ENCODE_FAST_PAIRS,s->deadline);
  if(r!=1||tick(s)!=1)return fail(s);
  s->state=A733_H264_ENCODE_HEADER_READY;break;
 }
 case A733_H264_ENCODE_RESET_READ:
  if(rd(s,0x804,&s->value)!=1)return -1;s->state=A733_H264_ENCODE_RESET_HIGH;break;
 case A733_H264_ENCODE_RESET_HIGH:
  if(wr(s,0x804,s->value|0x1000000)!=1)return -1;s->state=A733_H264_ENCODE_RESET_REREAD;break;
 case A733_H264_ENCODE_RESET_REREAD:
  if(rd(s,0x804,&s->value)!=1)return -1;s->state=A733_H264_ENCODE_RESET_LOW;break;
 case A733_H264_ENCODE_RESET_LOW:
  if(wr(s,0x804,s->value&~0x1000000u)!=1)return -1;s->state=A733_H264_ENCODE_ENABLE_READ;break;
 case A733_H264_ENCODE_ENABLE_READ:
  if(rd(s,0x800,&s->value)!=1)return -1;s->state=A733_H264_ENCODE_ENABLE6;break;
 case A733_H264_ENCODE_ENABLE6:
  if(wr(s,0x800,s->value|0x40)!=1)return -1;s->state=A733_H264_ENCODE_ENABLE_REREAD;break;
 case A733_H264_ENCODE_ENABLE_REREAD:
  if(rd(s,0x800,&s->value)!=1)return -1;s->state=A733_H264_ENCODE_ENABLE7;break;
 case A733_H264_ENCODE_ENABLE7:
  if(wr(s,0x800,s->value|0x80)!=1)return -1;s->state=A733_H264_ENCODE_ENABLE_CHECK;break;
 case A733_H264_ENCODE_ENABLE_CHECK:
  if(rd(s,0x800,&v)!=1)return -1;if((v&0xc0)!=0xc0)return fail(s);s->state=A733_H264_ENCODE_PROGRAM;break;
 case A733_H264_ENCODE_PROGRAM:
  a733_h264_encode_pair(&s->job,s->ordinal,s->cursor,s->index,&o,&v);if(wr(s,o,v)!=1)return -1;
  if(++s->index==A733_H264_ENCODE_PAIRS)s->state=A733_H264_ENCODE_STALE;break;
 case A733_H264_ENCODE_STALE:
  if(rd(s,0xb1c,&s->status)!=1)return -1;s->state=A733_H264_ENCODE_CLEAR;break;
 case A733_H264_ENCODE_CLEAR:
  if(wr(s,0xb1c,s->status&15)!=1)return -1;s->state=A733_H264_ENCODE_CLEAN;break;
 case A733_H264_ENCODE_CLEAN:
  if(rd(s,0xb1c,&v)!=1)return -1;if(v&15)return fail(s);
  s->state=s->ordinal?A733_H264_ENCODE_HEADER_READY:A733_H264_ENCODE_TRIGGER;break;
 case A733_H264_ENCODE_HEADER_READY:
  if(rd(s,0xb1c,&v)!=1)return -1;if(v&15)return fail(s);
  if(v&0x200)s->state=A733_H264_ENCODE_HEADER_DATA;break;
 case A733_H264_ENCODE_HEADER_DATA:
  if(wr(s,0xb20,0xf)!=1)return -1;s->state=A733_H264_ENCODE_HEADER_COMMAND;break;
 case A733_H264_ENCODE_HEADER_COMMAND:
  if(wr(s,0xb18,0x601)!=1)return -1;s->state=A733_H264_ENCODE_TRIGGER;break;
 case A733_H264_ENCODE_TRIGGER:
  if(wr(s,0xb18,8)!=1)return -1;s->state=A733_H264_ENCODE_WAIT;break;
 case A733_H264_ENCODE_WAIT:
  if(rd(s,0xb1c,&s->status)!=1)return -1;if(!(s->status&15))break;
  if((s->status&15)!=1)return fail(s);s->state=A733_H264_ENCODE_COUNT;break;
 case A733_H264_ENCODE_COUNT:
  if(rd(s,0xb90,&v)!=1)return -1;
  if(v<=(s->cursor+(s->ordinal?9:10))*8+(s->ordinal?6:0)||v%8||v/8>s->job.buffers[A733_H264_ENCODE_RING].bytes||
     v/8-s->cursor>s->job.picture_bytes-(s->ordinal?0:s->headers))return fail(s);
  s->end=v/8;s->state=A733_H264_ENCODE_COPY;break;
 case A733_H264_ENCODE_COPY:
  r=SS_STACK_CALL(a733_h264_encode_ops.copied, s->ops.copied)(s->context,s->token,s->ordinal,s->cursor,s->end,s->deadline);
  if(tick(s)!=1||r<0||r>1)return fail(s);if(r==1){s->state=A733_H264_ENCODE_COPIED;return 1;}break;
 default:return fail(s);
 }
 return 0;
}
