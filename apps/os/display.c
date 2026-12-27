/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Display output service (include/sunstone_display_service.h): the board's mini-HDMI output through TCON TV0 and the
 * display engine (DE).
 *
 * The register sequences come from the A733 vendor display and HDMI drivers and the DesignWare HDMI driver, written here as
 * straight-line owner code:
 * Copyright (C) 2016 Allwinner. Copyright(c) 2020 - 2023 Allwinner Technology Co.,Ltd. All rights reserved.
 * Copyright (C) 2013-2015 Mentor Graphics Inc. Copyright (C) 2011-2013 Freescale Semiconductor, Inc.
 * Copyright (C) 2010, Guennadi Liakhovetski <g.liakhovetski@gmx.de>
 *
 * The display task owns video. The DMA task can borrow the HDMI audio sampler. Listing the outputs or reading the modes brings
 * the HDMI blocks up from reset (VO1 resets asserted with the gates closed, then released), reads the hot-plug signal
 * and the sink's EDID over DDC, and takes them down again; setting a mode brings them up the same way and then the DE
 * (its domain, resets and clocks), the HDMI controller, its PHY and TCON TV0, in the order of the HDMI images. A show
 * is a page flip through the DE's register command queue (RCQ): the overlay's address, pitch and enable are written to
 * a command page, the queue is submitted while the DE scans a frame, and the DE loads them at that frame's end. TCON
 * TV0's field interrupt (GIC SPI 57) counts vertical blanks and wakes the owner for pending flips and layer disable.
 * The output's power domain (VO1, PCK domain 10) comes ON through the service's row on the power-domain owner at the
 * first bring-up and stays ON, as domain 1 does for G2D. DSI and DisplayPort report UNAVAILABLE. */
#include "os.h"
#include "device-owner.h"
#include "device-boot.h"
#include "display-power.h"
#include "display-audio-if.h"
#include "large-dma.h"
#include "os-task.h"
#include "sunstone_task_capacity.h"
#include "sunstone_deadline.h"
#include "sunstone_board.h"
#include "sunstone_display_service.h"
#include "a733_display_modes.h"
#include "a733_typec.h"
#include <limits.h>
#include "a733_clock_reference.h"
#include <stdatomic.h>
#include <string.h>

#define CCU UINT32_C(0x02002000)
#define DCXO UINT32_C(0x07090160)
#define SYSCTRL UINT32_C(0x03000000)
#define DE UINT32_C(0x05000000)
#define HDMI UINT32_C(0x05520000)       /* DesignWare HDMI, byte registers */
#define TOP UINT32_C(0x05510000)        /* VO1 top: TV and HDMI clock routing */
#define PHY UINT32_C(0x05600000)        /* HDMI PHY top: PLL and power */
#define TV UINT32_C(0x05730000)         /* TCON TV0 */
#define OVL UINT32_C(0x221000)          /* DE display 1's overlay channel (offsets from DE) */
#define BLD UINT32_C(0x2a1000)          /* and its blender */
#define TV_VB_EN (UINT32_C(1)<<30)      /* TV_GINT0: field interrupt enable; flag bit 14, write 0 to clear (15.2.10.2) */
#define TV_VB_FLAG (UINT32_C(1)<<14)
#define DE_FRAME_END 1u                 /* DE352 de_top.c: DE_IRQ_STATE_FRAME_END, W1C */
#define DE_FINISH 4u                    /* DE display 1 status (0x8144): RCQ finished (write 1 to clear); bit 4 busy */
#define DE_BUSY 16u
#define INTID 89u                       /* GIC SPI 57: sun60iw2p1.dtsi tcon3@5730000 (tv0) */
#define OWNER_ID UINT64_C(0x5344495300000002)
#define DOMAIN_OWNER UINT64_C(0x5344495300000003) /* rail-ledger owner of the domain-10 row */
/* Limit synchronous discovery to one second. At about 1 ms per byte this allows
 * roughly eight blocks, with clock stretching charged to the same budget. */
#define EDID_BUDGET_US 1000000u
#define DDC_BYTE_US 10000u
#define MODES 8u

/* Steps of the first failure (ss_display_info.fault). */
enum fault {
    F_NONE, F_OUTPUT, F_SUPPLY, F_HDMI_SUPPLY, F_CLOCK, F_OSC, F_DOMAIN10, F_VO1_RESET, F_PREFLIGHT, F_DISCONNECTED, F_DDC,
    F_EDID, F_MODE, F_FORMAT, F_DE_CLOCK, F_PLL_DE, F_DOMAIN1, F_DE_RESET, F_DE_SETUP, F_HDMI_VIDEO, F_PHY_PLL,
    F_PHY_I2C, F_PHY_LOCK, F_TV, F_GIC, F_START, F_MEMORY, F_MAP, F_SUBMIT, F_FLIP, F_STOP, F_DETACH
};
/* The longest call is a mode set or the probe's EDID read (device-owner.h bound_us): the power domain and the supply read, the
 * leases of the clocks and DE_SYS and their return, the register-lock updates of the CCU steps, the EDID budget plus one
 * in-flight byte, the PHY's and TCON's settles (20 ms each, six), the source's 50 ms start delay and
 * a live mode change (three frames to disable the layer, two to observe frame end and one after each stop
 * if the new mode also fails to start). The longest frame is 2750 x 1125 / 73.9375 MHz (<42 ms) at VIC 32. */
#define DISPLAY_BOUND_US (OS_OWNER_POWER_US+8u*OS_OWNER_LEASE_US+24u*OS_OWNER_LOCK_US+EDID_BUDGET_US+DDC_BYTE_US+6u*20000u+50000u+7u*42000u)
static struct os_owner owner={.bound_us=DISPLAY_BOUND_US};
static StaticTask_t owner_tcb;
SS_LINKED_TASKS(display, owner_tcb);
static const struct gicv3_spi line={UINT32_C(0x03400000),INTID};
static struct os_owner_domain vo1_domain;
enum { PCM_READY=1, PCM_HELD=2, PCM_LOST=4 };
static atomic_uint sampler;
static struct {
    struct a733_clock_token vo1, de;
    unsigned de_sys;   /* this service's use of DE_SYS (apps/os/de-sys.c) */
    unsigned up, de_up, on, hdmi_port, failed;
    enum { SUPPLY_OFF, SUPPLY_HELD, SUPPLY_RETAINED } supply;
    enum { LINK_ROUTED, LINK_UNROUTING, LINK_STOPPED } link;
    uint32_t dcxo_hz;
    struct ss_display_info info;
    struct sunstone_display_mode modes[MODES];
    unsigned mode_count;
    const struct sunstone_display_mode *active;
    uint32_t bytes_per_pixel, frame_us, blank_us, command_iova;
    /* Hold every mapped allocation until the DE is reset and detached. */
    struct os_large_hold surfaces[OS_DISPLAY_MAPPINGS];
    enum { LAYER_OFF, LAYER_PENDING, LAYER_ON } layer;
    atomic_uint vblanks, live, wake;
} hd;

/* The field interrupt: clear the flag (writing back the other W0C flags as read leaves them), count, and wake the
 * owner only while a field wait is armed. */
void os_display_irq(void)
{
    const uint32_t v=os_owner_rd(TV+0x04);
    os_owner_wr(TV+0x04,(v&~TV_VB_FLAG)&(atomic_load_explicit(&hd.live,memory_order_acquire)?~0u:~TV_VB_EN));
    if(v&TV_VB_FLAG){
        atomic_fetch_add_explicit(&hd.vblanks,1,memory_order_release);
        if(atomic_load_explicit(&hd.wake,memory_order_acquire))os_owner_notify_from_isr(&owner);
    }
}

static int note(unsigned step,uint32_t detail)
{
    if(!hd.info.fault){hd.info.fault=step;hd.info.fault_detail=detail;}
    return 0;
}
/* A step that returns the display to idle failed: its blocks may still run, so this device is unavailable
 * (os_owner_fault). */
static int unsafe(unsigned step,uint32_t detail)
{
    note(step,detail);
    hd.failed=1;
    atomic_fetch_or_explicit(&sampler,PCM_LOST,memory_order_release);
    os_owner_fault(&owner,hd.info.fault,hd.info.fault_detail);
    return 0;
}
static uint32_t rd(uintptr_t a){return os_owner_rd(a);}
static void wr(uintptr_t a,uint32_t v){os_owner_wr(a,v);}
/* A field of a block this service owns, with the readback the drivers made. */
static int field(uintptr_t a,uint32_t mask,uint32_t value)
{
    wr(a,(rd(a)&~mask)|value);
    return (rd(a)&mask)==value;
}
static int hfield(unsigned o,uint8_t mask,uint8_t value)
{
    os_owner_wr8(HDMI+o,(uint8_t)((os_owner_rd8(HDMI+o)&~mask)|value));
    return (os_owner_rd8(HDMI+o)&mask)==value;
}
struct step { uint32_t offset; uint32_t mask, value; };
static int hfields(const struct step *s,unsigned n)
{
    for(unsigned i=0;i<n;++i)if(!hfield(s[i].offset,(uint8_t)s[i].mask,(uint8_t)s[i].value))return 0;
    return 1;
}
#include "display-audio.h"

/* Only the DMA task borrows the sampler. Its FIFO deadline rules out a
 * round trip through the display queue. Publish the mode after unmute,
 * exclude reset until DMA has stopped, and remember HPD loss across replug. */
int os_display_audio_healthy(void)
{
    if(atomic_load_explicit(&sampler,memory_order_acquire)!=(PCM_READY|PCM_HELD))return 0;
    if((os_owner_rd8(HDMI+0x3004)&3)==3&&(rd(PHY+0x40)&1))return 1;
    atomic_fetch_or_explicit(&sampler,PCM_LOST,memory_order_release);
    return 0;
}
int os_display_audio_unmute(void)
{
    return os_display_audio_healthy()&&hfield(0x1063,0xf0,0);
}
int os_display_audio_stop(void)
{
    if(!(atomic_load_explicit(&sampler,memory_order_relaxed)&PCM_HELD))return 0;
    const int r=hdmi_audio_stop();
    if(r!=1)atomic_fetch_or_explicit(&sampler,PCM_LOST,memory_order_relaxed);
    /* If shutdown revoked new borrows first, it may be waiting with no video clock. */
    if(!(atomic_fetch_and_explicit(&sampler,~PCM_HELD,memory_order_acq_rel)&PCM_READY))
        xTaskNotifyGive(owner.task);
    return r;
}
int os_display_audio_start(void)
{
    unsigned ready=PCM_READY;
    if(!atomic_compare_exchange_strong_explicit(&sampler,&ready,PCM_READY|PCM_HELD,
                                               memory_order_acquire,memory_order_relaxed))return 0;
    const int r=os_display_audio_healthy()?hdmi_audio_start(hd.active->pixel_hz):0;
    if(r==1&&os_display_audio_healthy())return 1;
    if(os_display_audio_stop()!=1||r<0)return -1;
    return 0;
}
static int audio_idle(void *unused)
{
    (void)unused;
    return !(atomic_load_explicit(&sampler,memory_order_acquire)&PCM_HELD);
}
static int fields(uintptr_t base,const struct step *s,unsigned n)
{
    for(unsigned i=0;i<n;++i)if(!field(base+s[i].offset,s[i].mask,s[i].value))return 0;
    return 1;
}
static int ccu(const struct step *s,unsigned n)
{
    for(unsigned i=0;i<n;++i)if(!os_owner_update(CCU+s[i].offset,s[i].mask,s[i].value))return 0;
    return 1;
}
/* Wait for a status bit by sampling it every `every` us until `bound` us have passed. */
static int sample(uintptr_t a,unsigned width,uint32_t mask,uint32_t every,uint32_t bound)
{
    const uint64_t until=os_owner_now_us()+bound;
    for(;;){
        const uint32_t v=width==1?os_owner_rd8(a):rd(a);
        if(v&mask)return 1;
        if(os_owner_now_us()>=until)return 0;
        os_owner_sleep_us(every);
    }
}

/* --- VO1: the HDMI controller, its PHY and TCON TV0 ------------------------------------------------------------------ */
/* VO1 resets and gates: HDMI_24M/SFR 0x1690, TCON TV0 0x1604, HDMI 0x168c (two resets),
 * the VO1 top 0x16cc and the VO1 bus reset 0x16ec. */
static const struct step vo1_down[]={
    {0x16cc,1,0},{0x1604,1,0},{0x168c,1,0},{0x1690,1u<<31,0},
    {0x16ec,1u<<16,0},{0x16cc,1u<<16,0},{0x1604,1u<<16,0},{0x168c,3u<<16,0}
};
/* The VO1 top and TCON TV0 first, then the HDMI controller's resets and clocks once the top routes TCON TV0's clock to
 * it (hdmi_up). */
static const struct step vo1_up[]={
    {0x5c0,1u<<4,1u<<4},{0x16ec,1u<<16,1u<<16},{0x16cc,1u<<16,1u<<16},{0x1604,1u<<16,1u<<16},{0x16cc,1,1},{0x1604,1,1}
};
static const struct step hdmi_clocks[]={
    {0x168c,3u<<16,3u<<16},{0x1690,7u<<24,0},  /* SFR from SYS24M */
    {0x168c,1,1},{0x1690,1u<<31,1u<<31}
};
/* The PHY and controller state before DDC: interrupts muted, AV mute set, the
 * clocks of the main controller gated, the PHY powered with its output gate off. */
static const struct step preflight_hdmi[]={
    {0x1ff,3,3},{0x1018,3,2},{0x4001,0x7f,0x7f},{0x4005,1,1},{0x3000,0xdf,0x16},{0x3006,0xff,0xf3}
};
static const struct step preflight_phy[]={{0,0x17,0x17},{0x20,1u<<27,0},{4,1,0},{0x24,0x100,0}};
/* The DDC master at about 51.5 kHz from the 24 MHz SFR: high 221 and low 245 counts, (221 + 245) / 24 MHz = 19.4 us. */
static const struct step ddc_setup[]={
    {0x7e07,8,0},{0x7e0d,0xff,0},{0x7e0e,0xff,245},{0x7e0b,0xff,0},{0x7e0c,0xff,221},
    {0x7e05,4,0},{0x7e06,0x44,0},{0x7e00,0x7f,0x50},{0x7e08,0x7f,0x30},{0x7e0a,0xff,0}
};
#define DDC_BIT_US 20u

static void vo1_release(void)
{
    (void)os_owner_clock_release(&hd.vo1);
    if(!hd.de_up&&hd.supply==SUPPLY_HELD){os_display_supply_release();hd.supply=SUPPLY_OFF;}
}
/* Hold VO1 in reset with its gates closed and return its lease. */
static int hdmi_down(void)
{
    if(hd.up&&!ccu(vo1_down,sizeof vo1_down/sizeof *vo1_down))return unsafe(F_VO1_RESET,1);
    hd.up=0;
    vo1_release();
    return 1;
}
/* VCC18-HDMI, the HDMI PHY's 1.8 V IO supply, is CLDO2 (schematic v1.2 power tree). Its range: the datasheet gives
 * 1.8 V typical with the minimum and maximum TBD (Table 5-2) and a 2.1 V absolute maximum (Table 5-1), and CLDO2 steps
 * by 100 mV (a733_pmic.c), so the 1.8 V code is the only one within any tolerance under 100 mV. The reading must show
 * it enabled at that code, on the PMIC identity with which the power owner verifies DCDC2 (a733_power_domains.c
 * correct()). The shared lease keeps any other owner from changing the rail while it is held. */
static int hdmi_io_supply(const struct a733_pmic_snapshot *s)
{
    return s->rail==A733_RAIL_CLDO2&&s->chip==3&&!s->revision&&!s->page_before&&!s->page_after&&s->enabled==1&&
        s->decoded==1&&s->programmed_uv==1800000u;
}
static int hdmi_up(void)
{
    if(hd.up)return 1;
    uint32_t detail;
    if(hd.supply==SUPPLY_OFF){
        if(!os_display_supply(&detail))return note(F_SUPPLY,detail);
        hd.supply=SUPPLY_HELD;
        struct a733_pmic_snapshot s={0};
        const int read=os_display_cldo2(&s,&detail);
        if(read<0){hd.supply=SUPPLY_RETAINED;return unsafe(F_HDMI_SUPPLY,detail);}
        if(!read){vo1_release();return note(F_HDMI_SUPPLY,detail);}
        if(!hdmi_io_supply(&s)){vo1_release();return note(F_HDMI_SUPPLY,s.programmed_uv/1000u<<8|s.enabled<<4|s.chip);}
    }
    if(!os_owner_clock(OWNER_ID,A733_CLOCK_OSC|A733_CLOCK_REF|A733_CLOCK_FABRIC,A733_CLOCK_VO1,&hd.vo1)){
        vo1_release();return note(F_CLOCK,1);}
    /* The PHY PLL runs from the DCXO itself (24 or 26 MHz, vendor phy_top.c tables); the SFR from SYS24M. */
    const uint32_t osc=rd(DCXO);
    hd.dcxo_hz=a733_clock_dcxo_hz(osc);
    if((hd.dcxo_hz!=24000000&&hd.dcxo_hz!=26000000)||!a733_clock_ref24_valid(osc,rd(CCU))){
        vo1_release();return note(F_OSC,osc);}
    /* Domain 10 ON before any VO1 register, as the HDMI images powered it before their CCU writes. The row's PCK lease
     * also keeps the PPU clock on for the DE's domain-1 row; the row and its leases stay held (device-owner.h). */
    if(!os_owner_domain_on(&vo1_domain,os_pck_media_client(OS_PCK_DISPLAY),OS_NO_DEADLINE_US,&detail)){
        vo1_release();return note(F_DOMAIN10,detail);}
    if(!ccu(vo1_down,sizeof vo1_down/sizeof *vo1_down)){vo1_release();return note(F_VO1_RESET,0);}
    /* A reset needs a few cycles of its 24 MHz clock; the HDMI images held it 10 us, kept here (sure it is enough). */
    os_owner_sleep_us(10);
    hd.up=1;
    if(!ccu(vo1_up,sizeof vo1_up/sizeof *vo1_up)){hdmi_down();return note(F_VO1_RESET,2);}
    /* The VO1 top routes TCON TV0's clock to the HDMI controller (+0x20 bits 20 and 28, TV0 gate and HDMI source) with
     * the PHY clock from the CCU (+0x00 bits 1 and 3 clear) before the controller's resets and clocks open, the vendor's
     * order (u-boot sunxi_drm_hdmi.c __sunxi_hdmi_init_resource: sunxi_tcon_hdmi_open -> tcon1_hdmi_clk_enable and
     * tcon_hdmi_clk_src_sel, then _sunxi_drv_hdmi_clock_on). Without it the controller's first byte access stalls the
     * bus (run 1797258793203367683-e443d16a, watchdog); with it the controller answers (run
     * 1797259092521154405-97b538b4). The routing stays until hdmi_stop, and VO1's resets clear it. */
    if(!field(TOP,0xa,0)||!field(TOP+0x20,0x10100000,0x10100000)){hdmi_down();return note(F_VO1_RESET,3);}
    if(!ccu(hdmi_clocks,sizeof hdmi_clocks/sizeof *hdmi_clocks)){hdmi_down();return note(F_VO1_RESET,4);}
    /* The HDMI resistor calibration words in the system control block, shared with other blocks: locked updates. */
    if(!hfields(preflight_hdmi,6)||!fields(PHY,preflight_phy,4)||
       !os_owner_update(SYSCTRL+0x160,0x1000,0x1000)||!os_owner_update(SYSCTRL+0x164,0xff000000,0)){
        hdmi_down();return note(F_PREFLIGHT,0);}
    return 1;
}
static void forget_sink(void)
{
    hd.mode_count=hd.info.edid_lpcm48_stereo=0;
    hd.info.edid_bytes=hd.info.edid_modes=hd.info.edid_hdmi=0;
}
static int connected(void)
{
    if(os_owner_rd8(HDMI+0x3004)&2)return 1;
    forget_sink();
    return 0;
}

/* One EDID byte over DDC (the DesignWare I2C master: segment, offset, read command, done or error in IH_I2CM_STAT0).
 * A byte read is about 38 bit times (start, address, offset, restart, address, data, stop): the wait sleeps that long,
 * then samples once per 9-bit byte time. The 10 ms bound is the HDMI images' per-byte bound, a choice far above the
 * transfer (sure it does not cut a working read short; a sink may stretch the clock, which the standard allows). */
static int edid_byte(unsigned position,uint8_t *out)
{
    os_owner_wr8(HDMI+0x105,3);
    os_owner_wr8(HDMI+0x7e0a,(uint8_t)(position/256u));
    os_owner_wr8(HDMI+0x7e01,(uint8_t)(position&255u));
    os_owner_wr8(HDMI+0x7e04,position>=256u?2:1);
    const uint64_t until=os_owner_now_us()+DDC_BYTE_US;
    os_owner_sleep_us(38u*DDC_BIT_US);
    for(;;){
        const uint8_t s=os_owner_rd8(HDMI+0x105);
        if(s&1)return 0;
        if(s&2)break;
        if(os_owner_now_us()>=until)return 0;
        os_owner_sleep_us(9u*DDC_BIT_US);
    }
    *out=os_owner_rd8(HDMI+0x7e03);
    os_owner_wr8(HDMI+0x105,2);
    return 1;
}
static struct sunstone_display_mode *sink_mode(const struct sunstone_display_mode *m)
{
    for(unsigned i=0;i<hd.mode_count;++i)
        if(sunstone_display_mode_equal(&hd.modes[i],m))return &hd.modes[i];
    return NULL;
}
static void visit(void *context,const struct sunstone_display_mode *m)
{
    (void)context;
    if(!a733_tv_mode_valid(m))return;
    struct sunstone_display_mode *existing=sink_mode(m);
    if(existing)existing->flags|=m->flags&SUNSTONE_MODE_PREFERRED;
    else if(hd.mode_count<MODES)hd.modes[hd.mode_count++]=*m;
}
/* Later extensions can constrain earlier timings. Discard all candidates on
 * an incomplete read. HDMI framing and InfoFrames require an HDMI sink. */
static int read_edid(void)
{
    forget_sink();
    os_owner_wr8(HDMI+0x7e09,0);   /* DDC master software reset (self-clearing) */
    if(!hfields(ddc_setup,sizeof ddc_setup/sizeof *ddc_setup))return note(F_DDC,0);
    const uint64_t deadline=os_owner_now_us()+EDID_BUDGET_US;
    struct sunstone_edid_info info={0};
    unsigned blocks=1;
    for(unsigned b=0;b<blocks;++b){
        uint8_t data[SUNSTONE_EDID_BLOCK_BYTES];
        for(unsigned i=0;i<sizeof data;++i){
            const unsigned pos=b*SUNSTONE_EDID_BLOCK_BYTES+i;
            if(os_owner_now_us()>=deadline||!edid_byte(pos,&data[i])){
                forget_sink();
                return note(F_DDC,pos);
            }
        }
        if(!connected())return note(F_DISCONNECTED,0);
        int r=b?SUNSTONE_EDID_OK:sunstone_display_edid_blocks(data,&blocks);
        if(r==SUNSTONE_EDID_OK)r=sunstone_display_edid_block(data,b,&info,visit,NULL);
        if(r!=SUNSTONE_EDID_OK){forget_sink();return note(F_EDID,0x100u*b+(uint32_t)-r);}
    }
    hd.info.edid_lpcm48_stereo=info.hdmi&&info.lpcm48_stereo;
    hd.info.edid_bytes=blocks*SUNSTONE_EDID_BLOCK_BYTES;
    hd.info.edid_modes=(uint32_t)info.mode_count;hd.info.edid_hdmi=info.hdmi;
    /* The vendor block may follow the timings. RGB8 uses one TMDS clock per pixel. */
    if(!info.hdmi)hd.mode_count=0;
    if(info.max_tmds_hz){
        unsigned kept=0;
        for(unsigned i=0;i<hd.mode_count;++i)
            if(hd.modes[i].pixel_hz<=info.max_tmds_hz)hd.modes[kept++]=hd.modes[i];
        hd.mode_count=kept;
    }
    return 1;
}

/* --- the display engine ---------------------------------------------------------------------------------------------- */
/* PLL_DE (CCU 0x2e0) enabled, locked and at 2400 MHz from the 24 MHz reference, its 3X output (600 MHz, the DE clock's
 * parent 0, sun60iw2p1.dtsi assigned-clocks) gated on; the DE AHB and MBUS gates on. */
static int pll_de(void)
{
    const uint32_t v=rd(CCU+0x2e0),n=((v>>8)&255)+1,p=((v>>16)&7)+1;
    return (v&0xf4000000)==0xf4000000&&!(v&2)&&!(rd(CCU+0x2e8)&(1u<<31))&&!(rd(CCU+0x2ec)&0x8e000000)&&
        n>=53&&n<=105&&24u*n==600u*p&&(rd(CCU+0x1928)&0x20002)==0x20002&&(rd(CCU+0x19a8)&0x20000)&&
        (rd(CCU+0x5c0)&(1u<<5))&&(rd(CCU+0x5e0)&(1u<<11))&&(rd(CCU+0x5e4)&0x40302)==0x40302;
}
/* The DE clock 0xa00 (gate 31, mux and M 0: PLL_DE 3X undivided, 600 MHz), its bus gate and reset 0xa04, and the
 * DE_SYS reset 0xa74 shared with the G2D and the DI: this service releases it and never asserts it; the first DE_SYS
 * use (taken here before domain 1) and the last user's put do (apps/os/de-sys.c). */
static const struct step de_down[]={{0xa00,1u<<31,0},{0xa04,1,0},{0xa04,1u<<16,0}};
static const struct step de_up_steps[]={
    {0xa74,1u<<16,1u<<16},{0xa04,1u<<16,1u<<16},{0xa00,0x0700001f,0},{0xa04,1,1},{0xa00,1u<<31,1u<<31}
};
static int de_reset(void)
{
    if(hd.de_up&&!ccu(de_down,3))return unsafe(F_DE_RESET,1);
    hd.de_up=0;
    return 1;
}
static int de_down_all(void)
{
    if(!de_reset())return 0;
    if(!os_de_sys_put(&hd.de_sys))return unsafe(F_DE_RESET,3);
    return os_owner_clock_release(&hd.de)||unsafe(F_DE_RESET,4);
}
static int de_up(void)
{
    uint32_t detail;
    if(!os_owner_clock(OWNER_ID,A733_CLOCK_PLL_DE,0,&hd.de))return note(F_DE_CLOCK,0);
    if(!os_de_sys_get(&hd.de_sys)){(void)os_owner_clock_release(&hd.de);return note(F_DE_CLOCK,1);}
    if(!pll_de()){(void)os_de_sys_put(&hd.de_sys);(void)os_owner_clock_release(&hd.de);return note(F_PLL_DE,rd(CCU+0x2e0));}
    hd.de_up=1;
    if(!ccu(de_down,3)){de_down_all();return note(F_DE_RESET,0);}
    os_owner_sleep_us(10);   /* as for VO1 */
    /* The domain is powered and coherent before the resets are released. */
    if(!os_display_domain(&detail)){de_down_all();return note(F_DOMAIN1,detail);}
    if(!ccu(de_up_steps,5)){de_down_all();return note(F_DE_RESET,2);}
    return 1;
}
/* DE top and display 1 (vendor de_top.c): display 1's clock, reset and MBUS enables,
 * display 1 routed to TCON TV0 (route 4), its output size, the RCQ header cleared; the overlay's layer 0 configured
 * but disabled, layers 1 to 3 cleared, the blender on pipe 0 over an opaque black background. */
static int de_setup(uint32_t format)
{
    const uint32_t size=(uint32_t)(hd.active->width-1u)|(uint32_t)(hd.active->height-1u)<<16;
    static const struct step top[]={
        {0x8000,0x10010,0x10010},{0x8004,0x10010,0x10010},{0x8008,0x11,0x11},{0x8010,0xf0,0x40},
        {0x802c,0xf000,0x1000},{0x8034,0xf,0xb},{0x8054,~0u,0x1000},{0x8080,0xffff0000,0x08000000}
    };
    if(!fields(DE,top,sizeof top/sizeof *top))return 0;
    wr(DE+0x8148,size);wr(DE+0x8154,0);wr(DE+0x8158,0);wr(DE+0x815c,0);
    /* The register blocks the vendor publishes, cleared: four layers of seven words,
     * the high addresses and window size, the downsampling words; the blender's two blocks. */
    static const struct {uint32_t offset,words;} spans[]={{OVL,7},{OVL+0x20,7},{OVL+0x40,7},{OVL+0x60,7},
        {OVL+0x80,3},{OVL+0xe0,7},{BLD,24},{BLD+0x80,32}};
    for(unsigned i=0;i<sizeof spans/sizeof *spans;++i)
        for(unsigned w=0;w<spans[i].words;++w)wr(DE+spans[i].offset+4u*w,0);
    wr(DE+OVL,0xff000002u|format<<8);wr(DE+OVL+4,size);wr(DE+OVL+0x88,size);
    wr(DE+BLD,0x101);wr(DE+BLD+4,0xff000000);wr(DE+BLD+8,size);wr(DE+BLD+0x8c,size);wr(DE+BLD+0x90,0x03010301);
    if(rd(DE+0x8148)!=size||rd(DE+BLD+0x90)!=0x03010301)return 0;
    wr(DE+0x814c,rd(DE+0x814c)|1);
    return field(DE+0x8140,1,1);
}

/* --- the HDMI video path ----------------------------------------------------------------------------------------------- */
/* Controller video and packet configuration for 8-bit RGB with CTA limited range. */
static const struct step video_fixed[]={
    {0x1000,0xfb,0x78},{0x1011,0xff,12},{0x1012,0xff,32},{0x1013,0xff,1},{0x1014,0xff,11},{0x1015,0x3f,22},
    {0x1016,0x3f,33},{0x10e0,0xff,0x10},{0x0801,0xff,0x40},{0x0802,0x27,0x27},{0x0803,3,0},{0x0804,0x7f,0x47},
    {0x4004,1,1},{0x0200,0x9f,1},{0x0202,0xff,0},{0x0203,0xff,0},{0x0204,0xff,0},{0x0205,0xff,0},{0x0206,0xff,0},
    {0x0207,0xff,0},{0x0201,7,7},{0x1018,7,6},{0x1019,0xff,0},{0x101a,0xff,0x20},{0x101b,0xff,0},{0x1017,0x0f,0},
    {0x10b3,0x1f,0},{0x10b4,0x0f,1},{0x10b5,0xff,0x11},{0x10e3,0xff,6},{0x10e1,1,0},{0x1200,0x11,0},{0x4003,1,0}
};
static int hdmi_video(void)
{
    if(!hfields(video_fixed,sizeof video_fixed/sizeof *video_fixed)||!hfield(0x4100,0xb3,0))return 0;
    /* Full-range to limited-range RGB (dw-hdmi.c): diagonal 0x1b7c (219/255 with scale 1) and offset 0x20 (16),
     * column by column (A1 B1 C1, then A2 B2 C2, ...), each low byte (odd address) before its high byte. */
    for(unsigned col=0;col<4;++col)for(unsigned row=0;row<3;++row){
        const uint16_t c=col==3?0x20:col==row?0x1b7c:0;
        const unsigned a=0x4102+row*8+col*2;
        if(!hfield(a+1,0xff,c&255)||!hfield(a,0xff,c>>8))return 0;
    }
    if(!hfield(0x4101,0xf3,0x41))return 0;
    const struct sunstone_display_mode *m=hd.active;
    const unsigned hblank=m->hfront+m->hsync+m->hback,vblank=m->vfront+m->vsync+m->vback;
    const struct step timing[]={
        {0x1001,0xff,m->width&255},{0x1002,0x1f,m->width>>8},{0x1003,0xff,hblank&255},{0x1004,0x1f,hblank>>8},
        {0x1005,0xff,m->height&255},{0x1006,0x1f,m->height>>8},{0x1007,0xff,vblank},{0x1008,0xff,m->hfront&255},
        {0x1009,0x1f,m->hfront>>8},{0x100a,0xff,m->hsync&255},{0x100b,1,m->hsync>>8},{0x100c,0xff,m->vfront},
        {0x100d,0x3f,m->vsync},{0x101c,0xff,sunstone_display_cta_vic(m)}
    };
    /* The source writes the input configuration again after the timing to latch it. */
    return hfields(timing,14)&&hfield(0x4001,0x7f,0x68)&&hfield(0x1000,0xfb,0x78);
}
/* The PHY's internal registers through the controller's PHY I2C master, each written and read back. The HDMI images
 * sampled the done bit every 11 us for at most 5 ms; the PHY's I2C rate is not documented, so both are kept as they
 * were (unsure how close to the transfer time they are). */
static int phy_i2c_done(void)
{
    const uint64_t until=os_owner_now_us()+5000u;
    for(;;){
        os_owner_sleep_us(11);
        const uint8_t s=os_owner_rd8(HDMI+0x108);
        if(s&1)return 0;
        if(s&2){os_owner_wr8(HDMI+0x108,2);return 1;}
        if(os_owner_now_us()>=until)return 0;
    }
}
static int phy_write(uint8_t address,uint16_t value)
{
    os_owner_wr8(HDMI+0x108,3);
    os_owner_wr8(HDMI+0x3021,address);os_owner_wr8(HDMI+0x3022,(uint8_t)(value>>8));os_owner_wr8(HDMI+0x3023,(uint8_t)value);
    os_owner_wr8(HDMI+0x3026,0x10);
    if(!phy_i2c_done())return 0;
    os_owner_wr8(HDMI+0x108,3);
    os_owner_wr8(HDMI+0x3026,1);
    if(!phy_i2c_done())return 0;
    return (uint16_t)(os_owner_rd8(HDMI+0x3024)<<8|os_owner_rd8(HDMI+0x3025))==value;
}
/* Vendor phy_top.c: the 74.25 and 148.5 MHz rows share the VCO
 * (26 MHz x 91 or 24 MHz x 99). P0 encodes the divider minus one. */
static uint32_t pll_div(void){return hd.active->pixel_hz==148500000?16u:32u;}
static uint32_t pll_n(void){return hd.dcxo_hz==26000000?0x5a:0x62;}
/* The pixel rate the PLL makes and the frame and vertical-blank times at it, rounded up. */
static void rates(void)
{
    const struct sunstone_display_mode *m=hd.active;
    const uint64_t htotal=m->width+m->hfront+m->hsync+m->hback,vtotal=m->height+m->vfront+m->vsync+m->vback;
    hd.info.pixel_hz=(uint32_t)((uint64_t)hd.dcxo_hz*(pll_n()+1u)/pll_div());
    hd.frame_us=(uint32_t)(htotal*vtotal*1000000u/hd.info.pixel_hz)+1u;
    hd.blank_us=(uint32_t)(htotal*(vtotal-m->height)*1000000u/hd.info.pixel_hz)+1u;
}
static int hdmi_phy(void)
{
    const uint32_t n=pll_n();
    const struct step pll[]={
        {0x20,2,0},{0x20,0x20,0},{0x20,0xc0,0},{0x20,0xff00,n<<8},{0x20,0x7f0000,(pll_div()-1u)<<16},
        {0x28,~0u,0x00035000},{0x2c,~0u,0x80000000},{0x30,~0u,0x30000000},
        {0x20,1u<<31,1u<<31},{0x20,1u<<30,1u<<30},{0x24,0x80,0x80},{0x20,1u<<29,1u<<29}
    };
    if(!fields(PHY,pll,sizeof pll/sizeof *pll))return note(F_PHY_PLL,0);
    /* The vendor waits up to 20 ms for lock and then 20 us before the output gate; the lock time is not documented,
     * so the sample interval is a choice (50 us, a small part of the bound). */
    if(!sample(PHY+0x40,4,1,50,20000)||!sample(PHY+0x40,4,1,50,20000))return note(F_PHY_PLL,rd(PHY+0x40));
    os_owner_sleep_us(21);
    if(!field(PHY+0x20,1u<<27,1u<<27))return note(F_PHY_PLL,1);
    /* Controller PHY interface reset pulse, then its configuration. */
    if(!hfield(0x3000,0x20,0))return note(F_PHY_PLL,2);
    os_owner_sleep_us(6);
    if(!hfield(0x3000,0x20,0x20)||!hfield(0x4005,1,0)||!hfield(0x3027,4,0)||!hfield(0x3028,0x44,0))
        return note(F_PHY_PLL,3);
    os_owner_wr8(HDMI+0x3034,0x10);
    if(!hfield(0x3020,0x7f,0x69))return note(F_PHY_PLL,4);
    /* phy_snps.c: sun60i_mpll_rep0 RGB8 rows share the 25-165 MHz sun60i_drive settings. */
    static const uint8_t address[6]={6,0x10,0x11,0x19,0x0e,9};
    static const uint16_t value[][6]={
        {0x0002,0x1142,0x0214,7,0x8160,0x8188},
        {0x0001,0x2080,0x020a,7,0x8160,0x8188}
    };
    const uint16_t *row=value[hd.active->pixel_hz==148500000];
    for(unsigned i=0;i<6;++i)if(!phy_write(address[i],row[i]))return note(F_PHY_I2C,i);
    if(!hfield(0x3000,0x10,0)||!hfield(0x3000,8,8))return note(F_PHY_LOCK,0);
    /* The source samples the PHY lock every 5 us for 2.5 ms; two consecutive samples. */
    if(!sample(HDMI+0x3004,1,1,5,2500)){return note(F_PHY_LOCK,1);}
    os_owner_sleep_us(5);
    if(!(os_owner_rd8(HDMI+0x3004)&1))return note(F_PHY_LOCK,2);
    return 1;
}
/* TCON TV0 timing for the mode, the DE as its source, HDMI fed from TV0 with the PHY clock. */
static int tv_setup(void)
{
    const struct sunstone_display_mode *m=hd.active;
    const uint32_t htotal=m->width+m->hfront+m->hsync+m->hback,vtotal=m->height+m->vfront+m->vsync+m->vback;
    const uint32_t delay=vtotal-m->height-5u>31u?31u:vtotal-m->height-5u;
    const struct step tv[]={
        {0x90,0x800ffff0,delay<<4},{0,0x31,0},{0x40,7,0},{0x98,0x8001ffff,2u*vtotal},
        {0x9c,0x7fff7fff,(uint32_t)(m->width-1u)<<16|(m->height-1u)},
        {0xa0,0xffff7fff,(htotal-1u)<<16|(m->hsync+m->hback-1u)},{0xa4,0x7fff,m->vsync+m->vback-1u},
        {0xa8,0x0fff0fff,(uint32_t)(m->hsync-1u)<<16|(m->vsync-1u)},{0x88,0x0f000000,0x07000000},
        {0x8c,0x0f000000,0x0f000000},{0x300,1u<<31,0},{0x330,~0u,0},{0x334,0xffff,0},{0x338,~0u,0},{0x33c,0xffff,0},
        {0x340,7,1}
    };
    return fields(TV,tv,sizeof tv/sizeof *tv);
}
static int finished(void *unused){(void)unused;return (rd(DE+0x8144)&DE_FINISH)!=0;}
/* Arm field notifications before os_owner_wait tests ready(context), and disarm on every exit. */
static int wait_field(int (*ready)(void *),void *context,uint64_t until)
{
    atomic_store_explicit(&hd.wake,1,memory_order_seq_cst);
    const int done=os_owner_wait(ready,context,until);
    atomic_store_explicit(&hd.wake,0,memory_order_release);
    return done;
}
/* de_top_query_state_with_clear_v3xx: preserve unrelated fields and
 * write zero to every other W1C flag. Only one RCQ can be in flight. */
static void clear_flag(uint32_t flag)
{
    wr(DE+0x8144,(rd(DE+0x8144)&~0xdu)|flag);
}
static int load_layer(const uint32_t *c,uint64_t started)
{
    /* A stale finish could release the command page to the CPU while the
     * DE still needs it, even when two flips request the same address. */
    clear_flag(DE_FINISH);
    wr(DE+0x8154,hd.command_iova);wr(DE+0x8158,0);wr(DE+0x815c,32);
    /* Submit while the DE scans a frame (vendor de_top_set_rcq_update): read busy and set the update bit with nothing
     * between. Outside a frame the DE is idle for the vertical blank, so the owner sleeps that long and tries again;
     * busy must come within one frame. */
    const uint64_t submit_until=started+hd.frame_us;
    for(;;){
        taskENTER_CRITICAL();
        const uint32_t status=rd(DE+0x8144);
        const int busy=(status&(DE_BUSY|DE_FINISH))==DE_BUSY;
        if(busy)wr(DE+0x8150,rd(DE+0x8150)|1u);
        taskEXIT_CRITICAL();
        if(status&DE_FINISH)return note(F_SUBMIT,status);
        if(busy)break;
        if(os_owner_now_us()>=submit_until)return note(F_SUBMIT,rd(DE+0x8144));
        os_owner_sleep_us(hd.blank_us);
    }
    /* The DE loads the queue at the end of the frame it scans, which is at most two field interrupts away; one frame
     * more is margin for the order of the DE's frame end and the TCON's field interrupt (a choice, sure it is enough). */
    hd.layer=LAYER_PENDING;
    if(!wait_field(finished,NULL,started+3u*hd.frame_us))
        return note(F_FLIP,rd(DE+0x8144));
    for(unsigned i=0;i<5;++i)
        if(rd(DE+OVL+4u*i)!=c[8+i])return note(F_FLIP,OVL+4u*i);
    clear_flag(DE_FINISH);
    hd.layer=(c[8]&1)?LAYER_ON:LAYER_OFF;
    return 1;
}
/* The frame that loaded the disable command can already have set FRAME_END.
 * If another boundary races the clear, retry on the next field notification. */
static int later_frame(void *context)
{
    int *armed=context;
    if(*armed)return (rd(DE+0x8144)&DE_FRAME_END)!=0;
    clear_flag(DE_FRAME_END);
    *armed=!(rd(DE+0x8144)&DE_FRAME_END);
    return 0;
}
static void blank_layer(void)
{
    /* The last flip left the mapped command page and its header in place.
     * Never overwrite a pending queue or wait for frames after unplug. */
    if(hd.layer!=LAYER_ON||hd.failed||!hd.mode_count||!connected())return;
    uint32_t *c=os_display_command();
    c[8]&=~1u;
    if(!load_layer(c,os_owner_now_us()))return;
    int armed=0;
    if(!wait_field(later_frame,&armed,os_owner_now_us()+2u*hd.frame_us))note(F_STOP,5);
}
static int hdmi_stop(void)
{
    if(hd.link==LINK_STOPPED)return 1;
    if(hd.link==LINK_ROUTED){
        static const struct step mute[]={{0x1018,3,2},{0x3000,0x10,0x10},{0x3000,8,0},{0x4001,0x7f,0x7f}};
        const int muted=hfields(mute,4);
        if(!muted)unsafe(F_STOP,0);
        atomic_store_explicit(&hd.live,0,memory_order_release);
        wr(TV+0x04,0x1f00);   /* interrupt disabled, field flag cleared (the W0C flags 12:8 written 1 stay) */
        if(!os_owner_gic_disable(&line))return unsafe(F_STOP,1);
        if(!muted)return 0;
        if(!field(TV+0x90,1u<<31,0))return unsafe(F_STOP,2);
        /* Even a failed TOP readback can mean the HDMI clock route is
         * gone. Retrying controller accesses after this point can stall. */
        hd.link=LINK_UNROUTING;
    }
    if(!field(TOP+0x20,0x10100000,0)||!field(PHY+0x20,1u<<27,0))return unsafe(F_STOP,2);
    /* The vendor's top_phy_power(OFF): PHY reset, PDDQ, TX power, SVSRET and HPD sense cleared. */
    if(!field(PHY,0x1f,0))return unsafe(F_STOP,3);
    hd.link=LINK_STOPPED;
    return 1;
}

/* --- operations ------------------------------------------------------------------------------------------------------ */
static int off_all(void)
{
    if(hd.supply==SUPPLY_RETAINED)return 0;
    /* Close admission before the first change to a live output.
     * A busy off or mode change leaves playback and scanout intact. */
    unsigned state=atomic_load_explicit(&sampler,memory_order_acquire);
    if((state&PCM_HELD)||!atomic_compare_exchange_strong_explicit(&sampler,&state,0,
                                                                  memory_order_acquire,memory_order_relaxed))return 0;
    if(state&PCM_LOST)forget_sink();
    if(hd.on){
        /* Blank while the output still supplies timing. Loss of timing
         * or an unresolved command still requires stop and local reset. */
        blank_layer();
        const int stopped=hdmi_stop();
        if(!field(DE+0x8140,1,0))return unsafe(F_STOP,4);
        /* Allow a frame to settle. Elapsed time alone cannot prove DMA drain. */
        os_owner_sleep_us(hd.frame_us);
        if(!stopped)return 0;
        hd.on=0;
    }
    /* A disabled layer can still have pending requests. Verify the local
     * reset before detaching the master and releasing allocation holds. */
    if(!de_reset())return 0;
    if(!os_display_detach())return unsafe(F_DETACH,0);
    hd.layer=LAYER_OFF;
    for(unsigned i=0;i<OS_DISPLAY_MAPPINGS;++i)
        if(!os_large_drop(&hd.surfaces[i]))return unsafe(F_MEMORY,2);
    const int de=de_down_all();
    return hdmi_down()&&de;
}
/* A low hot-plug signal invalidates the running mode. Only the normal
 * shutdown can release its frames. A reconnect needs a fresh mode set. */
static enum ss_display_state probe(int edid)
{
    if(hd.on){
        if(!(atomic_load_explicit(&sampler,memory_order_acquire)&PCM_LOST)&&connected())return SS_DISPLAY_CONNECTED;
        atomic_fetch_or_explicit(&sampler,PCM_LOST,memory_order_release);
        forget_sink();
        if(!off_all()){
            if(!hd.failed)note(F_DISCONNECTED,0);
            return SS_DISPLAY_UNAVAILABLE;
        }
        note(F_DISCONNECTED,0);
        return SS_DISPLAY_DISCONNECTED;
    }
    hd.info.fault=hd.info.fault_detail=0;
    if(!hdmi_up())return SS_DISPLAY_UNAVAILABLE;
    enum ss_display_state state=connected()?SS_DISPLAY_CONNECTED:SS_DISPLAY_DISCONNECTED;
    if(state==SS_DISPLAY_CONNECTED&&edid&&!read_edid())state=SS_DISPLAY_UNAVAILABLE;
    return hdmi_down()?state:SS_DISPLAY_UNAVAILABLE;
}
struct port_args { unsigned output; struct sunstone_display_mode *modes; unsigned capacity; uint32_t format;
    const struct sunstone_display_mode *mode; uintptr_t pixels; uint32_t stride; struct ss_display_info *info; };
static const struct sunstone_display_port *port(unsigned i)
{
    const struct sunstone_board_description *b=sunstone_board_orangepi_zero3w();
    return i<b->display_port_count&&i<SS_DISPLAY_OUTPUTS?&b->display_ports[i]:NULL;
}
static int is_hdmi(unsigned i){const struct sunstone_display_port *p=port(i);return p&&i==hd.hdmi_port;}
/* Four lanes carry 24 bits per pixel. The burst profile uses 10/9 of
 * the nominal pixel rate. Never round a rate to obtain a PLL plan. */
static int panel_modes(const struct sunstone_display_port *p,struct sunstone_display_mode *out,unsigned capacity)
{
    const struct sunstone_panel *panel=p->panel;
    if(!sunstone_panel_valid(panel)||panel->mode_count>INT_MAX)return -1;
    int count=0;
    for(size_t i=0;i<panel->mode_count;++i){
        const struct sunstone_display_mode *m=&panel->modes[i];
        uint64_t ls=m->pixel_hz;
        if(panel->flags&SUNSTONE_PANEL_BURST){
            if(ls%9u)continue;
            ls=ls/9u*10u;
        }
        struct a733_dsi_video_timing timing;
        if(ls>UINT32_MAX/6u||a733_dsi_panel_timing(p,m,(uint32_t)(6u*ls),(uint32_t)ls,&timing)!=SUNSTONE_MODE_OK)continue;
        if((unsigned)count<capacity)out[count]=*m;
        ++count;
    }
    return count?count:-1;
}
/* TYPEC24 has no wired HPD pin. Read a fresh PD observation without
 * initiating negotiation or disturbing the default USB host profile. */
static unsigned blocker(const struct sunstone_display_port *p)
{
    if(p->connector==SUNSTONE_DISPLAY_DSI){
        if(!p->panel)return SS_DISPLAY_PANEL_MISSING;
        return panel_modes(p,NULL,0)>0?SS_DISPLAY_PANEL_SEQUENCE:SS_DISPLAY_PANEL_TIMING;
    }
    if(p->connector==SUNSTONE_DISPLAY_DP){
        struct a733_typec *tc=os_display_typec();
        if(!tc->config.displayport)return SS_DISPLAY_DP_DISABLED;
        const int hpd=a733_typec_dp_hpd(tc);
        if(hpd<0)return SS_DISPLAY_DP_NO_STATUS;
        return hpd?SS_DISPLAY_DP_LINK:SS_DISPLAY_DP_HPD_LOW;
    }
    return 0;
}
static int outputs_op(void *a)
{
    struct ss_display_output *out=a;
    int count=0;
    for(unsigned i=0;port(i);++i,++count){
        const struct sunstone_display_port *p=port(i);
        out[i]=(struct ss_display_output){.connector=p->connector,.state=SS_DISPLAY_UNAVAILABLE};
        strncpy(out[i].name,p->name,sizeof out[i].name-1u);
        if(i!=hd.hdmi_port){
            if(p->connector==SUNSTONE_DISPLAY_DP&&blocker(p)==SS_DISPLAY_DP_HPD_LOW)
                out[i].state=SS_DISPLAY_DISCONNECTED;
            continue;
        }
        out[i].state=probe(0);out[i].on=hd.on;
    }
    return count;
}
static int modes_op(void *p)
{
    const struct port_args *a=p;
    const struct sunstone_display_port *output=port(a->output);
    if(output&&output->connector==SUNSTONE_DISPLAY_DSI)return panel_modes(output,a->modes,a->capacity);
    if(!is_hdmi(a->output))return -1;
    if(probe(1)!=SS_DISPLAY_CONNECTED)return -1;
    for(unsigned i=0;i<hd.mode_count&&i<a->capacity;++i)a->modes[i]=hd.modes[i];
    return (int)hd.mode_count;
}
static int set_mode_op(void *p)
{
    const struct port_args *a=p;
    if(!is_hdmi(a->output))return -1;
    if(a->format!=SS_DISPLAY_XRGB8888&&a->format!=SS_DISPLAY_RGB565)return -1;
    /* Reject an unadvertised timing before blanking a live output.
     * Only the fresh EDID below authorizes the new scanout. */
    if(hd.on&&!sink_mode(a->mode)){
        if(probe(0)==SS_DISPLAY_CONNECTED)note(F_MODE,hd.mode_count);
        return -1;
    }
    if(hd.on&&!off_all())return -1;
    hd.info.fault=hd.info.fault_detail=0;
    if(!hdmi_up())return -1;
    if(!connected()){hdmi_down();return note(F_DISCONNECTED,0)-1;}
    if(!read_edid()){hdmi_down();return -1;}
    hd.active=sink_mode(a->mode);
    if(!hd.active){hdmi_down();return note(F_MODE,hd.mode_count)-1;}
    hd.bytes_per_pixel=a->format==SS_DISPLAY_XRGB8888?4u:2u;
    rates();
    hd.info.format=a->format;hd.info.flips=hd.info.flip_us=hd.info.vblanks=hd.info.underflows=0;
    /* DE layer formats (vendor de_base.h): 4 XRGB8888, 0x0a RGB565. */
    if(!de_up()){off_all();return -1;}
    if(!de_setup(a->format==SS_DISPLAY_XRGB8888?4u:0x0au)){off_all();return note(F_DE_SETUP,0)-1;}
    hd.link=LINK_ROUTED;
    hd.on=1;   /* from here a failure stops the DE too */
    if(!hdmi_video()){off_all();return note(F_HDMI_VIDEO,0)-1;}
    if(!hdmi_phy()){off_all();return -1;}
    if(!tv_setup()){off_all();return note(F_TV,0)-1;}
    atomic_store_explicit(&hd.vblanks,0,memory_order_relaxed);
    atomic_store_explicit(&hd.wake,0,memory_order_relaxed);
    atomic_store_explicit(&hd.live,1,memory_order_release);
    wr(TV+0x04,TV_VB_EN|0x1f00);
    if(!os_owner_gic_enable(&line)){off_all();return note(F_GIC,0)-1;}
    if(!field(TV+0x90,1u<<31,1u<<31)){off_all();return note(F_START,0)-1;}
    /* The vendor's source-start delay before it checks the link: 50 ms. */
    os_owner_sleep_us(50000);
    const uint32_t lock=rd(PHY+0x40),phy=os_owner_rd8(HDMI+0x3004),tv=rd(TV+0xfc);
    if(!(phy&2))forget_sink();
    if(!(lock&1)||(phy&3)!=3||(tv&0x60000000)){off_all();return note(F_START,(lock&1)|(phy&3)<<1|(tv>>29&3)<<3)-1;}
    if(!hfield(0x1018,3,1)){off_all();return note(F_START,0x20)-1;}   /* clear AV mute */
    if(hd.info.edid_lpcm48_stereo)atomic_store_explicit(&sampler,PCM_READY,memory_order_release);
    return 1;
}
static int show_op(void *p)
{
    const struct port_args *a=p;
    if(!is_hdmi(a->output)||!hd.on||probe(0)!=SS_DISPLAY_CONNECTED)return -1;
    const struct sunstone_display_mode *m=hd.active;
    const uint64_t row=(uint64_t)m->width*hd.bytes_per_pixel,bytes=(uint64_t)a->stride*(m->height-1u)+row;
    if(hd.layer==LAYER_PENDING)return -1;
    if((a->pixels&3)||(a->stride&3)||a->stride<row)return note(F_MEMORY,0)-1;
    struct os_large_hold *surface=NULL,*vacant=NULL;
    for(unsigned i=0;i<OS_DISPLAY_MAPPINGS;++i){
        struct os_large_hold *h=&hd.surfaces[i];
        if(!h->buffer.cell){if(!vacant)vacant=h;continue;}
        if(a->pixels>=h->buffer.base&&a->pixels-h->buffer.base<h->buffer.bytes){
            surface=h;break;
        }
    }
    const int fresh=surface==NULL;
    if(fresh){
        if(!vacant)return note(F_MAP,0)-1;
        if(!os_large_hold(a->pixels,SS_ACCESS_READ,vacant))return note(F_MEMORY,0)-1;
        surface=vacant;
    }
    const uint64_t base=surface->buffer.base,extent=surface->buffer.bytes;
    if(bytes>extent-(a->pixels-base)){
        note(F_MEMORY,0);goto unmapped;
    }
    if(!(surface->access&SS_ACCESS_UNCACHED)&&!os_display_clean(a->pixels,(size_t)row,a->stride,m->height)){
        note(F_MEMORY,1);goto unmapped;
    }
    uint32_t iova;
    uint32_t *c=os_display_command();
    const int mapped=c?os_display_map(base,extent,&iova,&hd.command_iova):0;
    if(mapped<0)return unsafe(F_MAP,1)-1;
    if(!mapped){
        note(F_MAP,0);goto unmapped;
    }
    /* The command page: one block header (data address, length in bytes with the address's high byte, dirty,
     * register offset), a zero header that ends the list, and layer 0's attributes (enabled, global alpha), size,
     * position, pitch and address (vendor de_base.h struct de_rcq_head; de_ovl_type.h struct ovl_u_lay_reg). */
    const uint32_t format=hd.bytes_per_pixel==4u?4u:0x0au;
    c[8]=0xff000003u|format<<8;c[9]=(uint32_t)(m->width-1u)|(uint32_t)(m->height-1u)<<16;c[10]=0;c[11]=a->stride;
    c[12]=iova+(uint32_t)(a->pixels-base);
    c[0]=hd.command_iova+32u;c[1]=20;c[2]=1;c[3]=OVL;c[4]=c[5]=c[6]=c[7]=0;
    const uint64_t started=os_owner_now_us();
    if(!load_layer(c,started)){
        if(hd.layer==LAYER_PENDING)unsafe(F_FLIP,rd(DE+0x8144));
        return -1;
    }
    /* The DE can latch the layer after the sink disconnects. Check again
     * before reporting success, including loss observed by the DMA task. */
    if(probe(0)!=SS_DISPLAY_CONNECTED)return -1;
    hd.info.flip_us=(uint32_t)(os_owner_now_us()-started);++hd.info.flips;
    if(rd(TV+0xfc)&0x60000000)++hd.info.underflows;
    return 1;
unmapped:
    if(fresh&&!os_large_drop(surface))(void)unsafe(F_MEMORY,2);
    return -1;
}
static int off_op(void *p)
{
    const struct port_args *a=p;
    if(!port(a->output))return -1;
    return !is_hdmi(a->output)||off_all()?1:-1;
}
static int end(void)
{
    /* Both owners stop in the device class. Revoke new starts, then
     * allow the DMA stall timeout (1 s), channel stop and lease returns. */
    if((atomic_fetch_and_explicit(&sampler,~PCM_READY,memory_order_acq_rel)&PCM_HELD)&&
       !os_owner_wait(audio_idle,NULL,os_owner_now_us()+1200000u))return -1;
    hd.info.fault=hd.info.fault_detail=0;
    return off_all()?1:-1;
}
static int info_op(void *p)
{
    const struct port_args *a=p;
    if(!port(a->output))return -1;
    struct ss_display_info *info=a->info;
    *info=is_hdmi(a->output)?hd.info:(struct ss_display_info){.fault=F_OUTPUT,.fault_detail=blocker(port(a->output))};
    if(is_hdmi(a->output))info->vblanks=atomic_load_explicit(&hd.vblanks,memory_order_acquire);
    return 1;
}

enum { CALL_OUTPUTS, CALL_MODES, CALL_SET_MODE, CALL_SHOW, CALL_OFF, CALL_INFO };
static int dispatch(unsigned call,void *arg)
{
    /* Reject queued calls even during OS shutdown, when os_owner_fault
     * leaves fault reporting to the close instead of recording it here. */
    if(hd.failed&&call!=CALL_OFF&&call!=CALL_INFO)return -1;
    switch(call){
    case CALL_OUTPUTS:return outputs_op(arg);
    case CALL_MODES:return modes_op(arg);
    case CALL_SET_MODE:return set_mode_op(arg);
    case CALL_SHOW:return show_op(arg);
    case CALL_OFF:return off_op(arg);
    case CALL_INFO:return info_op(arg);
    }
    return -1;
}
static void display_task(void *unused)
{
    (void)unused;
    OS_OWNER_SERVE(&owner,dispatch,end());
}
int os_display_task_privileged(void (*entry)(void *),void *context){return !context&&entry==display_task;}
/* HDMI's hot-plug, DDC and TMDS lines are dedicated pads: there is no pin to declare. */
int os_display_pins(struct a733_pin_handoff *pins){(void)pins;return 1;}
int os_display_start(void)
{
    hd.hdmi_port=SS_DISPLAY_OUTPUTS;
    for(unsigned i=0;port(i);++i)
        if(port(i)->connector==SUNSTONE_DISPLAY_HDMI&&port(i)->controller==0){hd.hdmi_port=i;break;}
    if(!os_display_power_start(&owner)||
       !os_owner_domain_register(&vo1_domain,&owner,10,DOMAIN_OWNER))return 0;
    if(!os_owner_register(&owner,OS_QUIESCE_DISPLAY,OS_SERVICE_DISPLAY))return 0;
    owner.priority=OS_PRIORITY_DISPLAY;
    return 1;
}
int os_display_launch(void)
{
    StackType_t *stack;
    TaskHandle_t task=os_guarded_task_create_runtime(display_task,"os-display",4096,NULL,
        owner.priority,&owner_tcb,1,&stack);
    atomic_store_explicit(&owner.task,task,memory_order_release);
    return task!=NULL;
}

/* The probes (the outputs, the modes) read the sink through the controller before any mode is set: the service starts
 * with the first of them, and is ready once a mode is set. After a fault no probe and no mode is offered; the application's
 * off and its info still run, so that it can try to put the display back. */
static int call(unsigned op,void *arg)
{
    if(op!=CALL_OFF&&op!=CALL_INFO&&!os_owner_start(&owner))return -1;
    return os_owner_call(&owner,op,arg);
}
int ss_display_outputs(struct ss_display_output out[SS_DISPLAY_OUTPUTS])
{
    if(!out)return -1;
    return call(CALL_OUTPUTS,out);
}
int ss_display_modes(unsigned output,struct sunstone_display_mode *modes,unsigned capacity)
{
    if(!modes&&capacity)return -1;
    struct port_args a={.output=output,.modes=modes,.capacity=capacity};
    return call(CALL_MODES,&a);
}
int ss_display_set_mode(unsigned output,const struct sunstone_display_mode *mode,uint32_t format)
{
    if(!mode)return -1;
    struct port_args a={.output=output,.mode=mode,.format=format};
    return os_owner_open(&owner,CALL_SET_MODE,&a);
}
int ss_display_show(unsigned output,const void *pixels,uint32_t stride)
{
    struct port_args a={.output=output,.pixels=(uintptr_t)pixels,.stride=stride};
    return call(CALL_SHOW,&a);
}
int ss_display_off(unsigned output)
{
    struct port_args a={.output=output};
    return call(CALL_OFF,&a);
}
int ss_display_info(unsigned output,struct ss_display_info *info)
{
    if(!info)return -1;
    struct port_args a={.output=output,.info=info};
    return call(CALL_INFO,&a);
}
