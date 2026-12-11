/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Register layout and setup adapted from the published display driver.
 * Copyright(c) 2020 - 2023 Allwinner Technology Co.,Ltd. All rights reserved.
 * Copyright (C) 2017 Allwinner.
 */
#include "a733_display_engine.h"
#include "a733_display_modes.h"
#include "a733_range.h"
#include <limits.h>
#include <stddef.h>
#include <string.h>
#define DE A733_DE_BASE
#define OVL UINT32_C(0x221000)
#define BLD UINT32_C(0x2a1000)
#define COUNT(a) (sizeof(a) / sizeof(*(a)))
struct word { uint32_t offset, mask, value; };
static int plan(unsigned width,unsigned height,unsigned pixel_bytes,unsigned format,
                const struct a733_de_surface *s,struct a733_de_plan *out)
{
    if(!s||!out||a733_ranges_overlap_or_wrap(s,sizeof(*s),out,sizeof(*out))||
       !s->owner||!s->device_address||
       (s->device_address&3)||(s->pitch&3)||s->pitch<pixel_bytes*width)return 0;
    uint64_t bytes=(uint64_t)s->pitch*height,limit=UINT64_C(1)<<40;
    if(!bytes||s->device_address>=limit||bytes>limit-s->device_address||
       s->mapped_bytes<bytes||s->mapped_bytes>limit-s->device_address)return 0;
    struct a733_de_plan p={0};
    p.size=(width-1)|((height-1)<<16);p.padded_bytes=bytes;
    p.last_pixel_address=s->device_address+bytes-s->pitch+pixel_bytes*width-1;
    p.overlay[0]=0xff000003|(format<<8);
    p.overlay[1]=p.size;p.overlay[3]=s->pitch;p.overlay[4]=(uint32_t)s->device_address;
    p.overlay[0x80/4]=(uint32_t)(s->device_address>>32);p.overlay[0x88/4]=p.size;
    p.blender[0]=0x101;p.blender[1]=0xff000000;p.blender[2]=p.size;
    p.blender[0x8c/4]=p.size;p.blender[0x90/4]=0x03010301;*out=p;return 1;
}
int a733_de_plan_mode(const struct sunstone_display_mode *m,unsigned pixel_bytes,
    const struct a733_de_surface *s,struct a733_de_plan *out)
{
    if(!sunstone_display_mode_valid(m)||m->flags&SUNSTONE_MODE_INTERLACED||m->width>1920||m->height>1200||
       (pixel_bytes!=2&&pixel_bytes!=4)||!out||a733_ranges_overlap_or_wrap(m,sizeof(*m),out,sizeof(*out)))return 0;
    return plan(m->width,m->height,pixel_bytes,pixel_bytes==4?4:0x0a,s,out);
}
int a733_de_plan(const struct a733_tcon_lcd_timing *t,const struct a733_de_surface *s,
                 struct a733_de_plan *out)
{
    struct a733_tcon_lcd_plan lcd;
    if(!t||!out||a733_ranges_overlap_or_wrap(t,sizeof(*t),out,sizeof(*out))||
       !a733_tcon_lcd_plan(t,&lcd))return 0;
    struct sunstone_display_mode pixels=a733_dsi_pixel_mode(&t->dsi);
    return a733_de_plan_mode(&pixels,4,s,out);
}
int a733_de_plan_tv0(const struct a733_de_surface *s,struct a733_de_plan *out)
{const struct sunstone_display_mode pixels={74250000,1280,720,110,40,220,5,5,20,3};
 return a733_de_plan_mode(&pixels,2,s,out);}
static unsigned ring_slots(const struct a733_de_config *,const struct a733_de_plan *,uint64_t *);
int a733_de_init(struct a733_de *d, const struct a733_de_config *c, uint64_t deadline)
{
    if (!d || !c || a733_ranges_overlap_or_wrap(d, sizeof(*d), c, sizeof(*c)) ||
        d->initialized || !deadline ||
        !c->lease || !c->ops.admit || !c->ops.read32 || !c->ops.write32 ||
        !c->ops.barrier || !c->ops.now_us) return 0;
    struct a733_de_plan p;
    if(c->output==A733_DE_LCD1_XRGB8888){if(!a733_de_plan(&c->timing,&c->surface,&p))return 0;}
    else if(c->output==A733_DE_TV0_RGB565||c->output==A733_DE_TV1_RGB565){if(!a733_de_plan_tv0(&c->surface,&p))return 0;}
    else return 0;
    uint64_t ring = 0;
    if (c->ring_frame_bytes && (!c->ops.rcq_submit || !ring_slots(c, &p, &ring))) return 0;
    memset(d, 0, sizeof(*d));
    d->config = *c; d->plan = p; d->deadline = deadline; d->initialized = 1;
    return 1;
}
int a733_de_request(struct a733_de *d, enum a733_de_action a, uint64_t deadline)
{
    if (!d || !d->initialized || d->entered || deadline <= d->last_now ||
        !((a == A733_DE_START && d->state == A733_DE_READY) ||
          ((a == A733_DE_OBSERVE || a == A733_DE_STOP) && d->state == A733_DE_ARMED))) return 0;
    d->action = a; d->deadline = deadline; d->state = A733_DE_PENDING;
    d->step = d->index = d->substep = 0;
    return 1;
}
static void fail(struct a733_de *d, enum a733_de_error error)
{
    d->error = error; d->state = A733_DE_FAULT_RETAINED;
}
static int time_ok(struct a733_de *d)
{
    uint64_t n = 0;
    if (d->config.ops.now_us(d->config.context, &n) != 1 || !a733_deadline_admit(n, &d->last_now, d->deadline)) {
        fail(d, A733_DE_TIME); return 0;
    }
    return d->state == A733_DE_PENDING;
}
/* Checks supplement authenticated cold/quiescent provenance. They do not
 * establish it. Complete shared-word exclusion also excludes autonomous RCQ. */
static const struct word common[] = {
    {0x8000, 0x10010, 0x10010}, {0x8004, 0x10010, 0x10010}, {0x8008, 0x11, 0x11},
    {0x8100, UINT32_MAX, 0}, {0x8110, 1, 0}, {0x8150, 1, 0},
    {0x80d0, 1, 0}, {0x8020, 1, 0},
    {0x220800, 1, 0}, {0x224000, 1, 0}, /* UCH3 CSC and scaler bypass. */
    {0x2a9000, 1, 0}, {0x2a9040, 0x1f, 0}, {0x2a9050, 1, 0},
    {0x2a9070, 1, 0}, {0x2a907c, 1, 0}, /* gamma/color test/CTC/demo/skin */
    {0x2a8000, UINT32_MAX, 0}, {0x2ab000, 1, 0}, /* dither, SMBL */
    {0x2a2800, UINT32_MAX, 0}, {0x2a2804, UINT32_MAX, 0}
};
static const struct word cold[] = {
    {0x8140, UINT32_MAX, 0}, {OVL, 1, 0}, {OVL+0x20, 1, 0},
    {OVL+0x40, 1, 0}, {OVL+0x60, 1, 0}, {BLD, 0x3f00, 0}
};
static const struct word setup[] = {
    {0x8010, 0xf0, 0x10}, {0x802c, 0xf000, 0x1000}, {0x8034, 0xf, 0xb},
    {0x8054, UINT32_MAX, 0x1000}, {0x8080, 0xffff0000, 0x08000000},
    {0x8148, UINT32_MAX, 0}, /* dimensions supplied by planner */
    {0x8154, UINT32_MAX, 0}, {0x8158, UINT32_MAX, 0}, {0x815c, UINT32_MAX, 0}
};
static const struct word start[] = {{0x814c, 1, 1}, {0x8140, 1, 1}};
static const struct word stop[] = {{0x8140, 1, 0}}; /* Leave clocks until external drain. */
/* Published AHB blocks, merging only the blender's overlapping 0xa0 word. */
static const struct { unsigned offset, words; } spans[] = {
    {OVL, 7}, {OVL+0x20, 7}, {OVL+0x40, 7}, {OVL+0x60, 7},
    {OVL+0x80, 3}, {OVL+0xe0, 7}, {BLD, 24}, {BLD+0x80, 32}
};
#define IMAGE_WORDS 94u
static struct word image_word(const struct a733_de *d, unsigned i)
{
    for (unsigned n = 0; n < COUNT(spans); ++n) {
        if (i < spans[n].words) {
            uint32_t offset = spans[n].offset + 4 * i;
            uint32_t value = offset < BLD ? d->plan.overlay[(offset-OVL)/4] : d->plan.blender[(offset-BLD)/4];
            return (struct word){offset, UINT32_MAX, value};
        }
        i -= spans[n].words;
    }
    return (struct word){0, 0, 0}; /* Unreachable with IMAGE_WORDS. */
}
static struct word write_word(const struct a733_de *d, unsigned i)
{
    if (d->action == A733_DE_START) return start[i];
    if (d->action == A733_DE_STOP) return stop[i];
    if (i < IMAGE_WORDS) return image_word(d, i);
    struct word w = setup[i - IMAGE_WORDS];
    if (w.offset == 0x8148) w.value = d->plan.size;
    if(w.offset==0x8010&&d->config.output==A733_DE_TV0_RGB565)w.value=0x40;
    if(w.offset==0x8010&&d->config.output==A733_DE_TV1_RGB565)w.value=0x50;
    return w;
}
/* DE352 RCQ: pinned de_base.h header encoding and sunxi_de.c aligned
 * header pairs; de_top.c output1 stride0x40, stale W1C and busy submission.
 * No CPU writes to any command page occur after bank publication. A ring has
 * n frames followed by n command pages; n==2 is the original replay bank. */
static int replay_shape(uint64_t base,uint64_t f,unsigned n)
{
    /* The replay command updates the low layer address only. Every pixel
     * and command page must stay below 4 GiB. */
    const uint64_t limit = UINT64_C(1) << 32;
    if (n < 2 || !base || (base & 4095) || base >= limit || !f || (f & 4095))
        return 0;
    uint64_t bytes_per_slot = (limit - base) / n;
    return bytes_per_slot >= 4096 && f <= bytes_per_slot - 4096;
}
/* Ring geometry fixed by the configuration, never by a request: a declared
 * frame size fills the mapping with n slots, and zero reads the mapping as
 * the two-slot bank. Returns n and the frame size, or zero. */
static unsigned ring_slots(const struct a733_de_config *c,const struct a733_de_plan *p,uint64_t *frame)
{
 const struct a733_de_surface *s=&c->surface;uint64_t f=c->ring_frame_bytes,n=2;
 if(!f){if(s->mapped_bytes<8192||(s->mapped_bytes&1))return 0;f=(s->mapped_bytes-8192)/2;}
 else if(f>UINT64_MAX-4096||s->mapped_bytes%(f+4096))return 0;
 else n=s->mapped_bytes/(f+4096);
 if(n>UINT_MAX||f<p->padded_bytes||!replay_shape(s->device_address,f,(unsigned)n))return 0;
 *frame=f;return (unsigned)n;
}
static void replay_words(uint32_t w[16],uint64_t base,uint64_t f,unsigned slot,unsigned n)
{
 memset(w,0,64);w[0]=(uint32_t)(base+n*f+(uint64_t)slot*4096+32);
 w[1]=4;w[2]=1;w[3]=OVL+0x10;w[8]=(uint32_t)(base+slot*f);
}
int a733_de_ring_build(void *pages,uint64_t base,uint64_t f,unsigned n)
{
 if(!pages||((uintptr_t)pages&4095)||!replay_shape(base,f,n)||
    !a733_span_excl_nonempty(pages,(size_t)n*4096))return 0;
 memset(pages,0,(size_t)n*4096);for(unsigned slot=0;slot<n;++slot){uint32_t words[16];
 replay_words(words,base,f,slot,n);memcpy((uint8_t *)pages+(uint64_t)slot*4096,words,64);}return 1;
}
int a733_de_ring_valid(const void *pages,uint64_t base,uint64_t f,unsigned n)
{
 if(!pages||((uintptr_t)pages&4095)||!replay_shape(base,f,n)||
    !a733_span_excl_nonempty(pages,(size_t)n*4096))return 0;
 for(unsigned slot=0;slot<n;++slot){uint32_t words[16];replay_words(words,base,f,slot,n);
 const uint8_t *p=(const uint8_t *)pages+(uint64_t)slot*4096;if(memcmp(p,words,64))return 0;
 for(unsigned i=64;i<4096;++i)if(p[i])return 0;}return 1;
}
int a733_de_replay_build(void *pages,uint64_t base,uint64_t f){return a733_de_ring_build(pages,base,f,2);}
int a733_de_replay_valid(const void *pages,uint64_t base,uint64_t f){return a733_de_ring_valid(pages,base,f,2);}
int a733_de_replay_request(struct a733_de *d,unsigned slot,uint64_t f,uint64_t deadline)
{
 if(!d||!d->initialized||d->entered||d->state!=A733_DE_ARMED||
 (d->config.output!=A733_DE_LCD1_XRGB8888&&d->config.output!=A733_DE_TV0_RGB565&&d->config.output!=A733_DE_TV1_RGB565)||
 !d->config.ops.rcq_submit||deadline<=d->last_now)return 0;
 uint64_t ring=0;unsigned n=ring_slots(&d->config,&d->plan,&ring);
 if(!n||f!=ring||slot>=n)return 0;
 d->replay_slot=slot;d->replay_slots=n;d->replay_frame_bytes=f;d->replay_rcq_done=d->replay_frame_end=0;
 d->deadline=deadline;d->state=A733_DE_PENDING;d->action=A733_DE_REPLAY;d->step=0;return 1;
}
int a733_de_replay_writable(const struct a733_de *d,unsigned slot,uint64_t f)
{
 /* RCQ finish, address readback and a later frame-end do not establish
  * completion of old pixel reads or prefetch. No independent proof is
  * available in this binding. Keep all published pixels immutable. */
 (void)d;(void)slot;(void)f;return 0;
}
static int replay_poll(struct a733_de *d)
{
 uint32_t v=0;int ok=0;void *c=d->config.context;unsigned step=d->step;
 uint64_t header=d->config.surface.device_address+d->replay_slots*d->replay_frame_bytes+4096*(uint64_t)d->replay_slot;
 if(!step)ok=d->config.ops.admit(c,&d->config,A733_DE_REPLAY);
 else if(step==1)ok=d->config.ops.read32(c,DE+0x8140,&v);
 else if(step==2||step==4||step==13||step==15||step==17||step==18)ok=d->config.ops.read32(c,DE+0x8144,&v);
 else if(step==3||step==16)ok=d->config.ops.write32(c,DE+0x8144,(d->raw_status&~13u)|(step==3?5u:1u));
 else if(step==5)ok=d->config.ops.write32(c,DE+0x8154,(uint32_t)header);
 else if(step==6)ok=d->config.ops.write32(c,DE+0x8158,0);
 else if(step==7)ok=d->config.ops.write32(c,DE+0x815c,32);
 else if(step==8||step==12)ok=d->config.ops.barrier(c);
 /* Steps 10 and 11 are unused: a submitted RCQ continues at the step12 barrier. */
 else if(step==9){ok=d->config.ops.rcq_submit(c);if(ok==0)return time_ok(d);if(ok==1){d->step=12;return time_ok(d);}}
 else if(step==14)ok=d->config.ops.read32(c,DE+OVL+0x10,&v);
 if(ok!=1){fail(d,step?A733_DE_IO:A733_DE_AUTHORITY);return 0;}
 if(!time_ok(d))return 0;
 if(step==1&&!(v&1)){fail(d,A733_DE_INITIAL_STATE);return 0;}
 if(step==2||step==15)d->raw_status=v;
 /* FRAME_END keeps latching while scanout runs, so a frame boundary may land
  * between a status clear and its readback. Only stale RCQ_FINISH faults at
  * step4; bit0 is first relied on after the step16 clear, which step17 retries
  * until a readback shows it clear or the deadline expires. */
 if(step==4&&(v&4)){fail(d,A733_DE_VERIFY);return 0;}
 if(step==13){if(!(v&4))return 1;d->replay_rcq_done=d->last_now;}
 if(step==14&&v!=(uint32_t)(d->config.surface.device_address+d->replay_slot*d->replay_frame_bytes)){fail(d,A733_DE_VERIFY);return 0;}
 if(step==17&&(v&1)){d->step=16;return 1;}
 /* Record the selected address and later frame boundary. These observations
  * do not prove that outstanding reads of the previous slot have completed. */
 if(step==18){if(!(v&1))return 1;d->raw_status=v;d->replay_frame_end=d->last_now;
  d->scanout_slot=d->replay_slot;++d->presented;d->state=A733_DE_ARMED;}
 ++d->step;return 1;
}
enum a733_de_state a733_de_poll(struct a733_de *d)
{
    if (!d || !d->initialized) return A733_DE_FAULT_RETAINED;
    if (d->state != A733_DE_PENDING) return d->state;
    if (d->entered) { fail(d, A733_DE_REENTRY); return d->state; }
    d->entered = 1;
    if (!time_ok(d)) goto out;
    if(d->action==A733_DE_REPLAY){
        /* Advance through ready operations. A stalled step needs a hardware
         * event, and a retry of the frame-end clear returns to the caller. */
        unsigned previous;
        do {
            previous=d->step;
        } while(replay_poll(d) && d->state==A733_DE_PENDING && d->step>previous);
        goto out;
    }
    unsigned step = d->step;
    unsigned check_count = COUNT(common) + (d->action == A733_DE_PREPARE ? COUNT(cold) : 1);
    unsigned write_count = d->action == A733_DE_PREPARE ? IMAGE_WORDS + COUNT(setup) :
        d->action == A733_DE_START ? COUNT(start) : COUNT(stop);
    uint32_t value = 0;
    struct word w = {0};
    void *ctx = d->config.context;
    int ok = 0;
    if (!step) ok = d->config.ops.admit(ctx, &d->config, d->action);
    else if (step == 1) {
        if (d->index < COUNT(common)) w = common[d->index];
        else if (d->action == A733_DE_PREPARE) w = cold[d->index-COUNT(common)];
        else w = (struct word){0x8140, UINT32_MAX, d->action == A733_DE_START ? 0 : 1};
        ok = d->config.ops.read32(ctx, DE + w.offset, &value);
    } else if (step == 2) ok = d->config.ops.read32(ctx, DE + 0x8010, &value);
    else if (step == 3) {
        w = write_word(d, d->index);
        /* A full-mask word keeps no current bits, so it needs no pre-read. */
        if (!d->substep && w.mask == UINT32_MAX) { d->expected = w.value; d->substep = 1; }
        if (d->substep == 1) {
            ++d->writes_attempted; ok = d->config.ops.write32(ctx, DE + w.offset, d->expected);
        } else ok = d->config.ops.read32(ctx, DE + w.offset, &value);
    } else if (step == 4) ok = d->config.ops.barrier(ctx);
    else if (step == 5) ok = d->config.ops.read32(ctx, DE + 0x8144, &value);
    else { fail(d, A733_DE_INITIAL_STATE); goto out; }
    if (d->state != A733_DE_PENDING) goto out;
    if (ok != 1) { fail(d, step ? A733_DE_IO : A733_DE_AUTHORITY); goto out; }
    if (!time_ok(d)) goto out;
    if (step == 1) {
        if ((value & w.mask) != w.value) { fail(d, A733_DE_INITIAL_STATE); goto out; }
        if (++d->index < check_count) goto out;
        d->index = 0;
    } else if (step == 2) {
        unsigned route=d->config.output==A733_DE_TV0_RGB565?4u:d->config.output==A733_DE_TV1_RGB565?5u:1u;
        if ((value & 0xf) == route || ((value >> 8) & 0xf) == route || ((value >> 12) & 0xf) == route ||
            (d->action != A733_DE_PREPARE && (value & 0xf0) != (route<<4))) {
            fail(d, A733_DE_INITIAL_STATE); goto out;
        }
        if (d->action == A733_DE_OBSERVE) { d->step = 5; goto out; }
    } else if (step == 3) {
        if (!d->substep) d->expected = (value & ~w.mask) | w.value;
        /* de_top_check_display_double_buffer_update_finish documents
         * READY as unreadable. ARMED permits downstream timing startup;
         * fresh RCQ/frame completion is observed separately by replay. */
        uint32_t verify = w.offset == 0x814c ? ~UINT32_C(1) : UINT32_MAX;
        if (d->substep == 2 && ((value ^ d->expected) & verify)) { fail(d, A733_DE_VERIFY); goto out; }
        if (++d->substep < 3) goto out;
        d->substep = 0;
        if (++d->index < write_count) goto out;
    } else if (step == 4) {
        if (d->action == A733_DE_PREPARE) d->state = A733_DE_READY;
        if (d->action == A733_DE_STOP) d->state = A733_DE_DISABLED_RETAINED;
    } else if (step == 5) {
        d->raw_status = value; d->state = A733_DE_ARMED;
    }
    ++d->step;
out:
    d->entered = 0;
    return d->state;
}
