/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The encoder's cold start, composed with the actual power-domain owner (docs/designs/video-encode.md).
 *
 * checks/power-domains-model.h supplies the actual PMIC provider, rail ledger and power-domain owner over modeled PPU
 * words: PCK domain 3 lives only in d.ppu[3], which the owner writes and the encoder's baseline reads. This model
 * supplies the CCU, the published nonsecure boot ROM, the GIC and the encoder window, and runs the actual
 * a733_video_encoder_open and a733_video_encoder_close from the port 3-3 FEL words. Every read passes the native read
 * allowlist and every CCU write the native write rule, as on the board. The expected writes are derived from the vendor
 * order (cedar_ve.c) and the PLL layout (ccu-sun60iw2.c), not from a run. */
#include "a733_video_encode_platform.h"
#include "power-domains-model.h"
#include "a733_power_domains_native.h"
#include <stdio.h>
#include <string.h>
#define CCU UINT32_C(0x02002000)
#define VE UINT32_C(0x01c10000)
#define GIC UINT32_C(0x03400000)
#define PCK3 UINT32_C(0x07063000)
#define LOCKBIT (1u<<28)
#define PLL (CCU+0x240)
enum pll_case { PLL_LOCKS, PLL_NEVER, PLL_DROP };
struct ev {uint32_t address,value;};
struct cold {
    uint32_t ccu[2048],ve[1024],gic[1024];
    uint8_t rom[45056];
    uint64_t now;
    unsigned lock,reads,writes,rom_reads,enters,wakes,pck_reads,locked_reads,waiting,pll_reads,lock_run;
    enum pll_case pll;unsigned rom_bad,wait_checked;
    uint64_t last_pll_read;
    struct ev ev[64];
    struct a733_power_domain_row row;struct a733_rail_token token;
    unsigned pulses;
    /* The encoder's completion: the trigger write, the status polls since, whether the acknowledgment came. */
    unsigned trig,status_polls,acked,jpeg_writes,jpeg_log_n;
    struct ev jpeg_log[1024];
};
static struct cold *K;
static unsigned domain_on(void){return (d.ppu[3][0]&15)==8&&(d.ppu[3][2]&15)==8;}
static int cnow(void *v,uint64_t *n){struct cold *c=v;*n=++c->now;return 1;}
static int center(void *v,uint64_t dl){struct cold *c=v;(void)dl;assert(!c->lock);c->lock=1;++c->enters;return 1;}
static int cleave(void *v){struct cold *c=v;assert(c->lock);c->lock=0;return 1;}
static int pll_read(struct cold *c,uint32_t *out)
{
    uint32_t v=c->ccu[0x240/4]&~LOCKBIT;
    /* The lock-enable readback inside the hold is not a lock read. */
    if(c->waiting&&!c->lock) {
        ++c->pll_reads;
        /* The lock wait reads without the register lock, each read at least 3 us after the one before (4 on this
         * whole-microsecond clock) once it has counted a locked read. */
        if(c->pll_reads>2&&c->pll!=PLL_NEVER&&!(c->pll==PLL_DROP&&c->pll_reads==4))v|=LOCKBIT;
        if(v&LOCKBIT){if(c->lock_run++)assert(c->now>=c->last_pll_read+4);c->last_pll_read=c->now;}
        else c->lock_run=0;
        c->locked_reads=c->lock_run;
        if(c->lock_run>=3)c->ccu[0x240/4]|=LOCKBIT;
    }else v|=c->ccu[0x240/4]&LOCKBIT;
    *out=v;return 1;
}
static int cread(void *v,uintptr_t a,uint32_t *out)
{
    struct cold *c=v;
    assert(a733_encode_read_allowed(a));
    if(a>=0x17000&&a<0x22000){assert(!c->lock&&!c->writes);++c->rom_reads;memcpy(out,c->rom+(a-0x17000),4);
        if(c->rom_bad&&a==0x19a88)*out^=1;return 1;}
    if(a!=PLL||c->lock||!c->waiting)assert(c->lock||a==PLL);
    ++c->reads;
    if(a==0x07090160){*out=0x10000002;return 1;}
    if(a==0x070101ac){*out=1;return 1;}
    if(a==PCK3||a==PCK3+8){assert(c->rom_reads==15&&domain_on()&&a733_power_domain_state(&c->row)==A733_POWER_ROW_ON);
        ++c->pck_reads;*out=d.ppu[3][(a-PCK3)/4];return 1;}
    if(a==PLL)return pll_read(c,out);
    if(a>=CCU&&a<CCU+sizeof(c->ccu)){*out=c->ccu[(a-CCU)/4];return 1;}
    if(a>=GIC&&a<GIC+sizeof(c->gic)){*out=c->gic[(a-GIC)/4];return 1;}
    if(a>=VE&&a<VE+sizeof(c->ve)) {
        /* The encoder window answers only with its reset released, its bus gate and its module gate open. */
        assert((c->ccu[0xa8c/4]&0x10001)==0x10001&&(c->ccu[0xa80/4]&0x80000000));
        if(a==VE+0x804){*out=c->ve[0x804/4]&~0x11u;return 1;} /* the pulse bits read zero, as the decoder's do */
        if(a==VE+0xb1c){*out=c->trig&&!c->acked&&++c->status_polls>=3?1:0;return 1;}
        if(a==VE+0xb90){assert(c->acked);*out=(623u+6000u)*8u;return 1;}
        *out=c->ve[(a-VE)/4];return 1;
    }
    assert(0);return -1;
}
static int policy_read(void *v,uintptr_t a,uint32_t *out)
{struct cold *c=v;assert(a>=CCU&&a<CCU+sizeof(c->ccu));*out=c->ccu[(a-CCU)/4];return 1;}
static int cwrite(void *v,uintptr_t a,unsigned width,uint32_t value)
{
    struct cold *c=v;
    assert(c->lock&&width==4&&c->writes<64&&c->rom_reads==15);
    /* Never a PCK600 word, the AHB or MBUS master gate, or another unit's bits. */
    assert(!(a>=0x07060000&&a<0x07070000)&&a!=CCU+0x5c0&&a!=CCU+0x5e0);
    if(a>=CCU&&a<CCU+sizeof(c->ccu)) {
        uint32_t owned,cur=c->ccu[(a-CCU)/4];
        assert(a733_encode_ccu_write_policy(a,width,value,policy_read,c,&owned)==1&&owned);
        assert(!((cur^value)&~owned));
        assert(domain_on()&&a733_power_domain_state(&c->row)==A733_POWER_ROW_ON);
        if(a==CCU+0xa80&&(value&0x80000000)&&!(cur&0x80000000))assert((c->ccu[0x240/4]&0xf8000000u)==0xf8000000u);
        if(a==CCU+0xa8c&&(value&0x10000)&&!(cur&0x10000))
            assert(!(c->ccu[0x5e4/4]^(c->ccu[0x5e4/4]|2))&&(c->ccu[0x5c0/4]&2)&&(c->ccu[0x5e0/4]&0x1000));
        c->ev[c->writes]=(struct ev){(uint32_t)a,value};
        if(a==PLL){
            value&=~LOCKBIT;
            if((value&0xa0000000u)==0xa0000000u&&!(cur&0x20000000)){c->waiting=1;c->pll_reads=c->lock_run=0;}
            if(value&0x08000000u){assert(c->locked_reads>=3);c->waiting=0;value|=LOCKBIT;}
            if(!(value&0x20000000))c->waiting=0;
        }
        c->ccu[(a-CCU)/4]=value;
    }else if(a==VE+0x804&&c->pulses<2) {
        assert((value&0x11)==(c->pulses?0:0x11)&&(c->ccu[0xa80/4]&0x80000000));++c->pulses;
        c->ev[c->writes]=(struct ev){(uint32_t)a,value};
        c->ve[0x804/4]=value;
    }else {
        /* The executor's writes: each at an allowlisted offset, with the module gate open. */
        assert(a>=VE&&a<VE+0x1000&&a733_encode_jpeg_write_allowed((uint32_t)(a-VE))&&(c->ccu[0xa80/4]&0x80000000));
        if(c->jpeg_log_n<1024)c->jpeg_log[c->jpeg_log_n++]=(struct ev){(uint32_t)(a-VE),value};
        ++c->jpeg_writes;
        if(a==VE+0xb18&&value==0x10008){assert(!c->trig);c->trig=1;}
        else if(a==VE+0xb1c){if(c->trig&&(value&15)==1)c->acked=1;}
        else c->ve[(a-VE)/4]=value;
        return 1;
    }
    ++c->writes;
    return 1;
}
static unsigned batches;
static int cbatch(void *v,uintptr_t base,const uint32_t (*pairs)[2],unsigned n)
{
    ++batches;
    for(unsigned i=0;i<n;++i)assert(cwrite(v,base+pairs[i][0],4,pairs[i][1])==1);
    return 1;
}
static int admit(void *v,const struct a733_video_platform_config *cf,const struct a733_jpeg_encode_job *j,uint64_t dl,uint64_t *t)
{struct cold *c=v;(void)cf;(void)j;(void)dl;assert(!c->lock);*t=42;return 1;}
static int memory(void *v,uint64_t t,const struct a733_jpeg_encode_job *j,uint64_t dl){(void)v;(void)t;(void)j;(void)dl;return 1;}
static unsigned copies;
static int copied(void *v,uint64_t t,size_t n,uint64_t dl){(void)v;(void)dl;assert(t==42&&n==623u+6000u+2u);++copies;return 1;}
static void row_wake(void *v){struct cold *c=v;++c->wakes;}
/* The board's FEL words (port 3-3, board-session-20261025-24): the three gate words, PLL_VE1 disabled at 0x41205600
 * with the PLL gate controls 0x00030003 and status 0x00030000, module words zero. */
static void fel(struct cold *c)
{
    memset(c->ccu,0,sizeof(c->ccu));
    c->ccu[0]=0xf8000000u|(99u<<8)|(99u<<16);
    c->ccu[0x580/4]=c->ccu[0x588/4]=0x80000000;
    c->ccu[0x5c0/4]=0x110103ff;c->ccu[0x5e0/4]=0xf1055803;c->ccu[0x5e4/4]=0x4;
    c->ccu[0x220/4]=0x41305a00;c->ccu[0x22c/4]=0x30000000;
    c->ccu[0x240/4]=0x41205600;c->ccu[0x24c/4]=0x30000000;
    c->ccu[0x1918/4]=0x00030003;c->ccu[0x1998/4]=0x00030000;
    c->ve[0x8e0/4]=0x00033310;c->ve[0x8e4/4]=0x00021320;c->ve[0x8f0/4]=0;
}
struct ctx {
    struct cold *c;struct a733_clock_leases clocks;
    struct a733_clock_holder clock_holders[2];
struct a733_gpu_resource_manager power;
    struct a733_video_platform_config cfg;struct a733_encode_platform p;
};
static int res_read(void *v,uintptr_t a,uint32_t *out)
{
    (void)v;
    if(a==0x07090160)*out=0x10000002;
    else if(a==0x070101ac)*out=1;
    else *out=(a&0xfff)==0||(a&0xfff)==8?8:0;
    return 1;
}
static int unused_update(void*v,uintptr_t a,uint32_t r,uint32_t s,uint64_t dl){(void)v;(void)a;(void)r;(void)s;(void)dl;assert(0);return 0;}
static int unused_rail(void*v,struct a733_gpu_resource_rail*r,uint64_t dl){(void)v;(void)r;(void)dl;assert(0);return 0;}
static int wnow(void *v,uint64_t *n){return cnow(v,n);}
static uint8_t rom_image[45056];
static void start(struct ctx *x,struct cold *c,uint32_t policy,uint32_t status,unsigned ack_us,uint32_t vendor_pll)
{
    memset(x,0,sizeof(*x));memset(c,0,sizeof(*c));K=c;x->c=c;
    fel(c);if(vendor_pll)c->ccu[0x240/4]=vendor_pll;
    memcpy(c->rom,rom_image,sizeof(c->rom));
    domains_model_setup(0x28,23);
    d.ppu[3][0]|=policy;d.ppu[3][2]|=status;d.ack_us=ack_us;
    c->now=0;
    assert(a733_clock_leases_init(&x->clocks,cnow,c,A733_CLOCK_HOLDERS(x->clock_holders)));
    struct a733_gpu_resource_ops po={wnow,res_read,unused_update,unused_rail};
    static struct a733_gpu_resource_client pck_client;
    pck_client=(struct a733_gpu_resource_client){.id=2};
    assert(a733_gpu_resources_init_clients(&x->power,&po,c,&pck_client,1));
    struct a733_gpu_power_resources ready;uint64_t token=0;
    assert(a733_gpu_resources_acquire(&x->power,2,A733_GPU_RESOURCE_OSC|A733_GPU_RESOURCE_PCK,100000,&token,&ready)==A733_GPU_RESOURCE_OK);
    assert(a733_power_domain_row_init(&c->row,&d.owner,3,90,&c->token));
    c->row.wake=row_wake;c->row.wake_context=c;
    domains_boot();
    c->token=domains_rail(90,A733_RAIL_DCDC2);
    x->cfg=(struct a733_video_platform_config){.clocks=&x->clocks,.power=&x->power,.power_client=2,.owner=99,.handoff=123,
        .pck={token,A733_GPU_RESOURCE_OSC|A733_GPU_RESOURCE_PCK,A733_GPU_RESOURCE_STABLE},
        .module=A733_VIDEO_VENDOR_MODULE|0x80000000u,.module_hz=A733_VIDEO_VENDOR_HZ,.fabric={0,0x80000000,0x80000000},
        .fabric_hz={24000000,24000000,24000000},.start=A733_VIDEO_COLD_NS_ROM,.row=&c->row};
    a733_clock_mask_t scopes;assert(a733_encode_platform_scopes(&x->cfg,&scopes));
    const a733_clock_mask_t excl=a733_encode_platform_exclusive(&x->cfg);
    assert(excl==(A733_CLOCK_VE_ENC|A733_CLOCK_PLL_VE1)&&!(scopes&A733_CLOCK_PLL_VE1)&&!(scopes&A733_CLOCK_PLL_VE0));
    assert(a733_clock_acquire(&x->clocks,99,scopes,excl,100000,&x->cfg.clock)==A733_CLOCK_OK);
    /* PLL_VE1 is being programmed: no other task shares it. */
    struct a733_clock_token other={0};
    assert(a733_clock_acquire(&x->clocks,101,A733_CLOCK_PLL_VE1,A733_CLOCK_NPU,100000,&other)==A733_CLOCK_BUSY);
    /* A cold start needs a domain-3 row. */
    {
        struct a733_video_platform_config bad=x->cfg;struct a733_encode_platform q={0};
        bad.row=0;
        struct a733_encode_platform_ops ops={.now_us=cnow,.admit=admit,.memory=memory,.copied=copied,.enter=center,
            .leave=cleave,.read=cread,.write=cwrite,.write_batch=cbatch};
        assert(!a733_encode_platform_init(&q,&bad,&ops,c));
    }
    struct a733_encode_platform_ops ops={.now_us=cnow,.admit=admit,.memory=memory,
        .copied=copied,.enter=center,.leave=cleave,.read=cread,.write=cwrite,.write_batch=cbatch};
    assert(a733_encode_platform_init(&x->p,&x->cfg,&ops,c));
}
/* The OS service's open: the binding's open called until it ends, the owner answering the row between calls. */
static int run_open(struct ctx *x,uint64_t deadline)
{
    struct a733_video_encoder *e=&x->p.encoder;int r=0;
    for(unsigned n=0;n<20000;++n) {
        r=a733_video_encoder_open(e,deadline);
        if(r!=0)return r;
        assert(a733_power_domain_state(&x->c->row)==A733_POWER_ROW_PENDING);
        if(d.notified||m.now>=d.wake_at)service_step();
        else if(d.wake_at!=UINT64_MAX)m.now=d.wake_at;
    }
    assert(0);return 0;
}
static const struct ev nominal[]={
    {CCU+0x5e4,0x40306},       /* the MBUS clock gate, bit 1, with the key value: FEL read 0x4 */
    {CCU+0xa8c,0x10000},       /* reset released, RST_BUS_VE_ENC0 */
    {CCU+0xa8c,0x10001},       /* bus gate, ve-enc0-bus */
    {CCU+0xa80,0x01000000},    /* the module selector, PLL_VE1 at mux 1, divider 1, gate closed */
    {CCU+0x240,0x41204d00},    /* factors N=78, P0=3 into the FEL word (its LDO already on) */
    {CCU+0x240,0xc1204d00},    /* enable */
    {CCU+0x240,0xe1204d00},    /* lock enable */
    {CCU+0x240,0xe9204d00},    /* the output gate after three locked reads */
    {CCU+0xa80,0x81000000},    /* the module gate, last */
    {VE+0x804,0x11},{VE+0x804,0x00}};
static void check_words(struct cold *c,uint32_t pll,uint32_t module,uint32_t bgr)
{
    assert(c->ccu[0x240/4]==pll&&c->ccu[0xa80/4]==module&&c->ccu[0xa8c/4]==bgr);
}
static void nominal_case(void)
{
    struct ctx x;struct cold c;start(&x,&c,0,0,120,0);
    assert(a733_power_domain_state(&c.row)==A733_POWER_ROW_IDLE);
    const int r=run_open(&x,900000);
    assert(r==1);
    struct a733_video_encoder *e=&x.p.encoder;
    assert(e->checked&&e->admitted&&!e->unit.locked&&!c.lock&&!e->unit.deadline&&e->version==UINT64_C(0x0003331000021320));
    assert(c.writes==sizeof(nominal)/sizeof(*nominal));
    for(unsigned i=0;i<c.writes;++i)assert(c.ev[i].address==nominal[i].address&&c.ev[i].value==nominal[i].value);
    /* The owner, not the binding, wrote domain 3: delay row and ON command. */
    assert((d.ppu[3][0]&15)==8&&e->unit.cold.on_at&&c.pck_reads>0);
    assert(e->unit.cold.entry_gates[0]==0x110103ff&&e->unit.cold.entry_gates[1]==0xf1055803&&e->unit.cold.entry_gates[2]==4);
    assert(e->unit.cold.mclk_written==0x40306&&e->unit.cold.mclk_readback==0x40306&&e->unit.cold.lock_reads>=3);
    check_words(&c,0xf9204d00,0x81000000,0x10001);
    assert(c.ccu[0x5e4/4]==0x40306);
    /* Close: module gate, bus gate, reset, then PLL_VE1's output gate, lock enable, enable and LDO. */
    const unsigned from=c.writes;
    assert(a733_video_encoder_close(e,900000,0)==1&&e->quiesced);
    static const struct ev closing[]={{CCU+0xa80,0x01000000},{CCU+0xa8c,0x10000},{CCU+0xa8c,0},
        {CCU+0x240,0xf1204d00},{CCU+0x240,0xd1204d00},{CCU+0x240,0x51204d00},{CCU+0x240,0x01204d00}};
    assert(c.writes-from==sizeof(closing)/sizeof(*closing));
    for(unsigned i=0;i<sizeof(closing)/sizeof(*closing);++i)
        assert(c.ev[from+i].address==closing[i].address&&c.ev[from+i].value==(closing[i].value&~(closing[i].address==CCU+0x240?LOCKBIT:0)));
    check_words(&c,0x01204d00,0x01000000,0);
    c.pulses=0;
    assert(run_open(&x,1000000)==1&&e->checked&&e->version&&c.pulses==2);
    assert(!e->unit.cold.mclk_written&&e->unit.cold.entry_gates[2]==0x40306);
    check_words(&c,0xf9204d00,0x81000000,0x10001);
    assert(a733_video_encoder_close(e,1000000,0)==1);
    puts("nominal: 11 open writes and 7 close writes in the vendor order");
}
/* One JPEG encode on the opened encoder with the executor, as the OS service runs it: the programming to the trigger,
 * the trigger, a completion that the model raises after three status polls (the service instead blocks for INTID 80 and
 * polls once), the acknowledgment, the bit count and the copy callback. */
static void encode_case(void)
{
    struct ctx x;struct cold c;start(&x,&c,0,0,10,0);
    assert(run_open(&x,900000)==1);
    static uint8_t frame[A733_JPEG_ENCODE_DMA_INPUT_BYTES];
    const struct a733_jpeg_encode_job job={frame,A733_JPEG_ENCODE_RAW_BYTES,0x10001000,0x10100000,
        A733_JPEG_ENCODE_DMA_INPUT_BYTES,1048576u,640,480,640,A733_JPEG_FORMAT_NV12,75};
    struct a733_jpeg_encode_run run={0};
    assert(a733_jpeg_encode_begin(&run,a733_encode_platform_jpeg_ops(),&x.p,&job,2000000));
    int r=0;unsigned n=0;
    while(!r&&run.state!=A733_JPEG_ENCODE_TRIGGER&&++n<5000)r=a733_jpeg_encode_poll(&run);
    assert(!r&&run.state==A733_JPEG_ENCODE_TRIGGER&&!c.trig&&!x.p.encoder.unit.failed);
    assert(x.p.encoder.prepared);
    /* A batch is judged whole before its first write: one offset outside the allowlist refuses all of it. */
    {
        const uint32_t bad[2][2]={{0xa00,1},{0x808,2}};
        const unsigned writes=c.jpeg_writes;
        assert(a733_encode_platform_jpeg_ops()->write_many(&x.p,42,bad,2,2000000)==-1&&c.jpeg_writes==writes);
        x.p.encoder.unit.failed=0;
    }
    const unsigned programmed=c.jpeg_writes;
    /* resets 2, enables 2, programming 24, quantiser 128, status clear 1. */
    assert(programmed==2+2+24+128+1);
    assert(a733_jpeg_encode_poll(&run)==0&&run.state==A733_JPEG_ENCODE_WAIT&&c.trig);
    n=0;while(!r&&run.state!=A733_JPEG_ENCODE_ACK&&++n<50)r=a733_jpeg_encode_poll(&run);
    assert(!r&&run.state==A733_JPEG_ENCODE_ACK&&run.status==1);
    assert(a733_jpeg_encode_poll(&run)==0&&run.state==A733_JPEG_ENCODE_ACKED&&c.acked);
    assert(c.jpeg_log[c.jpeg_log_n-1].address==0xb1c&&c.jpeg_log[c.jpeg_log_n-1].value==1);
    assert(a733_jpeg_encode_poll(&run)==0&&run.state==A733_JPEG_ENCODE_COUNT);
    assert(a733_jpeg_encode_poll(&run)==0&&run.state==A733_JPEG_ENCODE_COPY&&run.jpeg_bytes==623+6000+2);
    n=0;while(!r&&run.state!=A733_JPEG_ENCODE_COPIED&&++n<50)r=a733_jpeg_encode_poll(&run);
    assert(r==1&&run.state==A733_JPEG_ENCODE_COPIED);
    assert(c.jpeg_writes==programmed+2&&!c.lock);
    assert(copies==1&&batches==2);
    /* A second picture the stream way: one batch ending in the trigger, then the finish under one hold. */
    {
        uint32_t pairs[A733_JPEG_ENCODE_FRAME_PAIRS_MAX][2];
        const unsigned np=a733_jpeg_encode_frame_pairs(&job,&job,pairs);
        assert(np==8&&pairs[np-1][0]==0xb18&&pairs[np-1][1]==0x10008&&pairs[0][0]==0xa78);
        c.trig=c.acked=c.status_polls=0;
        const unsigned before=c.jpeg_writes;
        const struct a733_jpeg_encode_ops *ops=a733_encode_platform_jpeg_ops();
        assert(ops->write_many(&x.p,42,pairs,np,2000000)==1&&c.trig&&c.jpeg_writes==before+np&&!c.lock);
        uint32_t status=0,bits=0;int f;unsigned n2=0;
        while((f=ops->finish(&x.p,42,&status,&bits,2000000))==0&&++n2<10)assert(!c.acked&&(status&15)==0);
        assert(f==1&&(status&15)==1&&c.acked&&bits==(623u+6000u)*8u&&c.jpeg_writes==before+np+1&&!c.lock);
        assert(a733_jpeg_encode_file_bytes(bits,1048576u)==623u+6000u+2u&&!a733_jpeg_encode_file_bytes(623*8,1048576u));
    }
    puts("encode: 159 writes, trigger, completion, acknowledgment before the bit count, copy callback");
}
static void adopted_cases(void)
{
    /* Domain 3 already ON: the owner writes nothing at the PPU. */
    struct ctx x;struct cold c;start(&x,&c,8,8,0,0);
    const unsigned w=d.ppu_writes;
    assert(run_open(&x,900000)==1&&d.ppu_writes==w&&x.p.encoder.unit.cold.on_at);
    /* PLL_VE1 already running the vendor profile with its output open (an earlier image in this power lifetime): adopted
     * with no PLL write. */
    start(&x,&c,0,0,10,0xf9204d00);c.ccu[0x1998/4]=0x00030000;
    assert(run_open(&x,900000)==1);
    for(unsigned i=0;i<c.writes;++i)assert(c.ev[i].address!=PLL);
    check_words(&c,0xf9204d00,0x81000000,0x10001);
    /* Enabled at the vendor factors with the output closed (a start that failed after its enable write): lock enable
     * cleared and set again, then the same wait and output gate. */
    start(&x,&c,0,0,10,0xe1204d00);
    assert(run_open(&x,900000)==1);
    check_words(&c,0xf9204d00,0x81000000,0x10001);
    unsigned plls=0;for(unsigned i=0;i<c.writes;++i)plls+=c.ev[i].address==PLL;
    assert(plls==3);
    puts("adopted: domain ON, running PLL, enabled-closed PLL");
}
static void refusal_cases(void)
{
    struct ctx x;struct cold c;
    /* A ROM that differs: refused before any register is read or written. */
    start(&x,&c,0,0,10,0);c.rom_bad=1;
    assert(run_open(&x,900000)==A733_VIDEO_OPEN_REFUSED&&!c.writes&&!c.lock);
    /* The module gate already open: refused at the read-only entry. */
    start(&x,&c,0,0,10,0);c.ccu[0xa80/4]=0x81000000;
    assert(run_open(&x,900000)==A733_VIDEO_OPEN_REFUSED&&!c.writes&&!c.lock);
    /* The reset already released: refused. */
    start(&x,&c,0,0,10,0);c.ccu[0xa8c/4]=0x10000;
    assert(run_open(&x,900000)==A733_VIDEO_OPEN_REFUSED&&!c.writes);
    /* PLL_VE1 in a state no source explains: refused. */
    start(&x,&c,0,0,10,0x41205610);
    assert(run_open(&x,900000)==A733_VIDEO_OPEN_REFUSED&&!c.writes);
    /* Domain 3 incoherent: the owner refuses the row, and the binding has written nothing. */
    start(&x,&c,8,0,10,0);
    assert(run_open(&x,900000)==A733_VIDEO_OPEN_REFUSED&&!c.writes&&a733_power_domain_state(&c.row)==A733_POWER_ROW_REFUSED);
    /* A critical gate clear after ON: hold A refuses after the 0x5e4 write, before the reset release. */
    start(&x,&c,0,0,10,0);c.ccu[0x5c0/4]&=~2u;
    assert(run_open(&x,900000)==A733_VIDEO_OPEN_FAULT);
    for(unsigned i=0;i<c.writes;++i)assert(c.ev[i].address!=CCU+0xa8c);
    puts("refusals: ROM, module gate open, reset released, odd PLL word, incoherent domain, a critical gate clear");
}
static void fault_cases(void)
{
    struct ctx x;struct cold c;
    /* LOCK never appears: the open fails after its enable write, and the fault close returns the PLL to its disabled
     * state with the module gate and bus gate closed. */
    start(&x,&c,0,0,10,0);c.pll=PLL_NEVER;
    assert(run_open(&x,900000)==A733_VIDEO_OPEN_FAULT);
    struct a733_video_encoder *e=&x.p.encoder;
    assert(!(c.ccu[0xa80/4]&0x80000000)&&(c.ccu[0x240/4]&0x20000000)&&!(c.ccu[0x240/4]&0x08000000));
    assert(a733_video_encoder_close(e,2000000,1)==1);
    check_words(&c,0x01204d00,0x01000000,0);
    assert(e->unit.failed&&e->quiesced);
    assert(run_open(&x,2000000)==A733_VIDEO_OPEN_REFUSED);
    /* LOCK drops once and returns: the wait restarts its count and the open succeeds. */
    start(&x,&c,0,0,10,0);c.pll=PLL_DROP;
    assert(run_open(&x,900000)==1);
    check_words(&c,0xf9204d00,0x81000000,0x10001);
    puts("faults: no LOCK closed by the fault close, a LOCK drop recovered");
}
/* The native CCU write rule: the encoder's own bits only, and no write that retunes a running consumer. */
static int rd_words(void *v,uintptr_t a,uint32_t *out){struct cold *c=v;*out=c->ccu[(a-CCU)/4];return 1;}
static void policy_cases(void)
{
    struct cold c={0};uint32_t owned;
    #define P(a,w,v) a733_encode_ccu_write_policy((a),(w),(v),rd_words,&c,&owned)
    assert(P(CCU+0x240,4,0x41204d00)==1&&owned==0xf870ff02u&&P(CCU+0x240,1,0)==0);
    assert(P(CCU+0xa8c,4,0x10001)==1&&owned==0x10001u);
    assert(P(CCU+0x5e4,4,0x40306)==1&&owned==0x40302u&&P(CCU+0x5e4,4,0x40004)==0&&P(CCU+0x5e4,4,0x306)==0);
    assert(P(CCU+0x5c0,4,0x110103ff)==0&&P(CCU+0x5e0,4,0xf1055803)==0&&P(CCU+0x220,4,0)==0&&P(CCU+0xa88,4,0)==0);
    assert(P(CCU+0xa80,4,0x01000000)==1&&owned==0x0700001fu);
    c.ccu[0xa80/4]=0x01000000;
    assert(P(CCU+0xa80,4,0x81000000)==1&&owned==0x80000000u);
    c.ccu[0xa80/4]=0x81000000;
    assert(P(CCU+0xa80,4,0x01000000)==1&&owned==0x80000000u&&P(CCU+0xa80,4,0)==0&&P(CCU+0xa80,1,0x01000000)==0);
    /* PLL_VE1's consumers: the encoder at mux 1, the decoder at mux 0, the NPU at mux 5. */
    const struct {uint32_t module,word;int allowed;} rows[]={
        {0xa80,0x81000000,0},{0xa80,0x80000000,1},{0xa88,0x80000000,0},{0xa88,0x81000000,1},
        {0xb00,0x85000000,0},{0xb00,0x84000000,1}};
    for(unsigned i=0;i<sizeof(rows)/sizeof(rows[0]);++i) {
        memset(c.ccu,0,sizeof(c.ccu));c.ccu[rows[i].module/4]=rows[i].word;
        assert(P(CCU+0x240,4,0x41204d00)==rows[i].allowed);
    }
    /* The power-domain owner reaches domain 3 on the board: its policy, status and delay-row words, writes only to the
     * policy and delay row. (The first board run was refused here: the allowlist covered blocks 1, 2, 4 and 5.) */
    for(unsigned i=0;i<6;++i){
        static const uint32_t off[]={0,8,0x170,0x174,0xc00,0xc10};
        assert(a733_power_domains_native_address(PCK3+off[i],0)&&a733_power_domains_native_address(PCK3+off[i],1)==(off[i]!=8));
    }
    assert(!a733_power_domains_native_address(PCK3+4,0)&&!a733_power_domains_native_address(UINT32_C(0x07066000),0));
    puts("policy: PLL_VE1 consumers, module gate, reset and bus gate, key value");
}
int main(int argc,char **argv)
{
    assert(argc==2);FILE *f=fopen(argv[1],"rb");assert(f);
    assert(fread(rom_image,1,sizeof(rom_image),f)>0);fclose(f);
    /* The ROM file starts at 0x17000: the nonsecure ROM image the decoder's model reads. */
    nominal_case();encode_case();adopted_cases();refusal_cases();fault_cases();policy_cases();
    puts("PASS: encoder cold start on the actual power-domain owner: PLL_VE1 at 624 MHz (0xf9204d00), domain 3, vendor order");
    return 0;
}
