// SPDX-License-Identifier: GPL-2.0-or-later
#include "sunstone_stack_callbacks.h"
/* Copyright(c) 2020 - 2023 Allwinner Technology Co.,Ltd. All rights reserved. */
/* Register/descriptor definitions adapted from the A733 CE v5 source.
 *
 * The driver follows the vendor's non-secure Linux driver for this SoC (sunxi-ce, SUN60IW2): it uses only the
 * non-secure bank (rng/v5/sunxi_ce_reg.h, CE_REG_*), enables the TRNG's double entropy source in CE_REG_LPC bit 1
 * (sunxi_ce_reg.c:40-49, sunxi_ce.c:1218-1221) and programs no health-test register: the vendor driver has no access to
 * the secure bank for the TRNG (sun60iw2p1.dtsi:2401-2411 lists it, the TRNG path never touches it; the secure monitor
 * calls in smc_process/ are for key blobs). The TRNG health tests therefore run at the hardware's reset defaults and
 * this driver neither programs nor reads them. */
#include "a733_clock_reference.h"
#include "a733_ce.h"
#include "a733_ce_digest_methods.h"
#include "a733_fault_order.h"
#include "sunstone_crumb.h"
#include <stddef.h>
#define CCU UINT32_C(0x02002000)
#define NS UINT32_C(0x04603000)
#define BIT(n) (UINT32_C(1)<<(n))
enum { ADMIT,PREPARE,SUBMIT,WAIT,DONE,FAILED };
static const unsigned fabric_offset[]={0x500,0x580,0x588};
static const uint32_t fabric_mask[]={0x0300001f,0x8700001f,0x8700001f};
static const unsigned parent_mhz[3][8]={
    {24,0,0,600,0,0,0,0},{24,0,0,600,0,0,0,0},{24,600,0,0,400,0,0,0}};
static void zero(void *p,size_t n)
{volatile uint8_t *b=p;while (n--) *b++=0;}
static int extent(uint64_t a,uint64_t n)
{return a && !(a&63) && a<(UINT64_C(1)<<40) && n<=(UINT64_C(1)<<40)-a;}
int a733_ce_init(struct a733_ce *p,const struct a733_ce_config *c,const struct a733_ce_ops *o,
    void *cookie,struct a733_clock_leases *r,const struct a733_clock_token *t,struct a733_ce_memory *m)
{
    if (!p || p->initialized || !c || !o || !r || !t || !m || ((uintptr_t)m&63) ||
        !c->owner ||
        !a733_ce_capabilities(c->profile) ||
        !t->id || t->owner!=c->owner || !o->now_us || !o->authorize || !o->enter ||
        !o->leave || !o->retain || !o->read || !o->write || !o->sync) return 0;
    const void *objects[]={p,c,o,r,t,m};
    const size_t sizes[]={sizeof(*p),sizeof(*c),sizeof(*o),sizeof(*r),sizeof(*t),sizeof(*m)};
    for (unsigned i=0;i<6;++i) for (unsigned j=i+1;j<6;++j)
        if (!a733_ranges_disjoint(objects[i],sizes[i],objects[j],sizes[j])) return 0;
    a733_clock_mask_t stable=A733_CLOCK_PERI0|A733_CLOCK_REF|A733_CLOCK_OSC|A733_CLOCK_FABRIC;
    if ((a733_ce_capabilities(c->profile)&A733_CE_CAP_TRNG)) stable|=A733_CLOCK_RC16M;
    if ((t->exclusive&A733_CLOCK_CE)!=A733_CLOCK_CE || ((t->shared|t->exclusive)&stable)!=stable ||
        !extent(c->descriptor_physical,256) || !extent(c->output_physical,64) ||
        !(c->descriptor_physical+256<=c->output_physical || c->output_physical+64<=c->descriptor_physical)) return 0;
    if ((a733_ce_capabilities(c->profile)&(A733_CE_CAP_SHA256|A733_CE_CAP_AES128)) &&
        (!extent(c->descriptor_physical,sizeof(*m)) || c->output_physical!=c->descriptor_physical+256)) return 0;
    /* The health fields are reserved: nothing programs or checks the secure health registers. */
    if (c->health_profile || c->configure_health) return 0;
    for (unsigned i=0;i<4;++i) if (c->health[i]) return 0;
    for (unsigned i=0;i<3;++i) {
        uint32_t v=c->fabric[i];unsigned mhz=parent_mhz[i][(v>>24)&7],div=(v&31)+1;
        if ((v&~fabric_mask[i]) || (i && !(v&BIT(31))) || !mhz ||
            (mhz*1000000u)%div || c->fabric_hz[i]!=mhz*1000000u/div) return 0;
    }
    *p=(struct a733_ce){.self=(uintptr_t)p,.config=*c,.deadline=A733_CE_NO_DEADLINE,.ops=*o,.token=*t,.registry=r,.memory=m,.cookie=cookie,.initialized=1,.result_bytes=32,.task_configured=!!(a733_ce_capabilities(c->profile)&A733_CE_CAP_TRNG)};
    atomic_init(&p->busy,0);return 1;
}
static int timely(struct a733_ce *p)
{
    uint64_t now;
    return SS_STACK_LOAD(a733_ce_ops.now_us, p->ops.now_us)(p->cookie,&now)==1 && a733_deadline_admit(now,&p->last_now,p->deadline);
}
static int rd(struct a733_ce *p,uintptr_t a,uint32_t *v)
{return timely(p) && SS_STACK_LOAD(a733_ce_ops.read, p->ops.read)(p->cookie,a,v)==1 && timely(p);}
static int wr(struct a733_ce *p,uintptr_t a,uint32_t v)
{return timely(p) && SS_STACK_LOAD(a733_ce_ops.write, p->ops.write)(p->cookie,a,v)==1 && timely(p);}
static int bits(struct a733_ce *p,uintptr_t a,uint32_t mask,uint32_t value)
{uint32_t v;return rd(p,a,&v) && (v&mask)==value;}
static int update(struct a733_ce *p,uintptr_t a,uint32_t mask,uint32_t value)
{
    uint32_t old;
    return rd(p,a,&old) && wr(p,a,(old&~mask)|(value&mask)) && bits(p,a,mask,value);
}
static int clocks(struct a733_ce *p)
{
    uint32_t v,ref;
    if (!rd(p,UINT32_C(0x07090160),&v) ||
        ((a733_ce_capabilities(p->config.profile)&A733_CE_CAP_TRNG) && !(v&1)) ||
        !rd(p,CCU,&ref) || !a733_clock_ref24_valid(v,ref)) return 0;
    /* CE/PERI0 consume normalized PLL_REF; TRNG still requires RC16M above. */
    if (!rd(p,CCU+0xa0,&v) || !a733_clock_peri0_valid(v) ||
        !bits(p,CCU+0xa8,BIT(31),0) || !bits(p,CCU+0xac,0x8e000000,0)) return 0;
    uint32_t gates=BIT(11)|BIT(2)|BIT(1);
    for (unsigned i=0;i<3;++i) {
        if (parent_mhz[i][(p->config.fabric[i]>>24)&7]==600) gates|=BIT(9);
        if (!bits(p,CCU+fabric_offset[i],fabric_mask[i],p->config.fabric[i])) return 0;
    }
    return bits(p,CCU+0x1908,gates|(gates<<16),gates|(gates<<16)) &&
        bits(p,CCU+0x1988,gates<<16,gates<<16) &&
        bits(p,CCU+0xac0,0x8700001f,0x81000000) &&
        bits(p,CCU+0xac4,0x30003,0x30003) && bits(p,CCU+0x5e4,4,4);
}
/* The TRNG double-entropy source stays enabled (non-secure CE_REG_LPC bit 1, low-power bit 0 clear). */
static int task_health(struct a733_ce *p)
{return p->operation || bits(p,NS+0xd0,3,2);}
static void little(uint8_t *p,uint64_t v,unsigned n)
{for (unsigned i=0;i<n;++i) p[i]=(uint8_t)(v>>(8*i));}
static int prepare(struct a733_ce *p)
{
    uint32_t lpc;
    if (!clocks(p) || !bits(p,NS+8,15,0) ||
        !bits(p,NS+12,255,0) ||
        !bits(p,NS+0x18,UINT32_MAX,0) ||
        !bits(p,NS+0x10,0x8421,0)) return 0;
    if (!p->operation) {
        if (!rd(p,NS+0xd0,&lpc) || (lpc&1)) return 0;
        if (!(lpc&2) && (!wr(p,NS+0xd0,lpc|2) || !bits(p,NS+0xd0,UINT32_MAX,lpc|2))) return 0;
    }
    for (unsigned i=0;i<256;++i) p->memory->descriptor[i]=0;
    for (unsigned i=0;i<64;++i) p->memory->output[i]=0;
    if (p->operation==2) {
        zero(p->memory->cipher_output,sizeof(p->memory->cipher_output));
        little(p->memory->descriptor,2,4);
        little(p->memory->descriptor+4,UINT32_C(0x80000000)|(p->cipher_decrypt<<8),4);
        little(p->memory->descriptor+8,p->cipher_control,4);
        little(p->memory->descriptor+16,p->config.descriptor_physical+3456,5);
        /* CBC/CTR: IV line in, next counter block out to the output line. */
        if ((p->cipher_control>>8)&15) {
            little(p->memory->descriptor+21,p->config.descriptor_physical+320,5);
            little(p->memory->descriptor+26,p->config.descriptor_physical+256,5);
        }
        little(p->memory->descriptor+32,p->cipher_bytes,4);
        little(p->memory->descriptor+36,p->config.descriptor_physical+384,5);
        little(p->memory->descriptor+41,p->config.descriptor_physical+2432,5);
        little(p->memory->descriptor+48,p->cipher_bytes,4);
        little(p->memory->descriptor+52,p->cipher_bytes,4);
        return timely(p) && SS_STACK_LOAD(a733_ce_ops.sync, p->ops.sync)(p->cookie,p->memory,A733_CE_CIPHER_PUBLISH)==1 && timely(p);
    }
    little(p->memory->descriptor,p->operation ? (0x10002u|(p->hash_continue<<8)):0x11002u,4);
    little(p->memory->descriptor+4,p->operation ? p->hash_method:0x203,4);
    if (p->operation) {
        little(p->memory->descriptor+8,(uint64_t)p->hash_bytes*8,5);
        if (p->hash_continue) little(p->memory->descriptor+18,p->config.descriptor_physical+320,5);
        little(p->memory->descriptor+24,p->config.descriptor_physical+384,5);
        little(p->memory->descriptor+36,p->hash_bytes,4);
        little(p->memory->descriptor+200,p->hash_total_bits>>32,4);
        little(p->memory->descriptor+204,p->hash_total_bits,4);
    }
    little(p->memory->descriptor+29,p->config.output_physical,5);
    little(p->memory->descriptor+40,p->result_bytes,4);
    return timely(p) && SS_STACK_LOAD(a733_ce_ops.sync, p->ops.sync)(p->cookie,p->memory,A733_CE_PUBLISH)==1 && timely(p);
}
static enum a733_ce_result finish(struct a733_ce *p,enum a733_ce_result r)
{atomic_store_explicit(&p->busy,0,memory_order_release);return r;}
__attribute__((weak)) void a733_ce_retained_note(const struct a733_ce *p,unsigned line,const void *here)
{(void)p;(void)line;(void)here;}
/* The CE's own block, taken down in the order of a733_ce_clock_retire, the reverse of a733_ce_clock_provision's
 * bring-up: the bus gate (CE_BGR_REG bit 1), the CE's MBUS gate (bit 2 of CCU 0x5e4, whose other bits belong to other
 * modules), the module clock gate (CE_CLK_REG bit 31), the other gate (CE_BGR_REG bit 0), both resets (CE_BGR_REG
 * CE_SYS_RST bit 17 and CE_RST bit 16; U-Boot clock_autogen.h:2506-2517, as a733_ce_clock.c cites), then the module
 * source and divider. Provision brings the CE up from exactly this state. A task in flight does not hold this back:
 * provision takes the same reset-and-gate step on a CE found enabled at entry, as the exclusion of whatever DMA the
 * boot left running. Each step is a read-modify-write of the CE's own bits under the register lock, read back; the
 * raw callbacks, because the request's deadline may be what faulted. No PLL, fabric word or other parent is written. */
static const struct { uint32_t offset,bits; } contain_steps[]={
    {0xac4,BIT(1)},{0x5e4,BIT(2)},{0xac0,BIT(31)},{0xac4,BIT(0)},{0xac4,BIT(17)|BIT(16)},{0xac0,0x0700001f}};
static unsigned contain(struct a733_ce *p)
{
    void *c=p->cookie;
    if (!p->held) {
        uint64_t now;
        if (SS_STACK_LOAD(a733_ce_ops.now_us, p->ops.now_us)(c,&now)!=1 || now>UINT64_MAX-A733_CE_CONTAIN_US)
            return A733_CE_CONTAIN_NO_LOCK;
        int lock=SS_STACK_LOAD(a733_ce_ops.enter, p->ops.enter)(c,now+A733_CE_CONTAIN_US);
        if (lock!=1) {if (lock) SS_STACK_LOAD(a733_ce_ops.retain, p->ops.retain)(c);return A733_CE_CONTAIN_NO_LOCK;}
        p->held=1;
    }
    unsigned result=A733_CE_CONTAINED;
    for (unsigned i=0;i<sizeof(contain_steps)/sizeof(contain_steps[0]);++i) {
        const uintptr_t a=CCU+contain_steps[i].offset;const uint32_t bits=contain_steps[i].bits;
        uint32_t v;
        if (SS_STACK_LOAD(a733_ce_ops.read, p->ops.read)(c,a,&v)!=1) {result=A733_CE_CONTAIN_WRITE;break;}
        if (!(v&bits)) continue;
        if (SS_STACK_LOAD(a733_ce_ops.write, p->ops.write)(c,a,v&~bits)!=1 ||
            SS_STACK_LOAD(a733_ce_ops.read, p->ops.read)(c,a,&v)!=1 || (v&bits)) {result=A733_CE_CONTAIN_WRITE;break;}
    }
    /* The retain callback gives the lock back (a733_platform_lock_retain), the fault staying the CE's own. */
    SS_STACK_LOAD(a733_ce_ops.retain, p->ops.retain)(c);p->held=0;
    return result;
}
static enum a733_ce_result fail_at(struct a733_ce *p,unsigned line,const void *here)
{
    if (!p->fail_line) p->fail_line=line;
    if (!p->fault) {
        (void)a733_fault_order_take(&p->fault_order);
        a733_ce_retained_note(p,line,here);
        p->fault=1;p->contained=contain(p);
    }
    if (p->held) {SS_STACK_LOAD(a733_ce_ops.retain, p->ops.retain)(p->cookie);p->held=0;}
    if (a733_clock_retain(p->registry,&p->token)==A733_CLOCK_BUSY) return finish(p,A733_CE_BUSY);
    p->stage=FAILED;return finish(p,A733_CE_RETAINED);
}
#define failed(p) fail_at((p),(unsigned)__LINE__,SUNSTONE_CRUMB_HERE())
enum a733_ce_result a733_ce_fault(struct a733_ce *p)
{
    if (!p || !p->initialized || p->self!=(uintptr_t)p) return A733_CE_INVALID;
    if (atomic_exchange_explicit(&p->busy,1,memory_order_acquire)) return A733_CE_BUSY;
    if (p->stage==FAILED) return finish(p,A733_CE_RETAINED);
    return failed(p);
}
static enum a733_ce_result poll(struct a733_ce *p,uint8_t *output,size_t output_bytes)
{
    if (!p || !p->initialized || p->self!=(uintptr_t)p || !p->task_configured || !output ||
        output_bytes!=p->result_bytes ||
        !a733_ranges_disjoint(p,sizeof(*p),output,output_bytes) ||
        !a733_ranges_disjoint(p->memory,sizeof(*p->memory),output,output_bytes) || !a733_clock_storage_disjoint(p->registry,output,output_bytes)) return A733_CE_INVALID;
    if (atomic_exchange_explicit(&p->busy,1,memory_order_acquire)) return A733_CE_BUSY;
    if (p->stage==FAILED) return finish(p,A733_CE_RETAINED);
    if (p->fault) return failed(p);
    if (p->stage==DONE) return finish(p,A733_CE_CONSUMED);
    if (!timely(p)) return failed(p);
    enum a733_clock_result token=a733_clock_token_status(p->registry,&p->token);
    if (token==A733_CLOCK_BUSY) return finish(p,A733_CE_BUSY);
    if (token!=A733_CLOCK_OK) return failed(p);
    if (p->stage==ADMIT) {
        int ok=SS_STACK_LOAD(a733_ce_ops.authorize, p->ops.authorize)(p->cookie,&p->config,&p->token,p->memory);
        if (!timely(p) || (ok!=0 && ok!=1)) return failed(p);
        if (ok==0) return finish(p,A733_CE_PENDING);
        p->stage=PREPARE;return finish(p,A733_CE_PENDING);
    }
    int lock=SS_STACK_LOAD(a733_ce_ops.enter, p->ops.enter)(p->cookie,p->deadline);
    if (!lock) {if (!timely(p)) return failed(p);return finish(p,A733_CE_BUSY);}
    p->held=1;
    if (lock!=1 || !timely(p)) return failed(p);
    unsigned next=p->stage;uint8_t bytes[64]={0};unsigned ready=0;
    if (p->stage==PREPARE) {
        if (!prepare(p)) {if (!p->fail_line) p->fail_line=(unsigned)__LINE__;goto fail;}
        next=SUBMIT;
    } else if (p->stage==SUBMIT) {
        if (!clocks(p) || !task_health(p) ||
            !bits(p,NS+12,255,0) ||
            !bits(p,NS+0x18,UINT32_MAX,0) ||
            !wr(p,NS,(uint32_t)p->config.descriptor_physical) ||
            !update(p,NS+4,255,(uint32_t)(p->config.descriptor_physical>>32)) ||
            !update(p,NS+8,4,4) || !bits(p,NS+8,15,4) || !wr(p,NS+0x10,p->operation==2?1:0x400)) {if (!p->fail_line) p->fail_line=(unsigned)__LINE__;goto fail;}
        next=WAIT;
    } else {
        if (!rd(p,NS+12,&p->status_ns) || !rd(p,NS+0x18,&p->error_ns) ||
            p->error_ns || (p->status_ns&~0x30u)) {if (!p->fail_line) p->fail_line=(unsigned)__LINE__;goto fail;}
        uint32_t status=(p->status_ns>>4)&3;
        if (status>1) {if (!p->fail_line) p->fail_line=(unsigned)__LINE__;goto fail;}
        if (status==1) {
            if (!clocks(p) || !task_health(p) ||
                SS_STACK_LOAD(a733_ce_ops.sync, p->ops.sync)(p->cookie,p->memory,p->operation==2?A733_CE_CIPHER_ACQUIRE:A733_CE_ACQUIRE)!=1 || !timely(p)) {if (!p->fail_line) p->fail_line=(unsigned)__LINE__;goto fail;}
            if (p->operation!=2) for (unsigned i=0;i<p->result_bytes;++i) bytes[i]=p->memory->output[i];
            if (!wr(p,NS+12,0x30) || !update(p,NS+8,4,0) || !bits(p,NS+8,15,0)) {if (!p->fail_line) p->fail_line=(unsigned)__LINE__;goto fail;}
            /* The task completed and its result is copied. Do not leave the
             * random block, digest or (HMAC) hash state in the retained page.
             * TRNG writes only the output; IV and input hold no TRNG data. */
            if (p->operation!=2) {
                zero(p->memory->output,sizeof(p->memory->output));
                if (p->operation==1) {
                    zero(p->memory->iv,sizeof(p->memory->iv));
                    zero(p->memory->input,sizeof(p->memory->input));
                }
                if (SS_STACK_LOAD(a733_ce_ops.sync, p->ops.sync)(p->cookie,p->memory,p->operation==1?A733_CE_SCRUB:A733_CE_RANDOM_SCRUB)!=1 ||
                    !timely(p)) {if (!p->fail_line) p->fail_line=(unsigned)__LINE__;goto fail;}
            }
            ready=1;next=DONE;
        }
    }
    if (!timely(p)) {if (!p->fail_line) p->fail_line=(unsigned)__LINE__;goto fail;}
    SS_STACK_LOAD(a733_ce_ops.leave, p->ops.leave)(p->cookie);p->held=0;
    if (!timely(p)) {if (!p->fail_line) p->fail_line=(unsigned)__LINE__;goto fail;}
    p->stage=next;
    if (ready) {
        if (p->operation==2) {
            for (size_t i=0;i<output_bytes;++i) output[i]=p->memory->cipher_output[i];
        } else for (unsigned i=0;i<p->result_bytes;++i) output[i]=bytes[i];
        zero(bytes,sizeof(bytes));return finish(p,p->operation==2?A733_CE_CIPHER:(p->operation?A733_CE_DIGEST:A733_CE_RANDOM));
    }
    zero(bytes,sizeof(bytes));return finish(p,A733_CE_PENDING);
fail:
    zero(bytes,sizeof(bytes));return failed(p);
}

static int distinct(struct a733_ce *p,const void *a,size_t n)
{return a733_ranges_disjoint(a,n,p,sizeof(*p)) && a733_ranges_disjoint(a,n,p->memory,sizeof(*p->memory)) &&
    a733_clock_storage_disjoint(p->registry,a,n);}
static unsigned key_size(size_t bytes) {return bytes==16?0:(bytes==24?1:(bytes==32?2:3));}
/* operation 0 TRNG, 1 hash (method), 2 symmetric (sym). */
static enum a733_ce_result request(struct a733_ce *p,uint64_t deadline,unsigned operation,unsigned method,
    const uint8_t *input,size_t bytes,const uint8_t *state,unsigned continuation,uint64_t total,
    const struct a733_ce_symmetric *sym)
{
    if (!p || !p->initialized || p->self!=(uintptr_t)p || !deadline) return A733_CE_INVALID;
    unsigned capability=operation==0?A733_CE_CAP_TRNG:(operation==1?A733_CE_CAP_HASH:A733_CE_CAP_AES);
    if (!(a733_ce_capabilities(p->config.profile)&capability)) return A733_CE_INVALID;
    if (operation && (!input || !bytes || !distinct(p,input,bytes))) return A733_CE_INVALID;
    unsigned block=a733_ce_digest_block(method),state_bytes=a733_ce_digest_state(method);
    if (operation==1 && (!block || continuation>1 || bytes>2048 || bytes%block || total%(block*8) ||
        total<(uint64_t)bytes*8 || (!continuation && total!=(uint64_t)bytes*8) ||
        (continuation && (total==(uint64_t)bytes*8 || !state || !distinct(p,state,state_bytes)))))
        return A733_CE_INVALID;
    struct a733_ce_symmetric task={0};
    if (operation==2) {
        if (!sym || !distinct(p,sym,sizeof(*sym))) return A733_CE_INVALID;
        task=*sym;
        if (bytes>1024 || bytes%16 || !task.key || key_size(task.key_bytes)>2 ||
            !distinct(p,task.key,task.key_bytes) || task.mode>A733_CE_AES_CTR || task.decrypt>1 ||
            (task.mode==A733_CE_AES_ECB && (task.iv || task.counter_bits)) ||
            (task.mode==A733_CE_AES_CBC && task.counter_bits) ||
            (task.mode==A733_CE_AES_CTR && (task.decrypt || (task.counter_bits!=32 && task.counter_bits!=128))) ||
            (task.mode!=A733_CE_AES_ECB && (!task.iv || !distinct(p,task.iv,16)))) return A733_CE_INVALID;
    }
    if (atomic_exchange_explicit(&p->busy,1,memory_order_acquire)) return A733_CE_BUSY;
    if (p->stage==FAILED) return finish(p,A733_CE_RETAINED);
    if (p->fault) return failed(p);
    if (p->key_dirty || (p->stage!=DONE && p->stage!=ADMIT)) return finish(p,A733_CE_BUSY);
    uint64_t now;
    if (SS_STACK_LOAD(a733_ce_ops.now_us, p->ops.now_us)(p->cookie,&now)!=1 || now<p->last_now) return failed(p);
    p->last_now=now;
    if (deadline<=now) return finish(p,A733_CE_INVALID);
    enum a733_clock_result token=a733_clock_token_status(p->registry,&p->token);
    if (token==A733_CLOCK_BUSY) return finish(p,A733_CE_BUSY);
    if (token!=A733_CLOCK_OK) return failed(p);
    p->deadline=deadline;
    if (p->stage==ADMIT) goto configure;
    int lock=SS_STACK_LOAD(a733_ce_ops.enter, p->ops.enter)(p->cookie,deadline);
    if (!lock) {if (!timely(p)) return failed(p);return finish(p,A733_CE_BUSY);}
    p->held=1;
    if (lock!=1 || !timely(p) || !clocks(p) || !task_health(p) ||
        !bits(p,NS+8,15,0) ||
        !bits(p,NS+12,255,0) ||
        !bits(p,NS+0x18,UINT32_MAX,0) ||
        !bits(p,NS+0x10,0x8421,0)) return failed(p);
    if (!timely(p)) return failed(p);
    SS_STACK_LOAD(a733_ce_ops.leave, p->ops.leave)(p->cookie);p->held=0;
    if (!timely(p)) return failed(p);
    p->stage=PREPARE;
configure:
    /* A TRNG request replacing an unadmitted SHA request clears the hash
     * input and IV here, because its own scrub covers only the output. */
    if (!operation && p->operation==1) {
        zero(p->memory->iv,sizeof(p->memory->iv));
        zero(p->memory->input,sizeof(p->memory->input));
    }
    p->operation=operation;p->task_configured=1;p->result_bytes=32;
    if (operation) {
        zero(p->memory->input,sizeof(p->memory->input));
        for (size_t i=0;i<bytes;++i) p->memory->input[i]=input[i];
        zero(p->memory->iv,sizeof(p->memory->iv));
        if (operation==1) {
            if (continuation) for (unsigned i=0;i<state_bytes;++i) p->memory->iv[i]=state[i];
            p->hash_method=method;p->result_bytes=state_bytes;
            p->hash_bytes=(unsigned)bytes;p->hash_continue=continuation;p->hash_total_bits=total;
        } else {
            zero(p->memory->key,sizeof(p->memory->key));
            for (size_t i=0;i<task.key_bytes;++i) p->memory->key[i]=task.key[i];
            if (task.iv) for (unsigned i=0;i<16;++i) p->memory->iv[i]=task.iv[i];
            /* Key size, counter width (1: 32 bits, 3: 128 bits) and mode. */
            p->cipher_control=key_size(task.key_bytes)|(task.counter_bits==32?1u<<2:(task.counter_bits?3u<<2:0))|task.mode<<8;
            p->cipher_bytes=(unsigned)bytes;p->result_bytes=(unsigned)bytes;
            p->cipher_decrypt=task.decrypt;p->key_dirty=1;p->key_clean_complete=0;
        }
    }
    if (!timely(p)) return failed(p);
    return finish(p,A733_CE_PENDING);
}

enum a733_ce_result a733_ce_request(struct a733_ce *p,uint64_t deadline)
{return request(p,deadline,0,0,0,0,0,0,0,0);}
enum a733_ce_result a733_ce_hash_request(struct a733_ce *p,const uint8_t *input,size_t bytes,
    const uint8_t iv[32],unsigned continuation,uint64_t total,uint64_t deadline)
{return request(p,deadline,1,A733_CE_SHA256,input,bytes,iv,continuation,total,0);}
enum a733_ce_result a733_ce_digest_request(struct a733_ce *p,enum a733_ce_hash_method method,const uint8_t *input,
    size_t bytes,const uint8_t *state,unsigned continuation,uint64_t total,uint64_t deadline)
{return request(p,deadline,1,method,input,bytes,state,continuation,total,0);}
enum a733_ce_result a733_ce_digest_poll(struct a733_ce *p,uint8_t *state,size_t bytes)
{if (!p || p->operation!=1) return A733_CE_INVALID;return poll(p,state,bytes);}
int a733_ce_idle(const struct a733_ce *p)
{return p && p->initialized && p->self==(uintptr_t)p && !p->fault &&
    !p->key_dirty && !atomic_load_explicit(&p->busy,memory_order_acquire) && (p->stage==ADMIT || p->stage==DONE);}
int a733_ce_submitting(const struct a733_ce *p)
{return p && p->initialized && p->self==(uintptr_t)p && !p->fault && p->stage==SUBMIT;}
int a733_ce_waiting(const struct a733_ce *p)
{return p && p->initialized && p->self==(uintptr_t)p && !p->fault && p->stage==WAIT;}
int a733_ce_wait_status(struct a733_ce *p)
{
    if (!p || !p->initialized || p->self!=(uintptr_t)p) return -1;
    if (atomic_exchange_explicit(&p->busy,1,memory_order_acquire)) return -2;
    if (p->stage==FAILED || p->fault) { (void)finish(p,A733_CE_RETAINED); return -1; }
    if (p->stage!=WAIT) { (void)finish(p,A733_CE_PENDING); return 1; }
    if (!timely(p)) { (void)failed(p); return -1; }
    enum a733_clock_result token=a733_clock_token_status(p->registry,&p->token);
    if (token==A733_CLOCK_BUSY) { (void)finish(p,A733_CE_BUSY); return -2; }
    if (token!=A733_CLOCK_OK) { (void)failed(p); return -1; }
    int lock=SS_STACK_LOAD(a733_ce_ops.enter, p->ops.enter)(p->cookie,p->deadline);
    if (!lock) {
        if (!timely(p)) { (void)failed(p); return -1; }
        (void)finish(p,A733_CE_BUSY); return -2;
    }
    p->held=1;
    uint32_t isr=0;
    if (lock!=1 || !timely(p) || !rd(p,NS+12,&isr) || !timely(p)) { (void)failed(p); return -1; }
    SS_STACK_LOAD(a733_ce_ops.leave, p->ops.leave)(p->cookie);p->held=0;
    if (!timely(p)) { (void)failed(p); return -1; }
    (void)finish(p,A733_CE_PENDING);
    return (isr&0x30u)!=0 ? 1 : 0;
}

enum a733_ce_result a733_ce_poll(struct a733_ce *p,uint8_t output[32])
{if (!p || p->operation==2) return A733_CE_INVALID;return poll(p,output,32);}
enum a733_ce_result a733_ce_cipher_request(struct a733_ce *p,const uint8_t key[16],
    const uint8_t *input,size_t bytes,unsigned decrypt,uint64_t deadline)
{
    const struct a733_ce_symmetric task={.key=key,.key_bytes=16,.decrypt=decrypt};
    return request(p,deadline,2,0,input,bytes,0,0,0,&task);
}
enum a733_ce_result a733_ce_symmetric_request(struct a733_ce *p,const struct a733_ce_symmetric *task,
    const uint8_t *input,size_t bytes,uint64_t deadline)
{return request(p,deadline,2,0,input,bytes,0,0,0,task);}
enum a733_ce_result a733_ce_cipher_task_poll(struct a733_ce *p,uint8_t *output,size_t bytes)
{if (!p || p->operation!=2) return A733_CE_INVALID;return poll(p,output,bytes);}
enum a733_ce_result a733_ce_cipher_clear_key(struct a733_ce *p)
{
    if (!p || !p->initialized || p->self!=(uintptr_t)p) return A733_CE_INVALID;
    if (atomic_exchange_explicit(&p->busy,1,memory_order_acquire)) return A733_CE_BUSY;
    if (p->stage==FAILED) return finish(p,A733_CE_RETAINED);
    if (p->fault) return failed(p);
    if (p->operation!=2 || p->stage!=DONE) return finish(p,A733_CE_INVALID);
    if (!p->key_dirty) return finish(p,A733_CE_CONSUMED);
    if (!timely(p)) return failed(p);
    enum a733_clock_result token=a733_clock_token_status(p->registry,&p->token);
    if (token==A733_CLOCK_BUSY) return finish(p,A733_CE_BUSY);
    if (token!=A733_CLOCK_OK) return failed(p);
    if (!p->key_clean_complete) {
        int lock=SS_STACK_LOAD(a733_ce_ops.enter, p->ops.enter)(p->cookie,p->deadline);
        if (!lock) {if (!timely(p)) return failed(p);return finish(p,A733_CE_BUSY);}
        p->held=1;
        if (lock!=1 || !timely(p)) return failed(p);
        zero(p->memory->key,sizeof(p->memory->key));
        zero(p->memory->output,sizeof(p->memory->output));
        zero(p->memory->iv,sizeof(p->memory->iv));
        zero(p->memory->input,sizeof(p->memory->input));
        zero(p->memory->cipher_output,sizeof(p->memory->cipher_output));
        if (SS_STACK_LOAD(a733_ce_ops.sync, p->ops.sync)(p->cookie,p->memory,A733_CE_KEY_CLEAN)!=1 || !timely(p)) return failed(p);
        SS_STACK_LOAD(a733_ce_ops.leave, p->ops.leave)(p->cookie);p->held=0;
        if (!timely(p)) return failed(p);
        p->key_clean_complete=1;
        token=a733_clock_token_status(p->registry,&p->token);
        if (token==A733_CLOCK_BUSY) return finish(p,A733_CE_BUSY);
        if (token!=A733_CLOCK_OK) return failed(p);
    }
    p->key_dirty=0;return finish(p,A733_CE_KEY_CLEARED);
}
