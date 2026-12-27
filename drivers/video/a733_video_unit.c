/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "a733_video_unit.h"
#include "a733_clock_reference.h"
#include "a733_range.h"
#include "a733_pll_lock.h"
#define CCU UINT32_C(0x02002000)
#define R_CCU UINT32_C(0x07010000)
#define GIC UINT32_C(0x03400000)
#define BIT(n) (UINT32_C(1)<<(n))
static const uint64_t decoder_versions[]={
    UINT64_C(0x3332100021321),UINT64_C(0x3331000021320),UINT64_C(0x3052000012011)
};
static const uint64_t encoder_versions[]={UINT64_C(0x0003331000021320)};
/* Decoder: domain 2 and IRQ81; module mux 1 selects VE0. */
const struct a733_video_unit_desc a733_video_decoder_unit={
    .ve=UINT32_C(0x01c0e000),.pck=UINT32_C(0x07062000),.module=0xa88,.bus=BIT(18)|BIT(2),
    .mbus={BIT(0),BIT(14),BIT(18)},.autonomous={0x30001,0x20000},.irq=81,.ve0_mux=1,
    .exclusive=A733_CLOCK_VE_DEC,.identity=0,.feature={0,0x16670040},
    .versions=decoder_versions,.version_count=3
};
/* Encoder: domain 3 and IRQ80; module mux 0 selects VE0. Source: sun60iw2
 * platform encoder path and domain3 pck600 data. */
const struct a733_video_unit_desc a733_video_encoder_unit={
    .ve=UINT32_C(0x01c10000),.pck=UINT32_C(0x07063000),.module=0xa80,.bus=BIT(0)|BIT(16),
    .mbus={BIT(1),BIT(12),BIT(1)},.autonomous={0,0},.irq=80,.ve0_mux=0,
    .exclusive=A733_CLOCK_VE_ENC,.identity=0x800,.feature={0,0},
    .versions=encoder_versions,.version_count=1
};
/* NS_BROM at0x17000, published sun60iw2p1 revision. These instruction
 * observations bind the literal to the FEL identity constructor. Never execute
 * ROM code or accept caller-provided bytes as native identity evidence. */
const struct a733_video_rom_word a733_video_rom_identity[15]={
    {0x19a88,0xe3a02008},{0x19a8c,0xe28f1c02},
    {0x19a90,0xe28d0004},{0x19a94,0xebfff6ca},
    {0x19a98,0xe59f0200},{0x19a9c,0xe58d000c},
    {0x19aa0,0xe3a00001},{0x19aa4,0xe58d0010},
    {0x19aa8,0xe1cd01b4},{0x19abc,0xe59f01e0},
    {0x19ac0,0xe58d0018},{0x19c94,0x53555741},
    {0x19c98,0x58454642},{0x19ca0,0x00190300},
    {0x19ca4,0x000ee800}
};
/* The ROM identity, before the entry hold and outside the register lock:
 * the boot ROM is immutable, so its fifteen words need no mutex. The
 * deadline is checked once, before the reads. A word that differs refuses
 * the start; a read the native allowlist or mapping refuses is uncertain,
 * as in a hold. */
int a733_video_unit_rom_matches(struct a733_video_unit *u)
{
    if(!a733_video_unit_timely(u))return 0;
    for(unsigned i=0;i<15;++i) {
        uint32_t w;
        if(a733_video_unit_read_unlocked(u,a733_video_rom_identity[i].address,&w)!=1||w!=a733_video_rom_identity[i].word)return 0;
    }
    return 1;
}
static const uint32_t fabric_off[]={0x500,0x580,0x588};
static const uint32_t fabric_mask[]={0x0300001f,0x8700001f,0x8700001f};
static const uint32_t mhz[3][8]={
    {24,0,0,600,0,0,0,0},{24,0,800,600,480,0,0,0},{24,600,0,480,400,0,0,0}
};
static int ve0(const struct a733_video_unit_desc *d,uint32_t module)
{return ((module>>24)&1)==d->ve0_mux;}
static a733_clock_mask_t selected_pll(const struct a733_video_unit_desc *d,uint32_t module)
{return ve0(d,module)?A733_CLOCK_PLL_VE0:A733_CLOCK_PLL_VE1;}
static int program_pll(const struct a733_video_platform_config *c)
{
    return c->start==A733_VIDEO_COLD_NS_ROM&&(c->module&0x0700001fu)==A733_VIDEO_VENDOR_MODULE&&
        c->module_hz==A733_VIDEO_VENDOR_HZ;
}
int a733_video_unit_scopes(const struct a733_video_unit_desc *d,const struct a733_video_platform_config *c,
    a733_clock_mask_t *out)
{
    if(!d||!c||!out||!c->clocks||!c->power||!c->owner||!c->handoff||!c->module_hz||
       c->module_hz>720000000u||(c->module&~0x8700001fu)||!(c->module&BIT(31))||
       ((c->module>>24)&7)>1||(c->start!=A733_VIDEO_INHERITED&&c->start!=A733_VIDEO_COLD_NS_ROM))return 0;
    a733_clock_mask_t shared=A733_CLOCK_FABRIC|A733_CLOCK_REF|A733_CLOCK_OSC|
        (program_pll(c)?0:selected_pll(d,c->module));
    for(unsigned i=0;i<3;++i) {
        unsigned rate=mhz[i][(c->fabric[i]>>24)&7],div=(c->fabric[i]&31)+1;
        if((c->fabric[i]&~fabric_mask[i])||(i&&!(c->fabric[i]&BIT(31)))||!rate||
           (rate*1000000u)%div||c->fabric_hz[i]!=rate*1000000u/div)return 0;
        if(rate!=24)shared|=A733_CLOCK_PERI0;
    }
    *out=shared;return 1;
}
a733_clock_mask_t a733_video_unit_exclusive(const struct a733_video_unit_desc *d,
    const struct a733_video_platform_config *c)
{return d->exclusive|(program_pll(c)?selected_pll(d,c->module):0);}
int a733_video_unit_init(struct a733_video_unit *u,const struct a733_video_unit_desc *d,
    const struct a733_video_platform_config *c,const struct a733_video_unit_ops *o,void *cookie)
{
    a733_clock_mask_t shared;
    if(!u||u->initialized||!o||!o->now_us||!o->enter||!o->leave||!o->read||!o->write||
       !a733_video_unit_scopes(d,c,&shared)||
       !c->clock.id||c->clock.owner!=c->owner||c->clock.shared!=shared||
       c->clock.exclusive!=a733_video_unit_exclusive(d,c)||!a733_gpu_resources_client(c->power,c->power_client)||
       !c->pck.token||c->pck.mask!=(A733_GPU_RESOURCE_OSC|A733_GPU_RESOURCE_PCK)||
       c->pck.mode!=A733_GPU_RESOURCE_STABLE)return 0;
    *u=(struct a733_video_unit){.desc=d,.config=*c,.ops=*o,.cookie=cookie,.shared=shared,
        .program_pll=program_pll(c),.initialized=1};
    for(unsigned i=0;i<3;++i)u->selected_mhz[i]=mhz[i][(c->fabric[i]>>24)&7];
    return 1;
}
void a733_video_unit_rearm(struct a733_video_unit *u)
{
    u->deadline=0;
    u->cold_step=u->requested=0;
    u->pll_inherited=0;
    u->pll_state=u->pll_started=u->pll_locked=u->pll_done=u->pll_reads=0;
}
enum { COLD_ENTRY, COLD_POWER, COLD_HOLD_A, COLD_WAIT, COLD_HOLD_B };
int a733_video_unit_written(const struct a733_video_unit *u)
{return u->config.start==A733_VIDEO_COLD_NS_ROM&&u->cold_step>=COLD_HOLD_A;}

static int held_phase(struct a733_video_unit *u,a733_video_hold phase,uint64_t *at)
{
    int r=a733_video_unit_lock(u);
    if(r!=1)return r;
    if(u->cold_step==COLD_ENTRY)u->cold.entry_at=u->last_now;
    if(!phase(u))return a733_video_unit_fail(u);
    if(a733_video_unit_unlock(u)!=1)return -1;
    *at=u->last_now;
    return 1;
}
/* Only a pending domain request or a busy register lock suspends a start.
 * After the ON answer run both holds in one call, releasing the register
 * lock while the PLL locks and settles. Advance only after a successful hold. */
int a733_video_unit_start(struct a733_video_unit *u,a733_video_hold entry,a733_video_hold hold_a,a733_video_hold hold_b)
{
    if(!u->cold_step&&u->cold.closed_at)u->cold=(struct a733_video_cold_record){0};
    if(u->config.start!=A733_VIDEO_COLD_NS_ROM){
        const int r=a733_video_unit_lock(u);
        if(r!=1)return r;
        if(!a733_video_unit_baseline(u))return a733_video_unit_fail(u);
        return a733_video_unit_unlock(u);
    }
    for(;;++u->cold_step){
        int r=1;
        switch(u->cold_step){
        case COLD_ENTRY:
            if(!u->rom_checked){
                if(!a733_video_unit_rom_matches(u))return a733_video_unit_fail(u);
                u->rom_checked=1;
            }
            r=held_phase(u,entry,&u->cold.entered_at);break;
        case COLD_POWER: {
            if(!u->requested){
                if(!a733_power_domain_request(u->config.row,1))return a733_video_unit_fail(u);
                u->requested=1;
            }
            const enum a733_power_row_state s=a733_power_domain_state(u->config.row);
            if(s==A733_POWER_ROW_PENDING)return 0;
            if(s!=A733_POWER_ROW_ON)return a733_video_unit_fail(u);
            if(a733_video_unit_now(u,&u->cold.on_at)!=1)return -1;
            break;
        }
        case COLD_HOLD_A:r=held_phase(u,hold_a,&u->cold.hold_a_at);break;
        case COLD_WAIT:
            if(!a733_video_unit_pll_wait(u))return a733_video_unit_fail(u);
            if(a733_video_unit_now(u,&u->cold.locked_at)!=1)return -1;
            u->cold.lock_reads=u->pll_reads;
            break;
        case COLD_HOLD_B:r=held_phase(u,hold_b,&u->cold.hold_b_at);break;
        default:return 1;
        }
        if(r!=1)return r;
    }
}
int a733_video_unit_fail(struct a733_video_unit *u)
{
    if(u->locked){
        u->locked=0;
        if(u->ops.leave(u->cookie)!=1)u->uncertain=1;
    }
    u->failed=1;return -1;
}
int a733_video_unit_now(struct a733_video_unit *u,uint64_t *out)
{
    uint64_t n;
    if(!u||!u->initialized||u->failed||!out||u->ops.now_us(u->cookie,&n)!=1||
       !a733_monotonic_advance(n,&u->last_now))
        return u?a733_video_unit_fail(u):-1;
    *out=n;return 1;
}
int a733_video_unit_timely(struct a733_video_unit *u)
{
    uint64_t n;
    if(a733_video_unit_now(u,&n)!=1)return 0;
    if(n>=u->deadline){u->late=1;return 0;}
    return 1;
}
/* A busy registry is effect-free: another task is inside its short critical
 * section. Retry for at most two scheduler ticks, so an equal-priority holder
 * on this core can finish after a time slice; then report 0 (not held). */
#define BUSY_RETRY_US 2000u
int a733_video_unit_held(struct a733_video_unit *u)
{
    uint64_t first=0,n;
    for(unsigned tries=0;;++tries) {
        enum a733_clock_result c=a733_clock_token_status(u->config.clocks,&u->config.clock);
        if(c!=A733_CLOCK_OK&&c!=A733_CLOCK_BUSY)return a733_video_unit_fail(u);
        if(c==A733_CLOCK_OK) {
            enum a733_gpu_resource_result g=a733_gpu_resources_status(u->config.power,u->config.power_client,&u->config.pck);
            if(g==A733_GPU_RESOURCE_OK)return 1;
            if(g!=A733_GPU_RESOURCE_BUSY)return a733_video_unit_fail(u);
        }
        if(a733_video_unit_now(u,&n)!=1)return -1;
        if(!tries)first=n;
        if(n>=u->deadline||n-first>=BUSY_RETRY_US||tries==65535)return 0;
    }
}
int a733_video_unit_lock(struct a733_video_unit *u)
{
    if(u->failed||!a733_video_unit_timely(u))return a733_video_unit_fail(u);
    int h=a733_video_unit_held(u);if(h!=1)return h;
    if(u->locked)return a733_video_unit_fail(u);
    int r=u->ops.enter(u->cookie,u->deadline);
    if(r==1)u->locked=1;
    if(r!=0&&r!=1)u->uncertain=1;
    if((r!=0&&r!=1)||!a733_video_unit_timely(u))return a733_video_unit_fail(u);
    return r;
}
int a733_video_unit_unlock(struct a733_video_unit *u)
{
    if(u->failed||!u->locked||!a733_video_unit_timely(u))return a733_video_unit_fail(u);
    u->locked=0;
    if(u->ops.leave(u->cookie)!=1){u->uncertain=1;return a733_video_unit_fail(u);}
    return a733_video_unit_timely(u)?1:a733_video_unit_fail(u);
}
/* The deadline is checked when a hold starts and when it ends (lock and unlock), not on each access: a hold is a
 * bounded run of accesses, and an overrun inside it fails the unit at the unlock. */
int a733_video_unit_read(struct a733_video_unit *u,uintptr_t a,uint32_t *v)
{
    if(u->failed||!u->locked)return a733_video_unit_fail(u);
    u->last_address=a;
    if(u->ops.read(u->cookie,a,v)!=1){u->uncertain=1;return a733_video_unit_fail(u);}
    u->last_word=*v;
    return 1;
}
int a733_video_unit_read_unlocked(struct a733_video_unit *u,uintptr_t a,uint32_t *v)
{
    if(u->failed||u->locked)return 0;
    u->last_address=a;
    if(u->ops.read(u->cookie,a,v)!=1){u->uncertain=1;return -1;}
    u->last_word=*v;
    return 1;
}
int a733_video_unit_write(struct a733_video_unit *u,uintptr_t a,unsigned width,uint32_t v)
{
    if(u->failed||!u->locked)return a733_video_unit_fail(u);
    if(u->ops.write(u->cookie,a,width,v)!=1){u->uncertain=1;u->last_address=a;return a733_video_unit_fail(u);}
    return 1;
}
int a733_video_unit_write_batch(struct a733_video_unit *u,uintptr_t base,const uint32_t (*pairs)[2],unsigned n)
{
    if(u->failed||!u->locked||!pairs||!n)return a733_video_unit_fail(u);
    if(!u->ops.write_batch) {
        for(unsigned i=0;i<n;++i)if(a733_video_unit_write(u,base+pairs[i][0],4,pairs[i][1])!=1)return -1;
        return 1;
    }
    u->last_address=base+pairs[n-1][0];
    if(u->ops.write_batch(u->cookie,base,pairs,n)!=1){u->uncertain=1;return a733_video_unit_fail(u);}
    return 1;
}
int a733_video_unit_check(struct a733_video_unit *u,uintptr_t a,uint32_t mask,uint32_t expected)
{uint32_t v;return a733_video_unit_read(u,a,&v)==1&&(v&mask)==expected;}
int a733_video_unit_update(struct a733_video_unit *u,uintptr_t a,uint32_t mask,uint32_t value)
{
    uint32_t old,actual;
    if(a733_video_unit_read(u,a,&old)!=1)return 0;
    value=(old&~mask)|(value&mask);
    return a733_video_unit_write(u,a,4,value)==1&&a733_video_unit_read(u,a,&actual)==1&&actual==value;
}
int a733_video_unit_rmw(struct a733_video_unit *u,uintptr_t a,uint32_t mask,uint32_t value,uint32_t *before)
{
    uint32_t old;
    if(a733_video_unit_read(u,a,&old)!=1)return 0;
    if(before)*before=old;
    return a733_video_unit_write(u,a,4,(old&~mask)|(value&mask))==1;
}
/* PLL_VE0 at CCU+0x220 and PLL_VE1 at CCU+0x240 share one layout (ccu-sun60iw2.c lines 291-333), A733 User Manual V1.00 4.1.6.36: enable 31, LDO 30,
 * lock enable 29, LOCK 28 (read-only status), output gate 27, P0 22:20,
 * N 15:8, lock levels 7:5, M1 1. The board reads reserved bit 24 set
 * (0x41305a00); like the board kernel's read-modify-writes, every write keeps
 * it. The unit programs its own vendor parent: PLL_VE0 for the decoder, PLL_VE1 for the encoder. */
#define PLL_LOCK A733_PLL_LOCK_BIT
#define PLL_INHERITED BIT(24)
#define PLL_FIELDS UINT32_C(0xf870ff02) /* Enable, LDO, lock enable, LOCK, output, P0, N, M1. */
#define PLL_ENABLED (UINT32_C(0xe0000000)|A733_VIDEO_PLL_FACTORS)
#define PLL_OPEN (UINT32_C(0xe8000000)|A733_VIDEO_PLL_FACTORS)
enum { PLL_OFF=1, PLL_ENABLED_CLOSED, PLL_ADOPTED };
static uintptr_t pll_address(const struct a733_video_unit *u)
{return CCU+(ve0(u->desc,u->config.module)?0x220:0x240);}
/* entry: a cold start may find a programmed PLL disabled, or running the
 * vendor profile. Otherwise the selected PLL must run at module_hz. */
static int parents(struct a733_video_unit *u,int entry)
{
    uint32_t osc,ref,pll,pat,gate,status;
    /* The shared rule admits an enabled, stable DCXO whose PLL_REF output is
     * normalized to 24 MHz, including the 26 MHz board's N=96/M=104. */
    if(a733_video_unit_read(u,0x07090160,&osc)!=1||a733_video_unit_read(u,CCU,&ref)!=1||
       !a733_clock_ref24_valid(osc,ref))return 0;
    unsigned n,m,v0=ve0(u->desc,u->config.module);
    if(a733_video_unit_read(u,pll_address(u),&pll)!=1||
       a733_video_unit_read(u,pll_address(u)+8,&pat)!=1||(pat&BIT(31))||
       a733_video_unit_read(u,pll_address(u)+12,&pat)!=1||(pat&BIT(27))||
       a733_video_unit_read(u,CCU+0x1918,&gate)!=1)return 0;
    unsigned required=v0?(BIT(0)|BIT(16)):(BIT(1)|BIT(17));
    if((gate&required)!=required||a733_video_unit_read(u,CCU+0x1998,&status)!=1||
       (status&(required&0xffff0000u))!=(required&0xffff0000u))return 0;
    if(u->program_pll) {
        const uint32_t running=PLL_OPEN|PLL_LOCK;
        /* Entry states: running the vendor profile with its output open,
         * which an earlier image in this power lifetime leaves (adopted);
         * enabled at the vendor factors with its output closed, lock enable
         * either way, which a start that failed after its enable write
         * leaves (lock enable is cleared and set and the lock qualified
         * again); disabled, with the lock levels zero and nothing set
         * outside the documented fields but bit 24. */
        if(entry) {
            const uint32_t w=pll&~PLL_INHERITED;
            u->pll_inherited=pll&PLL_INHERITED;
            u->pll_state=w==running?PLL_ADOPTED:(w&~(PLL_LOCK|BIT(29)))==(PLL_ENABLED&~BIT(29))?PLL_ENABLED_CLOSED:
                !(w&UINT32_C(0xb8000000))&&!(w&~PLL_FIELDS)?PLL_OFF:0;
            if(!u->pll_state)return 0;
        }else if(!u->pll_done||pll!=(running|u->pll_inherited))return 0;
    }else if((pll&0xf8000000u)!=0xf8000000u)return 0;
    /* No-Auto, requested enable and effective output status are independent. */
    n=((pll>>8)&255)+1;m=(((pll>>20)&7)+1)*((pll&2)?2:1)*(1+(u->config.module&31));
    if(!(u->program_pll&&entry&&u->pll_state!=PLL_ADOPTED)&&
       (n<53||n>105||24000000u*n%m||24000000u*n/m!=u->config.module_hz))return 0;
    if(!(u->shared&A733_CLOCK_PERI0))return 1;
    if(a733_video_unit_read(u,CCU+0xa0,&pll)!=1||!a733_clock_peri0_valid(pll)||
       a733_video_unit_read(u,CCU+0xa8,&pat)!=1||(pat&BIT(31))||
       a733_video_unit_read(u,CCU+0xac,&pat)!=1||(pat&BIT(27))||
       a733_video_unit_read(u,CCU+0x1908,&gate)!=1||a733_video_unit_read(u,CCU+0x1988,&status)!=1)return 0;
    n=((pll>>8)&255)+1;if(n<53||n>105)return 0;
    for(unsigned i=0;i<3;++i) {
        unsigned div,mask,rate=u->selected_mhz[i];
        switch(rate) {
        case 24:continue;
        case 600:div=(((pll>>20)&7)+1)*2;mask=BIT(11)|BIT(9);break;
        case 400:div=(((pll>>20)&7)+1)*3;mask=BIT(11)|BIT(2)|BIT(1);break;
        case 800:div=((pll>>16)&7)+1;mask=BIT(10);break;
        case 480:div=((pll>>2)&7)+1;mask=BIT(8)|BIT(7);break;
        default:return 0;
        }
        mask|=mask<<16;
        if((gate&mask)!=mask||(status&(mask&0xffff0000u))!=(mask&0xffff0000u)||
           24u*n!=rate*div)return 0;
    }
    return 1;
}
static int clocks(struct a733_video_unit *u,int entry)
{
    for(unsigned i=0;i<3;++i)
        if(!a733_video_unit_check(u,CCU+fabric_off[i],fabric_mask[i],u->config.fabric[i]))return 0;
    return parents(u,entry)&&a733_video_unit_check(u,R_CCU+0x1ac,1,1);
}
int a733_video_unit_clocks(struct a733_video_unit *u) {return clocks(u,0);}
int a733_video_unit_clocks_entry(struct a733_video_unit *u) {return clocks(u,1);}
/* One PLL write from the last word read: the masked field takes value, LOCK
 * is written as zero, every other bit keeps its value. A field that already
 * holds its value is not written, as the dumped word's LDO is. The readback
 * ignores LOCK and becomes the next write's base. */
static int pll_write(struct a733_video_unit *u,uint32_t *word,uint32_t mask,uint32_t value)
{
    const uintptr_t PLL=pll_address(u);
    value=(*word&~(mask|PLL_LOCK))|(value&mask);
    if((*word&~PLL_LOCK)==value)return 1;
    return a733_video_unit_write(u,PLL,4,value)==1&&
        a733_video_unit_read(u,PLL,word)==1&&(*word&~PLL_LOCK)==value;
}
/* The table follows the manual's enable method 2 (4.1.4.1): LDO, factors,
 * enable, lock enable; the lock wait and the output gate follow. The board
 * kernel instead enables the PLL at its reset factors and then retunes it
 * (ccu_gate.c ccu_pll_gate_helper_enable, ccu_nm.c ccu_nm_set_rate); both end
 * in the same word. A PLL left enabled with its output closed gets the
 * kernel's lock-enable clear and set again (ccu_nm.c lines 327-334) and the
 * same wait. The selector and divider come first, as clk_set_parent
 * (cedar_ve.c line 1789) and setup_ve_freq (lines 351-366) set them before
 * the module clock opens. */
int a733_video_unit_pll_start(struct a733_video_unit *u)
{
    const uintptr_t PLL=pll_address(u);
    if(!u->program_pll)return 1;
    if(!u->pll_state||u->pll_started||
       !a733_video_unit_update(u,CCU+u->desc->module,0x0700001fu,A733_VIDEO_VENDOR_MODULE))return 0;
    u->pll_started=1;
    if(u->pll_state==PLL_ADOPTED){u->pll_done=1;return 1;}
    static const uint32_t enable[4][2]={{BIT(30),BIT(30)},{0x0070ff02u,A733_VIDEO_PLL_FACTORS},
        {BIT(31),BIT(31)},{BIT(29),BIT(29)}};
    /* A PLL left enabled: lock enable cleared (skipped when already clear)
     * and set again. */
    static const uint32_t relock[2][2]={{BIT(29),0},{BIT(29),BIT(29)}};
    const uint32_t (*table)[2]=u->pll_state==PLL_OFF?enable:relock;
    const unsigned steps=u->pll_state==PLL_OFF?4:2;
    uint32_t word;
    if(a733_video_unit_read(u,PLL,&word)!=1||(word&PLL_INHERITED)!=u->pll_inherited)return 0;
    for(unsigned i=0;i<steps;++i)if(!pll_write(u,&word,table[i][0],table[i][1]))return 0;
    return 1;
}
/* The lock wait reads without the register mutex: the exclusive PLL_VE0
 * token makes this unit its only writer, as the NPU startup's token does for
 * PLL_NPU. The deadline ends the wait. */
/* One read of the control word in the lock wait: the deadline is checked once per read, on the shared clock. */
static int unlocked_read(void *v,uint32_t *out)
{
    struct a733_video_unit *u=v;
    ++u->pll_reads;
    return a733_video_unit_read_unlocked(u,pll_address(u),out)==1&&a733_video_unit_timely(u);
}
/* The gap and settle clock: the plain per-core clock when given, which the lock wait reads in a spin. */
static int unit_now(void *v,uint64_t *out)
{
    struct a733_video_unit *u=v;
    int (*spin_now)(void *,uint64_t *)=u->ops.spin_now_us;
    if(spin_now)return spin_now(u->cookie,out)==1;
    return a733_video_unit_now(u,out)==1&&*out<u->deadline;
}
int a733_video_unit_pll_wait(struct a733_video_unit *u)
{
    if(!u->program_pll||u->pll_done)return 1;
    if(!u->pll_started||u->pll_locked||u->locked||a733_video_unit_held(u)!=1||
       !a733_pll_lock_wait(unlocked_read,unit_now,u,PLL_ENABLED|u->pll_inherited))return 0;
    u->pll_locked=1;return 1;
}
int a733_video_unit_pll_open(struct a733_video_unit *u)
{
    if(!u->program_pll||u->pll_done)return 1;
    uint32_t word;
    const uintptr_t PLL=pll_address(u);
    if(!u->pll_locked||a733_video_unit_read(u,PLL,&word)!=1||word!=(PLL_ENABLED|PLL_LOCK|u->pll_inherited)||
       !pll_write(u,&word,BIT(27),BIT(27))||word!=(PLL_OPEN|PLL_LOCK|u->pll_inherited))return 0;
    u->pll_done=1;return 1;
}
int a733_video_unit_pll_stop(struct a733_video_unit *u)
{
    if(!u->program_pll||!u->pll_started)return 1;
    static const uint32_t disable[4]={BIT(27),BIT(29),BIT(31),BIT(30)};
    uint32_t word;
    const uintptr_t PLL=pll_address(u);
    if(a733_video_unit_read(u,PLL,&word)!=1||(word&PLL_INHERITED)!=u->pll_inherited)return 0;
    for(unsigned i=0;i<4;++i)if(!pll_write(u,&word,disable[i],0))return 0;
    return (word&~PLL_LOCK)==(A733_VIDEO_PLL_FACTORS|u->pll_inherited);
}
int a733_video_unit_irq_quiet(struct a733_video_unit *u)
{
    unsigned irq=u->desc->irq;uint32_t word=4*(irq/32),bit=BIT(irq%32);
    return a733_video_unit_check(u,GIC,BIT(31),0)&&a733_video_unit_check(u,GIC+0x100+word,bit,0)&&
        a733_video_unit_check(u,GIC+0x200+word,bit,0)&&a733_video_unit_check(u,GIC+0x300+word,bit,0)&&
        a733_video_unit_check(u,GIC+0xc00+4*(irq/16),3u<<(2*(irq%16)),0);
}
int a733_video_unit_baseline(struct a733_video_unit *u)
{
    /* Inspect CCU/PCK before any potentially inaccessible VE read. No cold
     * reset release/power-on is inferred from zeros or from identity values. */
    const struct a733_video_unit_desc *d=u->desc;
    return a733_video_unit_clocks(u)&&a733_video_unit_check(u,d->pck,15,8)&&
        a733_video_unit_check(u,d->pck+8,15,8)&&
        (!d->autonomous[0]||a733_video_unit_check(u,CCU+0x1b10,d->autonomous[0],d->autonomous[1]))&&
        a733_video_unit_check(u,CCU+d->module,0x8700001f,u->config.module)&&
        a733_video_unit_check(u,CCU+0xa8c,d->bus,d->bus)&&
        a733_video_unit_check(u,CCU+0x5c0,d->mbus[0],d->mbus[0])&&
        a733_video_unit_check(u,CCU+0x5e0,d->mbus[1],d->mbus[1])&&
        a733_video_unit_check(u,CCU+0x5e4,d->mbus[2],d->mbus[2])&&a733_video_unit_irq_quiet(u);
}
int a733_video_unit_identity(struct a733_video_unit *u,uint64_t *version)
{
    const struct a733_video_unit_desc *d=u->desc;uintptr_t base=d->ve+d->identity;uint32_t *w=u->identity;
    if(a733_video_unit_read(u,base+0xf0,&w[0])!=1||(w[0]!=d->feature[0]&&w[0]!=d->feature[1])||
       a733_video_unit_read(u,base+0xe0,&w[1])!=1||a733_video_unit_read(u,base+0xe4,&w[2])!=1)return 0;
    const uint32_t h=w[1],l=w[2];
    *version=((uint64_t)(h&0xfffff)<<32)|(l&0xfffff);
    for(unsigned i=0;i<d->version_count;++i)if(*version==d->versions[i])return 1;
    return 0;
}
#ifdef __aarch64__
#include "a733_mapping_check.h"
#include "a733_mmio.h"
/* Every 4 KiB page a video binding accesses: the decoder's and the encoder's VE windows, the two CCU pages, the GIC
 * distributor, R_CCU, PCK600 domains 2 (decoder) and 3 (encoder), the RTC page and the boot ROM page that holds the
 * decoder's identity words. */
static const uintptr_t pages[]={0x01c0e000,0x01c10000,0x02002000,0x02003000,0x03400000,0x07010000,0x07062000,
    0x07063000,0x07090000,0x00019000};
/* 0 not checked, 1 every page identity-mapped Device-nGnRnE outer shareable, -1 one is not. */
static int mapped;
int a733_video_unit_native_map(void)
{
    static const struct a733_mapping_rule rule={A733_MAPPING_WRITE,1,{{A733_MAIR_DEVICE_NGNRNE,A733_SH_OUTER}},0,1};
    int state=__atomic_load_n(&mapped,__ATOMIC_ACQUIRE);
    if(state)return state==1;
    state=1;
    for(unsigned i=0;i<sizeof(pages)/sizeof(*pages);++i)
        if(!a733_mapping_check(aarch64_device_translate,pages[i],pages[i],&rule))state=-1;
    __atomic_store_n(&mapped,state,__ATOMIC_RELEASE);
    return state==1;
}
static int device(uintptr_t a)
{
    if(!a733_video_unit_native_map())return 0;
    for(unsigned i=0;i<sizeof(pages)/sizeof(*pages);++i)if((a&~(uintptr_t)0xfff)==pages[i])return 1;
    return 0;
}
#else
int a733_video_unit_native_map(void){return 0;}
#endif
int a733_video_unit_native_read(uintptr_t a,uint32_t *out)
{
#ifdef __aarch64__
    if(!out||(a&3)||!device(a))return -1;
    *out=a733_mmio_read32_dsb_sy_both(a);return 1;
#else
    (void)a;(void)out;return -1;
#endif
}
int a733_video_unit_native_write_batch(uintptr_t base,const uint32_t (*pairs)[2],unsigned n)
{
#ifdef __aarch64__
    if((base&0xfff)||!n||!device(base))return -1;
    for(unsigned i=0;i<n;++i)if(pairs[i][0]>=0x1000||(pairs[i][0]&3))return -1;
    a733_mmio_dsb_sy();
    for(unsigned i=0;i<n;++i)a733_mmio_write32(base+pairs[i][0],pairs[i][1]);
    a733_mmio_dsb_sy();return 1;
#else
    (void)base;(void)pairs;(void)n;return -1;
#endif
}
int a733_video_unit_native_write(uintptr_t a,unsigned width,uint32_t owned,uint32_t value)
{
#ifdef __aarch64__
    if((width!=1&&width!=4)||(a&(width-1))||(owned&&width!=4)||!device(a))return -1;
    a733_mmio_dsb_sy();
    if(owned&&((a733_mmio_read32(a)^value)&~owned))return -1;
    if(width==1)a733_mmio_write8(a,(uint8_t)value);
    else a733_mmio_write32(a,value);
    a733_mmio_dsb_sy();return 1;
#else
    (void)a;(void)width;(void)owned;(void)value;return -1;
#endif
}
